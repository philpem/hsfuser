# Measured behaviour over modelled channels

All figures are Conexant HSF talking to Conexant HSF, one modem per process,
over the D-modem `socket_frame` wire format at 8 kHz. No Smart Link datapump
and no D-modem process is involved — this is our own modem at both ends, which
is the control case for any later cross-project comparison.

Rates come from the modem's own `+MRR` report, not from throughput.
`+MCR` gives the modulation, `+ER` the error control, `+DR` the compression.
`AT+MR=1`, `AT+ER=1`, `AT+DR=1` enable them.

**`+MRR: <transmit>, <receive>`, and `CONNECT` reports the receive rate.**
Every table below said `rx / tx` until this was measured, and the order matters
the moment a result is asymmetric — it decides which *direction* of the path is
being blamed. Settled with `CHAN_L0_*` / `CHAN_L1_*`, which impair one
direction only (`impair_env_overlay`, added for this):

| impaired direction | originator reports | answerer reports |
|---|---|---|
| originator transmit (`CHAN_L0_SNR=21`) | `19200, 33600`, `CONNECT 33600` | `33600, 19200`, `CONNECT 19200` |
| answerer transmit (`CHAN_L1_SNR=21`) | `33600, 19200`, `CONNECT 19200` | `19200, 33600`, `CONNECT 33600` |

The impaired figure is the *first* field at the end that transmits into it and
the *second* at the end that receives from it, both ways round. That reading
inverted the diagnosis in §15.

A typical clean connection reports:

```
+MCR: V34
+MRR: 33600, 33600
+ER: LAPM
+DR: V.42B
CONNECT 33600
```

---

## 1. The channel itself costs nothing

| path | rate | notes |
|---|---|---|
| 16 kHz direct | 33600 | our own block format |
| 8 kHz `socket_frame` | 33600 | after the resampler and framing were fixed |
| + G.711 A-law | 33600 | 31529 bps payload vs 31531 linear |
| + G.711 μ-law | 33600 | 31530 bps payload |

A-law's ~38 dB SNR is comfortably more than 33600 needs, so companding on its
own is free. **The codec is not the obstacle for SIP.**

### Tandem transcoding — when the path crosses operators

A single pass is free; a **transform between laws** is not, because A-law's
13-segment curve and μ-law's 15-segment curve do not share decision levels.
Measured on a 12-tone excitation across the band (a single sine sits near its
extremes far more than a modulated carrier does, and companding error depends
on the amplitude distribution):

| chain | −13 dBFS | −25 dBFS | −37 dBFS |
|---|---|---|---|
| A-law, one pass | 37.5 dB | 37.5 dB | 35.8 dB |
| **A-law twice** (same law) | 37.5 dB | 37.5 dB | 35.8 dB |
| **A → μ**, one transform | **33.5 dB** | 36.3 dB | 33.6 dB |
| A → μ → A, out and back | 36.1 dB | 36.4 dB | 33.7 dB |
| A → μ → A → μ | **33.5 dB** | 36.3 dB | 33.6 dB |

Three results, one of which contradicts what we assumed going in:

1. **A second pass through the same law changes nothing at all** — not
   approximately, but bit-identically, because the samples already sit on that
   law's grid. `t_g711.c` asserts this with `memcmp`.
2. **One cross-law transform costs about 4 dB** at −13 dBFS, 37.5 → 33.5.
3. **Further transforms cost essentially nothing more.** Four transforms
   measure the same as one. We had assumed the error would *compound* with each
   hop; it does not. After the first transform the samples sit where the two
   grids nearly agree, and subsequent transforms barely move them.

That third point is the useful one: **a multi-hop route that transcodes
repeatedly is no worse than one that does it once**, so a poor result on such a
path should not be blamed on hop count.

**Prediction for the cross-operator trunk.** 33.5 dB is not fatal but it is not
free either. §2 measured full 33600 at 36 dB SNR and 33600/31200 at 33 dB, so a
transcoding path lands right on that boundary and should be expected to cost
**about one rate step**, not the connection. If the measured trunk does much
worse than that, transcoding is not the explanation and something else is
wrong — which is exactly the sort of thing having a prediction is for.

## 2. Noise alone

| SNR | modulation | tx / rx |
|---|---|---|
| clean | V34 | 33600, 33600 |
| 45 dB | V34 | 33600, 33600 |
| 39 dB | V34 | 33600, 33600 |
| 36 dB | V34 | 33600, 33600 |
| 33 dB | V34 | 33600, **31200** |
| 30 dB | V34 | 28800, 28800 |

Note the asymmetry at 33 dB — only `+MRR` reveals it; `CONNECT` reports one
number. Below about 30 dB the noise would be plainly audible to a human, at
which point a real line would be reported as faulty, so this range is
diagnostic rather than representative.

## 3. A realistic ATA channel

VG204 line response (flat to 3300, −6.2 dB at 3400, −15.5 at 3700, −33.6 at
3900), tilt, noise and A-law together. **These rows were measured with the
`vg204-2000` curve**, which §10 shows is about twice as steep as the real hop —
reproduce them with `CHAN_LINE=vg204`:

| condition | modulation | tx / rx | training |
|---|---|---|---|
| VG204 line + A-law | V34 | 33600, 33600 | 22.5 s |
| + tilt −6 dB, SNR 36 dB | V34 | 33600, 33600 | 22.5 s |
| + tilt −9 dB, SNR 32 dB | V34 | 28800, 28800 | 27.7 s |
| + tilt −12 dB, SNR 28 dB | V34 | 24000, 24000 | 22.9 s |

A textbook V.34 degradation curve, matching field experience: a good ATA gives
33.6k, a mediocre line 28.8k, a poor one 24k.

**The first row is the significant one.** Full-rate 33600 survives a modelled
VG204 ATA — which attenuates V.34's own 3429-baud upper edge by 14.9 dB —
*together with* G.711 companding. Those are the two impairments a SIP path
imposes unavoidably, and V.34 rides through both because its equaliser and
pre-emphasis exist for exactly this.

### Pre-emphasis: what the modem asks for

The SCR trace reports the V.34 pre-emphasis filter the receiver requests
(`Preemph chosen %d`, echoed as `Tx PreEmph`/`Rx PreEmph`). Against the VG204
line with tilt added:

| tilt | pre-emphasis filter | rate |
|---|---|---|
| 0 dB | 0 (flat) | 33600 |
| −3 dB | 2 | 33600 |
| −6 dB | 3 | 33600 |
| −9 dB | 3 | 33600 |
| −12 dB | 4 | 33600 |
| −18 dB | 4 | 33600 |
| −12 dB, **no A-law** | **4** | 33600 |

So pre-emphasis is doing exactly the job it exists for: the receiver measures
the slope, asks the far transmitter to pre-compensate, and full rate is held
even at −18 dB of tilt. **A-law is not influencing the choice** — −12 dB
selects filter 4 with or without companding.

Two things worth noting. The index saturates at 4 even at −18 dB, yet the rate
holds, so the adaptive equaliser is absorbing the residue. And tilt *alone*
never costs rate here: the composite cases in §3 that did lose rate combined
tilt with noise, which is consistent with pre-emphasis boosting the high end
where the noise is and so trading tilt correction for signal-to-noise ratio at
the top of the band.

## 4. Loss, jitter and sample slip

Loss and jitter turn out to be survivable and *graceful*. Abrupt retiming is
the one that breaks V.34 outright, and the contrast is the point of this
section.

