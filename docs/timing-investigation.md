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
