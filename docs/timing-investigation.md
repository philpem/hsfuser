# Newer-blob timing investigation

This note records the timing problem investigated while bringing the newer
`hsfmodem` blob up in userspace. It separates the timer contract from the
other sources of intermittent training failures, so that a future change does
not accidentally reintroduce an already-rejected timer behavior.

## Symptom

Early newer-blob calls were intermittent. A run could start both modems but
then fail to reach `CONNECT`, end in `NO CARRIER`, or stop during training.
The failures were initially suspected to be timer-related because the blob's
OS timer API was being emulated by a userspace pthread, while the original GPL
implementation used Linux 2.2 jiffies and a kernel work queue.

There was also an independent singleton problem: two newer-blob instances in
one process corrupted process-global blob state. That made the timing diagnosis
look worse than it was. The successful architecture is one blob instance per
process, with the two modem processes connected by the existing IPC exchange.

## Contract recovered from the GPL source

The reference is `hsfmodem/modules/osservices.c`, especially
`TimerThreadFunction`, `OsCreatePeriodicTimer`, `OsSetPeriodicTimer`, and
`OsImmediateTimeOut`, together with the declarations in
`modules/imported/include/osservices.h`.

The relevant behavior is:

1. `OsCreatePeriodicTimer` initializes the timer expiry to the current jiffies
   value. When `InitialTimeOut` is non-zero it calls `add_timer`, so the first
   callback is queued immediately. The nominal interval is used for subsequent
   callbacks.
2. The callback runs from the modem work queue, not recursively from the timer
   interrupt path.
3. After the callback returns, the GPL worker clears its queued bit and rearms
   the timer for `now + mSec`.
4. `OsImmediateTimeOut` moves the timer expiry to the current jiffies. If it is
   called by the callback itself, the callback's subsequent normal rearm wins;
   it does not recursively invoke the callback or create a zero-delay loop.
5. `OsSetPeriodicTimer` changes the interval and rearms a non-zero timer. A
   zero interval marks the timer for deletion and cancels it.
6. `OsDestroyPeriodicTimer` marks the timer for deletion, removes it, waits for
   an already queued callback to finish, and only then frees the timer state.

The important subtlety is the ordering after a callback. Treating an immediate
timeout request as a persistent flag after the callback is not equivalent to
the GPL code.

## Implementations tried

### Original userspace implementation

The first adapter used a detached-style pthread loop with `usleep`. It had a
special `first` flag, so the first callback was delayed by the configured
interval. It also read and changed timer state without a lock while the timer
thread and blob callbacks could run concurrently. That differed from the GPL
startup behavior and left races around interval changes and destruction.

### Relative monotonic clock

The timer was changed to `pthread_cond_timedwait` using `CLOCK_MONOTONIC`.
This avoids wall-clock adjustments and lets `OsSetPeriodicTimer` and
`OsImmediateTimeOut` wake a sleeping timer. `OsGetSystemTime` was also changed
to return milliseconds relative to an initialization epoch, matching the GPL
implementation's relative time instead of exposing the host's absolute Unix
time.

### Immediate first expiry

The timer is created with an `immediate` flag set. This reproduces the GPL
combination of `Timer.expires = jiffies` and `add_timer`, rather than waiting
for one full interval before the first callback.

### Callback serialization

Timer callbacks are serialized with the engine lock. Modem setup is performed
under the same lock because `ComCtrl_Open` starts the blob's periodic worker;
otherwise a callback could enter the engine while the second endpoint was only
partly initialized.

### Immediate-timeout rearm ordering

One attempted fix allowed `OsImmediateTimeOut` called from a callback to survive
that callback and cause another immediate callback. This was reverted. The
current implementation clears the immediate request after the callback and
then waits for the normal interval, matching the GPL `TimerThreadFunction`
ordering.

### Zero-delay and unchanged-interval behavior

The deeper audit found two edge cases that were not covered by the original
integration test. The first userspace timer set its immediate flag even when
created with a zero delay. Because the worker treated that flag as runnable,
the callback could spin continuously. The GPL code only calls `add_timer` when
`InitialTimeOut` is non-zero, so zero-delay timers are disarmed.

The first `OsSetPeriodicTimer` implementation also restarted the timer every
time it was called, including when the requested interval was unchanged. The
GPL implementation returns immediately when the interval is unchanged. This
matters when the blob refreshes a timer from a control path: restarting the
deadline can turn a fixed timeout into a sliding one.

The adapter now tracks whether a timer is armed, waits without invoking the
callback while disarmed, and preserves the existing deadline for an unchanged
interval. The unchanged-interval fast path also returns success even when the
unchanged interval is zero, matching the GPL implementation's ordering:
`OsSetPeriodicTimer` checks equality before treating zero as a cancellation
request. `tools/t_newer_timer.c` covers zero-delay creation, unchanged
zero-delay setting, arming, disarming, immediate first expiry, sample-clock
eligibility, and destruction.

## Sample-clock experiment

The legacy harness makes the relationship explicit: `jiffies` and
`do_gettimeofday()` are derived from the number of samples processed, and the
timer queue is serviced from the sample pump. The newer adapter originally
used host time for both `OsGetSystemTime()` and the timer worker. That is close
to GPL behavior when the exchange is perfectly real-time, but it can diverge
under scheduling load.

`HSF_TIMER_CLOCK=sample` is now an experimental mode. The newer modem child
advances a per-process clock by 128 samples per hardware tick; timer eligibility
is determined by that clock, not by elapsed host time. A focused regression
test covers the mode's basic scheduling behavior.

The first end-to-end sample-clock run did not reach answer handling, so the
mode is not the default and is not yet evidence of a fix. It demonstrates that
changing the clock source alone is insufficient: the newer blob's timer worker,
`OsSleep`, engine callbacks, and sample pump need a consistent scheduling
contract before sample-locked timing can replace the current GPL-compatible
wall-clock implementation.

The most likely safe resolution to test first is therefore not a broader
sample-clock rewrite, but exact GPL timer edge-case fidelity. The broader
sample-locked design remains plausible, especially because the legacy wrapper
ties `jiffies` to sample progress, but it should be tested only after the
small API mismatches are eliminated.

Follow-up testing on 2026-08-21 showed that this edge-case fix is a real API
correction but not a complete resolution for the intermittent newer-blob call
failure. The focused timer regression and `make check` passed. One traced
newer end-to-end run passed, reaching `CONNECT` on both modems and exchanging
payload, but the next traced run timed out: the answer side reported
`NO CARRIER` after V.22bis rate reporting while the originator later reached
`CONNECT`. A non-traced control run also timed out immediately after `ATDT`,
and the current `HSF_TIMER_CLOCK=sample` experiment timed out before answer
handling. That evidence rules out the zero-delay/unchanged-interval timer bug
as the sole cause of the remaining instability.

Deeper testing the same day moved the remaining failure away from the timer
wrapper. Exchange-side state logging showed that both modem processes and the
parent exchange continued to tick until timeout. In failed calls the answerer
produced non-zero training audio for a bounded interval and then went silent
while the originator was still transmitting; both sides eventually reported
`NO CARRIER`. A realistic ring-only answer path did not auto-answer, delaying
the forced `ATA` did not help, and adding a fixed 40 ms channel delay did not
produce a pass.

### Rejected: pinning the test to V.22bis