Frame loss, measured properly: 15 trials per point, a fresh channel seed each
trial, and the **median negotiated rate** rather than pass/fail. Connect rate is
reported too but it saturates — the modem keeps connecting well past the point
where the rate has collapsed, so a binary hides the whole effect.

| impairment | connect | median rate | p25–p75 |
|---|---|---|---|
| clean (control) | 15/15 | 33600 | 33600–33600 |
| 0.5 % loss | 15/15 | 33600 | 26400–33600 |
| 1 % loss | 14/15 | 31200 | 21600–33600 |
| 2 % loss | 14/15 | 28800 | 21600–33600 |
| 4 % loss | 14/15 | 21600 | 19200–24000 |
| 20 ms jitter, 20 ms buffer | — | 33600 | see §6 |
| 20 ms jitter, **no** buffer | — | no connect | see §6 |

**Loss has no cliff.** It degrades the rate smoothly and monotonically —
33600, 33600, 31200, 28800, 21600 — while the *connection* survives even 4 %
loss in 14 of 15 attempts. Earlier versions of this file claimed a threshold
between 1 % and 2.5 %; there is no threshold, and the appearance of one came
from reading single trials of a binary outcome.

The practical reading for a packet network: **about 0.5 % is free, and beyond
that you trade rate roughly a step per doubling.** Nothing falls over.

### Sample slip — the impairment that does break it

`CHAN_DRIFT_PPM`, which inserts or deletes **whole samples**. No seed is
involved: the accumulator is deterministic, so unlike the loss rows above these
did not need re-measuring after the seed defect.

| slip drift | modulation | tx / rx | training |
|---|---|---|---|
| 5 ppm | V34 | 33600, 33600 | 22.5 s |
| 10 ppm | — | **no connect** | — |
| 20 ppm | — | **no connect** | — |
| 50 ppm | — | **no connect** | — |
| 100 ppm | V34 | **4800, 4800** | 52.6 s |
| 1000 ppm | — | **no connect** | — |

Set against the loss curve, the asymmetry is stark: **4 % of frames deleted
outright still connects at 21600, while 10 ppm of clock offset — one slipped
sample every twelve seconds — does not connect at all.** It is not the amount of
damage that matters, it is whether the stream's timing survives it.

### What "drift" means here, precisely

`impair.c` implements drift by inserting or deleting **whole samples** when the
accumulator crosses one sample. (Sign convention, since the two clock models
once disagreed about it: **positive ppm means the far end's clock is fast**, so
samples are deleted and the delay shrinks. `t_impair.c` now asserts that
`impair.c` and `drift.c` agree on this, which nothing previously checked.) That is a phase discontinuity each time, i.e.
what a jitter buffer does when it runs dry or overflows — **not** a smooth
frequency offset. The distinction matters: a real clock offset is a continuous
frequency difference, and V.34's timing recovery is designed to track it,
because the PSTN's own clocks differ.

So the honest reading of the table is a **slip rate**, not a clock tolerance:

| drift | slips/s at 8 kHz | one every | expected during a 22 s training |
|---|---|---|---|
| 5 ppm | 0.04 | 25 s | ~0.9 |
| 10 ppm | 0.08 | 12.5 s | ~1.8 |
| 100 ppm | 0.80 | 1.25 s | ~17.6 |

The 5-to-10 ppm cliff is therefore not a tolerance limit at all — it is the
point at which a slip becomes *likely to land inside the training window*.
**One abrupt sample slip during V.34 negotiation is enough to break it.** At
100 ppm, with ~18 slips during training, it still connects but collapses to
4800.

## 5. Smooth clock offset — the same drift done properly

`CHAN_SMOOTH_PPM` (`drift.c`) models the offset as it physically is: the stream
resampled at 1 + ppm/1e6 through a 48-tap Kaiser-windowed sinc, so the sampling
instants slide continuously and nothing ever jumps. The two ends get opposite
signs, since they are offset from each other rather than from a reference.

| smooth offset | modulation | tx / rx | training |
|---|---|---|---|
| 10 ppm | V34 | 33600, 33600 | 28.9 s |
| 50 ppm | V34 | 33600, 33600 | 33.0 s |
| 100 ppm | V34 | 33600, 33600 | 51.3 s |
| 200 ppm | V34 | 33600, 33600 | 46.2 s |
| 500 ppm | V34 | 33600, 33600 | 28.5 s |
| 700 ppm | V34 | 33600, 33600 | 28.5 / 28.9 / 46.8 s (3/3) |
| 800 ppm | — | **2 of 3 no connect**, third 16800, 4800 | — |
| 1000 ppm | — | **no connect** | — |

**Full rate to 700 ppm, then a cliff at 800.** Set against 10 ppm for the slip
model, that is a factor of seventy — and it settles the question:

| | breaks at | vs. a ±100 ppm crystal pair |
|---|---|---|
| whole-sample slip | 10 ppm | fails by 20× |
| smooth resampling | 800 ppm | passes with 3.5× margin |

**The offset was never the problem; the reconciliation method is.** This is
what the hardware precedent predicts. Real modems ran on cheap crystals and
V.34 worked, because a V.34 receiver recovers the far end's symbol clock from
the signal and tracks it continuously. 700 ppm is several times the worst
offset a pair of consumer crystals produces.

800 ppm is a genuine transition rather than a wall: one run in three still
connected, but at 16800/4800 — timing recovery holding on by its fingertips.

### How these were measured

The boundary is only meaningful if offset is the sole variable, and two things
had to be controlled for.

*Repeats.* An earlier sweep had 100 ppm fail once and pass twice, so the rig
does produce spurious training failures. Every figure at the boundary is
therefore n=3: 700 ppm passed 3/3 at full rate, 800 ppm failed 2/3.

*Latency.* `drift.c` primes its buffer with silence, so the lag is real added
delay. Sizing that lag from the actual ppm — the obvious implementation —
varies latency and offset **together**, and any threshold found could be
either. The lag is therefore fixed at the `DRIFT_MAXPPM` worst case for every
run: a constant 212 ms regardless of offset. Pure delay was separately
confirmed harmless (0/32/128/256 ms all train to 33600, the last in 35.3 s),
and the longer training times in the table above versus a clean run are that
constant latency, not the offset.

### Consequence for RTP

**V.34 over RTP is viable, but only with an asynchronous sample-rate
converter.** The two reconciliation strategies are not merely different in
degree:

- A path that drops or duplicates samples **will not carry V.34** at any
  plausible offset. Consumer crystals are ±20–100 ppm and two endpoints can
  differ by over 200 ppm — a slip every few hundred milliseconds, where a
  *single* slip during negotiation is enough to break training.
- A path that **resamples smoothly** carries it at full rate with room to
  spare, tolerating several times the worst offset real hardware produces.

So the SIP endgame needs a proper ASRC in the receive path, clocked off the
RTP timestamps. That is a well-understood component, and the margin measured
here says it does not need to be a particularly good one — though it does need
to be *flat*. The first attempt at one here rolled off 3 dB at 3400 Hz and cost
the entire connection, which is a sharper constraint than its ppm accuracy.

---

## 6. Jitter, through a jitter buffer


The `20 ms jitter → no connect` result above was an artefact of the model, in
the same way the drift results were. `impair.c` redrew the read pointer's
position *every block*, so 20 ms of jitter meant a phase discontinuity of up to
160 samples, fifty times a second. That describes a receiver with **no jitter
buffer at all**, which nothing real is built as.

`CHAN_JBUF_MS` adds the receiver that was missing. Each frame's transit delay
is drawn from `[0, CHAN_JITTER_MS]`; a buffer of the given depth absorbs
everything up to that depth, and a frame arriving after its playout slot is
**discarded**, exactly as a real buffer discards it. Playout stays continuous
and in phase, and the only cost of the buffer itself is its depth in latency.

