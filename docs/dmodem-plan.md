# Plan: connecting hsfuser to D-modem

> **Path note (2026-08-16).** `/home/philpem/dev/D-Modem-fork` no longer exists;
> it was consolidated into `/home/philpem/dev/sip-D-modem/d-modem/` after this
> document was written. That repo now contains **two** `slmodemd/` directories
> and only one is the fork's. The disambiguating test:
>
> ```sh
> grep -c SIP_RATE d-modem/slmodemd/modem.h   # 2 -> the fork's, use this
> grep -c SIP_RATE slmodemd/modem.h           # 0 -> the reconstruction's
> ```
>
> Note also that `chancall.sh` defaults `SLMODEMD` to the *reconstruction*, so
> set it explicitly. Paths below that say `D-Modem-fork` should be read as
> `sip-D-modem/d-modem`.



Phase 1 (one modem per process, two Conexant modems talking over an
inter-process link) is done. This is the plan for phase 2, to be agreed before
any code is written.

Background research is in [dmodem-interop.md](dmodem-interop.md).

---

## 1. There are two D-modems, and we were aimed at the older one

| | `sip-D-modem` (2021) | **`D-Modem-fork` (current)** |
|---|---|---|
| payload | raw PCM, no header | `struct socket_frame`: 4-byte type + 320-byte union = **324 B** |
| audio frame | 192 samples / 384 B @ **9600 Hz** | 160 samples / 320 B @ **8000 Hz** (20 ms) |
| sockets | one `SOCK_STREAM` | audio `SOCK_STREAM` + control `SOCK_DGRAM` |
| call control | none | `SOCKET_FRAME_SIP_INFO`, plus `MH`/`MD`/`MA` down, `SR`/`SH` up |
| child argv | `dial, audio_fd` | `dial, audio_fd, sip_fd` |

Verified directly: `slmodemd/modem.h:103-104` gives `SIP_RATE 8000` and
`SIP_FRAMESIZE (SIP_RATE/(1000/20))` = 160; `struct socket_frame` at `:140`.

**Recommendation: target the fork.** Its `chanshim.py` *is* the channel model and
speaks only that format; `claude_re/tools/hybrid_link.sh` links the bench against
it; and it is the only one with a call-control channel, which we need for
off-hook/ring rather than inventing our own signalling.

The fork is also the easier target for us: 8000 Hz is the G.711 rate we
ultimately care about, and 16000 → 8000 is an exact 2:1 decimation instead of
the older tree's 5:3.

---

## 2. Framing arithmetic

| | our engine | D-modem fork |
|---|---|---|
| rate | 16000 Hz | 8000 Hz |
| block | 128 samples = 8 ms | 160 samples = 20 ms |

40 ms is the common period: **5 of our blocks (640 samples) = 2 of their frames
(320 samples)**. Integer both ways, so the framing closes with no residue and no
drift. A 2:1 decimator with a modest anti-alias FIR is all the rate conversion
needed — nothing exotic, and it does not need to be adaptive.

Levels are full-scale unsigned int16, unscaled, on both sides — the research
verified the fork's internal resampler is unity gain. So no gain staging is
required initially, but level is the first thing to suspect if training fails
while framing looks correct.

---

## 3. The clock problem — the one real design tension

> **Superseded in part (8762498, 2026-08-17).** The driver's clock now comes
> from the sample count (`src/kstubs.c`), so the reason given below no longer
> holds, and `HSF_UNPACED=1` runs a `modem ... dmframe` child faster than real
> time against a peer that answers frame for frame. Kept as written for the
> history.

D-modem and slmodemd **have no clock**. slmodemd `select`s, reads one frame,
processes it, writes one frame back; it runs happily faster or slower than real
time (which is how their `replay.py` works).

**Our engine cannot.** Its timers come from the wall clock while its notion of
elapsed audio comes from the sample count, so anything other than real time
breaks dial-tone timeouts and makes the ring detector's
milliseconds-per-cycle test unsatisfiable at any cadence. We proved this the
hard way in phase 1: a pacing bug let the pipeline free-run and nothing worked.

