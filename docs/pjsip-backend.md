# PJSIP as the SIP/RTP backend

> **Superseded in part.** We now have our own endpoint, `hsfsip`, built on a
> pinned pjproject 2.17 submodule — see [Our own endpoint](#our-own-endpoint) at
> the end. The analysis of d-modem below is still the reason it exists, and the
> protocol and contracts still describe the interface both speak.

The SIP front end does not need writing. `/home/philpem/dev/sip-D-modem/d-modem`
is already a PJSUA client that bridges SIP/RTP to a softmodem over exactly the
`socket_frame` format `src/dmframe.c` speaks, and it vendors pjproject-2.15.1.
Making HSF a SIP modem is therefore an integration job, not a PJSIP job.

## How d-modem is built

`d-modem.c` registers a custom `pjmedia_port` whose `put_frame` / `get_frame`
do not touch a sound card — they write and read `struct socket_frame` on a UNIX
socket:

```
Asterisk <--SIP/RTP--> d-modem  <--socket_frame over AF_UNIX-->  softmodem
                    (pjsua + custom pjmedia_port)
```

Two facts make this fit us with almost no new audio code:

- The frame is the 324-byte `socket_frame` already implemented in
  `src/dmframe.c` — 160 samples of S16LE at 8 kHz, one per 20 ms.
- It negotiates **PCMA/8000** (G.711 A-law), which `src/g711.c` already models
  and which §1 of [channel-results.md](channel-results.md) measured as free.

## The role split, which is the thing to get right

**slmodemd is the parent and launches d-modem**, not the other way around:

```
d-modem <dialstr> <audio_fd> <sip_fd>          (d-modem.c:831-833)
```

The two fds are inherited socketpairs. So hsfuser takes slmodemd's role: it
spawns `d-modem` and owns both fds. That suits the existing architecture, since
`exchange.c` already forks modem children and relays frames between them — the
SIP mode replaces the peer modem and the channel model with one child process.

The SIP password is deliberately **not** in `argv` (it would be visible to every
user via `ps`); it is passed by environment and over the control socket.

## The control protocol

Messages ride in a `socket_frame` of type `SOCKET_FRAME_SIP_INFO`, payload a
NUL-terminated string in `data.sip.info`. The leading letter is a direction
marker checked separately, so the command is the *second* byte.

| direction | message | meaning |
|---|---|---|
| modem → d-modem | `MD<number>` | dial |
| modem → d-modem | `MA` | answer the pending inbound call |
| modem → d-modem | `MH<0\|1>` | hook state: `MH0` hangs up, `MH1` is off-hook |
| d-modem → modem | `SR` | incoming call ringing |
| d-modem → modem | `SH` | remote hung up |

`MH` carrying a hook state rather than being a bare command is easy to miss:
`d-modem.c:1135` does `packet++; hs = atoi(packet);` and hangs up only on a
*transition* to on-hook. On an inbound call d-modem stores the `call_id` and
waits for `MA` before answering (`d-modem.c:761`).

This maps onto hsfuser's existing control vocabulary almost one-for-one, which
is why the mismatch was worth resolving rather than working around:

| hsfuser today | SIP_INFO equivalent |
|---|---|
| `OFFHOOK` (originate) | `MD<number>` then `MH1` |
| `OFFHOOK` (answer) | `MA` |
| `ONHOOK` | `MH0` |
| `RING` (to the modem) | `SR` |
| — | `SH` → report `NO CARRIER` to the DTE |

The control fd is currently unwired (`HSF_NOCTL`) precisely because slmodemd
sends 324-byte frames here where our channel speaks newline-delimited text.
That is the gap to close, and it is the only real protocol work.

## The mode

```sh
hsfuser sip <number>      # place a call
hsfuser sip answer        # wait for one
```

It spawns two children and translates between them:

```
DTE (PTY) <- hsfuser modem -> [sipmode] <- d-modem -> SIP/RTP
```

`src/sipmode.c`. The state machine is `sip_step()`, driven by a caller-supplied
clock so it can be stepped deterministically by `tools/t_sipmode.c` against
stand-in peers on socketpairs — no driver, no network, no PBX. That split is
deliberate: the bench these verbs reach is wired to the PSTN, so "does `MD`
carry the right digits" is settled against sockets, not live.

`HSF_DMODEM` overrides the path to the d-modem binary;
`tools/fake-dmodem.py` is a stand-in that speaks the wire format and prints the
verbs it receives, which covers the part `t_sipmode.c` cannot — fork/exec, argv
carrying fd numbers, and the child inheriting those descriptors. That is exactly
where a first live call would fail, and it would look like a SIP fault rather
than a plumbing one.

The mode clears `HSF_NOCTL` rather than inheriting it. That variable exists
*because* this translation did not; leaving it set would silence the hook
reports every verb keys off, and hand the answering side a bare `ATA` instead of
letting our ring reach its ring detector.

### The verb mapping, as built

| modem side | what we send |
|---|---|
| `OFFHOOK`, no call ringing | `MD<number>` then `MH1` |
| `OFFHOOK`, `SR` outstanding | `MA` |
| `ONHOOK` (a real transition) | `MH0` |
| `SR` received | ring the modem on its ordinary `RING` path |
| `SH` received | silence the receive path; the modem drops carrier itself |

Two of those are less obvious than they look. **`SR` does not answer the call** —
it rings the modem and lets its own ring detector and `ATS0` decide, so inbound
SIP takes the same path the exchange already exercises. And **`SH` sends nothing
to the DTE**: cutting the audio makes the modem lose carrier and emit `NO
CARRIER` through its own logic, where synthesising the result code ourselves
would mean inventing one the modem never produced.

The modem's *own* dialled digits are discarded. `ATD` goes into a loopback, not
a network; the number that reaches SIP is the one `hsfuser sip` was started
with. A dial allow-list, if one is wanted, therefore belongs here.

## Contracts hsfuser has to honour

Two things in `d-modem.c` constrain the parent, and both are easy to get wrong.

**One audio frame per 20 ms, without fail.** `dmodem_get_frame` is a *blocking*
`read()` inside a `while (1)` that spins until an `AUDIO` frame arrives — it
consumes and discards `VOLUME` and `SIP_INFO` frames on the way. So pjmedia's
media thread is parked on our socket, and if hsfuser ever stops producing, the
whole SIP stack stalls rather than glitching. The reverse direction is more
forgiving: `dmodem_put_frame` writes zero-filled silence when the frame size is
not what it expects, deliberately, to keep the modem's DSP clock running.

**Two sockets, different traffic.** `d-modem <dialstr> <audio_fd> <sip_fd>`:
audio and volume on the first, `SIP_INFO` call control on the second. The fd
*numbers* are passed in `argv`, so the child must inherit them — the same
mechanism `exchange.c:spawn_line` already uses for modem children.

**Credentials.** `SIP_SERVER`, `SIP_USER` and `SIP_PASSWORD` are read from the
environment (`d-modem.c:692-694`), with `--sip-*` flags winning where given.
Environment is inherited across `fork`/`exec` at no cost, so the right thing to
do is simply *not* pass them in `argv` and never log them.

## Audit: is PJSIP configured safely for modem signals?

PJMEDIA has several DSP features that exist to make *speech* sound better and
that would each destroy a V.34 signal. Line numbers are `d-modem/d-modem.c`
unless stated.

### Already correct

| risk | how it is handled |
|---|---|
| **Resampling / bandlimiting** | `med_cfg.clock_rate = SIP_RATE` (896). pjsua's default is **16000** (`pjsua.h:7174`); leaving it would put a resampler between the 8 kHz codec and the bridge. Set to 8000, so there is no rate conversion anywhere in the path. |
| Silence suppression | `med_cfg.no_vad = true` (898), and `setting.vad = 0` on both G.711 codecs. |
| Packet loss concealment | `setting.plc = 0` on both codecs. Verified this is the flag that matters: `stream.c:598` gates the PLC call on `stream->codec_param.setting.plc`, so no audio is fabricated on loss. |
| Echo cancellation | `med_cfg.ec_tail_len = 0` (899) and `pjsua_set_ec(0,0)`. |
| A compressing codec being negotiated | Only `PCMU/8000/1` and `PCMA/8000/1` get non-zero priority; every other codec is set to 0. |
| Sound-card AGC / resampling | `pjsua_set_null_snd_dev()` — there is no device in the path. |
| Frame geometry | Port is `SIP_RATE, 1 ch, 16 bit, SIP_FRAMESIZE` = 8000 Hz, mono, 160 samples, and `audio_frame_ptime = 20`. Identical to our `socket_frame`. |

So the specific worry — that something bandlimits — is already answered: **there
is no resampler**, because the one setting that would have introduced one is
overridden.

### Three things that are not right

**1. The jitter buffer discards frames by default.** `jb_discard_algo` falls
through to `PJMEDIA_JB_DISCARD_PROGRESSIVE` (954). Progressive discard *drops
frames* to pull latency down when it judges the buffer over-full — loss
manufactured locally, with nothing wrong on the network. `DMODEM_JB_DISCARD=none`
exists but is not the default. For modem use it should be.

**2. The prefetch is pinned, and this is probably the big one.**
`jb_min_pre == jb_max_pre == 40` (926-927). The code's own comment (finding
1941) states the consequence: pjmedia absorbs clock skew by *growing* the
prefetch, `min == max` leaves it nothing to grow into, and the measured cost is
**a fabricated frame on the receive path every four seconds with zero network
loss**.