Discard rates are **measured** over 200 000 frames, not computed — the mapping
from buffer depth to discard rate goes through `ms_to_n`'s rounding, and the
arithmetic version of this table was wrong by enough to matter.

**Covered jitter — the buffer is at least as deep as the jitter.** These rows
consume no randomness at all: `transit > jbuf_n` is unsatisfiable when
`jbuf >= jitter`, verified as exactly zero drops at every seed tried. They are
therefore seed-independent, and were never affected by the seed defect below.

| jitter / buffer | discard | modulation | tx / rx |
|---|---|---|---|
| 20 ms / 20 ms | 0 % | V34 | 33600, 33600 |
| 60 ms / 60 ms | 0 % | V34 | 33600, 33600 |
| 100 ms / 100 ms | 0 % | V34 | 33600, 33600 |

**Covered jitter is free, at any magnitude.** 100 ms of it costs nothing but
100 ms of latency. What matters is not how much jitter there is, but whether the
buffer covers it — the opposite of what the old model said.

**Uncovered jitter**, at 15 trials per point with a fresh seed each:

| jitter / buffer | discard | connect | median rate | p25–p75 |
|---|---|---|---|---|
| 20 ms / 19.6 ms | 1.82 % | 14/15 | 28800 | 21600–33600 |
| 20 ms / 10 ms | 49.4 % | — | no connect | — |
| 20 ms / 0 ms | 99.4 % | — | no connect | — |

### Uncovered jitter is loss, and the numbers say so

An undersized buffer discards late frames, the stream stays in phase, and what
reaches the modem is indistinguishable from frame loss. That is structural — the
discard path zeroes a frame and leaves the delay untouched, and `t_impair.c`
asserts `walk == 0` across a run where half the frames are discarded.

The measurement agrees quantitatively. 1.82 % of jitter-discard gives a median
of 28800, which sits exactly where §4's loss curve puts 1.82 %:

| drop rate | median rate |
|---|---|
| 1 % loss | 31200 |
| **1.82 % jitter-discard** | **28800** |
| 2 % loss | 28800 |

This claim was made, withdrawn, and then restored, so it is worth recording why
it was hard to get: the withdrawal came from a sweep with `CHAN_SEED` fixed, and
the two mechanisms fire on **opposite tails of the same uniform stream**, so
they drop disjoint frames and each condition was measuring one particular
channel. See the note on seeds at the end. With seeds varying they agree.

### Consequence for RTP

Jitter is a **buffer sizing problem, not a modem problem** — and a mild one,
since the depth needed is bounded by the network's jitter and V.34 tolerates
well over 100 ms of added latency (256 ms still trains). Size the buffer to
cover the jitter and it costs nothing at all. Undersize it and it becomes
discard, which behaves exactly like §4's loss curve: about 0.5 % is free, and
past that the rate falls roughly a step per doubling without the connection
failing.

Since the buffer is nearly free, the design advice is simply to make it
comfortably deeper than the measured jitter rather than to trim it against a
discard budget.

Note this pulls against the ASRC conclusion of §5 in a way worth stating: a
buffer wants to be *deep* to cover jitter, and deep buffers make clock offset
accumulate faster. The two are handled by different mechanisms — depth for
jitter, resampling for offset — and an implementation needs both. What it must
not do is reconcile clock offset by letting the jitter buffer slip, which is
the single combination these measurements say will not work.

## 7. The first live call — 33600 over real SIP/RTP

Extension to extension through the bench Asterisk, both ends HSF, one `hsfsip`
endpoint each:

```
+MCR: V34
+MRR: 33600, 33600
+ER: LAPM
+DR: V.42B
CONNECT 33600
```

Both sides report it — the answering side saw `RING`, answered, and trained to
the same rate. **Full rate, over a real packet network, with no channel model
in the path.**

Measured conditions during the call, from the endpoint's own RTCP:

| | value |
|---|---|
| rx packets | 6416, **1 lost** (0.016 %), 0 duplicated, 0 reordered |
| rx jitter | mean 431 µs, max 2875 µs |
| tx packets | 6418, 0 lost |
| round-trip time | mean 1112 µs, max 2746 µs |
| ring underruns / overruns | 0 / 246 |

This is a benign path, and that is the point of running it first: it is the
control. Loss of 0.016 % is far below the ~0.5 % §4 measured as free, and 2.9 ms
of jitter is nothing against a 20 ms frame. **The model predicted full rate here
and reality agrees**, which is the first evidence that the modelled results mean
anything about real paths.

The 246 overruns are worth noting rather than dismissing: both endpoints ran on
one machine and therefore one clock, so that is not clock offset — it is the
ring's pacing against RTP arrival. On a trunk, where the oscillators really are
independent, this is the counter that matters (§5, and the ASRC that does not
yet exist).

### Three things the live call found that no self-test had

1. **RTP port collision.** pjsua defaults the media port to a fixed 4000 with no
   range, so two endpoints on one machine collide: the second fails to bind, its
   INVITE fails transport selection, and the call limps. Every test until then
   had run one endpoint at a time — and running both ends on one host is exactly
   what an extension-to-extension test is.

2. **No dial tone on the SIP line.** `exchange.c` has always presented dial tone;
   a SIP line is silent until the far end answers. The modem waited for it and
   gave up with `NO DIALTONE`, never placing the call at all. `sipmode.c` now
   presents the same 350+440 Hz until the far end has audio, so the two harnesses
   are indistinguishable to the modem.

3. **The capture lost 93 % of itself.** With the far end silent, the transmit
   queue filled and dropped 7003 of 7499 frames. That is the wrong trade: what we
   transmitted is exactly the record needed to work out why nothing came back.
   One direction running dry now pairs against silence, which is also the honest
   record — if no frame arrived, silence is what the modem heard.

## 8. Interop against real hardware modems

Every measurement before this had **our own code at both ends**, where a shared
misreading of V.34 would be invisible to all of it. These are the first peers
that are not ours. All calls placed from HSF over SIP through the bench PBX to
the modem's extension.

| peer | modulation | tx / rx | error control | compression | peer's own report |
|---|---|---|---|---|---|
| HSF (ours) | V34 | 33600, 33600 | LAPM | V.42bis | — |
| SupraExpress 56e PRO | V34 | 31200, 31200 | LAPM | V.42bis | `CONNECT 31200` |
| Oli'Net V92 | V34 | 31200, 31200 | LAPM | V.42bis | `CONNECT 31200` |
| USR Courier V.34 | V34 | 28800, 28800 | LAPM | none | `CONNECT 28800/ARQ` |

**HSF interoperates with all three**, V.34 with LAPM every time, and in each case
the peer's own reported rate agrees with our `+MRR`. That is the result this
whole project needed and could not get from itself: the datapump is right, not
merely self-consistent.

### Reading the rates

**The Courier's 28800 is its own ceiling, not a fault — and this is measured
from both ends, not inferred from a model name.**

*From the modem itself.* USR's `&N` command pins the link rate, so the values it
accepts are the rates it can do:

```
AT&N14   (28800)  ->  OK
AT&N15   (31200)  ->  ERROR
AT&N16   (33600)  ->  ERROR
```

It refuses to be set above 28800. `ATI7` lists `HST, V32bis, Terbo, V.FC, V.34`
— original V.34, which topped out at 28800; 33600 arrived with the 1996
extension and this unit predates it. It also negotiated no compression, which
fits its vintage against V.42bis.

