# Running the tests and taking measurements

Everything here is reproducible from a clean clone. Tests are grouped by what
they cost: self-tests are free and fast, modelled-channel runs cost minutes,
live calls cost a PBX and possibly money.

---

## 0. Build

```sh
git clone --recursive git@github.com:philpem/hsfuser.git
cd hsfuser
make check        # both 32-bit wrappers and the portable self-tests. Seconds.
```

`make legacy` unpacks the vendor driver from `third_party/olitec/` on first run.
Needs `gcc-multilib` — the vendor objects are x86-32.

For SIP work only:

```sh
git submodule update --init    # if you did not clone --recursive
./build-sip.sh                 # builds pjproject once, then hsfsip. Minutes.
./build/hsfsip --selfcheck     # asserts the media config is modem-safe
```

`--selfcheck` has teeth: it exits non-zero if the jitter buffer is pinned or set
to discard, which are the two settings that quietly break V.34.

---

## 1. Self-tests — free, run them always

```sh
make check                     # builds and runs them
for t in build/t_*; do "$t" || echo "FAILED: $t"; done
```

Nine of them. They cover the resampler's response, the G.711 codecs and tandem
transcoding, the channel impairments, the line model, the clock-offset model,
the frame codec, the SIP relay and its dial guards, the SIP endpoint's ring, and
the line probe against known answers.

They are the first thing to run after any change and the first thing to check
when a measurement looks strange.

---

## 2. One call over the modelled channel

```sh
python3 tools/exchangetest.py
```

Two modem processes, one channel between them, verified data both directions.
Expect `+MRR: 33600, 33600` and `VERIFIED` twice.

**Always drive through `exchangetest.py`.** Running `hsfuser exchange` with
nothing reading the PTYs fills the master buffers and stalls the DTE, which
looks exactly like a training failure.

**`CHAN_*` only apply with `HSF_WIRE=dmframe`.** The channel model lives in the
frame-relay path, so on the default 16 kHz block wire every impairment is
ignored and the impairment objects are not even built. Measured: `CHAN_SNR=18`
gives 33600 without it and 14400 with it — a clean-channel result wearing an
impaired label. The exchange now prints `*** CHAN_* IGNORED ***` when that
happens, but set the wire and do not rely on noticing.

Impairments are `CHAN_*` environment variables, documented in `src/impair.h`:

```sh
CHAN_SNR=33 CHAN_LOSS=0.01 CHAN_LINE=1 HSF_COMPAND=alaw \
    HSF_WIRE=dmframe python3 tools/exchangetest.py
```

| variable | what |
|---|---|
| `CHAN_SNR` | AWGN, dB against the signal actually present |
| `CHAN_LOSS` / `CHAN_BURST` | frame loss rate and mean burst length |
| `CHAN_DELAY_MS` | bulk one-way delay |
| `CHAN_JITTER_MS` / `CHAN_JBUF_MS` | network jitter, and the buffer covering it |
| `CHAN_DRIFT_PPM` | clock offset as whole-sample **slip** |
| `CHAN_SMOOTH_PPM` | clock offset done **smoothly** (`drift.c`) |
| `CHAN_LINE` / `CHAN_TILT` | analogue-hop response, and tilt across the band. `CHAN_LINE=vg204` selects the original 2000-era curve; anything else selects the one measured on this bench (§10) |
| `CHAN_ECHO_MS` / `CHAN_ECHO_DB` | near hybrid: delay, and return loss as positive dB **down** |
| `CHAN_ECHO2_MS` / `CHAN_ECHO2_DB` | far hybrid, for a SIP-to-PSTN call with one at each end |
| `CHAN_SEED` | channel realization — **see below** |
| `HSF_COMPAND` | `alaw` / `ulaw` |
| `HSF_WIRE=dmframe` | 8 kHz `socket_frame` instead of our 16 kHz block format |

---

## 3. Measuring properly — many trials, not one

**A single call is not a measurement.** Two wrong conclusions in this project
came from treating it as one. Use the sweep harness:

```sh
tools/sweep.py -n 15 -j 2 'clean (control):' 'loss 1%:CHAN_LOSS=0.01'
```

It reports a connect rate with a Wilson interval and — usually the informative
half — the median and quartiles of the negotiated rate.

Three rules, each learned the hard way:

1. **Always include a `clean` control condition.** If it is not ~100 %, discard
   the run: the rig is the problem, not the channel.
2. **`-j 2`.** `-j 4` costs about 10 % in spurious failures on a 12-core box;
   `-j 2` is clean. The reason given here was that the exchange paces against
   the wall clock, so on an overloaded machine a fixed training timeout expires
   early. That can't be the whole story: the drivers' timers have counted
   samples since 8762498, which came before this measurement. What does fail
   under load is not known; the rule stands because the measurement does.
