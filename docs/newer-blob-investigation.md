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

## The rate ceiling is a licence, not a bug (2026-08-24)

The newer blob will not exceed **14.4 kbps**, and no amount of work on this
adapter will change that. Asked directly, with `HSF_AT_EXTRA`:

```text
newer   AT+MS?   ->  +MS: V32B, 1, 75,14400, 75,14400
        AT+MS=?  ->  +MS: (B103,B212,V21,V22,V22B,V23C,V32,V32B),(0,1),(75-14400),...

legacy  AT+MS?   ->  +MS: V90, 1, 75,33600, 75,56000
        AT+MS=?  ->  +MS: (...,V32B,V34,K56,V90),(0,1),(75-33600),(75-56000),...
```

V.34 is not failing to train; it is **not offered**. The capability is present in
the object -- the string
`(B103,B212,V21,V22,V22B,V23C,V32,V32B,V34,V90,V92),(0,1),(75-48000)...` is in
`hsfengine-i386.O` -- so the advertised list is computed at run time and capped.

The cap is licensing, stated plainly by the distribution the blob came from,
`../hsfmodem/scripts/cnxtconfig.in`:

> Without one, the modem operates in FREE mode (max 14.4Kbps data only, no fax)
>
> This is the free version of the driver, limited to 14.4Kbps data only.

The key lives in NVM at `<nvmdir>/dynamic/<hwInstName>/LICENSE_KEY` -- which is
why `osnvm.c` builds its paths from `hwInstName` -- and this adapter reports
every NVM record missing, so the engine runs unlicensed.
`imported/include/configcodes.h` carries the matching `CFGMGR_LICENSE_OWNER`,
`CFGMGR_LICENSE_KEY` and `CFGMGR_LICENSE_STATUS`.

**So the 33600 that the legacy path reaches is not a target this blob can meet.**
The Olitec `HSF_V1.01.02` driver is an OEM-licensed build shipped with hardware;
this one is the free Linuxant release. Comparing their connect rates compares
two licences, not two integrations.

Two things were tested and are *not* the cause, so they need not be retried:

* **Hardware capability gates.** Monitor codes 27/28, 2015, 2017 and 2038 are
  device-id range checks in the real module. Answering them as a capable device
  leaves the advertised list unchanged.
* **Blanket NVM presence.** `HSF_NVM_OK=all` reports every record present; the
  engine then fails to initialise at all, and the list never appears. A missing
  record must select the compiled default, as the existing stub comment says.

### 2400 is a second, lower wall

The 14.4k ceiling does not explain why calls negotiate **2400**. That is a
training failure underneath it: forcing `AT+MS=V32B,0,14400,...` and
`AT+MS=V32B,1,2400,14400,...` both give `connect=0/0` with no rate report at
all. V.32bis will not train in this harness, so automode falls to V.22bis, the
most robust modulation on the list.

That is the slow-datapump problem documented in
`docs/timing-investigation.md` -- the same one that forces the RTMgr worker to
be paced at about a second, and that leaves the originator taking 4 to 40
seconds to emit its first block. Fixing it would plausibly move calls from 2400
to 14400. It cannot move them to 33600.

## Current success criterion

`./test-newer.sh --gdb` now verifies the complete local call: two separate
newer-blob child processes receive the setup commands, both report `CONNECT`,
the originating child sends `HSF-NEWER-DATA` which the answering child
receives, and the answer child returns `HSF-NEWER-REPLY` which the originator
receives. A passing run is recorded in the timestamped directory under
`build/test-results/`; the verified run on 2026-08-20 is
`newer-20260820T165842Z`.