*From our own datapump.* The SCR trace records the V.34 rate selection, and it
separates what the CHANNEL could carry from what was agreed:

```
ALL/V34Call/RxSym/RateSelection Max Rx Rate 31200
ALL/V34Call/RxSym/RateSelection BitRates: Rx 28800 , Tx 28800
```

**Our receiver measured the channel as good for 31200 and then negotiated
28800.** The path was not the limit; the far end was. Two independent
measurements, from opposite ends of the call, agreeing.

That also explains the other two. 31200 is what the SupraExpress and the
Oli'Net each negotiated — i.e. exactly the channel ceiling our own receiver
measured on this path. So the analogue hop to a hardware modem costs one step
relative to SIP-to-SIP, both hardware modems hit that ceiling, and the Courier
alone is held below it by its own capability.

**Two independent chipsets both settling at 31200** is more interesting than
either alone. The SupraExpress and the Oli'Net share no design, and both land one
step below the 33600 that HSF reaches against itself over the same PBX — so the
path to a hardware modem costs about one rate step relative to the path between
two SIP endpoints.

That is consistent with §3 and is arguably its confirmation. An analogue modem
must reach the PBX through an FXS port or ATA, which adds a genuine analogue hop
— codec, hybrid, level and band-edge rolloff — on top of the packet path. §3
measured a modelled VG204 ATA as costing nothing on its own but a step once
combined with tilt or noise, and one step is exactly what shows up here.

This is now measurement rather than inference for the *ceiling* — `Max Rx Rate
31200` is our receiver's own estimate of the channel, and both hardware modems
landed on it. What remains uncharacterised is *why* the analogue hop costs that
step: level, band-edge rolloff, hybrid echo or codec. The probe run against a
modem extension would separate those.

### Tracing the negotiation

`HSF_SCR=scrXXXX.log` makes the driver decode the negotiation as it happens —
the V.8 state machine, `AnsAm` detection, the V.21 capability exchange, the
data pumps offered (`V90`, `V34 Duplex`, `V32`), the INFO0 fields one at a time
(symbol rates 2743/2800/3429 supported, carrier abilities at 3000 and 3200), and
then the rate selection above. It is the most direct answer to "what actually
happened on that call".

**Tracing used to change the result, and no longer does.** It writes ~100 KB per
call, and that used to be one `pwrite()` per line from the driver's own
execution — which is the audio path. 1820 syscalls for a `pair` run, measured,
against zero untraced; a traced call to the SupraExpress failed to train where
the untraced one reached 31200 reliably.

The audio path now only appends to a preallocated ring and a writer thread does
the syscalls (`src/kstubs.c`), taking it to 210 syscalls, none of them on the
audio path. Traced and untraced agree at 33600 across repeated runs, and the
trace content is byte-identical to before. If the ring ever overflows it drops
rather than blocks and writes a `*** TRACE GAP ***` marker into the trace at the
point of loss, so a gap is never silent; `HSF_SCR_BUF` sizes it.

### Identifying the modems

The bench notes require checking which `/dev/ttyUSB*` is which at the start of
every cycle, and the mapping is **not** in extension order:

| device | modem | extension |
|---|---|---|
| `/dev/ttyUSB0` | Oli'Net V92 | 1903 |
| `/dev/ttyUSB1` | USRobotics Courier HST Dual Standard V.34 | 1902 |
| `/dev/ttyUSB2` | SupraExpress 56e PRO | 1901 |

`tools/modem-id.sh` asks rather than assumes. Note it has to try several `ATIn`:
no two makes agree on which one carries the model name, and the Courier answers
`ATI3` with a call timer that looks like an identification and is not.

## 9. Why the analogue hop costs a rate step — measured

§8 established that both hardware modems land on 31200 where HSF-to-HSF reaches
33600 over the same PBX, and that our own receiver measured the channel as good
for 31200. This is what that step actually is.

### The measurement comes free with every call

V.34 phase 2 sends **~21 equal-amplitude tones on a 150 Hz grid** — a calibrated
sweep, transmitted by the peer to a standard, specifically so the far end can
measure the channel. Every recorded call therefore contains a frequency response
measurement of its own path, needing no cooperation from the peer and no extra
call. `tools/v34probe.py` recovers it from any `captures/*/audio.wav`.

Averaged over every probe repetition in each call, normalised to the 800–2400 Hz
mean so that peers transmitting at their own levels stay comparable:

| Hz | HSF↔HSF (33600) | SupraExpress (31200) | Oli'Net (31200) | Courier (28800) |
|---|---|---|---|---|
| 300–3300 | flat, ±1.5 dB | flat, ±2.6 | flat, ±1.5 | flat, ±2.7 |
| 3450 | −0.1 | −1.1 | −2.9 | −3.8 |
| 3600 | **+1.4** | **−2.1** | **−4.6** | **−4.6** |
| 3750 | **−0.0** | **−8.8** | **−11.2** | **−9.9** |

**The pure SIP path is flat to 3750 Hz. All three analogue paths roll off at the
top of the band** — 2 to 4.6 dB down at 3600, and 9 to 11 dB at 3750.

### Why that costs exactly one step

V.34 at 3429 baud on a 1959 Hz carrier occupies **244–3674 Hz**, so 3600 Hz is
*inside* the working band, close to its upper edge. Losing 2–5 dB there removes
margin from the band edge and so reduces the achievable bits per symbol.

Everything else is ruled out by measurement:

- **Not the symbol rate.** All four paths negotiated 3429 baud, the highest
  available — measured from the occupied bandwidth of the trained signal. The
  rate difference is bits per symbol at the same baud, which is an SNR-margin
  question by definition.
- **Not the codec.** Every path is A-law end to end: 100 % of received samples
  land exactly on the A-law grid, 3 % on μ-law's. No transcoding stage, so §1's
  tandem-companding penalty does not apply here.
- **Not gross frequency response.** Flat within a couple of dB from 300 to 3300
  on every path, analogue hop or not.
- **Not echo.** Measured with a chirp (§11), the analogue hop has **no echo
  above about 46 dB return loss** — none that a method able to find a 40 dB
  echo could see. (An earlier draft reported 33–37 dB here from correlating a
  V.34 call against itself; that figure was an artifact and is retracted.)

### This validates §3's model, and corrects it

§3 modelled a VG204 ATA as flat to 3300, then −6.2 dB at 3400, −15.5 at 3700.
The real analogue hop measured here is **flat to 3300 then rolling off** — the
same shape, which is the part that matters, and a genuine confirmation that the
modelled curve describes the right phenomenon.

But it is roughly **twice as aggressive in dB** as the real thing:

| | model (§3) | measured |
|---|---|---|
| ~3400–3450 | −6.2 dB | −1.1 to −3.8 dB |
| ~3700–3750 | −15.5 dB | −8.8 to −11.2 dB |

That explains a discrepancy left open in §3: the modelled VG204 combined with
tilt and noise dropped to 28800 and then 24000, while a real ATA costs a single
step. The model's band edge is too steep. Anyone using `CHAN_LINE` to represent
a typical ATA should expect it to be pessimistic by about a rate step.

### The driver already measures all of this, and we cannot read it

The SCR trace shows the datapump doing exactly this measurement — and every
number destroyed by the `INT_MIN` formatter bug of
[debug-trace.md](debug-trace.md) §9:

