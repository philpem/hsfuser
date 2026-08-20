# Newer hsfmodem blob investigation

This file is the durable record for the userspace adapter in this worktree.
It is intentionally updated with observations that are useful when a test run
outlives the current chat context.

## Reproducing the current state

Build and run the newer engine:

```sh
make test-newer NEWER_RUNNER=gdb
```

The Makefile writes `build/test-results/newer-<UTC timestamp>/`, containing the
build log, run log, and a small report with the tested commit and exit status.
Use `make newer` for a compile/link check. The historical
`./test-newer.sh --gdb` and `--build-only` forms remain compatibility wrappers;
restricted environments may trap the old blob's privileged-instruction probe,
so `NEWER_RUNNER=gdb` is the preferred diagnostic mode.

## Scope and provenance

The local copy of `third_party/hsfmodem/hsfengine-i386.O` is linked into the
newer adapter.  The adapter uses the GPL-visible API declarations vendored in
`third_party/hsfmodem/include/comtypes.h` and `comctrl_ex.h`; it does not reach
into the sibling `hsfmodem` checkout at build or run time.

The GPL code documents the public `ComCtrl_Monitor` contract and its status,
FIFO, and count/free-space constants.  The lower hardware-vtable
`ModemMonitor` callback is not documented with meaningful operation names in
the GPL C source: its useful subcontracts have to be recovered from callers
and the newer blob.

## Timer and scheduling findings

The newer blob expects the GPL OS-layer semantics: a periodic timer fires
immediately when first armed, then at the requested interval; an immediate
timeout requested from inside a callback is consumed after that callback and
does not recursively re-enter the callback.  The adapter uses a relative
millisecond clock, serializes engine callbacks with modem setup and sample
ticks, and advances the synthetic hardware in 128-sample (8 ms at 16 kHz)
blocks.

## ModemMonitor findings

The newer blob calls the hardware monitor with codes 2012, 2013, 2015, and
2017 (and code 27 in a related control path).

* 2012 is a probe with an optional buffer result.  Returning success without
  filling its descriptor makes the blob copy an uninitialised length.  The
  adapter therefore reports no result for this code.
* 2013 requests the active gain-table index.  Index zero selects an invalid
  placeholder in the newer blob; index one is the first populated table and
  removes the earlier pre-answer DSP crash.
* 2015 and 2017 have output arguments, but their complete meanings are not
  established.  The current adapter reports them unavailable, matching the
  optional-result behavior used for 2012.  Code 27 is reported successful with
  a zero result, matching the old monitor's generic-success behavior.

The adapter reaches the synthetic ring path: the answer side receives RING
events, then is answered explicitly after a real ring interval because the
synthetic DAA cannot provide physical relay feedback.  With one blob per
process, both sides complete training and reach `CONNECT`; the earlier
`hsfengine3552_` table failure was an artefact of putting two singleton
instances in one address space, not a timer failure.

## Singleton and process boundary

The newer blob is not safe to instantiate twice in one process.  The earlier
diagnostic opened two `ComCtrl` handles in one address space; that produced
cross-instance state corruption and intermittent DSP/table failures.  The
original hsfuser architecture already supplies the intended solution:
`exchange.c` forks one modem process per endpoint and uses separate audio and
control `socketpair()`s.

The newer adapter now follows that contract independently of the legacy build:

* `newer-exchange` is the parent/channel process;
* each `newer-modem` child maps the DMI window, calls `HsfEngineInit`, and opens
  exactly one `ComCtrl` instance;
* `modemlink.c` carries one 128-sample, 16 kHz PCM block in each direction per
  tick, while `link.c` carries OFFHOOK/ONHOOK/RING/ANSWER and test status;
* the parent supplies dial tone, ring cadence, and connected audio by relaying
  the two child links.

This is the same process/IPC boundary used by the original source, and keeps
the newer blob's singleton state private to each modem process.

## Current success criterion

`./test-newer.sh --gdb` now verifies the complete local call: two separate
newer-blob child processes receive the setup commands, both report `CONNECT`,
the originating child sends `HSF-NEWER-DATA` which the answering child
receives, and the answer child returns `HSF-NEWER-REPLY` which the originator
receives. A passing run is recorded in the timestamped directory under
`build/test-results/`; the verified run on 2026-08-20 is
`newer-20260820T165842Z`.