3. **Let the seed vary.** `sweep.py` sets `CHAN_SEED` per trial. Pinning it
   measures one realization N times, not the impairment — that produced a
   confident, entirely false result before it was caught.

Above about 1 % loss the connect rate saturates and only the *rate* moves, so
read the median column, not pass/fail.

---

## 4. Live SIP calls

```sh
tools/livecall.sh <secret-file> <number> [seconds] [label]
```

Reads credentials at point of use, applies the audited media settings and the
dial guards, verifies the media config **before** dialling, and writes
everything to `captures/<date>-<label>/`:

| file | |
|---|---|
| `audio.wav` | stereo, ch0 TX, ch1 RX, 8 kHz — the artefact that matters |
| `call.log` | full log including RTCP |
| `conditions.txt` | everything needed to repeat the run (no password) |
| `probe.txt` / `.json` | analysis, where the capture allows it |

### Two endpoints on one machine

They must not collide. Give each its own SIP and RTP port:

```sh
# answering side
HSFSIP_PORT=5080 HSFSIP_RTP_PORT=4000 tools/livecall.sh \
    ~/dev/sip-D-modem/asterisk-login-4343.secret answer 240 ext-answer &
sleep 15                       # let it register before calling it

# originating side
HSFSIP_PORT=5082 HSFSIP_RTP_PORT=4100 tools/livecall.sh \
    ~/dev/sip-D-modem/asterisk-login-4242.secret 4343 150 ext-originate
```

pjsua defaults the RTP port to a fixed 4000, so without `HSFSIP_RTP_PORT` the
second endpoint fails to bind and the call limps. Verify registration succeeded
(`registration success, status=200`) before dialling — a call to an unregistered
extension just fails.

### Safety

The PBX reaches the PSTN. `HSF_DIAL_ALLOW` restricts destinations and
`HSF_DIAL_MAX` (default 3) bounds retries — a modem that fails to train hangs up
and tries again, and each retry is a real call. `livecall.sh` sets both.

---

## 5. Hardware modem interop

The bench has three real modems on this machine's USB serial ports. **Verify
which is which at the start of every cycle** — the notes are explicit that node
names and cabling must not be assumed stable, and a mis-identified modem
silently attributes one device's results to another.

```sh
tools/modem-id.sh              # ATI3/ATI4 on every /dev/ttyUSB*
```

As measured on 2026-08-17 — note this is **not** in extension order:

| device | modem | extension |
|---|---|---|
| `/dev/ttyUSB0` | Oli'Net V92 | 1903 |
| `/dev/ttyUSB1` | USRobotics Courier HST Dual Standard V.34 | 1902 |
| `/dev/ttyUSB2` | SupraExpress 56e PRO | 1901 |

To have one answer a call, set auto-answer and leave it holding the port:

```sh
tools/modem-answer.sh /dev/ttyUSB1 120   # ATS0=1, then watch for 120 s
```

Then dial its extension from hsfuser as in §4. The Courier is the one that
matters most: it is a reference V.34 implementation, and every other
measurement in this project has had *our own code at both ends*, where a shared
misreading of V.34 would be invisible.

---

## 6. Analysing a capture offline

```sh
./build/hsfuser probe-file captures/<dir>/audio.wav
```

The full report needs the probe's own stimulus. For a modem-call capture it will
say so — but echo, delay and frequency response can still be recovered from
arbitrary traffic by correlating ch0 against ch1, which is why TX is recorded
alongside RX on one timebase and deliberately **not** delay-aligned.

`tools/echofit.py captures/*/audio.wav` fits the echo path by correlating ch0
against ch1. **Read §11 of [channel-results.md](channel-results.md) before
believing a number it gives for a modem call** — both ends of a V.34 call send
the same standardised sequences, so that correlation finds signal similarity
rather than echo, and unrelated calls score about as well as matched ones. For a
real echo figure use `HSF_SIP_PROBE=<wav>`, which makes `sipmode` host the line
probe instead of the modem so the stimulus is one the far end cannot reproduce.

`tools/v34probe.py captures/*/audio.wav` needs no stimulus at all. V.34 phase 2
sends 21 equal-amplitude tones on a 150 Hz grid so the far end can measure the
channel, so **every recorded call already contains a calibrated frequency sweep**
— including calls to peers we do not control. This is how §9 measured the
analogue hop.

To characterise a path properly with our own signals:

```sh
./build/hsfuser probe <audio_fd> [out.wav]      # live
PROBE_CLOCK_S=60 ./build/hsfuser probe-file in.wav
```

---

## 7. What "good" looks like

| test | expected |
|---|---|
| self-tests | 9/9 |
| `exchangetest.py` | `+MRR: 33600, 33600`, `VERIFIED` twice |
| clean sweep control | ~100 % connect, median 33600 |
| live ext-to-ext SIP | `CONNECT 33600` both sides |