```
ALL/V34Call/phase2/probing/results -   RxLevel       =--2147483648.-2147483648
ALL/V34Call/phase2/probing/results -   NoiseLevel    =--2147483648.-2147483648
ALL/V34Call/phase2/probing/results -   HarmonicLevel =--2147483648.-2147483648
ALL/V34Call/phase2/probing/results  3450    --2147483648.-2147483648
ALL/V34Call/phase2/probing/results ^^^ SNR of L2 Is  = --2147483648.-2147483648 dB
```

Received level, noise level, harmonic distortion, the per-tone response table
from 150 to 3750 Hz, the noise slope and the L1/L2 SNRs — the complete channel
characterisation, computed by the modem, unreadable.

**So the bug is not cosmetic.** It was closed on the grounds that only the trace
consumes it; this investigation is what the trace was for, and it had to be done
the long way round instead.

Worth noting for whoever returns to it: these particular lines carry **one float
each**. The shim in `fix/format-floats` failed because trailing conversions on
multi-value lines read past the end of the argument list and got garbage that
looked like pointers — a hazard that does not exist on a line with a single
conversion. A fix restricted to the last conversion in a format string would
recover precisely this table while never dereferencing past the arguments.

## 10. The line curve, re-fitted against real hardware

§3's results were measured with `linemodel.c`'s original curve, fitted to points
from a VG204 ATA. §9 measured the real analogue hop on this bench and found that
curve **the right shape and about twice too steep**.

The measurement is the difference between an analogue path and a pure-SIP call
between two of our own endpoints. That subtraction matters: the V.34 probe grid
beats against the analysis FFT and puts a ±0.7 dB ripple in *every* column
including pure SIP, and differencing cancels it. What is left is what the
analogue hop itself adds, averaged over all three modems:

| Hz | 3000 | 3150 | 3300 | 3450 | 3600 | 3750 |
|---|---|---|---|---|---|---|
| measured | −0.5 | −0.9 | −1.6 | −2.5 | −5.2 | −10.0 |
| vg204-2000 | −0.0 | −2.1 | −4.1 | −7.4 | −11.6 | −16.4 |

`CHAN_LINE` now selects between them:

- **`CHAN_LINE=1`** (or any value but `vg204`) — the curve measured here. The
  default, because it is the accurate one.
- **`CHAN_LINE=vg204`** — the original, kept so §3 stays reproducible.

Above 3750 Hz is **extrapolated, not measured** — the probe grid stops there.
Nothing V.34 does depends on it; the signal is already 10 dB down and outside
the 244–3674 Hz band that 33600 occupies.

`t_linemodel.c` asserts both curves: the new one against the measured points
(worst 0.37 dB), and that the old one is still reachable and still itself.

### What actually changes — less than expected

Re-running §3's impaired rows on both curves, 11 trials each with a clean
control:

| condition | curve | connect | median | p25–p75 |
|---|---|---|---|---|
| clean (control) | — | 11/11 | 33600 | 33600–33600 |
| tilt −9, SNR 32 | vg204-2000 | 11/11 | 28800 | 28800–28800 |
| tilt −9, SNR 32 | **ata-measured** | 11/11 | 28800 | 28800–28800 |
| tilt −12, SNR 28 | vg204-2000 | 11/11 | 24000 | 24000–24000 |
| tilt −12, SNR 28 | **ata-measured** | 10/11 | 24000 | 24000–**26400** |

**The correction barely moves them**, and that is worth understanding rather
than glossing over. Those rows combine the line curve with tilt *and* noise, and
at these settings the tilt and SNR dominate: the band-edge difference between
the curves is a few dB in a region the tilt is already attenuating and the noise
is already limiting. Only the harshest row shows it at all, where the corrected
curve reaches 26400 in the upper quartile against a flat 24000.

So the honest summary is that the old curve was wrong about the *hop*, not
necessarily about the *composite* conditions §3 tabulated. Where it matters is
any result attributing a rate loss to the line response alone — §8's analogue
hop costs one step, and the old curve would have predicted two.

## 11. Hybrid echo

`impair.c` modelled everything except echo, which is a real omission for any
path touching the PSTN — and the reason V.34 carries an echo canceller at all.
Every measurement before this was echo-free, so that canceller had **never been
exercised**: a path the model called fine could have failed live for a reason we
had no way to express.

`CHAN_ECHO_MS` / `CHAN_ECHO_DB` give the near hybrid and `CHAN_ECHO2_*` the far
one, since a SIP-to-PSTN call has one at each end. Return loss is quoted as
positive dB **down**, the way it is measured — the opposite sense to
`CHAN_ATTEN_DB`, which is worth knowing before reading a config line.

It bites hard. On an otherwise clean channel:

| echo | rate |
|---|---|
| none | 33600 |
| 22 dB at 12 ms | **16800** |

### Why the parameters are not fitted to the bench yet

**Echo cannot be measured from a V.34 call recording by correlating transmit
against receive.** Both ends transmit the *same* standardised sequences — the
phase-2 probe tones on one 150 Hz grid, the training patterns — so the two
channels are structurally correlated whether or not any echo exists.

The control that settles it: correlating one call's transmit against an
**unrelated** call's receive gives ~30 dB, against ~25 dB for a matched pair.
The floor swamps the signal, and **the 33–37 dB "ERL" previously reported for
these paths is that artifact rather than echo.**

Separating them needs a stimulus the far end does not reproduce.

### §11 The chirp, and what it found

A swept sine is the one signal on the line that nothing else resembles. Its
autocorrelation is a sharp impulse, so deconvolving the return *is* the impulse
response; and because nothing in V.34 sweeps, the far end's signal is genuinely
uncorrelated with ours rather than merely assumed to be. **That is what lets the
measurement run while the far end is transmitting**, which is what blocked the
previous attempt — the bench's modems answer and start training immediately and
never go quiet.

Exponential rather than linear, deliberately: with a log sweep the harmonic
distortion products land at *negative* time in the deconvolved result, separated
from the linear response instead of smeared through it. Every path here is
A-law companded, so a linear sweep would fold quantisation distortion into the
echo estimate and read a longer, messier hybrid than exists.

Design: 250 ms sweeps over 300–3400 Hz, 150 ms gap, 16–24 repetitions. The
time-bandwidth product gives ~29 dB of processing gain and the averaging adds
~12 dB more, which is what allows a 25 dB echo to be read out from under an
interferer of comparable power. The gap is not padding — it is the window the
response tail lands in, and without it one sweep's tail is deconvolved as the
next sweep's direct path.

**Calibration first.** `t_chirp` plants echoes through the same `echo.c` the
model uses and asks for them back:

| planted | recovered |
|---|---|
| 20 dB @ 12 ms | 20.0 dB @ 12.00 ms |
| 25 dB @ 6 ms | 25.0 dB @ 6.00 ms |
| 15 dB @ 30 ms | 15.0 dB @ 30.00 ms |
| 20 dB @ 12 ms, **interferer at the echo's own level** | 20.0 dB @ 12.00 ms |

That last row is the case the correlation method could not do at all.

**Measured on the bench: no echo.** A chirp call to the SupraExpress on 1901,
with the modem answering and training throughout, reports the strongest tap at
−46.4 dB against a residual floor of −46.6 dB — no margin, so the probe declines
to call it a measurement rather than reporting a number.

To show that is a null and not a blind spot, the same real capture was re-run
with echoes planted into its receive channel, keeping the far end's actual V.34
training as interference:

| planted into the real capture | recovered |
|---|---|
| 20 dB @ 11 ms | 20.0 dB @ 11.00 ms |
| 30 dB @ 11 ms | 29.9 dB @ 11.00 ms |
| 40 dB @ 11 ms | 39.7 dB @ 11.00 ms |

