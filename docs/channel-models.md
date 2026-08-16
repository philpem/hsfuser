# Channel models: what already exists, and what we had to write

Survey done before writing `src/impair.c`, because the long-term goal is
interop testing between three datapumps — our Conexant HSF, slmodem's Smart
Link, and eventually HCF — and three separate channel models means three sets
of results that are never quite comparable.

**The short answer.** There is exactly one calibrated channel model in this
workspace, `chanshim.py`, and it is a Python script welded to slmodemd's `-e`
fork protocol: it cannot be called from our exchange, in-process, in C. The
canonical C models (spandsp's `line_model`/`g1050`) are present as source in
three trees, are built in none of them, have no settable seed, no configurable
bulk delay, and no clock drift at all. So `src/impair.c` exists — but it takes
`chanshim.py`'s parameter vocabulary verbatim, name for name and default for
default, so that the numbers line up with their bench.

Everything below was read from the code. Where a claim comes from a comment or
a recorded finding rather than from the source, it says so.

---

## 1. What exists

| model | where | domain | impairments | invoked by | callable from C? |
|---|---|---|---|---|---|
| **chanshim.py** | `sip-D-modem/testbench/chanshim.py` | 8 kHz samples, in path | band limit, tilt, delay, AWGN, frame loss, JB underrun ("slip"), clipping | `CHAN_*` env, as slmodemd's `-e` child | **no** — Python, and welded to the transport |
| spandsp `line_model` | `claude_re/third_party/spandsp/spandsp-sim/line_model.c` | 8 kHz samples | EIA/Proakis FIR shapes, AWGN, hybrid echo ×4, companding, 1 ms delay, DC, mains hum | C API | yes, **if built** — see §2.2 |
| spandsp `g1050` | same directory, `g1050.c` | IP packets | jitter, loss, out-of-sequence, route flap, link failure, congestion | C API | yes, same caveat; wrong domain |
| pjmedia | `d-modem/pjproject-2.15.1/pjmedia/` | real transport | jitter buffer, PLC/WSOLA, resample, echo | `DMODEM_JB_*` env | yes — it is a C library, but it *is* the path, not a model of one |
| linesim.py | `sip-D-modem/testbench/linesim.py` | **DFT bins, offline** | sqrt(f) loss, codec corner, SNR, dud bins, quantisation | CLI | no — no audio passes through it |
| replay.py | `sip-D-modem/testbench/replay.py` | 8 kHz samples | **none** — open loop by design | `REPLAY_WAV`, `-e` child | no |
| rtprelay.py / relay.py | `sip-D-modem/testbench/` | real RTP | none / conference-bridge reclocking | CLI | no |

Two things that look like channel models and are not, recorded because both
cost someone time already:

- **`linesim.py` is not a channel model.** It is an offline Monte-Carlo that
  scores tilt estimators against synthetic `dftenergy` bins. No datapump is
  involved and no audio passes through it. (Already recorded in
  `dmodem-interop.md` §5; confirmed again here.)
- **`claude_re`'s spandsp is a modem, not a channel.** The `t_spandsp_*`
  interop tests use spandsp as an independent datapump — "audio in, bits out"
  — wired sample-for-sample with nothing in between. A tree-wide grep for
  `line_model|g1050|awgn|codec_munge` outside `third_party/` returns zero hits,
  and `claude_re/Makefile` links `libspandsp.a` only.

### 1.1 chanshim.py in detail

Two instances, one per modem, each in d-modem's place, joined over a loopback
TCP socket. `Channel.apply()` runs on the **transmit** direction (band filter →
delay → noise → clip) and `slip_apply()` on the **receive** direction. Frame
format is slmodemd's 324-byte `socket_frame`; the shim-to-shim link carries the
bare 320-byte payload.

| variable | default | meaning |
|---|---|---|
| `CHAN_DELAY_MS` | `70` | one-way delay; two shims ⇒ ~140 ms round trip, which is what finding 1916 measured (141–152 ms) |
| `CHAN_SNR` | unset | AWGN, `sigma = (p / 10**(snr/10))**0.5` with `p` the **per-frame** mean square |
| `CHAN_LOSS` | `0` | independent per-frame probability; a lost frame is silence **in phase** |
| `CHAN_SLIP` | `0` | jitter-buffer underruns per second; each **inserts** 10 ms of repeated audio |
| `CHAN_SLIP_MAX_MS` | `500` | queue cap; past it the oldest audio is discarded, as pjmedia does at `jb_max` |
| `CHAN_TILT` | `0` | linear dB slope 300–3400 Hz; negative is the physical case |
| `CHAN_SEED` | `12345` | must be identical on both sides — "the two shims model one channel" |
| `CHAN_ROLE`, `CHAN_PORT`, `CHAN_TIMING` | `client`, `45001`, off | transport and instrumentation |

The band limit is always on and is fitted to measurement rather than to a
template — flat to 3300 Hz, **−6.2 dB at 3400, −15.5 at 3700, −33.6 at 3900**
(finding 1907, the VG204 at `bearer-cap 3100Hz`) — because "a plain rectangular
low-pass would be wrong in the one region that decides whether 3429 baud
survives".

Its own stated limits are worth carrying over: noise is off by default and
deliberately uncalibrated ("this bench cannot measure its own noise floor, so
any figure here would be invented"); there is **no measured packet-loss figure
anywhere in that tree**, `CHAN_LOSS` is exploratory; and "do not report an
emulated rate as a bench rate".

---

## 2. Is any of it reusable as-is?

### 2.1 chanshim.py — reusable, but only by becoming its parent

Not as a library: it is Python, it owns a socket, and its topology is strictly
*chanshim ↔ chanshim* with no third seat (`peer_socket` does exactly one
`listen(1)`/`accept()`). Connecting to `CHAN_PORT` **replaces** a shim rather
than joining the channel, which would leave our transmit unimpaired while our
receive is impaired — a half-modelled channel that looks like it is working.
All of that is analysed in `dmodem-interop.md` §5 and is unchanged by this
survey.

Reusing `chanshim.py` *itself* therefore has exactly one honest shape: **hsfuser
implements the `-e` parent half of the fork's protocol** and runs `chanshim.py`
unmodified (option (b) there). Then the model is the bench's model by
construction, and `chancall.sh`, `replay.py` and real SIP through `d-modem`
come with it.

The other shape — option (a′), hsfuser as the `-e` **child**, which is what
`tools/slmodemd-shim.sh` now makes possible — explicitly requires *our own copy
of the model*, because the shim we replace was the half of the channel that
impaired our transmit. Without one, the far end hears us over a perfect wire
while we hear it over a modelled one, which `dmodem-interop.md` rightly calls
worse than no channel model at all. **That is the trap `impair.c` closes**, and
it is the strongest argument for its existing.

That path and `impair.c` are not competing:

- the `-e` parent is about **interop topology** — talking to a real slmodemd or
  d-modem, with their channel in the middle;
- `impair.c` is about **our own exchange**, where two hsfuser processes meet and
  there is no Python in the loop and no socket to a third party.

**Three topologies, three different answers about where the impairment goes.**
Getting this wrong produces a channel that is modelled in one direction only,
or twice over, and either looks like it is working:

1. **Two hsfuser modems through our exchange** (`hsfuser exchange`). The
   impairment belongs in the exchange, one `struct impair` per direction. This
   is what `impair.c` was written for.
2. **hsfuser as slmodemd's `-e` child** (`tools/slmodemd-shim.sh`, added
   alongside this work). There is no exchange in the path at all — hsfuser is
   the *modem* in the line slot, and the socket between them is a perfect wire.
   If a channel is wanted here it has to be applied on our transmit inside the
   modem process; and if the peer is running `chanshim.py` rather than a bare
   slmodemd, both sides must carry the same `CHAN_*` settings **and the same
   seed**, exactly as `chancall.sh` insists, or the two directions are different
   channels. Two hsfuser ends reading the same `CHAN_*` out of the same shell
   give precisely that — one seed, one prefix, one realisation in both
   directions — which is the convention `chancall.sh` enforces and the reason
   `impair_env`'s prefix is part of the stream identity.
3. **hsfuser as the `-e` parent with `chanshim.py` as the child** (option (b) of
   `dmodem-interop.md` §5, not built). Then the impairment must be switched
   **off**, or the two models stack and the numbers mean nothing.

### 2.2 spandsp-sim — the canonical C model, and why it does not fit

`line_model.c` and `g1050.c` are present in three trees
(`claude_re/third_party/spandsp` 3.1.0, `re/_deps/spandsp` 3.0.0, and
`sip-foxmodem/spandsp`). Debian's `libspandsp-dev` installs the *headers*
(`/usr/include/spandsp/line_model.h`, `g1050.h`) but **not the library**:
`nm -D libspandsp.so | grep -c 'line_model\|g1050'` is 0. The sim library is a
separate `libspandsp-sim.la` that is not packaged and is not built in any of the
three trees, because `spandsp-sim` is in `DIST_SUBDIRS` but not `SUBDIRS`, and
because its 20 coefficient tables are a build product — `line_models.c` does not
exist on disk until `make_line_models` has been built and run.

Cost to adopt: build `make_line_models`, generate `line_models.c`, build
`spandsp-sim`, and install `libspandsp-dev:i386` (available, not installed) so
a 32-bit link is possible at all. That is a new external dependency for a
project whose only ones today are `libm` and `libpthread`.

And after paying it, the blockers are in the model itself:

- **No settable seed.** `one_way_line_model_init` hardcodes
  `awgn_init_dbm0(&s->near_noise, 1234567, ...)`. There is no seed argument.
  Worse, `g1050_init` calls `srand48(time(NULL))` — the G.1050 network model is
  **not reproducible at all**, and it stamps on the process-global `drand48`
  stream while it is at it. A channel that cannot be replayed cannot be used to
  compare two modems.
- **No configurable bulk delay.** `s->bulk_delay = 8;` — 1 ms, hardcoded in
  both init functions, with an 8000-sample buffer that is never used. Settable
  only by poking the struct.
- **Noise is absolute (dBm0), not referenced to the signal**, so "20 dB SNR"
  has to be computed by the caller from a level it must already know.
- **No clock drift, in either model.** Nothing in spandsp inserts or deletes a
  sample to model two oscillators.
- `g1050` is packet-domain (`g1050_put`/`g1050_get` with sequence numbers and
  departure times), parameterised by model index and one of 168 speed patterns
  — not by "20 ms of jitter and 1% loss".
- Licence: LGPL. `claude_re` maintains an explicit firewall against including
  spandsp in its own sources; we are a different project with a different
  licence position, but it is a question to answer rather than ignore.

**Worth borrowing later:** the `line_models[]` tables are the EIA/TIA-496
attenuation-distortion × envelope-delay-distortion pairings, i.e. standard
measured line shapes. They are *data*, 129 floats each, and adopting them would
make a frequency-response impairment comparable with every other project that
uses spandsp. That is the one part of spandsp-sim worth taking.

### 2.3 pjmedia — already in the path, not a model of it

`d-modem` exposes its jitter buffer through `DMODEM_JB_MIN_PRE`/`_MAX_PRE`/
`_INIT`/`_MAX`/`_DISCARD` (ms, defaults 40/40/40/500, progressive). This is
real behaviour on the real path rather than an emulation — and it is the origin
of the drift problem: finding 1941 measured pjmedia fabricating a frame on the
modem's receive path **every four seconds with zero network loss**, because it
absorbs crystal skew between the two ends by growing the prefetch. That is
precisely the impairment `CHAN_DRIFT_PPM` models offline.

---

## 3. What genuinely needed writing

Four things that no existing model covers, in the order of how much evidence
there is that they matter.

**1. Bursty loss.** `claude_re/docs/findings.md` finding **1937** is the
strongest single result in the whole channel-emulation effort: *"STATIONARY
NOISE NEVER CAUSES A RETRAIN — BURSTY LOSS DOES."* An SNR sweep from 45 dB down
to 15 dB gave a clean rate curve (33600 → 9600) and **no retrains at all**;
adding packet loss at 24 dB SNR gave

    0.2% loss  ->  CONNECT 16800   1 handshake    0 retrains
    1%   loss  ->  CONNECT  7200   4 handshakes   1 retrain
    3%   loss  ->  no connect      1 handshake    0 retrains

i.e. 1% reproduced the bench's own signature. `chanshim.py` draws loss as an
independent coin per frame and has **no burst parameter**, so the impairment
shown to cause the behaviour under investigation cannot be shaped. `CHAN_BURST`
(mean burst length, Gilbert two-state) fills that, and collapses exactly to
chanshim's independent draw at `CHAN_BURST=1`.

**2. Clock drift.** Nothing in this workspace models it: not chanshim, not
spandsp, not linesim. The real path has it — that is what pjmedia's fabricated
frame every four seconds *is* — but there was no way to ask "what does 100 ppm
do to a V.34 handshake" without a real gateway. `CHAN_DRIFT_PPM` inserts or
deletes one sample every 1e6/|ppm| samples; the reasoning about where the slip
happens, and about the delay walk that is forced by a lock-step n-in/n-out box,
is in the long comment above `apply_drift()` in `impair.c`.

**3. Flat attenuation.** Neither chanshim nor spandsp has a level control, and
the bench's one attempt to vary level through the gateway was a no-op (the
`output attenuation 3` arm recorded in `records/atagain-RESULT.txt` turned out
to be the platform default, so it changed nothing). `CHAN_ATTEN_DB` is one
multiply, and the level at which a datapump gives up is a real question.