One change did make the test pass repeatably: adding
`AT+MS=V22B,0,2400,2400,2400,2400` to both init sequences. Three consecutive
`make test-newer` runs then passed. That change has been removed from `master`
and is preserved on the `bodge/v22b-pin` branch, because it suppresses the
symptom without explaining it, and because the reasoning behind it was wrong:

* Comparing the run logs shows the *auto-modulation* runs were already choosing
  the same carrier. A passing pre-`AT+MS` run reports `+MCR: V22B`,
  `+MRR: 2400, 2400` and `CONNECT 2400`, exactly like the pinned runs. The
  `AT+MS` command therefore did not lower the connect rate, and removing it does
  not raise it. It only shortened and de-randomised the negotiation, which
  reduced the exposure window for the real defect.
* Three consecutive passes is not evidence at the observed failure rate. At the
  roughly 50% pass rate seen on the unpinned build, three passes in a row occur
  by chance about one time in eight.

Two separate defects were being conflated, and they should be tracked
separately:

1. **Instability.** Runs intermittently fail to complete training. See below.
2. **Rate ceiling.** Under auto-modulation this pair negotiates V.22bis 2400 on
   a lossless, zero-delay synthetic channel, not V.34. That is a pre-existing
   result that the `AT+MS` pin hid rather than caused, and it is a separate
   investigation: it points at V.8 / ANSam handling, the answer-tone path, or
   the country/NVM defaults, not at the OS timer contract.

### What the failing runs actually look like

Comparing a passing and a failing run at the same commit, with `HSF_TRACE=1`:

| event                        | passing run | failing run |
| ---------------------------- | ----------- | ----------- |
| originator `+MCR`/`+MRR`      | block ~1950 | block ~2450 |
| answerer `+MCR`/`+MRR`        | block ~2000 | block ~2650 |
| originator `CONNECT 2400`     | block ~3100 | block ~3430 |
| answerer outcome              | `CONNECT 2400` at ~3050 | `NO CARRIER` at ~3130 |

Both runs hold real time: the exchange's `clock_nanosleep` pacing never slips,
and both children tick every block until the harness timeout. What differs is
that in the failing run the whole training sequence starts ~500 blocks (4 s)
late and the two ends drift ~200 blocks (1.6 s) apart, after which the answerer
gives up. Audio delivery is deterministic here -- one block in and one block out
per tick, driven by the exchange -- so the only run-to-run variable in the
system is the scheduling of the blob's periodic timer callbacks.

## The worker starvation finding (2026-08-23)

This section supersedes the guesswork above. It is the first part of this
investigation backed by a measurement rather than by an argument from the GPL
source, and its conclusion is uncomfortable: **the adapter currently works only
while the blob's periodic worker is starved, and every independent correction
that lets the worker run at its proper rate kills the call outright.**

### How the blob uses the periodic timer

The timer is not a metronome, it is a work queue. `OsImmediateTimeOut` is the
engine posting work and the callback is the worker draining it. That is plain in
the GPL source (`../hsfmodem/modules/osservices.c`):

* `TimeOutHandler` -- the kernel timer callback -- does not run the work. It
  sets `TASK_QUEUED` and calls `OsThreadSchedule(OsMdmThread, ...)`.
* `OsMdmThread` is a single kernel thread named `modem`, created once for the
  first timer, so every timer's callbacks are serialised on it.
* `TimerThreadFunction` runs the callback, clears `TASK_QUEUED`, and rearms with
  `mod_timer(jiffies + MSECS_TO_TICKS(mSec))`.
* `OsImmediateTimeOut` is `mod_timer(Timer, jiffies)` -- fire at the next tick.

At HZ=100 a 20 ms interval, which is what the blob asks for, means the worker
runs about **50 times a second**, and a posted item waits at most one jiffy.

### What the adapter was actually doing

`HSF_TIMERLAT=<ms>` measures the wait from a callback becoming runnable to it
actually starting, split into the part spent getting the timer thread scheduled
and the part spent blocked on the engine lock. On the unmodified adapter:

```text
sched = 0.00 - 0.05 ms          the thread is scheduled immediately
lock  = 148, 180, 204, 250, 556, 3612, 3900 ms
```

and the resulting callback rate is about **2 per second** -- 25x slower than
nominal, with individual work items waiting up to 3.9 seconds.

The cause is structural, and it is in `newer_mode.c`, not in the timer. The
child's loop held the engine lock across `hwloop_tick()`, and `hwloop_tick()`
blocks inside the transport on the peer socket for almost the whole 8 ms block
period. The lock is therefore held continuously; the only chance the timer
thread ever gets is the few nanoseconds between one `newer_engine_unlock()` and
the next `newer_engine_lock()`, and an ordinary pthread mutex has no fairness
guarantee, so it usually loses that race. **How badly it loses varies from run
to run, and that is the only non-deterministic quantity in the whole exchange:**
audio is one block in and one block out per tick, paced by `clock_nanosleep`.
It is the natural suspect for an intermittent failure.

### Three corrections, one result

Each of these was tried on its own, is independently justified by the GPL
source, and each made the test dramatically worse. The failure they produce is
`connect=0/0`: no rate report, no `NO CARRIER`, no result code at all, both
engines simply idle. Each is preserved on a branch.

`connect=0/0` is not unique to them -- it occurs in the `master` baseline too,
once in six -- so the signal is the rate, not the mode.

| branch | change | result |
| --- | --- | --- |
| `wip/hwloop-lock-split` | split `hwloop_tick()` so the blocking peer round trip runs with no engine lock held | worker rate 2/s -> 44/s. `connect=0/0`, 0 of 2 |
| `wip/hwloop-staged-split` | as above, but the DMA rings are touched only under the lock, via staging buffers | `connect=0/0`, 0 of 2 |
| `wip/recursive-oslocks` | make `OsCriticalSection*` and `OsLock*` recursive, as the GPL ones are | `connect=0/0`, 0 of 6 |

The last of those is worth spelling out, because it does not touch the lock
structure at all. `OsCriticalSectionAcquire` and `OsLockLock` both keep an owner
and a nest count and let the current owner re-acquire; `OsLockTry` returns TRUE,
not FALSE, when the caller already owns the lock. Ours are plain pthread
mutexes, so a nested acquire deadlocks the calling thread and a nested trylock
reports failure. Correcting that flips a decision the blob makes about whether
it may proceed -- and the path it then takes does not work here either.

Three independent corrections, all in the direction of the documented vendor
behaviour, all with the same outcome: 0 passes in 2, 2 and 6 runs against 3 in 6
for the unmodified adapter. That is the finding.

### What that rules out

Each of these was a live hypothesis and each was killed by evidence, so none of
them needs testing again:

* **The `AT+MS` pin lowered the connect rate.** No. Auto-modulation runs already
  report `+MCR: V22B`, `+MRR: 2400, 2400`, `CONNECT 2400`.
* **`HW_Wakeup` resets the ring cursor under the split.** No. `HW_Wakeup` never
  fires during a call -- zero occurrences in every traced run.
* **The transport races the engine on the DMA rings.** No.
  `wip/hwloop-staged-split` confines all ring access to the locked steps and
  fails identically.