So the tool would have found an echo at 40 dB on this exact path and found
none. **The bench's SIP-to-FXS path has an echo return loss better than about
46 dB**, which is most plausibly the gateway's own echo canceller doing its job.
That corroborates §9 independently: echo is not what costs the analogue hop its
rate step, and now that is measured rather than argued.

**The model still ships with echo off**, and now for a better reason than
before — not because we could not measure it, but because on this bench there
is nothing to model. `CHAN_ECHO_MS`/`CHAN_ECHO_DB` are calibrated and ready for
a path that does have one; §10 shows what happens when it does.

Two numbers are reported, and conflating them is worth avoiding. `erl_db` comes
from the strongest tap and round-trips exactly: plant `CHAN_ECHO_DB=20` and it
reads 20.0. The whole-response energy figure reads ~1.2 dB stronger for a single
clean reflection, because a 300–3400 Hz sweep cannot represent a perfect impulse
and leaves shoulders about 18 dB down either side — a property of the probe, not
of the path.

## 12. The echo window was too narrow — and the result is still inconclusive

**A real bug, found by reading D-modem's `chirpdelay.py`.** Its header records
this bench's echo measured at **205.6 ms** — a round trip through both jitter
buffers, packetisation and the VG204, not a 2-wire reflection.

Our probe could not have seen that. It fitted 512 taps (**64 ms**), and
`chirp_fit` additionally clamps the fit to the inter-sweep gap, which was
150 ms. So §11's "no credible echo" meant **"we did not look far enough out"**,
twice over. A packet path puts its echo hundreds of milliseconds away, not tens.

Fixed: `CHIRP_MAXTAP` now covers 512 ms, `PROBE_ECHO_TAPS` is tunable at run
time, and `CHIRP_GAP_S` must be opened past the delay of interest **at capture
time**, since the gap is part of the stimulus and cannot be widened afterwards.

### What the wider window actually showed

| run | window | strongest path | floor | verdict |
|---|---|---|---|---|
| 1901, run 1 | 300 ms | **175.75 ms, 39.1 dB down** | −48.2 dB | 9 dB margin |
| 1901, run 2 | 300 ms | −67.6 dB | −37.9 dB | nothing |
| 1901, run 2 | 64 ms (control) | −101.6 dB | −58.9 dB | nothing |

**One candidate, not reproduced.** The second run's noise floor was 10 dB worse,
which is enough to hide a 39 dB echo entirely — so it does not refute the first,
it just fails to confirm it. The floor is set by how loudly the far end happens
to be training over the measurement, and that varies per call.

So the position is *inconclusive*, not *negative*, and specifically:

- §11's bound of "no echo above ~46 dB" applies **only within 64 ms** and should
  be read that way. It says nothing about the packet round trip.
- There is a candidate at ~176 ms, in the same regime as D-modem's 205.6 ms,
  worth chasing rather than claiming.
- Confirming it needs repeats with a controlled floor — ideally a far end that
  answers and stays quiet, which is the same obstacle §11 hit.

## 13. The gateway's line impedance explains both results

The bench's analogue side is a **Cisco VG204**, and its FXS ports are configured
for modems rather than for speech: `no echo-cancel enable`, `no non-linear`,
`no comfort-noise`, `no vad`, `compand-type a-law`, `bearer-cap 3100Hz`,
`cptone GB`. So nothing in the gateway is cancelling or suppressing anything.

**The impedance setting changed between the two sets of measurements, and that
is the physical explanation for both of this section's puzzles.**

- The original `CHAN_LINE` curve (`vg204-2000`) was taken with the port at its
  **default** impedance, which is a mismatch against a UK modem.
- The gateway is **now set to `complex2`**, the UK/BT complex impedance, and
  every measurement in §9 and §11 was taken that way.

### It is not that the old model was wrong

§10 recorded the re-fitted curve as the old one being "about twice too steep".
That framing is wrong, and this is the correction: **both curves are right, for
different gateway configurations.** A mismatched termination reflects more and
rolls off harder; matching it flattens the band edge. The two curves differ
because the hardware differed, not because the earlier fit was inaccurate.

| Hz | 3300 | 3450 | 3600 | 3750 |
|---|---|---|---|---|
| default impedance (`vg204-2000`) | −4.1 | −7.4 | −11.6 | −16.4 |
| `complex2` (current default) | −1.6 | −2.5 | −5.2 | −10.0 |

Keep both. `CHAN_LINE=vg204` selects the mismatched curve, which is the
realistic model for a gateway nobody has tuned — probably the commoner case in
the field.

### And it explains the absent echo

A 2-wire hybrid reflects in proportion to how badly its termination is matched.
`complex2` against a UK modem is a *good* match, so the hybrid balance is good
and there is little to reflect. Measured with the chirp against all three
modems, with the gateway's echo canceller **disabled**, so this is the raw
hybrid:

| modem | strongest tap | residual floor | conclusion |
|---|---|---|---|
| SupraExpress 56e PRO | −46.4 dB | −46.6 dB | no echo above ~46 dB |
| USR Courier | −41.0 dB | −27.2 dB | no echo above ~27 dB |
| Oli'Net V92 | −70.0 dB | −38.7 dB | no echo above ~39 dB |

None shows a credible echo. The floors differ because the far end is training
throughout and its signal is the interferer; the Courier's is the noisiest and
so gives the weakest bound.

**The prediction this makes is testable:** set the ports back to the default
impedance and the echo should appear, because the same mismatch that steepens
the band edge also unbalances the hybrid. That would be the way to get a real
hybrid response to fit `echo.c` against, and it is a gateway setting rather than
a code change.

### Which config is which, and when it changed

Two saved configs exist and the difference between them is **exactly** the four
`impedance complex2` lines — nothing else differs:

| file | device's own "last configuration change" | impedance |
|---|---|---|
| `vg204-runconf` | Wed 12 Aug 2026 07:38 UTC | *(absent — default)* |
| `vg204-runconf-new` | **Sun 16 Aug 2026 10:46 UTC** | `complex2` on all four ports |

That timestamp is the one that matters, and it is the device's, not the file's.
`complex2` was applied **the day before** every measurement in §9 and §11, so
all of them — the line re-fit and all three chirp runs — were taken with it in
place. The earlier `CHAN_LINE` fit predates it and was on the default.

Take the change date from the config header rather than the file's mtime: the
older file was *saved* five days after the change it records, which would put a
measurement on the wrong side of the boundary if trusted.

## 14. Where the pre-training time goes

`tools/phasetime.py` segments a stereo capture spectrally, so the timeline of a
call can be read from its recording without instrumenting anything. On a SIP
call that trained to 33600:

| | |
|---|---|
| 0.0-1.4 s | silence -- the seven-command init sequence, one per 200 ms |
| 1.4-3.0 s | dial tone |
| 3.0-4.3 s | DTMF dialling |
| 4.3-6.7 s | wait / ringback |
| 6.7-9.1 s | answer tone (ANSam) |
| 9.1 s -> | V.34 training proper |

Timed directly against the exchange, the split is **~4.7 s of pre-training and
~16.7 s of V.34 training**. The training half is protocol-bound. The other half
is PSTN ritual, and on a SIP path we generate all of it ourselves -- the DTMF
digits go into a loopback, because `sipmode` places the call with the `MD` verb.

### What does not reclaim it

Measured, not assumed. Each of these was tried and did nothing:

- **Faster init.** `HSF_INIT_BLOCKS=5` cuts the init sequence from 1.4 s to
  0.29 s, confirmed in the log -- and time-to-CONNECT does not move. The saving
  is absorbed downstream.