Anything below that is a finding — check the control first, then the rig, then
believe the channel.

---

## 8. Watching a call negotiate, live

`HSF_SCR=scrXXXX.log` writes the driver's own trace — the V.8 state machine,
`AnsAm` detection, the data pumps offered, the INFO0 fields one at a time, and
the V.34 rate selection. The filename **must** contain `XXXX` or the driver
truncates it on every open, and the path is sandboxed under `$HSFUSER_ROOT`.

The trace is a post-mortem. To watch it happen instead, tee it somewhere live:

```sh
nc -u -l -p 9000 &                     # or: nc -u -l 9000, depending on netcat
HSF_SCR=scrXXXX.log HSF_SCR_SINK=udp:127.0.0.1:9000     tools/livecall.sh ~/dev/sip-D-modem/asterisk-login-4242.secret 1902 100 watched
```

`HSF_SCR_SINK` takes `udp:host:port`, `tcp:host:port`, or a path to a FIFO. It
is **additive** — the file is still written — and best-effort: everything is
non-blocking and a failed send is dropped, because a writer thread stalled on a
socket with no reader would back the ring up and start costing us the trace
itself. A monitor that misses lines is a monitor; a monitor that costs you the
trace is a bug.

### Tracing no longer changes the result

It used to. The trace was written synchronously from the driver's own execution,
which is the audio path, and a traced call to a hardware modem failed to train
where the untraced call reached 31200 reliably.

The audio path now only `memcpy`s into a preallocated ring and a writer thread
does the syscalls — measured 1820 → 214 `pwrite64` per run, and traced and
untraced now agree at 33600. If the ring ever does fill, it drops rather than
blocks and injects a `*** TRACE GAP: N bytes dropped ***` marker at the point of
loss, so a truncated trace says so rather than quietly lying.

---

## 9. Measuring echo with a chirp

Echo **cannot** be measured by correlating a V.34 call's transmit against its
receive: both ends send the same standardised sequences, so the channels are
structurally correlated whether or not an echo exists. Correlating one call
against an *unrelated* one scores about as well as a matched pair.

A swept sine defeats that — nothing in V.34 sweeps, so the far end's signal is
genuinely uncorrelated with ours and the measurement works **while the far end
is transmitting**:

```sh
# park a modem in auto-answer, then chirp at it
tools/modem-answer.sh /dev/ttyUSB2 130 &
PROBE_CHIRP=1 HSF_SIP_PROBE=/tmp/chirp.wav CHIRP_REPS=24 \
  HSFSIP_PORT=5094 HSFSIP_RTP_PORT=4700 \
  tools/livecall.sh ~/dev/sip-D-modem/asterisk-login-4242.secret 1901 70 chirp

# re-analyse a capture later (CHIRP_* must match the run that made it)
PROBE_CHIRP=1 CHIRP_REPS=24 ./build/hsfuser probe-file /tmp/chirp.wav
```

`CHIRP_SWEEP_S`, `CHIRP_GAP_S`, `CHIRP_REPS` and `CHIRP_LEVEL` tune it. More
repetitions buy 10log10(N) dB; the gap must stay longer than the response you
expect, or one sweep's tail is read as the next sweep's direct path.

**It refuses to report a number it cannot support.** If the strongest tap does
not clear the residual floor it says so instead of quoting a figure — which is
what happened on the bench, where the path turned out to have no measurable
echo at all (§11 of channel-results.md).

To check a null is real rather than a blind spot, plant a known echo into the
captured receive channel and re-analyse: on real bench audio it recovers 20, 30
and 40 dB echoes to within 0.3 dB.

---

## 10. Repeated SIP calls: partly fixed, still not reliable

The answerer used to take exactly one call and exit, so every later call in a
batch failed against a peer that was no longer there. That specific defect is
fixed, but repeated live calls are **still not dependable** — read this before
trusting any batch of SIP measurements.

### What was wrong, and what now happens

The far end hanging up does not put our modem back on-hook: it loses carrier and
reports `NO CARRIER`, but the line stays seized. `service_ring` refuses to ring
an off-hook line, so the next `SR` set `ring_pending` against a modem that was
never rung — silently unanswerable. Traced: `SR, MA, SH,` then `SR` with no
off-hook and no `MA` ever after.

`ATH` is the obvious fix and **crashes the driver** (SIGSEGV), reproduced with no
network in the path at all. So the modem child is **replaced** between calls
instead, which also guarantees a clean AT state. The re-arm uses a shortened
init (`HSF_INIT_BLOCKS=3`): at the default pacing a fresh child is not answerable
for ~1.4 s, and with ringing 2 s on in a 6 s cadence a call arriving in that
window is missed entirely.