That is a slip at 0.25/s, and it lands squarely on what §5 of
[channel-results.md](channel-results.md) measured: an abrupt whole-sample
retiming is the one impairment V.34 cannot absorb, where a *single* event during
training is enough to break it, while a smooth offset is tolerated to 700 ppm.
**A pinned prefetch converts an ordinary crystal difference into exactly the
impairment V.34 cannot survive.** If D-modem has unexplained training failures,
this is the first thing to look at, and `DMODEM_JB_MIN_PRE` already exists to
test it without a rebuild.

**3. Speaker volume attenuates the line.** `WITH_AUDIO` *is* defined (Makefile
line 12), so the volume path is live. slmodemd sends a `SOCKET_FRAME_VOLUME`
alongside every audio frame carrying `modem_volume` (`modem_main.c:840`), which
`MDMCTL_SPEAKERVOL` sets (`modem_main.c:1047`). d-modem turns it into
`pjsua_conf_adjust_tx_level(id, value / 3.0)` (506-514):

| speaker volume | tx level |
|---|---|
| 0 | **0.0 — muted** |
| 1 | 0.33 (−9.5 dB) |
| 2 | 0.67 (−3.5 dB) |
| 3 | 1.0 |

`MDMCTL_SPEAKERVOL` is the *monitor speaker* — what the user hears while the
call is set up. It must not touch the transmitted line signal at all. It does
not fire today only because both sides happen to initialise to 0 and the write
is guarded by `value != volume` (`d-modem.c:54`, `modem_main.c:157`), so the
comparison is false on the first frame. Anything that sets speaker volume and
then returns it to 0 mutes the transmit path.