- **Shorter dialling.** One digit instead of seven, and `S11=50` for faster
  DTMF: 22.1 s either way.
- **`S6=0`** (no wait before blind dialling) and **`S7=15`**: the call fails
  outright.
- **Dialling sooner.** Pulling the dial forward from block 250 to just after
  init makes the SIP path report `NO DIALTONE`. The settle time is doing
  something real and is not slack.
- **A shorter ring burst.** Suggestive on single runs (answer 4.68 s -> 3.00 s),
  and gone when repeated through the harness -- 22.1 s either way. A reminder
  that one run is not a measurement.

The answering modem picks up at the same absolute time regardless of when the
call is dialled, so the cost sits in the driver's own ring detector: it needs a
burst of ring events **and needs the burst to stop** before it declares a ring
and `ATS0` fires. That is correct for a PSTN line and is not tunable from
outside.

### HSF_SIP_FAST, which does not yet work

The obvious answer on SIP is not to ring at all: the INVITE has already said a
call is here, so `LINK_MSG_ANSWER` makes the modem child issue `ATA` directly.
That part works -- the answering side goes `SR` -> `ATA` -> `MA` in
milliseconds.

It breaks the *other* end, and the reason is worth recording. Dial tone was
being cut when the far end's audio appeared. Answer instantly and that audio
arrives 0.6 s in, before the originating modem has waited out `S6` and dialled
-- the tone vanishes underneath it and it reports `NO DIALTONE`. The two ends
are coupled through a rule that looked local.

Cutting the tone on *our own* modem dialling instead is what `exchange.c`
already does and is clearly right, but the pair still does not train end to end.
So `HSF_SIP_FAST` is **opt-in and off by default**; the default path is
unchanged and still trains at 33600.

## 15. The 4800/33600 asymmetry was ours, not the line's

Every SIP call placed after 17 Aug 22:01 connected asymmetrically — one
direction at 33600, the other at 4800 — and it reproduced on every call
including the first of a run, so it was not left-over state from a previous
call. It was our own transmit path.

**The bracket.** 17 Aug 18:00, git `a363d1d`: `33600, 33600`. 17 Aug 23:30, git
`34f9d2c`: `33600, 4800`. The ASRC landed inside that window, at 22:01
(`5b47738`).

**What the counters said.** hsfsip's own periodic report, originator and
answerer on the same host, same binary, same Asterisk:

| | modem→us | us→pjmedia | difference | ring overruns | correction |
|---|---|---|---|---|---|
| answerer | 1960 | 1959 | **1** | 0 | −154 ppm, never clamped |
| originator | 2155 | 2063 | **92** | 13 | **+1000 ppm, clamped 2061 of 2063** |

A 92-frame gap that does not change over the call — 1.84 s of audio held
somewhere — and a correction pinned at its limit for the entire call.

**The arithmetic identifies where it came from.** `asrc_pull` drains the ring
completely each time, so a `get_frame` that reads the full 8 frames overruns the
7-deep ring exactly once. 13 overruns × 7 net frames = 91 ≈ 92. The backlog
therefore arrived as a burst over ~13 frames (260 ms), which is what it looks
like when a media session starts and the socket already has audio in it.

**Why it was there — the root cause.** hsfsip's main loop drains the modem's
socket whenever pjmedia is not doing it, precisely so the socket cannot fill.
It keyed that on `g_call == PJSUA_INVALID_ID`. But `pjsua_call_make_call()`
sets `g_call` the moment the call is **dialled**, while `get_frame` does not
start until its **media** goes active — so for the whole of ringing the socket
had *no reader at all*. 168 frames, 3.36 s, which is exactly the ring-and-answer
delay. The drain now keys on a `g_media_active` flag instead, which is the
thing it was always trying to ask.

That also removes a second hazard that had not yet bitten: the main loop and
`get_frame` are different threads, and keying on `g_call` let both of them call
`dmf_stream_read` on the same `g_port.st` during the handover. A torn frame
boundary would have been far harder to find than a backlog.

**Why the loop could not recover.** At `ASRC_LIMIT_PPM` = 1000 the correction
removes 8 samples per second, so 1.84 s of backlog needs half an hour to drain
— and `asrc_init()` ran exactly once, at process start, so nothing ever cleared
it. Meanwhile the interpolator was holding ~12600 samples in `DRIFT_BUF` =
8192, which laps: the write pointer overtakes the read pointer and the
transmitted audio is spliced once every 1.024 s. `drift_push` counts that lap.
**Nothing printed the count**, so the report said only "clamped", which reads as
a tuning matter rather than as corrupted transmit audio.

Everything then fits, once `+MRR` is read the right way round (see the top of
this file — the order was documented backwards, which inverted the diagnosis
and pointed it at the receive path for some time). The originator reports
`4800, 33600`: **its transmit** is the broken direction, which is exactly where
the railed correction and the lapping buffer are. The answerer's transmit is
clean — 1 frame of gap, no overruns, −154 ppm — and the originator receives it
at 33600.

**The fix**, in four parts, of which only the first addresses the cause:

1. **Key the drain on media, not on `g_call`.** This is the fix — nothing
   accumulates, so there is nothing to recover from.
2. Discard whatever is queued when media comes up, before bridging
   (`sipflush.h`). With (1) in place this finds one frame instead of 168, but
   it is what makes the invariant true rather than merely likely, and it is
   also the wrong audio — dial tone and DTMF for a call that has since
   connected.
3. `asrc_reset()` per call. Per-call hygiene, **not sufficient alone**: the
   backlog was in the *socket*, so a freshly zeroed store refills from it
   within a few frames and rails exactly as before.
4. `ASRC_MAX_HELD` plus reporting `held`, `shed` and `lapped`. A backstop,
   **also not sufficient alone**: it lets the store climb to its ceiling and
   then sheds ~450 ms in one step, and §4 measured that a single slip during
   training is the one impairment V.34 does not survive. Measured: with (2)–(4)
   but not (1), the store still took a burst, shed 8319 samples, and the call
   still came out `4800, 33600`. Its real value is the reporting.

**Confirmed live**, 18 Aug, 4242 → 4343:

```
+MRR: 33600, 33600      both ends
discarded 1 pre-call frame(s)          (was 168)
overruns 0                             (was 11–13)
asrc mean -215 ppm, clamped 0, shed 0, lapped 0
modem->us 4912, us->pjmedia 4913       gap of -1 frame (was 92)
```

Both endpoints now read −215 ppm, which is the sanity check that matters: two
endpoints on one host against one Asterisk must see the *same* offset, and the
old +1000 / −150 disagreement could not have been a clock difference at all.

`t_hsfsip.c` §6 covers the flush, `t_asrc.c` §6 and §7 the other two.
`t_asrc.c`'s earlier sections deliberately started the ring at target depth —
"the loop's job is to TRACK an offset, not to fill from empty" — which was a
reasonable scope and is precisely the gap the live call fell through.

**A diagnostic worth keeping.** `get_frame` now logs any multi-frame read
(`burst: read N frames at once, held H`), capped. A backlog can only ever enter
the elastic store through one of those, so their absence is a positive
statement that the path is clean — the confirming call logged none. Aggregate
counters could say a backlog existed by the end; only this says when it arrived.

## 16. The two trunks, compared — and what Sipgate is doing to the audio

Both trunks were measured the same way on 18 Aug: a paired line probe over the
path, then two Conexant softmodems over the same path. **Outbound always leaves
by the A&A trunk**, whichever number is dialled, so the "Sipgate" path is
A&A-out / Sipgate-in and only the return leg differs.

### The result

