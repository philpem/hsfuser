# Newer hsfmodem blob investigation

This file is the durable record for the userspace adapter in this worktree.
It is intentionally updated with observations that are useful when a test run
outlives the current chat context.

## Reproducing the current state

Build and run the newer engine:

```sh
./test-newer.sh --gdb
```

The script writes `build/test-results/newer-<UTC timestamp>/`, containing the
build log, run log, and a small report with the tested commit and exit status.
Use `./test-newer.sh --build-only` for a compile/link check.  A direct run is
also available with `./test-newer.sh`, although restricted environments may
trap the old blob's privileged-instruction probe; `--gdb` is the preferred
diagnostic runner in that case.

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
* 2013 requests the active gain-table index.  The adapter currently reports
  index zero through the output pointer.
* 2015 and 2017 have output arguments, but their complete meanings are not
  established.  The current adapter supplies zero-filled results and reports
  success so execution can reach the DSP path.

This is enough to eliminate the malformed-copy crash, but not yet enough for a
successful call.  The current remaining failure is a null or invalid gain /
filter-table pointer in the newer DSP path.  That points to missing hardware
configuration/NVM data rather than a timer failure.

## Current success criterion

The integration test is two newer ComCtrl instances completing a synthetic
`ATDT`/`ATA` call and both reporting `CONNECT`.  Until that happens, changes
should preserve the build and the earliest failure signature in the saved test
logs.