### Recommended settings for modem use

```sh
DMODEM_JB_DISCARD=none    # never manufacture loss locally
DMODEM_JB_MIN_PRE=20      # leave the buffer room to grow into
DMODEM_JB_MAX_PRE=100     # so clock skew becomes latency, not a slip
```

## The bench, and its safety rules

Read `/home/philpem/dev/sip-D-modem/README.md` before anything dials.

- **The PBX reaches the PSTN.** Allowed destinations are **1901, 1902, 1903 and
  4242, and nothing else.** The allow-list is enforced three times over —
  `row.sh`, `dmodem-guard-fork.sh`, and `d-modem.c` itself — because only the
  last covers a call the modem places on its own. An hsfuser dial path must
  respect it too, or it simply becomes a fourth way around it.
- Credentials are in `asterisk-login-4242.secret` and `-4343.secret`
  (`Server` / `Extension` / `Secret`). Read at point of use, passed by
  environment, never echoed, never in `argv`.
- **Real-time DSP needs an idle machine.** A neighbouring build at 100 % is
  enough to make a measurement untrustworthy.

Two extensions and an external trunk that loops back to one of them, so a call
can be made to traverse the internet and return.

## What the live bench would settle

The modelled channel gets 33600 (§1–§3), so the interesting part is where the
model and reality diverge:

- **Extension to extension**, both HSF — the direct control against 33600 over
  the modelled channel.
- **Over the trunk** — real jitter, real loss, and above all **two genuinely
  independent oscillators**. This is the first real test of §5's conclusion
  that an RTP path needs an asynchronous sample-rate converter; everything
  measured so far used one machine's clock with the offset modelled on top.