| path | modem calls | rate |
|---|---|---|
| A&A out, A&A back | **3 of 3 trained** | 33600 / 33600 every time |
| A&A out, Sipgate back | **1 of 3 trained** | 28800 / 26400 on the one that did |

Two softmodems reach full V.34 rate over a trunk that leaves the building. The
same pair, minutes apart, on the same machine and binaries, mostly cannot train
at all when the return leg is Sipgate.

### A&A is a passthrough, and the numbers say so precisely

| | sip-to-sip | A&A | Sipgate |
|---|---|---|---|
| samples on the A-law grid | 100.00 % | 100.00 % | 100.00 % |
| distinct levels | 224 | **224** | **252** |
| matches ONE companding pass | 0.3 % | **0.3 %** | 0.4 % |
| clock offset | −226.74 ppm | **−226.73 ppm** | **−45.74 ppm** |
| worst response departure | 0.18 dB | **0.21 dB** | **8.18 dB** |

A&A is indistinguishable from the purely local path on every one of these — the
same level count, the same companding figure, the same response, and the same
clock offset to two decimal places. That is what a byte-preserving relay looks
like, and it is what the bench notes predicted for an A&A-only route.

### What Sipgate is doing

**Re-clocking, almost certainly resampling.** The clock offset is the strongest
single piece of evidence. Our two endpoints and the PBX did not change between
these calls — the A&A run minutes earlier measured −226.73 ppm — yet the Sipgate
return leg reads **−45.74 ppm**. A path that merely forwards packets preserves
the timing relationship between the two ends. A different offset means the audio
was regenerated on somebody else's clock in between, which is resampling.

**Filtering.** The response is flat to 1900 Hz and then:

| | 2200 Hz | 3400 Hz | 3600 Hz | 3700 Hz |
|---|---|---|---|---|
| A&A | −0.01 | −0.13 | −0.15 | −0.18 |
| Sipgate | **−1.05** | −0.52 | **−2.90** | **−8.18** |

An isolated 1 dB notch at 2200 Hz with flat neighbours either side, and a band
edge that falls away from 3400 Hz. **That is what breaks the modem.** V.34 at
3429 baud on a 1959 Hz carrier occupies up to about 3674 Hz, so the top of the
band is sitting in 3 to 8 dB of roll-off — and §3 measured that rolloff of this
order is worth rate steps even before noise is added.

**Transcoding: not proven, and the usual test cannot prove it here.** All three
paths show 100 % of samples on the A-law grid, which is expected either way — a
G.711A→µ→A round trip re-encodes to A-law and lands back on the grid. The
distinguishing signature would be *fewer* distinct levels, because several
A-law codes collapse onto one through µ-law. Sipgate shows **more** (252 vs
224), which is the signature of the samples having been *altered* — by the
filtering and resampling above — rather than merely re-quantised. So the
measured evidence supports **processing**, and does not by itself establish an
A/µ transform. §1's prediction for a transcode was "about one rate step, not a
failure", and what is seen here is worse than one rate step, which is itself
consistent with something more than transcoding.

**Packet loss and jitter are NOT the problem.** Both trunks:

| | loss | jitter mean / max | reordered | RTT |
|---|---|---|---|---|
| A&A | 0.1 % | 0.33 / 1.0 ms | 0 | 0.90 ms |
| Sipgate | 0.1 % | 0.20 / 0.5 ms | 1 | 0.75 ms |

§4 measured 0.5 % loss still returning a 33600 median, so 0.1 % is nowhere near
enough to explain a failure to train, and sub-millisecond jitter is absorbed by
the endpoint's buffer many times over. **Whatever costs Sipgate its rate is in
the audio, not in the packets.**

### What to do about it

The bench notes already anticipated this and named the remedy: if the Sipgate
line proves unusable, request an extension whose *outgoing* route is Sipgate.
That is worth doing for a different reason than originally intended — every
measurement here has Sipgate on the **return leg only**, so it isolates one
direction. A Sipgate-out extension would say whether the processing is applied
to both directions or only inbound, which is the difference between "avoid this
trunk for modem calls" and "avoid this direction".

Until then: **A&A carries V.34 at full rate; Sipgate should not be used for
modem calls.** One call in three is not a link.

### Reproducing the Sipgate path in the model

The response above is the part that matters, and `linemodel.c` has no curve for
it. `CHAN_LINE` fits an analogue hop, not this shape — flat, then a notch, then
a cliff — so reproducing Sipgate needs a new curve fitted to the measured table,
not a parameter change. The probe capture holds the full response.

## What is not modelled

- **Real network transport with independent clocks.** §7 is a real network, but
  both endpoints were on one machine and therefore one oscillator. A trunk call
  is still the only way to see genuine two-crystal drift.
- **An adaptive jitter buffer.** `CHAN_JBUF_MS` is a fixed depth, which is the
  right shape for asking how deep a buffer has to be, and matches what a real
  receiver does with a late packet — discard it. A real one grows and
  shrinks against a running jitter estimate, so a burst of jitter would cost a
  few discards and then stop costing anything.
- **Second and subsequent calls** in one process lifetime.

## Reproducing

```sh
CHAN_LINE=1 CHAN_TILT=-6 CHAN_SNR=36 HSF_COMPAND=alaw \
    HSF_WIRE=dmframe python3 tools/exchangetest.py
```

Environment: `CHAN_*` follow chanshim.py's vocabulary (`SNR`, `TILT`, `LOSS`,
`DELAY_MS`, `JITTER_MS`, `JBUF_MS`, `DRIFT_PPM`, `SLIP`, `SEED`), plus `CHAN_LINE` to
enable the VG204 response and `CHAN_SMOOTH_PPM` for smooth clock offset
(`CHAN_DRIFT_PPM` remains the whole-sample slip model; they are deliberately
separate so the two can be compared). `HSF_COMPAND=alaw|ulaw`, `HSF_WIRE=dmframe`,
`HSF_TRAINWAIT=<s>`, `HSF_THROUGHPUT=1`.

**Always drive through `tools/exchangetest.py`.** Running `hsfuser exchange`
with nothing reading the PTYs fills the master buffers and stalls the DTE,
which looks exactly like a training failure.

---

## On seeds, and what it invalidated

`tools/sweep.py` runs many trials per condition so a connect *rate* can be
reported instead of a single call. The first version of it left `CHAN_SEED` at
its default, so every trial of a condition replayed the **identical** drop
sequence. Twenty trials of "1.82 % loss" were twenty trials against one
realization of 1.82 % loss.

It surfaced as a result that could not be true. Jitter-discard and plain loss,
at the same measured rate, came back 5/20 and 20/20 — non-overlapping intervals,
apparently a large effect. But the two mechanisms fire on **opposite tails of
the same uniform stream** (jitter when `uni() > 0.975`, loss when
`uni() < 0.018`), so at any given seed they drop *disjoint* sets of frames:
measured overlap is exactly zero at every seed tried. Each condition drew one
different realization and repeated it. The comparison was between two channels,
not two impairments.

**What this invalidates:** everything measured with discrete random events —
all of §4's loss rows and all of §6's jitter table. Those are not merely
imprecise, they are *unmeasured*, because a lucky or unlucky realization is
indistinguishable from the effect of the rate.

**What it does not invalidate:** §2's SNR figures (AWGN is insensitive to
realization over these lengths), §3's line and pre-emphasis results, and §5's
clock offset, which has no randomness in it at all.

Trials now use `seed0 + i`, with the same seeds reused across conditions so
conditions are compared against the same set of channels — and both directions
still share the seed within a trial, since they are one channel.