**Therefore: we must be the clock.** Whatever we connect to, our side paces at
8 ms per block and the peer follows. That is fine against slmodemd (it has no
opinion) but it must be stated, because it removes "run the whole thing at
100× for a fast test" as an option on our side — the very trick their harness
relies on.

Flagged as *not determined* by the research and worth an early experiment:
whether our engine tolerates being clocked by frame *arrival* rather than by its
own timer, when the peer is the one pacing.

---

## 4. Transport options

The audio path is already isolated behind `src/link.h`, so the transport is a
substitution, not a rewrite.

| option | what it buys | cost |
|---|---|---|
| **A. socketpair, fork the peer** | exact drop-in for how slmodemd spawns d-modem; no addressing | both ends must be local and parent/child |
| **B. UNIX socket by path** | either side can start first; easy to insert a shim | trivial extra setup |
| **C. UDP** | remote peers, and the first place real jitter/loss appears | needs framing discipline; datagram loss is silent |
| **D. RTP proper** | the actual end goal | most work; only worth it once A–C are solid |

**Recommendation: A first** (it is exactly what slmodemd does, so it validates
the format against a real peer with the fewest variables), then **B** as soon as
we want a channel model in the middle, since B lets three processes meet without
a fork tree. C and D come later and are where clock drift stops being
hypothetical.

---

## 5. Where the adapter lives

Three places it could go:

- **In `hsfuser modem`** — it speaks `socket_frame` natively. Simplest topology,
  but bakes a peer's wire format into the modem process.
- **In `hsfuser exchange`** — the exchange already owns the line model and is
  where a channel model belongs. One line stays a local modem, the other becomes
  a D-modem peer.
- **A separate `hsfuser bridge` process** — converts our raw-PCM link to
  `socket_frame`. Testable standalone against a canned frame stream, with no
  modem involved.

**Recommendation: bridge first, fold in later if it earns its place.** It can be
tested with no modem and no D-modem, which matters because everything else in
this phase is hard to attribute when it fails.

---

## 6. The chanshim trap

`chanshim.py` applies impairments **on transmit, in each shim**, and
`peer_socket()` has exactly one `accept()`. **There is no third seat.**
Connecting to `CHAN_PORT` *replaces* a shim rather than joining the channel — so
our transmit would be unimpaired while our receive is impaired. That produces a
half-modelled channel which looks like it is working, which is the worst
possible failure mode for a comparison test.

Options, in preference order:

1. Run two shims and sit outside both (needs a shim change, or a second port).
2. Implement the impairments on our transmit side too, mirroring `chanshim.py`'s
   `CHAN_*` semantics, so each end impairs what it sends — matching their model.
3. Use `chanshim.py` unmodified and *state* that only one direction is impaired.

**Recommendation: 2.** The user has said changing d-modem's low-level interface
is acceptable, but mirroring the transmit-side model is less invasive and keeps
us a drop-in participant.

---

## 7. Proposed order

1. **Bridge, standalone.** `socket_frame` encode/decode + 2:1 resampler, tested
   against canned frames. No modem, no D-modem.
2. **Two hsfuser modems through the bridge**, i.e. our own phase-1 test but with
   the D-modem wire format in the middle. Proves format and resampler without a
   foreign peer.
3. **hsfuser ↔ real D-modem**, socketpair, no channel model. First cross-project
   call.
4. **Insert the channel model**, with transmit-side impairment on our end.
5. **Side-by-side comparison** — Conexant vs Smart Link over identical channel
   conditions. This is the actual objective.
6. **UDP/RTP transport**, where clock drift becomes real.

Steps 1 and 2 are worth doing even if the target tree changes, because the
resampler and the framing arithmetic are the same either way.

---

## 8. Decisions needed before starting

1. **Target the fork** (`D-Modem-fork`) rather than `sip-D-modem`? The research
   says yes; it is the user's call.
2. **Bridge as a separate process** first, or straight into the exchange?
3. **Mirror `chanshim.py`'s impairments on our transmit**, or change their shim
   to allow a third seat?
4. Is **"we are the clock"** acceptable, given it forecloses faster-than-real-time
   runs on our side?