* **The sample clock and the wall clock disagree, so a correctly-paced worker
  sees the wrong elapsed time.** No. `HSF_BLOCK_US` sweeps the exchange's block
  period over 8000, 10667, 13333 and 16000 us -- 16 kHz down to 8 kHz for a
  128-sample block. All four give `connect=0/0` with no rate report.
* **`HSF_TRACE` or the run-length cap changes the outcome.** No. Both arms of
  every comparison above were run at `HSF_TRACE=1` with the same block cap.
* **The timer thread deadlocks or spins.** No. In the stuck state both children
  have exactly two threads: the main thread in `unix_stream_data_wait` (the
  normal pacing read) and the timer thread in `futex_do_wait`, with negligible
  CPU time.

### Modelling the interrupt relationship (branch `wip/isr-preemption`)

The lead above was followed. `HSF_ENGINE_MODEL` now selects the model at run
time so all of them come from one binary; `global` is the default and is
unchanged.

* `isr` -- no global mutex; the blob's own primitives are the only exclusion.
  **Reproducible SIGSEGV inside the engine on the sample path**, around block
  840. From the core: thread 1 is
  `hwloop_tick -> hsfengine1233_ -> ... -> hsfengine1072_`, thread 2 (the
  worker) idle in `pthread_cond_timedwait`.
* `irqlock` -- the global mutex models the interrupt-disable flag instead of the
  engine: recursive, taken by the sample tick and by
  `OsCriticalSectionAcquire/Release`, not held across the worker's callback nor
  across the blocking peer round trip. No crash, but **0 passes in 4**.

The `isr` crash identifies the part of the vendor contract a userspace port
cannot inherit. `OsCriticalSectionAcquire` does `local_irq_save`, so on real
hardware a worker inside its own critical section causes the sample interrupt to
be **deferred** -- the interrupt side is excluded without acquiring anything.
Here the sample tick is just another thread and runs straight through. `irqlock`
restores that exclusion explicitly and still does not produce a call.

### The convergent failure point

Every failing configuration dies at the same place, and this is the sharpest
signal in the investigation. Immediately after the **second**
`DevMgr_ActivateMsParams - DigitalDelay not CALCULATED (0)`, the engine stops:

| configuration | what happens after the second activation |
| --- | --- |
| `master`, failing run | goes quiet, then `NO CARRIER` |
| `wip/hwloop-lock-split` | goes quiet, no result code |
| `wip/recursive-oslocks` | goes quiet, no result code |
| `HSF_ENGINE_MODEL=isr` | SIGSEGV on the sample path |
| pre-split adapter (`1a92fe3`) | SIGSEGV at 4.3 s |

In a *passing* `master` run the same two activations appear, but **5.6 s apart**
rather than 1.46 s. So the starved worker is not making the modulation-parameter
path work -- it is spacing the attempts far enough apart to survive it. That
path, not the timer contract, is where the defect lives.

### What the real hardware module returns (branch `wip/hw-monitor-2015`)

`hwloop.c` stubs several `ModemMonitor` codes as "no data". The genuine module
for this blob is vendored at
`../hsfmodem/modules/imported/hsfpcibasic2-i386.O`, so what it returns can be
read rather than guessed. `GetHwFuncs` (0xde0) yields the 41-slot table
`hsfpcibasic212_` at `.data+0x20` -- slot 0 is `mov eax,1; ret` and slots 29-31
are NULL, confirming hwloop.c's layout. Each slot is a C++ thunk; `Create` is
`operator new(0x410)` plus a constructor that stores `hsfpcibasic2306_+8` as the
vtable, so slot 6 resolves through vtable+0x24 to `hsfpcibasic2130_` at 0x7760:

```text
0x7df (2015)  hwType != 1     -> *out = -17000, return TRUE
              hwType == 1     -> *out = devid < 0x8a2 ? -7000 : 7000, TRUE
0x7e1 (2017)  devid <= 0x883  -> return FALSE
              otherwise       -> *(UINT16 *)out = hwType, TRUE
0x1b/0x1c     *out = (0x870 <= devid <= 0x883)
0x7f6 (2038)  *out = (devid == 0x88e)
0x7e5 (2021)  devid == 0x870  -> *out = 2
```

So 2015 was reported unavailable when the real hardware always answers it, and
2017 returning FALSE is correct for a pre-0x883 device. Implementing 2015 is
**not** the fix: the `(%d)` in the `DigitalDelay` message is the monitor's
return status, not the delay -- it tracks 0 -> 1 exactly as the stub's result
changes, and the message is still emitted. -17000, -7000 and 7000 all still gave
`connect=0/0`. The decode is reliable and reusable; the identification of 2015
as the delay source is wrong.

### On the record of connect rates

A claim that the newer blob "has only ever reported 2400" would be too strong.
Every **archived** newer run reports `+MRR: 2400, 2400`, but the archive begins
at `newer-20260820T194524Z`, which is after both the one-blob-per-process split
(`f04db58`, 17:59) and the harness that does the archiving (`e35c3c3`, 19:44).
The adapter's first five hours -- `baf95d2` 14:51 through `da02477` 20:00 --
left no logs at all, and that window is the two-instances-in-one-process
arrangement. Rebuilding and running that arrangement today gives an immediate
SIGSEGV, 3 for 3, at the same point as everything else, so it neither confirms
nor refutes a higher rate having been seen there.

Two HSF modems reaching V.34 33600 **is** solidly recorded -- 53 instances of
`+MRR: 33600, 33600` -- but all of it is the *legacy* build (the Aug 17-18
captures, `exchangetest.py`, the SIP paths), which is a different blob through
`exchange.c` with its line model, impairments, echo and drift. The newer
adapter's exchange has no channel model at all: `newer_mode.c` cross-connects
the two ends losslessly with **zero** propagation delay, where even the older
in-process `pair.c` had one block (8 ms) each way.

### Bisect: the newer blob has never connected above 2400

Every commit that touched the newer adapter was rebuilt and run three times
(`HSF_TRACE=1`, 6000 blocks). The answer is unambiguous:

| commits | result |
| --- | --- |
| `baf95d2` .. `1a92fe3` (the whole pre-split, two-instances-in-one-process era) | never reaches a call at all -- `ComCtrl_Open` fails (rc 3) or SIGSEGV (rc 139), 3 tries each |
| `f04db58` (the per-process split) | first commit that connects: `+MRR: 2400, 2400`, 3 of 3 |
| `49ba1f6`, `e35c3c3`, `da02477` .. | `+MRR: 2400, 2400` |

So the newer blob has reported 2400 from the first commit that could connect at
all, and there is no commit at which it negotiated V.34. The caveat is that the
pre-split commits fail *today*; they cannot be shown to have behaved this way on
the day. But nothing in the range produces a higher rate.