**4. Delay jitter as a distribution.** chanshim has fixed delay plus a Poisson
slip; it has no "delay varies over a range" knob. `CHAN_JITTER_MS` draws a
fresh delay per frame over `[delay, delay+jitter]`, and each step is concealed
by repeating buffered audio — the same concealment chanshim uses, for the same
reason.

Two further differences that are improvements rather than gaps, both cheap:

- **Two PRNG streams, not one.** chanshim runs slip, noise and loss off a single
  `self.rng`, so switching `CHAN_SLIP` on changes the noise realisation for the
  same `CHAN_SEED`. `impair.c` keeps a noise stream and a channel stream apart,
  so an A/B of "loss off vs loss on" is not also an A/B of two different noises.
- **A running power estimate** for the SNR reference rather than the per-frame
  mean square, so the noise does not blink off during a gap in the signal. The
  two agree once the level is steady and differ through a transition.

### What we did NOT implement, and why

- **`CHAN_TILT` and the fitted band limit.** These are the two impairments
  chanshim has that we do not, and it is deliberate. Our exchange already band
  limits: `resample.c` is flat to 3700 Hz and stopped by 4050 Hz, applied
  *before* the impairment point. Cascading the VG204-fitted FIR on top gives
  neither their response nor ours but the product of the two, and they differ
  exactly in 3400–3900 Hz, which is the region chanshim's own docstring says
  decides whether 3429 baud survives. Matching their band limit properly means
  *replacing* the resampler's, not stacking a second filter — a change to files
  this work does not own.