- **Jitter buffer depth.** d-modem exposes `DMODEM_JB_MAX_PRE` and
  `DMODEM_JB_MAX`, so §6's "covered jitter is free, uncovered jitter is loss"
  is directly testable against a real network rather than a model.
- **HSF to slmodemd** — the cross-project interop test this whole channel
  effort was building toward.

---

## Our own endpoint

`src/hsfsip.c`, built by `./build-sip.sh` against `third_party/pjproject` (tag
2.17). It presents the identical interface, so `sipmode.c` drives either:

```sh
HSF_DMODEM=$PWD/build/hsfsip ./build/hsfuser sip 4242
```

### Why, given d-modem already worked

Every defect in the audit above is a *media configuration* defect, and none was
fixable without editing a tree we do not own. That tree has since been rewritten
with `DMODEM_JB_*` removed entirely, so the recommendations no longer have
settings to apply. The configuration is the thing that decides whether V.34
survives a SIP path — it has to be ours.

### Compile time versus run time, split on purpose

`src/config_site.h` removes what should not exist **at all**: every codec except
G.711, every sound-device backend, the video stack, both echo cancellers. A
codec that is not compiled in cannot appear in an SDP offer no matter how the
runtime is misconfigured, which is a stronger guarantee than priority 0.

Runtime carries what should be *sweepable*, from the environment:
`HSFSIP_JB_INIT`, `HSFSIP_JB_MIN_PRE`, `HSFSIP_JB_MAX_PRE`, `HSFSIP_JB_MAX`,
`HSFSIP_JB_DISCARD`, `HSFSIP_LOG`, `HSFSIP_PORT`, `HSFSIP_STAT_S`.

### The configuration, read back rather than assumed

`hsfsip --selfcheck` starts pjsua, reads the settings back out of it, and exits
non-zero if any is not what was asked for. Setting a parameter and believing it
took is how d-modem's configuration came to be wrong.

```
clock 8000 Hz, ptime 20 ms, 160 samples/frame
jitter buffer: init 60, prefetch 20..240, max 500 ms, discard NONE
vad OFF, echo canceller OFF
codec PCMU/8000/1 priority 200 plc 0 vad 0
codec PCMA/8000/1 priority 200 plc 0 vad 0
```

Only two codecs are listed *at all* — the rest are not compiled in. And the
check has teeth: it detects both of the real defects found in d-modem.

| forced condition | result |
|---|---|
| `HSFSIP_JB_MIN_PRE=40 HSFSIP_JB_MAX_PRE=40` (d-modem's pinning) | `MEDIA CONFIGURATION WRONG`, exit 1 |
| `HSFSIP_JB_DISCARD=2` (pjmedia's `PROGRESSIVE` default) | `MEDIA CONFIGURATION WRONG`, exit 1 |

### The two clocks, and why it does not block

d-modem's `get_frame` blocks until a frame arrives, which hides the clock
difference between pjmedia and the modem by stalling the SIP stack. `hsfsip`
does not: `src/sipring.h` holds a shallow ring and **counts** underruns and
overruns, because that count is the measurement that decides whether an
asynchronous sample-rate converter is needed on a real trunk — the open question
from §5 of [channel-results.md](channel-results.md).

On overflow the ring drops the **oldest** frame. Dropping the newest would
accumulate delay that is never recovered, leaving the modem listening further
and further into the past; dropping the front keeps latency bounded, as a
jitter buffer does. `tools/t_hsfsip.c` asserts this rather than leaving it to a
comment.

Statistics are reported periodically and at hangup: our own frame counters, plus
RTCP from `pjsua_call_get_stream_stat` (loss, duplicates, reordering, jitter,
RTT). Two independent views of the same path, which is worth a great deal when
the path cannot be re-run cheaply.

### What remains before a live call

1. `./build-sip.sh` on the machine that will place it.
2. Export `SIP_SERVER` / `SIP_USER` / `SIP_PASSWORD` from the `.secret` files.
   They are read from the environment and never appear in `argv` or any log.
3. Nothing else in the code — the spawn path, verb exchange and media bridge are
   exercised end to end against a stand-in. **Not yet tested against a real
   registrar**, so registration and SDP negotiation are the parts still unproven.
4. `HSF_DIAL_ALLOW` / `HSF_DIAL_MAX` still apply; the bench reaches the PSTN.