The recorded 33600 results -- 53 of them -- are the **legacy** build, and the
"one call, then restart the wrapper" behaviour that goes with them is documented
there too: it was heap corruption on the re-arm path, fixed by `src/memguard.c`
and the commits around `169d4da` ("The answerer re-arms live: two calls, one
child, 33600 both times").

### Correlating the old driver's real symbols with the newer blob

The 2000-era driver in `third_party/olitec/PCI_56K_V2/` still has its original
symbol names, including full C++ mangling in `mod_basic2.o` -- the module
`hwloop.c` reimplements. The newer blob and module are the same code with
`osuniqredef.h` privatisation applied, so behaviour that is opaque in
`hsfengineNNNN_` can often be read straight out of the old objects.

That is how the `DigitalDelay` message was resolved.
`mod_dev_mgr.o::SignalMgrReadBufferSwitchDelay` is a named function, and it says:

```text
hw->ModemMonitor(hwself, 0x17b, out, 2);
if (*(UINT16 *)out > 5) *(UINT16 *)out = 5;   /* clamp  */
*(UINT16 *)out <<= 7;                         /* x128 -> samples */
```

so the delay is a small count the hardware supplies, scaled to samples. The
newer blob numbers its monitor codes differently, and following the newer
module's own dispatch (see the decode above) identified what it actually asks
for.

**Monitor code 2012 is the gain table**, and `hwloop.c` was reporting it
unavailable while answering 2013, which returns the active *index* into that
table -- so the blob was indexing a table it had never been given. The real
handler is `hsfpcibasic2223_` at 0x2350:

```text
0x7dc (2012)  self->[0x6c] <= 1 -> *a = 8;  b[0..7]  = tbl[0..7]
              otherwise         -> *a = 16; b[0..15] = ...
              tbl at .rodata+0xc0 = { 20, 60, 120, 160, 170, 210, 220, 260 }
```

`a` is a COUNT out and `b` is an ARRAY out, which is why an earlier attempt to
return plain success made the blob copy an uninitialised length.

Implemented on `wip/hw-gain-table` and measured: **3 passes in 6, against 3 in 6
for master**, rate still 2400. It is a real correctness fix and not the fix for
either defect. The decode route -- `GetHwFuncs` to the 41-slot table, thunk to
the C++ vtable, then the sub-object handler -- is reusable for the codes still
stubbed.

### The channel model, and what it says

The newer exchange now has the same channel the legacy one does -- the same
objects, the same `CHAN_*` names, the same order of application -- and it is
**passive by default**: with no `CHAN_*` variable set nothing is allocated and
the exchange is the plain cross-connect it always was. Measured at 3 passes in 6
with the model off, against 3 in 6 for the previous `master`, so the default
path is unchanged.

That default is deliberate. This exchange exists to test the modem, and a
channel that quietly imposed loss, delay or a frequency response would make
every failure ambiguous between the modem and the harness.

The first results are a caution rather than a fix. One run each:

| channel | result |
| --- | --- |
| `CHAN_DELAY_MS=8` | `connect=0/0`, no rate report |
| `CHAN_DELAY_MS=8 CHAN_ATTEN_DB=6` | `connect=0/0`, no rate report |
| `CHAN_LINE=1 CHAN_DELAY_MS=8` | `connect=0/0`, no rate report |
| `CHAN_LINE=1 CHAN_DELAY_MS=8 CHAN_ATTEN_DB=6 CHAN_SNR=40` | `connect=0/0`, no rate report |
| `CHAN_ECHO_MS=4 CHAN_ECHO_DB=20` | `connect=0/0`, no rate report |

The qualitative part matters more than the pass/fail, because one run at a
roughly even base rate proves little on its own: **none of these reached even a
`+MRR` line**, where an ordinary `master` failure normally does. Eight
milliseconds is less delay than any real telephone line, and the older
in-process `pair.c` imposed exactly that much. So the channel does not unlock
V.34 -- on this evidence the newer datapump cannot presently tolerate a channel
at all, which is a sharper statement of the same fragility everything else in
this note keeps running into, and it is consistent with a modem that only
completes a call when its own worker is starved.

### Call progress: there are no dialled digits

The exchange answers 50 blocks after the caller's first transmit, which looks
like it would cut the callee through while seven DTMF digits were still going
out. Instrumenting the exchange shows the premise is wrong, in a way that
matters more than the original worry.

**This originator emits no DTMF at all.** Its first non-zero block arrives
between **565 and 4981 blocks after `ATDT` -- 4 to 40 seconds** -- and sometimes
not at all within a run. `master` behaves identically, so this is long-standing.
What the `dialled` flag detects is not digits; it is the modem finally starting
its calling tone. There are no digits for the callee to overhear, and nothing in
the audio marks the end of dialling, so it cannot be detected by waiting for the
line to fall quiet either.

`feature/newer-call-progress` rings and answers on a fixed interval from
seizure instead, which does not depend on the modem transmitting first, and adds
the ringback a real exchange presents (400 + 450 Hz, UK cadence, `HSF_RINGBACK=0`
silences the tone while keeping the timing). Measured:

| variant | passes |
| --- | --- |
| `master` | 3 / 6 |
| seizure-timed answer, with ringback tone | 0 / 4 |
| seizure-timed answer, tone silenced | 1 / 5 |

Both parts hurt and the timing hurts more, so the branch is not merged.

The useful conclusion is about the rule it replaced. `blocks >= 300 &&
l[0].dialled` is **load-bearing, not arbitrary**: it makes the callee answer
just after the caller starts transmitting, whenever that turns out to be.
Answering on a clock instead lets the callee begin its answer sequence while the
caller is still tens of seconds from saying anything, and the handshake times
out before the two ever meet. That is the same starved-worker slowness showing
up in the call flow rather than in the timer trace.

Neither legacy exchange models ringback either; `pair.c` says so outright, "no
ringback modelled". So ringback is not what separates them from this one.

## Resolved: it was never the starvation, it was where it landed

The worker's callback interval was made an independent variable --
`HSF_WORKER_MIN_MS` enforces a floor on it, outside every lock, on a tick that
does not hold the engine lock across the peer round trip -- and then swept. The
result is a **narrow band**, not a slope:

| effective interval | passes |
| --- | --- |
| nominal, ~50/s | 0 / 4 |
| 50 ms | 0 / 4 |
| 100 ms | 0 / 4 |
| 200 ms | 0 / 4 |
| 500 ms | 0 / 4 |
| **1000 ms** | **10 / 10** |
| 2000 ms | 0 / 4 |

Ten runs at 1000 ms all pass *and all finish at the same block, 4193*. Against
`master`'s 3 in 6 finishing anywhere between blocks 2902 and 5502, the call
stops being merely more reliable and becomes reproducible.

So the causal variable is the **effective interval between worker callbacks**,
and it has to be about a second. `master` reaches roughly that by accident: its
measured engine-lock waits average about 1000 ms, which is why it works at all,
and their spread -- up to 12.6 s -- is why it works only half the time. "The
worker must be starved" was a description of the symptom. The mechanism is that
the accidental starvation happens to land in a narrow working band.

Two controls separate the interval from the lock:

* The same 1000 ms floor applied to **master's own tick** gives 0/4. The floor
  stacks on top of the contention already there, landing near 2000 ms, which the
  sweep shows fails. Neither change works alone.
* The worker callback costs **under 10 us** (`dur_mean`/`dur_max` both 0.00 ms),
  so running it often is not stealing time from the sample path. The cost is not
  the point; the spacing is.

Two other explanations were tested and refuted along the way, and need not be
retried:

* **Timeout stretching.** RTMgr does not scale timeouts with its tick rate.
  `mod_octopus.o::UpdateIRQLListElapsedTime` -- a named function in the old
  driver -- reads `OSGetSystemTime()` and subtracts *real elapsed milliseconds*
  from a delta list, so a slow tick makes timeouts fire late, not longer.
* **Mid-tick phase.** `exp/tick-phase` reorders the tick to exchange-first, so
  the worker can run freely but never between a block's Tx capture and its Rx
  delivery -- the window master's coarse lock closed. Also 0/4.

### What the worker actually is

Correlating with the old driver's real symbols: `RTMgr_Init` in `mod_octopus.o`
is what calls `OSCreatePeriodicTimeOut`, so the callback is the **Real Time
Manager** tick. RTMgr is the modem's deferred-call and timeout scheduler --
`RTMgr_RegisterClient`, `RTMgr_SetClientTimerResolution`, `CreateAsyncCall`,
`DispatchAsyncCall`, with `FindMinTimerResolution` choosing the tick period from
what its clients ask for. Every protocol timeout in the modem is an async call
dispatched from it.

### Why the band is where it is

It is not 1000 ms, and nothing is special about that value. Refining the sweep
gives a band with two different failure modes at its edges:

| interval | 500 | 700 | 850 | 1000 | 1200 | 2000 |
| --- | --- | --- | --- | --- | --- | --- |
| result | fail | **pass** | **pass** | **pass** | fail | fail |

**The retry sequence is clocked in worker callbacks, not in wall time.** The two
`DevMgr_ActivateMsParams` activations that every run produces are separated by
exactly **seven worker callbacks**, whatever the interval is:

| interval | 1st activation | 2nd activation | gap | gap / interval |
| --- | --- | --- | --- | --- |
| 500 ms | 5.500 s | 9.001 s | 3.50 s | 7.0 |
| 700 ms | 5.600 s | 10.501 s | 4.90 s | 7.0 |
| 1000 ms | 7.001 s | 14.002 s | 7.00 s | 7.0 |

Every activation timestamp is an exact integer multiple of the interval, and
**`CONNECT` occurs at the same instant as the second activation** -- the second
attempt is the one that succeeds. So the modem makes an attempt, waits seven
worker ticks, and attempts again.

That gives two constraints pulling in opposite directions:

* **Lower bound.** The gap has to be long enough in *wall* time for the datapump
  actually to train. At 500 ms the gap is 3.50 s and the second attempt arrives
  before training has completed; at 700 ms it is 4.90 s and it works. So training
  here needs somewhere between 3.5 and 4.9 seconds.
* **Upper bound.** At 1200 ms and 2000 ms the log shows `NO CARRIER` at the same
  timestamp as the *first* activation -- the modem abandons the call before the
  second attempt ever happens. A wall-clock carrier timeout between roughly 7.0 s
  (which passes at 1000 ms) and 8.4 s (7 x 1200 ms) is expiring first.

Putting those together, `4.9 s <= 7 x interval <= ~8 s`, which is
`700 ms <= interval <= ~1140 ms` -- exactly the measured band. 1000 ms simply
sits in the middle of it.

### What that says about the real defect

A callback-clocked retry and a wall-clock timeout only conflict because **the
datapump is far too slow.** On real hardware the worker runs at the 10 ms the
blob asks for, so seven callbacks are 70 ms and training completes comfortably
inside that. Here training needs about 5 seconds, so the retry cadence has to be
stretched by roughly 70x before the second attempt lands late enough to be
useful -- and that is all the pacing is doing.

**Worker pacing is therefore a workaround, not a fix.** It is a well
characterised one, it makes the test deterministic, and it is measured rather
than guessed, but it compensates for a slow datapump rather than repairing it.
The same slowness shows up directly in the call flow: the originator's first
transmitted block arrives 4 to 40 seconds after `ATDT`. Whatever makes the
datapump take seconds to do what should take milliseconds is the remaining
defect, and it is upstream of everything else in this note.

`HSF_WORKER_MIN_MS=0` restores the unpaced behaviour for comparison.

## The vendor timer contract, and where V.32bis actually fails (2026-08-24)

`HSF_TIMER_MODEL=jiffies` runs the kernel timer the blob was written against
instead of imposing a rate on it. From `osservices.c`:

* HZ=100, so every expiry lands on a 10 ms boundary and every requested interval
  is rounded to whole jiffies first --
  `MSECS_TO_TICKS(m) = m/10`, rounded up when `m%10 >= 5` or `m < 10`.
* `TimeOutHandler` **drops** an expiry whose work is already queued rather than
  stacking it: a slow callback loses ticks instead of building a backlog.
* `OsImmediateTimeOut` is `mod_timer(Timer, jiffies)`, which **replaces** the
  pending expiry rather than adding to it.

It delivers exactly what the blob asks for -- 89 callbacks by 1991 ms while the
request is 20 ms (~45/s), then 370 more in 3.7 s once the blob lowers it to
10 ms (~100/s).

**It does not make training work.** At the blob's own rate nothing trains,
V.22bis included. The artificial slowdown is still required, so it remains the
default and this model is opt-in; the default path is unchanged at
`blocks=4193 connect=1/1`.

### V.32bis does not fail in training

Read off the diagnostics channel, the three cases are quite different:

| configuration | state machine | result |
| --- | --- | --- |
| V.22bis | IDLE DIALING CALL_PROGRESS TRAINING PHYS PROT | 2400 |
| V.32bis, automode on | ... TRAINING ... | **2400** |
| V.32bis, automode off | IDLE DIALING CALL_PROGRESS **(stalls)** | no result code |

With automode on, V.32bis is **not failing to train -- it is falling back**, and
the 2400 is V.22bis winning the automode. That is why "force V32B" appeared to
work: `connect=1/1` with `+MRR: 2400, 2400` is not a V.32bis connection.

With automode off it **never reaches `DIAG_TRAINING` at all**, at 4800, 9600 and
14400 alike. It does not abandon either -- an earlier note said it returned to
`DIAG_IDLE`, which was `grep | tail -3` picking up the two IDLE states from the
start of the run. It **stalls**: the originator sits in `DIAG_CALL_PROGRESS`,
the answerer in `DIAG_TRAINING`, neither terminates, and no result code is ever
emitted.

Decoding `CSDIAG_CALL_SETUP_RES` through the `UD_CallSetupInfo_*` table makes
the gate exact:

```text
V.22bis  originate  UnknownSignal(4) ... -> DataAns(7) -> TRAINING -> PHYS -> PROT
V.32bis  originate  UnknownSignal(4) ... -> (nothing more)
```

**Entry to training is the originator's call-progress detector reporting
`DataAns(7)`, the data answer tone.** Under V.32bis it never leaves
`UnknownSignal(4)`.

Both ends do transmit under V.32bis, but far less. Counting blocks with non-zero
Tx content over an identical run: **V.32bis 4, V.22bis 40**. The answerer emits
a short burst and stops rather than sustaining an answer tone.

So the failure is in answer-tone generation or detection, ahead of training --
not the equaliser, the constellation, or the datapump's signal processing, and
not a level problem either: `CHAN_ATTEN_DB` at 6, 12 and 18 dB changes nothing.

That is where to look next, and it is a different subsystem from everything this
note has been chasing.

### The answer tone was inaudible, not wrong (2026-08-24)

`HSF_TXLOG=1` reports each stretch of blocks a line transmits, with its peak,
a zero-crossing frequency estimate and Goertzel energy at 2100 Hz. That settles
what the answerer is doing:

```text
originator DTMF   7 runs of 0.10 s at peak ~27600, blocks 673-1441
answerer   ANS    one run, blocks 915-1438, 4.19 s, ~2096 Hz, g2100 = 6.16
```

The answer tone is **correct** -- a clean 2100 Hz of the right duration. It was
simply never heard. **The exchange rang the callee on the caller's first digit**,
so the tone ran from 915 to 1438, entirely underneath the remaining digits, and
finished *three blocks* before the caller stopped dialling and began listening.

V.22bis survives that because its answerer runs straight from the answer tone
into its carrier and is still transmitting when the caller finally listens.
V.32's ANS is a fixed ~4.2 s and is gone.

`HSF_DIAL_QUIET_BLOCKS=200` rings only once the caller's line has been quiet for
longer than the inter-digit gap (measured at ~115 blocks). With it, V.32 clears a
gate it had never passed:

| | without gate | with gate |
| --- | --- | --- |
| originator call setup | `UnknownSignal(4)` | **`DataAns(7)`** |
| states reached | CALL_PROGRESS | **both ends `DIAG_TRAINING`** |

**The two modulations want opposite things.** V.22bis needs the callee to answer
as soon as the caller starts transmitting; with the gate on, the default path
goes from 4/4 to 0/4. So the gate is off by default and the default path is
unchanged. That conflict is real and not yet reconciled -- a correct exchange
would always wait for dialling to finish, and V.22bis's tolerance of an early
answer is incidental.

### The next gate: no V.32 training signal

Past the answer tone, **neither end transmits its V.32 training signal**. Line 0
stays at the 89 blocks of DTMF, line 1 at the 4.2 s of ANS, and both then return
to `DIAG_IDLE`. Worker rate makes no difference: the faithful jiffy timer, 100 ms
and 300 ms pacing all behave identically.

So the sequence is now: answer tone generated correctly, answer tone heard
correctly, training entered at both ends, and then nothing is sent. That is the
same "the engine produces nothing" signature this note keeps returning to, now
isolated to V.32 training entry.

### V.32 training entry: everything tried so far

With `HSF_DIAL_QUIET_BLOCKS=200` both ends reach `DIAG_TRAINING`. Neither then
transmits anything -- line 0 stays at its 89 blocks of DTMF, line 1 at its 4.2 s
of ANS -- and both return to `DIAG_IDLE`. Tone generation works (DTMF and a
clean 2100 Hz ANS) and the V.22bis modulator works, so it is specifically the
V.32 modulator that produces no output.

Tried, and none of it changes that:

| | tried | result |
| --- | --- | --- |
| worker rate | jiffy model (blob's own), 100, 300, 1000 ms | identical |
| echo path | `CHAN_ECHO_MS` 2/6/10 at 12/18/24 dB | identical |
| delay, level | `CHAN_DELAY_MS=8`, `CHAN_ATTEN_DB` 6/12/18 | identical |
| rate | V.32bis fixed 4800, 9600, 14400; plain V.32 | identical |
| automode floor | `V32B,1,4800,14400` and `9600,9600` -- excludes the V.22bis fallback | no connection, no `+MCR` |
| digital delay | monitor 2015 = -17000, -7000, 7000, and 0..5 | message persists |
| gain table | monitor 2012 = count + the real table | no change |

The echo hypothesis deserved the test -- V.32 is echo-cancelled where V.22bis is
frequency-division duplex, and the exchange gives each side only the peer's
signal -- but supplying a hybrid reflection makes no difference.

`branch exp/digital-delay` holds the 2012 and 2015 implementations. They are
faithful to the real module and they take the default path from 4/4 to 0/4, so
they are parked rather than landed -- the same pattern as the recursive locks and
the lock split.

**V.32 has still never established a connection.** Two further results narrow
where it can possibly be:

* **The engine asks the hardware for nothing different.** A differential of every
  `[hw]` call between a working V.22bis run and a failing V.32 run is identical
  apart from two extra `SetSpeakerVolume` calls, which are a consequence rather
  than a cause. Whatever V.32 needs, it is not something it asks this adapter
  for and fails to get.
* **Transmit is completely independent of what is received.** Across clean,
  8/16/32 ms delay, three echo settings and delay-plus-echo, the totals are
  bit-identical every time: `tx0=89` (the DTMF) and `tx1=522` (the ANS). A
  datapump that was failing to converge would vary with its input. One that
  never starts would not.

Also tried and ruled out since: `ModemControl(2002)` returning failure as the
genuine module does -- decoded from `hsfpcibasic2255_`, where `0x7d2 - 0x7dd`
underflows the jump-table range so the real hardware declines the call while
this adapter was reporting success -- and the OEM engine, which fails
byte-identically.

### The engine's diagnostics, and the end of the instruments

The `I_DIAG_MGR` interface is now driven correctly, after three mistakes each
found by the previous one failing:

1. **Never call its `Create`.** `OsDiagMgrOpen` *is* the callback the engine
   makes while constructing its diag block, so calling `Create` from inside it
   recursed **149531 times** before the run was killed.
2. **The block handle is a field of the system-instances structure**, not
   something the OS side creates -- `osdiag.c` calls
   `pDiagMgrInterface->Monitor(pSys->hDiagMgr, ...)`. The vendored
   `SYSTEM_INSTANCES_TAG` is `#if`-guarded and its offsets do not match this
   build, so `pftDiagMgr` is found by searching `pSys` for the interface pointer
   just handed to us and `hDiagMgr` taken from the next word. Measured at
   `pSys[13]`, not the header's 15.
3. **`CSDIAG_CTRL_CODE_TRACE_MASK` is a `Control()` code, not a `Configure()`
   one.** Passing the `CNXT_DIAG_CODES` value `0x6002` to `Configure` returned
   `COM_STATUS_FAIL` -- a valid entry point given a code from the wrong enum.

With those right, **`Monitor()` returns `COM_STATUS_SUCCESS`** and the engine can
be polled. `HSF_DIAG_POLL=1` watches `MODEM_STATE`, `CALL_SETUP_RES`,
`TERMINATION_CAUSE`, the V.8 CM/JM octets, V.34 INFO, SNR, MSE, EQM, round-trip
delay and both signal powers.

**And it closes the last avenue.** `Control(CSDIAG_CTRL_CODE_TRACE_MASK)` returns
`COM_STATUS_CODE_NOT_SUPPORTED` for every mask value tried; the header itself
calls it "A BLAM code. Keep it here for compatibility." The engine's internal
trace is compiled out of this blob. There is no deeper view to be had from
outside it.

What the poll shows for V.32: states run 1 `IDLE`, 4 `DIALING`, 6
`CALL_PROGRESS`, 9 `TRAINING` on the originator and 1, 9 on the answerer, and
then nothing changes for the rest of the run. **SNR, MSE, EQM and both signal
powers stay 0 throughout, and `TERMINATION_CAUSE` is never set.** The engine
enters training, never runs its DSP, and never decides it has failed.

## V.32 connects (2026-08-24)

`HSF_MS='V32B,1,4800,14400,4800,14400' python3 tools/exchangetest.py`:

```text
+MCR: V32B    +MRR: 14400, 14400   CONNECT 14400   VERIFIED both directions
```

and plain V.32, and the default automode:

| pinned modulation | carrier | rate | data |
| --- | --- | --- | --- |
| `V32B,1,4800,14400,...` | **V32B** | 14400 | VERIFIED both ways |
| `V32,1,4800,9600,...` | **V32** | 9600 | VERIFIED both ways |
| default automode | V34 | 33600 | VERIFIED both ways |

The 4800 floors put the fallback above V.22bis, so these are genuine V.32bis and
V.32 connections and not automode quietly dropping to 2400 -- which is the trap
every "forced V32B" result on the newer path fell into. Training takes about
20 s and repeats.

### What was actually wrong

Not the modulation, and nothing this note had been chasing. `61f42c1`, "Use GPL
ComCtrl headers in newer adapter", changed `src/hwloop.c` -- which **both**
builds compile -- in two ways for the newer engine and took the legacy path with
it:

1. **It removed the ring-detector guard.** The 2000 blob drops a ring silently
   unless `ctx->[0x34c]` is non-NULL (`mod_dev_mgr` 0x506). Delivering rings
   before that object exists is not harmless: the detector is a timed state
   machine, and events arriving before construction leave it unable to accept a
   ring afterwards.
2. **It changed the default ring quantum from 1 to 3.** That value is the sample
   count the detector accumulates, and it accepts a ring only when
   `acc*14 < elapsed_ms < acc*66`. The newer adapter raises one event per
   3-block (24 ms) cycle; the legacy exchange raises one per cycle. Tripling
   `acc` against an unchanged cadence put every ring below the floor.

The symptom was the answerer taking **686 rings without ever going off-hook**,
and a call that never got past training -- which reads exactly like a modulation
or datapump failure, and is why it was chased as one.

Both are now conditional on which vtable the engine asked for, so the two builds
no longer share a setting that only suits one of them.

### Superseded: the legacy build does not reach 33600 either, right now

`docs/running-tests.md` documents `tools/exchangetest.py` as reaching
`+MRR: 33600, 33600`, and `captures/` holds 53 recorded 33600 results from
2026-08-17/18. Run in this tree today, against a freshly built
`build/hsfuser-legacy`, it **fails**: `NO CARRIER` at both ends, no `CONNECT`,
after 180 s of training.

That matters for the V.32 question, because it means high-speed training is not
working in **either** build at the moment. The newer adapter's inability to get
past V.32 training entry is not, on this evidence, a gap between the newer
adapter and a working reference -- there is currently no working reference in
the tree to be a gap from.

It also gives a far more tractable line of attack than reverse-engineering the
newer blob: the legacy path demonstrably worked a week ago and demonstrably does
not now, so it can be bisected against its own history with a known-good
expectation, which the newer path never had.

(Note also the warning that doc carries, which is why the raw
`hsfuser exchange` invocation is not a valid control: a DTE nobody reads "fills
the master buffers and stalls the DTE, which looks exactly like a training
failure". The newer child had a version of that bug -- `out_n` only ever grew,
so after 2047 bytes it stopped draining the modem entirely -- now fixed.)

### The same ring fault on the newer path, checked without guessing at offsets

The legacy guard reads the 2000 blob's ring-detector pointer at `ctx->[0x34c]`.
That offset is known for that blob and **not** known for the newer engine, so
reusing it there would be inventing a fact. `hwloop` therefore takes a pluggable
readiness predicate: the legacy path keeps its direct check, the newer path
supplies one built on a **documented external code**.

That code is `CSDIAG_MODEM_STATE` from the diagnostics channel --
`DIAG_INITIALIZING` while the engine is still coming up, `DIAG_IDLE` once it can
be rung. No internal layout is involved.

Two cadence errors on the newer path fall straight out of the detector's
acceptance window, `acc*14 < elapsed_ms < acc*66`:

| | was | now |
| --- | --- | --- |
| ring period | 24 **blocks** = 192 ms, quantum 3 -> ratio **64** (ceiling 66) | 3 blocks = 24 ms, quantum 1 -> ratio **24** |
| burst | continuous | 2 s in every 6 s, as `pair.c` |

The first was in band only until the first jitter. The second matters because
`link.h` says the detector must see the burst **stop** before it declares a
ring -- an unbroken stream never becomes one. With the ratio unified at 24 the
per-vtable quantum is gone; one rule now serves both builds.

Measured on the ring-only path (`HSF_RING_ONLY=1` withholds the forced ANSWER so
the callee must answer on its own detector -- the path this note recorded as
never auto-answering), RING result codes reaching the DTE went:

```text
none  ->  1 (cadence fixed)  ->  10 (burst cadence as well)
```

So ring detection on the newer path was broken in the same way, and is now
working. It still does not complete the answer: the newer engine never drives
the DAA -- a full traced call makes zero `SetDAARelay` calls -- so nothing seizes
the line and the exchange never cuts through. That gap is unchanged and separate
from ring detection.

### Readiness: one mechanism, no internal state

`DIAG_IDLE` cannot serve the legacy path. The 2000-era driver **predates
DiagMgr entirely** -- no diag symbols defined or imported in any of its modules,
and no `CSDIAG` strings at all. `DevMgr_Monitor` is exported and named, but its
dispatch returns bare status codes for almost every input and the single arm
that produces output returns an unrelated field, so it is not a readiness query
either.

That left the question of whether the legacy `ctx->[0x34c]` check was needed at
all. **It is not.** Restoring it was a plausible story rather than a measured
one: `61f42c1` changed two things, and the guard was put back alongside the
quantum without being tested separately. Tested separately -- quantum correct,
no guard -- five consecutive `exchangetest.py` runs give V.34 33600 and V.32bis
14400, `VERIFIED` in both directions every time. **The regression was the ring
quantum alone.**

So readiness is now expressed once, as an optional predicate the caller
supplies:

| path | readiness source |
| --- | --- |
| newer | `CSDIAG_MODEM_STATE` -- `DIAG_INITIALIZING` vs `DIAG_IDLE`, a documented external code |
| legacy | none needed |

and neither path reaches into engine context any more.

### The ring fix does not move the newer path's V.32

Measured with everything in place -- correct cadence, correct quantum, readiness
gate, dialling gate:

| flow | result |
| --- | --- |
| forced answer, V32B pinned | `connect=0/0`; both ends reach `DIAG_TRAINING`; `tx0=89` (DTMF only), `tx1=522` (ANS only) -- identical to before the ring fix |
| ring-only answer, V32B pinned | 9 RING result codes delivered, but no `ATA`, no answer, `DIAG_TRAINING` never reached |

Neither is surprising once the two failures are separated:

* In the **forced-answer** flow the ring detector is not involved at all -- the
  harness answers directly -- and the failure is *after* training entry, which
  ring delivery cannot affect.
* In the **ring-only** flow ring detection now works (0 RINGs before the fix,
  9-10 after), but the call still cannot proceed because **the newer engine
  never drives the DAA**. A full traced call makes zero `SetDAARelay` calls, so
  the modem's own answer never seizes the line and the exchange never cuts
  through.

So the ring fix is real and is confirmed on both builds, and it is simply not
what was blocking V.32 on the newer path. The two open items there are unchanged
and independent: **nothing drives the DAA**, and **the V.32 modulator emits
nothing once training is entered**.

The strongest untried test is now structural rather than another parameter.
`exchange.c` is proven to carry V.32bis and V.34 to a connection, and it already
forks one modem process per endpoint, which is the arrangement the newer blob's
singleton state requires. Running the newer engine through *that* exchange would
separate "the engine cannot do V.32 here" from "`newer_mode.c`'s own minimal
exchange cannot carry it" -- a distinction nothing tested so far can make.

### Where to look next

The one thing that has *not* been checked is what the blob does differently on
the path it takes when the worker keeps up. The evidence says the engine reaches
a state it never reaches when starved, and then stops: in a failing split run
the `DevMgr_ActivateMsParams` reactivations that are 5.6 s apart on master come
1.46 s apart, and after the second one the engine posts no further work.

Two concrete leads, in order of cost:

1. `request_irq` in `../hsfmodem/modules/osresour.c` shows the sample path is a
   real hard interrupt handler, and `OsCriticalSectionAcquire` disables local
   interrupts around the engine's own critical sections. So on real hardware the
   sample callback **preempts** the worker, and the blob is built for that. Our
   single `engine_mutex` instead makes them mutually exclusive, which is a
   coarser contract than the blob was written against, and the more often the
   worker runs the more that difference bites. Modelling the ISR relationship
   properly -- rather than serialising both behind one lock -- is the change
   this evidence actually points at.
2. Instrument which engine entry point stops being reached. The adapter has no
   visibility inside the blob; correlating `ComCtrl_Monitor` state against the
   worker rate would say what the engine believes has failed, instead of leaving
   it to be inferred from silence.

### Measuring anything here

`make test-newer` is one sample of a coin whose bias is the thing under
investigation. The measured pass rate on `master` is **3 of 6** -- a small
enough sample that the true rate could plausibly be anywhere from about a
quarter to about three quarters, so treat it as "roughly half", not as 50%. At
that rate,
three consecutive passes -- the evidence the `AT+MS` pin was landed on -- occur
by chance about one time in eight. Use `tools/newer-runs.sh <n> <label>` and
compare rates over at least a handful of runs, with `HSF_TRACE` and
`NEWER_BLOCKS` identical in both arms.

## SIP/RTP silence before media

The SIP path does not currently stop the modem clock when RTP has not started.
In DMFRAME mode the modem child advances one 128-sample tick on its own
absolute schedule. `dmf_pull_block()` supplies zero PCM while its receive FIFO
is priming or underruns, so the blob continues to receive sample blocks even
when the d-modem/RTP side has supplied no audio frames. The new
`rx_silence` counter in the modem progress log makes this explicit.

Injecting additional zero socket frames at the SIP relay would therefore be
redundant and could change FIFO priming and latency. The next useful SIP test
is to compare `rx_silence`, modem tick progress, and the instant RTP becomes
active. If ticks stop or the FIFO never reaches its required prefill, then
null-frame injection belongs at that boundary; if ticks continue with silence,
the remaining failure is in timer ordering, control signalling, or modem
state rather than a missing audio clock.

## Current conclusion

This section predates the measurement in "The worker starvation finding" above,
which supersedes its optimism: the timer wrapper's *API* follows the GPL
contract, but the rate at which the adapter lets it run does not.

The current timer wrapper follows the observable GPL contract:

```text
create -> immediate callback -> normal interval -> callback -> normal interval
                         \-> immediate request is consumed by the callback's
                             normal rearm, not recursively replayed
```

The timer work fixed real differences in startup, clock source, synchronization,
and destruction. It did not by itself prove that every intermittent training
failure was a timer failure. Once each blob instance was moved into its own
process, the two-process integration test reached `CONNECT` at both ends and
exchanged payload in a passing run. The remaining occasional training failures
must therefore be investigated separately from the already-established timer
ordering.

## Useful diagnostics

Set `HSF_TRACE=1` to log timer creation, the first callbacks, and immediate
timeout requests. The newer integration test records complete run logs under
`build/test-results/newer-<UTC timestamp>/`:

```sh
make test-newer
make test-newer NEWER_RUNNER=gdb
```

`HSF_TIMERLAT=<ms>` reports timer callback latency, split into the scheduler
wait and the engine-lock wait, and logs every callback later than the given
threshold. `HSF_BLOCK_US` sets the exchange's real-time block period (on the
`wip/hwloop-staged-split` branch). `tools/newer-runs.sh <n> <label> [make args]`
repeats the test and reports a pass rate.

When examining a failure, compare timer callback counts and delays with the
modem's sample/IPC progress. A missing first callback, an interval that never
changes, a callback after destruction, or recursive immediate callbacks would
be evidence against the current contract. A clean timer trace with failed
training points to the blob state, monitor contract, synthetic hardware, or
sample/IPC path instead.

## Does the blob tell us what the worker interval should be?

Asked 2026-08-24. **Yes, and giving it exactly that does not work** — which is
the useful part of the answer.

Traced with `HSF_TRACE=1`, both newer engines call
`OsCreatePeriodicTimer(delay=1000)` once per modem and **never call
`OsSetPeriodicTimer` at all**. There is no schedule to discover and nothing that
later lowers the interval. (An earlier note in this file said the blob lowers it
to 20 ms then 10 ms; that is the **legacy** path and does not apply here.)

So the blob asks for 1000 ms. Honouring that literally fails in both clock
domains we can offer it:

| model | what the blob gets | OEM | full |
|-------|--------------------|-----|------|
| `HSF_TIMER_MODEL=jiffies`, `WORKER_MIN_MS=0` | exactly 1000 ms of **wall** time | 0/0 | — |
| `HSF_TIMER_CLOCK=sample`, `WORKER_MIN_MS=0` | exactly 1000 ms of **sample** time | 0/0 | 0/0 |
| paced (default) + wall-clock floor | an imposed minimum, request ignored | **500 ms works** | **1000 ms works** |

The harness runs the sample clock at a measured **2.02x** real time (2366 blocks
= 37.9 s of modem time in 18.8 s wall; the full engine gives the same ratio over
4193 blocks). Converting the floors through that ratio:

- OEM at 500 ms wall = **1010 ms of modem time** — the blob's request, near exactly.
- full at 1000 ms wall = **2020 ms of modem time** — twice its request.

That OEM's working value lands on the blob's own request is suggestive, but it
is not a theory yet: driving the timer directly off the sample clock at 1000 ms
should then be equivalent, and it gives 0/0.

**Conclusion: `HSF_WORKER_MIN_MS` is a workaround for an integration defect, not
a tuning parameter.** The blob's requested rate is known and honouring it fails,
so the floor is compensating for something else — most plausibly the
interleaving between the worker and the sample path, which is what the original
starvation finding pointed at. Fitting a per-engine constant is treating the
symptom. Do not present a swept value as a fix.

### OEM engine status

- Pacing band is engine-specific: `HSF_WORKER_MIN_MS=500` connects, while
  0/750/1000/1250/1500/2000 all give 0/0. The 1000 ms default was derived for
  the full engine and leaves OEM connecting at nothing.
- At 500 the OEM engine reaches **`CONNECT 2400`** — the same wall as the full
  engine. The licence ceiling was never what held the rate down.
- `AT+MS=V34,1,300,33600,300,33600` is accepted (`OK`) and changes nothing:
  identical rate and identical block count (2366). V.34 is not being entered
  even when explicitly requested.
- Ruled out as red herrings: `DevMgr_ActivateMsParams - DigitalDelay not
  CALCULATED (0)` is emitted by the **full** engine too, which connects, so it
  is informational.
