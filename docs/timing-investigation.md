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

When examining a failure, compare timer callback counts and delays with the
modem's sample/IPC progress. A missing first callback, an interval that never
changes, a callback after destruction, or recursive immediate callbacks would
be evidence against the current contract. A clean timer trace with failed
training points to the blob state, monitor contract, synthetic hardware, or
sample/IPC path instead.