`HSF_UNPACED=1` (a `modem ... dmframe` child only) drops the 8 ms pacing sleep:
each block waits instead for the replies to the frames of earlier blocks (what a
paced run has by then), and the link ends if no reply comes within 2 s. It suits a peer that answers frame for frame
and keeps no clock of its own; anything timed by the wall clock on the far side
(ring cadence, AT timeouts) will not scale with it.

Measured effect: the answerer now survives across calls and answers repeatedly,
where before it answered once and died.

### Re-arming, and what it took

The line is **released with ATH** rather than by replacing the modem child.
`HSF_RESTART_ON_HANGUP=1` restores the old respawn.

**Live, 18 Aug: six consecutive calls on one answerer, all `33600, 33600`.**
Six MA, six ATH releases, six on-hooks, no spurious dial, no crash, no
allocation failure. That is the first time re-arming has worked live at all.

An earlier run of the same six got **4 of 6**, failing every third call, and the
answerer was healthy throughout it — the failures were a *later* call being torn
down by an *earlier* one:

```
12:37:14  call 0 answered, trains, 33600
12:38:38  call 1 answered, trains, 33600
12:39:08  call 1 disconnects -> ATH, on-hook.  Correct.
12:39:38  call 0 FINALLY disconnects -> ATH
12:40:02  call 2 answered ... into an ATH meant for a call that ended
          two and a half minutes earlier.  No CONNECT.
```

`hsfsip` had **no signal handling**, so `timeout` killed it outright and no BYE
was ever sent; the dialogue stayed up on the PBX until it timed out. Handling
SIGTERM so the existing `pjsua_call_hangup_all()` is reached is what fixed this
— on the passing run the stale-call guard added alongside it never fired once,
because there were no longer any stale calls to ignore. Worth knowing when
reading the two changes: one did the work, the other is defence in depth.

Leaving dialogues up for minutes after every killed call was poor bench hygiene
independently of this bug.

Three separate faults had to be fixed to get there, and they only became visible
one at a time — each was hidden behind the one before it:

1. **`LL_SearchNode` wrote its "not found" answer through an unchecked pointer**
   (vendor bug; `tools/depriv.py` patches it). Any failed free-list search
   faulted, and ATH is the first thing in this project that ever made a search
   fail.
2. **A MemMgr client handle cached in a global that nothing cleared on
   unregister** (`src/memguard.c`). ATH unregisters and then immediately
   allocates.
3. **The Automode element's critical section used after it was destroyed.**
   Created by `Element_AutomodeInit` when training starts, destroyed by
   `Element_AutomodeClose` at carrier loss, then still acquired — and
   `OSCriticalSectionAcquire` is `pushfd; pop [p]`, so the acquire wrote EFLAGS
   into freed memory. glibc keeps its tcache forward pointer in those same
   bytes, so it surfaced as `malloc(): unaligned tcache chunk detected` at some
   later, unrelated allocation. Contained by leaking the four bytes.

Finding (3) is what `HSF_MEMTRACK` is for:

```sh
HSF_MEMTRACK=1 ...     # check every free against what kmalloc returned
HSF_MEMTRACK=2 ...     # the above, plus quarantine freed blocks and watch them
tools/symbolise.py build/hsfuser 0x811b9a8 ...   # resolve the addresses
```

Mode 1 reported **nothing** on the failing call — which was itself the result,
because it ruled out a bad pointer being passed to `free()`. Mode 2 named the
block, its size, and both backtraces. Use `symbolise.py` and not `addr2line`:
almost every vendor symbol is local after `objcopy --localize-symbols`, and the
usual resolvers report the nearest *exported* symbol instead. That is exactly
how this bug was first misattributed to `Osatoi`, `LL_DestroyNode` and
`PlaceInt`, none of which were involved.

### What is still open

- **A semaphore used after free**, same shape as (3) and in the same
  `Element_AutomodeClose` path: `LL_RemoveNode -> OSSemaphoreWait`, which does
  `decl (%ecx)` through the pointer. Seen **once**, and only on a spurious
  outbound call that `sipmode` no longer makes, so it may be unreachable now.
  `OSSemaphoreDestroy` is also just `kfree`, so the same containment would apply
  if it recurs.
- Longer soaks. Six calls over thirteen minutes is not an hour, and nothing
  here has run overnight.

Before attributing any live failure to the channel, check the answerer is still
alive:

```sh
pgrep -xc hsfsip        # 0 means your answerer is gone
```

`[sip] stopping: <peer>` now names which peer went away, and the child's exit is
reported as `signal N` or `exit N` — worth reading before assuming a channel
problem.

### The 4800/33600 asymmetry

Every successful call in these batches negotiated **4800 up / 33600 down**, where
the same path gave a clean 33600/33600 earlier. It reproduces on the *first* call
of a run, so it is **not** caused by unclean teardown and is a separate problem
still to be explained.