- **Frame reordering, hybrid echo, DC offset, mains hum, phase jitter, carrier
  frequency offset, impulse noise.** spandsp-sim has the middle four if they are
  ever wanted; §2.2 says what taking them would cost.
- **chanshim's second loss mechanism.** Its slip queue discards the *oldest*
  audio past `CHAN_SLIP_MAX_MS`; ours clamps the delay at the same cap and
  counts a rail hit instead. Same ceiling, and the delay stops growing either
  way, but a sustained slip on their model also destroys audio and on ours does
  not.

---

## 4. If a shared model is wanted — and it should be

For three datapumps to be compared on one channel, the model has to be callable
from wherever each datapump lives. Today:

- hsfuser and (presumably) HCF want it **in-process, in C, 32-bit**;
- slmodemd wants it as an **`-e` child speaking the 324-byte frame protocol**.

`impair.c` is a plain C object with a `(buf, n)` interface and environment
configuration. A ~100-line C `-e` shim — read a 324-byte frame, call
`impair_process` on the 160-sample payload, forward to the peer socket — would
let slmodemd run the *same impairment code* our exchange runs. That is strictly
better for comparability than two implementations of one model, and it removes
numpy from a 50-frames-per-second loop.

Parity with the bench's own runs needs two more things first, and neither is
ours to do here: the fitted band limit (with the `resample.c` overlap resolved,
per §3), and someone to run one call each way and check the numbers agree.

Until that is done, the honest statement is the one chanshim already makes about
itself: **do not report an emulated rate as a bench rate.**

---

## 5. Reading list

- `src/impair.h` — the parameter table and every deliberate difference from
  `chanshim.py`, in the form the exchange sees them.
- `tools/t_impair.c` — every impairment measured rather than asserted.
- `docs/dmodem-interop.md` §5 — the `-e` parent analysis, still current.
- `sip-D-modem/testbench/chanshim.py` — the model itself. Read its docstring;
  it is where the measured numbers are, not the README.
