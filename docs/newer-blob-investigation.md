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

The adapter now links `third_party/hsfmodem/hsfengine-i386-oem.O`. The Full
engine and dual-build Makefile used in the historical experiments below are
available at `5090c9b`. The adapter uses the GPL-visible API declarations vendored in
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

## Datapump: what has been ruled out, and what is left (2026-08-24)

Reaching 14400 needs V.32bis to train, and it will not. The work so far has
narrowed where that can be coming from without yet fixing it.

**Ruled out: the DMA rings.** `HSF_RING_DEBUG=1` maps which blocks of each ring
hold non-zero samples against the block the transport is reading and writing. If
we read Tx at an offset the engine does not write, we would transmit stale
silence -- which is exactly what a slow datapump looks like. We do not. Before
the engine transmits the ring is uniformly empty; once it does, the whole ring
is non-zero with our cursor inside it:

```text
[hw:ring] 0 blk=8/16 tx[--------.-------] rx[++++++++R+++++++]
[hw:ring] 0 blk=8/16 tx[++++++++T+++++++] rx[--------.-------]
```

**Ruled out: the hardware vtable is misaligned.** Every slot of the 41-entry
table was checked against the real module by resolving each thunk to its C++
vtable offset. The offsets increase monotonically across all 29 populated slots
and match our ordering.

**Ruled out: dialling and dial-tone detection.** The *answerer* is just as slow
to transmit as the originator, and it never dials, so nothing about the dialler
or the dial tone can explain the delay.

**So the engine is simply producing nothing for seconds**, on both ends, and
that is upstream of modulation choice.

Two concrete things remain unimplemented and are the next place to look:

1. **The engine never drives the DAA.** A full traced call makes *zero*
   `SetDAARelay` and `GetDAARelay` calls, and only two `ModemControl code=2002`.
   Hook state is set entirely by `hwloop_force_offhook`, a harness hack. If the
   engine believes the line is still on-hook it has no reason to transmit, and a
   timeout is what eventually moves it on -- which would fit the 4-to-40 second
   spread. Code 2002 is *below* the real `ModemControl` jump table, whose base is
   0x7d3 (2003), so it falls through to a generic handler rather than the relay
   path; what actually seizes the line in this blob is not yet identified.
2. **Two added hardware operations are no-ops.** Slots 27 and 28 of the 41-entry
   table resolve to vtable+0x14 and +0x18, sitting between `Init` and the
   monitor. In the real module they are real: one chains three virtual calls
   (`[eax+0x38]`, `[eax+0xc]`, `[eax+0x98]`) when `this->[0xc]` is set, the other
   tail-calls `[edx+0x94]`. The old driver's `mod_basic2.o` has named
   `Activate__9CHardware` / `Deactivate__9CHardware` methods that were not
   exported in the old 24-slot table, which is the obvious thing these newly
   added slots are.

## What actually seizes the line: nothing does

Every vtable slot now traces, including the ones that were silent
(`HW_GetDAARelay`, `Mute`, `ConnectHandset`, `SetD3`, `Sleep`, the added slots).
The complete hardware call inventory for an entire call is about forty calls:

```text
 2 Create      2 Init          4 ModemConfigure   10 New ModemMonitor
 8 SetSpeakerVolume            2 ModemControl      2 SLOT 27   2 SLOT 13
 1 VoiceChannelsSupported      2 ConnectHandset
```

**Not one relay call.** `HSF_NO_FORCE_OFFHOOK=1` removes the harness crutch that
forces the hook state, to check whether the crutch was simply short-circuiting a
path that would otherwise work. It was not: with the force removed the engine
still makes no `SetDAARelay` call, `ATDT` still returns `OK`, and the line is
never seized. So the newer engine does not drive the DAA through the hardware
interface at all in this configuration, and the harness hook is the only thing
that makes the exchange believe a call exists.

Two loose ends fell out of the full trace:

* **`ConnectHandset` is called with pointers.** Slot 24 receives two
  pointer-shaped arguments sixteen bytes apart, not the `(int, int)` our
  prototype declares, so slot 24 is not `ConnectHandset` in the 41-entry table.
* **`ModemControl` code 2002** is *below* the real module's jump table, whose
  base is `0x7d3` (2003), so it falls through to a generic handler rather than
  any relay path.

## The rate ceiling is the object, not the wrapper

Linuxant's notice states that the OEM release "does not require any license
key". It is a different object with a different `osuniqredef` prefix, and the
adapter now builds against either:

```sh
make newer                     # full (default), cnxthsf_7800205full_
make newer NEWER_ENGINE=oem    # oem,            cnxthsf_7800206oem_
```

The OEM engine is **not capped**: `+MS: V92, 1,75,48000,75,56000`, against the
full build's unlicensed `V32B, 1,75,14400,75,14400`. So 14400 was a property of
which object was linked.

It is not the default, because it does not yet complete a call: 0 of 3,
`connect=0/0`. The worker pacing band in `docs/timing-investigation.md` was
derived against the full build and this is a different release, so it has to be
re-derived before the OEM engine can be judged.

### The OEM engine is up (2026-08-24)

Superseded: the section below concluded there was no band. There is one. The
OEM engine was never blocked on pacing.

What found it was the blob's **own diagnostics channel**. `OsDiagMgrOpen` was
stubbed to return `NULL`, with the wrong arity as well -- `osdiag.h` declares
`OsDiagMgrNotify(h, Code, dwData)` where `dwData` is a *value*, not a pointer and
length -- and the GPL implementation rejects every notification on a NULL
handle. The engine had been reporting its state all along and nothing was
listening. `HSF_DIAG=1` opens it, with names generated into
`src/newer_diagnames.h`, and `CSDIAG_MODEM_STATE` becomes a readable state
machine:

```text
full  originate  IDLE DIALING CALL_PROGRESS TRAINING PHYS PROT
      answer     IDLE TRAINING PHYS PROT
oem   originate  IDLE DIALING CALL_PROGRESS TRAINING PROT
      answer     IDLE TRAINING                            <- stuck
```

The OEM answerer never leaves `DIAG_TRAINING`, and the originator very nearly
completes. That is not what `0/3, no +MRR` had suggested, and it is the
difference between "the engine is broken" and "one phase does not finish".

**The cause is the modulation profile, not the engine.** The OEM build is
uncapped so it defaults to V.92 automode; the full build without a licence
defaults to V.32bis automode, which falls back to V.22bis and trains. Neither
V.92 nor V.32bis automode trains in this harness. Constrained to
`AT+MS=V22B,1,2400,2400,2400,2400` the OEM engine completes the whole state
machine at both ends -- `connect=1/1`, `+MRR: 2400, 2400` -- and its band is the
full engine's band:

| `HSF_WORKER_MIN_MS` | 700 | 1000 | 1300 |
| --- | --- | --- | --- |
| OEM + V22B | 4/4 (blocks 3210) | 4/4 (blocks 4193) | 0/4 |

1000 ms gives the same block count as the full engine, 4193, which is what two
engines doing the same thing should look like.

So the ceiling is unchanged and the target is unchanged: **nothing above V.22bis
trains here, for either engine.** That is the datapump, and it is now the only
thing between this harness and 14400 -- or, on the OEM engine, more.

`HSF_DIAG` defaults off because returning a live handle makes the engine do work
it currently skips and every earlier measurement was taken without it. Isolated
four ways it changes no outcome: V22B passes with and without, V.92 fails with
and without.

### Superseded: the OEM engine has no pacing band

The pacing band was re-derived for the OEM engine and there is not one. It fails
at every interval tried, and it fails *earlier* than the full build ever did:
**no `+MRR` at all**, where the full build at least reports `2400, 2400`.

| `HSF_WORKER_MIN_MS` | 600 | 700 | 800 | 900 | 1000 |
| --- | --- | --- | --- | --- | --- |
| result | 0/3 | 0/3 | 0/3 | 0/3 | 0/1 |

Constraining it to the same profile the full build defaults to,
`AT+MS=V32B,1,300,14400,300,14400`, does not help either: 0/3 at 700, 850 and
1000. So this is not the V.92 automode being too ambitious for the harness.

The retry mechanics are recognisably the same. The two `DevMgr_ActivateMsParams`
activations still bracket the failure, and their spacing is a wall-clock
threshold **rounded up to the next worker callback**:

| interval | 1st | 2nd | gap | gap / interval |
| --- | --- | --- | --- | --- |
| 600 ms | 5.401 s | 12.002 s | 6.60 s | 11.0 |
| 700 ms | 5.601 s | 12.602 s | 7.00 s | 10.0 |
| 800 ms | 6.401 s | 13.602 s | 7.20 s | 9.0 |
| 1000 ms | 7.252 s | 15.252 s | 8.00 s | 8.0 |

The multiplier falls as the interval rises while the gap grows only slowly,
which is quantisation rather than a fixed callback count -- and it means no
interval puts the second attempt both late enough to train and early enough to
beat the carrier timeout.

The adapter is not missing anything the OEM engine needs: the two objects have
**identical undefined-symbol sets** once the prefix is normalised, so the whole
OS layer requirement is the same. The OEM engine simply needs its own bring-up
before a band can exist, and pacing is not what is blocking it.

Note also that `../hsfmodem/modules/imported/hsfpcibasic2-i386.O`, the hardware
module every decode in these notes came from, ships with 7.80.02.06 -- so it is
the OEM engine's own partner module, not the full build's.

## Cross-referencing privatised symbols

`tools/symxref.py` matches functions between two objects by what the code *is*
rather than what it is called: the instruction stream with addresses, relocated
immediates and symbol names removed.

**full <-> oem works well.** 1092 of ~4733 functions match, 3 ambiguous, in
`docs/xref/hsfengine-full-to-oem.tsv`. The numbering is close to a fixed shift:

| offset | matches |
| --- | --- |
| -22 | 450 |
| -1 | 318 |
| 0 | 126 |
| -21 | 116 |

so anything learned about one build is findable in the other -- `hsfengine1072_`,
the crash site under `HSF_ENGINE_MODEL=isr`, sits in the -1 cluster.

**Reaching the old named driver this way does not.** `mod_session_ctrl` 0
matches, `mod_octopus` 0, `mod_dev_mgr` 5, `v34module` 27. A decade of compiler
difference defeats structural matching, so the bridge to real names still has to
go through referenced strings and constants -- which is how
`SignalMgrReadBufferSwitchDelay` gave up the `DigitalDelay` contract.

## Current success criterion

`./test-newer.sh --gdb` now verifies the complete local call: two separate
newer-blob child processes receive the setup commands, both report `CONNECT`,
the originating child sends `HSF-NEWER-DATA` which the answering child
receives, and the answer child returns `HSF-NEWER-REPLY` which the originator
receives. A passing run is recorded in the timestamped directory under
`build/test-results/`; the verified run on 2026-08-20 is
`newer-20260820T165842Z`.

## Why the newer engine never drives the DAA relay

Answered 2026-08-24. The finding that does not depend on any slot naming:

**Between `Init` and `CONNECT` the newer engine issues no hardware operation at
all.** The only slots it touches after initialisation are the sample path. The
legacy engine, by contrast, drives the relay at *call-setup* time
(`SetDAARelay code=0` then `code=3`, twice each per call).

The two anonymous slots the newer engine does call, 13 and 27, are **not** relay
operations: both fire immediately after `Create`/`Init` with `a1=0, a2=0`,
before either modem dials or answers. `hw_new_slot` speculatively tested
`a1 == DAA_RELAY_OFFHOOK`; that guess is wrong and the argument values disprove
it.

### The cause: the DAA and country configuration surface is entirely unanswered

The relay codes are not opaque GPIO operations. `configtypes.h` defines them as
indices into country parameters:

    typedef enum {
        DEVMGR_GPIO_RELAY_MASK,        /* the legacy code=0 */
        DEVMGR_GPIO_DEFAULT_STATE,
        DEVMGR_OFFHOOK_PHONETOLINE,
        DEVMGR_OFFHOOK_PHONEOFFLINE,   /* the legacy code=3 */
        ...
    } DEVMGR_DAA_RELAY_CODE;

and `tagCtryPrmsStruct` carries `DAA_RELAY_TYPE Relays[DEVMGR_LAST_RELAY_ENTRY]`
("Relay Control Parameters"), populated by `NVM_ReadCountry()` in the GPL
`osnvm.c`. No country data, no `Relays[]` table, nothing to program.

Tracing `NVM_Read` (142 requests per run, the same walk twice — once per modem)
shows the engine asks for, and we refuse, every DAA descriptor it looks for:

| code | name | size | our answer |
|------|------|------|------------|
| 327 | `CFGMGR_COUNTRY_NAME` | 256 | not found |
| 328 | `CFGMGR_COUNTRY_CODE_LIST` | 181 | **success, zero-filled** |
| 344 | `CFGMGR_COUNTRY_CALL_WAITING` | 1 | not found |
| 405 | `CFGMGR_OEM_DAATYPE` | 99 | not found |
| 406 | `CFGMGR_OEM_SMARTDAA_PARAMS` | 99 | not found |
| 407 | `CFGMGR_OEM_SMARTDAA_PARAMSK3` | 99 | not found |
| 408 | `CFGMGR_OEM_SMARTDAA_PARAMSHAL` | 30 | not found |
| 409 | `CFGMGR_OEM_SOFT_RING_PARAMS` | 4 | not found |

It never asks for `325 CFGMGR_COUNTRY_CODE`, `329 CFGMGR_COUNTRY_STRUCT`,
`330 CFGMGR_COUNTRY_BLIST` or `337 CFGMGR_RELAYS` at all.

Notably this is a *silent* path, not a failure one: the blob's
`"OFF HOOK FAILED"`, `"DAA Fault Signal Detected"` and `"Extension Offhook"`
strings appear in **none** of the run logs. The engine does not try to take the
line and fail — with no DAA type and no relay table it has nothing to program,
so it never tries.

The relay is evidently not load-bearing for the loopback: both newer engines
still reach `CONNECT 2400` without it. Treat this as a measure of how
incompletely the engine is initialised, not as the rate blocker.

### Refuted along the way

- **"The empty country list short-circuits the config walk."** It does not. The
  walk continues normally past 328 (next requests are 408, 400, 403, 404, 409,
  367...) and runs to 142 requests. Checked before changing anything.
- **"Monitor codes 27/28 gate hardware capability."** `HSF_HW_CAPABLE` flips
  that answer; `SetDAARelay calls: 0` either way.

### Caveat on slot naming

`NewExportFunctions` in `src/hwloop.c` names slot 17 `SetDAARelay` by analogy
with the 24-slot table. **That naming is unverified.** The newer module's
`hsfpcibasic2306_` vtable does not correlate: its slot 17 (`hsfpcibasic2168_`)
is a `this += 0x224` adjustor thunk and slot 18 dispatches on codes
`0x7e5..0x7eb`, neither of which resembles the named legacy
`SetDAARelay__15CBasic2Hardware14DAA_RELAY_CODEUl` (3 args; `this->[0x204]`,
`this->[0x164]`, constants `0x8807` and register `0x28`). The conclusion above
is stated so that it does not rest on the naming: *no* slot is called between
Init and CONNECT, whichever one the relay occupies.

## Why V.34 is never entered — and what replaces it as the blocker

Answered 2026-08-24, in two parts.

### Part 1: the originator was still dialling through the V.8 invitation

The far end answers on ring, which in this harness happens while the digits are
still going out. Captured with `HSF_WAV_DIR` (stereo, ch0=Tx ch1=Rx, 16 kHz):

| time | originator Tx | answerer Tx |
|------|---------------|-------------|
| 4.86–8.06 s | DTMF `5551234` (766/697/1336/1477 Hz) | — |
| 6.08–10.43 s | *still dialling, then silent* | **ANSam** (2100 Hz, 15.1 Hz AM, 23 phase reversals) |
| ~11.2 s | 1200 Hz | 2400 Hz |

The answerer correctly offers V.8, but the originator is busy dialling for the
first two seconds of ANSam and silent for the rest, so it never sends CM. Both
fall back to V.22bis, `CONNECT 2400`.

**Dialling a single digit fixes the V.8 exchange outright.** The originator
sends **CM** on V.21 channel 1 (977/1180 Hz, 8.32–9.98 s) and the answerer
replies with **JM** on channel 2 (1648/1867 Hz, 8.96–9.86 s). `HSF_DIAL`
controls the string; empty dials blind.

### Part 2: the V.34 datapump runs at half the stream's sample rate

V.34 is now entered and still does not train. The reason is measurable. Same
harness, same `hwloop`, same 16 kHz stream, 99 %-energy bandwidth of the
transmitted signal:

| engine | 99 % of energy below | energy above 4 kHz |
|--------|---------------------|--------------------|
| legacy | **3715 Hz** | **0.0 %** |
| newer (oem), answer | 7676 Hz | **44.9 %** |
| newer (oem), originate | 7602 Hz | 15.5 % |

The legacy engine emits a correct voiceband signal through the identical path.
The newer engine puts nearly half its energy **above 4 kHz**, which no telephone
channel carries, at almost exactly **twice** the legacy bandwidth
(3715 x 2 = 7430 = 7676).

It is specific to the datapump, not the engine as a whole: its ANSam measures
2100 Hz, its V.21 channels 977/1180 and 1648/1867 Hz, and its DTMF 770/1336 Hz
— all correct at 16 kHz. Only the V.34 phase is doubled, showing a spectrum
smeared across the whole band with peaks at 3000–3500 Hz and 6500–7000 Hz.

**CORRECTION (same day): the 8 kHz-datapump reading above is wrong.** The
doubled bandwidth is real, but it is not a rate mismatch. V.34's Phase 2 line
probe is a multitone comb at 150 Hz spacing, which is a structural test the
scaling hypothesis must pass:

| interpretation | on-comb / off-comb energy | verdict |
|---|---|---|
| as captured, **16 kHz** | **5.43** | **comb present** |
| decimated, read as 8 kHz | 1.51 | no comb |
| JM segment (anchor) | 1.28 | no comb, as expected for FSK |

The probe is a **structurally valid V.34 multitone at 16 kHz**. The datapump is
running and generating the right signal at the right rate. Decimation does not
recover structure, so the 7676/2 = 3838 = 3715 arithmetic was coincidence.

**What is actually anomalous: the comb extends to ~7.7 kHz instead of stopping
at V.34's 3750 Hz.** The engine is probing far outside the telephone band. Our
loopback passes everything unfiltered, whereas a real DAA and codec band-limit,
and the legacy 33600 figures were taken over SIP at 8 kHz A-law where nothing
above 4 kHz can survive. Why the engine probes that wide is the open question.

Ruled out as the cause:

- `ModemConfigure` — both engines send exactly the same codes (90002, 90003)
  and we no-op both identically. No hardware call of any kind is made during
  V.34 entry.
- Supplying the OEM board-parameter records the engine asks for and we report
  missing — `CFGMGR_OEM_HWDATA` (404), `OEM_DAATYPE` (405) and the
  `SMARTDAA_PARAMS` group (406-409), which populate `BOARD_PARAMS.HwData` and
  `wDAAType` and include the sample-rate capability bits `f12KhzSRSupported`
  and `Enable48KHFifo`. Every arm still gives `no-connect`. **Caveat:**
  `HSF_NVM_OK` reports a record present but **zero-filled**, which asserts
  "every capability flag false" rather than "absent"; this rules out all-zero
  HWDATA, not HWDATA as a cause.
- Band-limiting the channel to a measured telephone response
  (`CHAN_LINE=bench`, a 129-tap FIR over 300-3400 Hz) — still `connect=0/0`.

### Caveat on the legacy control

The legacy 33600 figures in `docs/path-characterisation.md` were measured over
**sip-to-sip at 8 kHz A-law**, not this loopback; legacy did not complete a call
over plain `exchange` in 3000 or 9000 blocks here. The bandwidth comparison
above is still sound — it measures the emitted signal, not whether the call
completed — but do not read it as "legacy trains V.34 on this path".

### V.34 signal forensics, and what the emitted tones actually are

From `captures/latest` (full 33 s run, `HSF_DIAL=1`, V.34 pinned), measured over
t=12–16 s while both ends sit in V.34:

| | 99 % energy below | above 4 kHz | tone spacing | span |
|---|---|---|---|---|
| answerer Tx | 7719 Hz | 53.1 % | **600 Hz** | 600 – 7800 Hz |
| originator Tx | 7605 Hz | 16.5 % | **400 Hz** | 1200 – 6000 Hz |

**V.34's Phase 2 line probe is specified as 150 Hz spacing confined to
150–3750 Hz. Neither end matches, in spacing or in extent.** So although both
signals have clear tonal structure, neither is a conforming V.34 probe. The
earlier "150 Hz comb present" reading came from a ratio test that is degenerate
when off-comb energy is near zero — the originator's ratios ran to 10^12,
which means "sparse line spectrum", not "150 Hz comb".

The two ends are also markedly asymmetric: the answerer emits three times as
much out-of-band energy as the originator, which is audible — the originator's
probe repeats steadily while the answerer sounds like hash.

**The transport is exonerated.** The answerer's Tx and the originator's Rx have
identical spectra (99 % bandwidth, above-4 kHz fraction and comb ratio all
equal to three significant figures), and likewise in the other direction. The
channel is a faithful passthrough, so the malformed signal is generated that
way by the engine, not corrupted in transit.

### Tested and rejected as the cause

| hypothesis | test | result |
|---|---|---|
| datapump at half sample rate | 150 Hz comb / decimation | disproved; and the decimation test itself was invalid (no anti-alias filter, so it folds 4–8 kHz down and destroys structure regardless) |
| missing OEM board params | `HSF_NVM_OK=404,405,406-409` | no change; caveat: reports records present but **zero-filled** |
| channel not band-limited | `CHAN_LINE=bench` (129-tap, 300–3400 Hz) | no change |
| zero round-trip delay | `CHAN_DELAY_MS=0/20/50/89` | no change at any value |
| `ModemConfigure` | compare against legacy | identical codes (90002, 90003) in both |
| worker pacing | floors 100–2000 ms | only 500 connects at all, and then only V.22bis |

The 89 ms figure was chosen because the legacy 33600 results in
`docs/path-characterisation.md` were measured on a path with 89–109 ms delay.

**Current state: V.8 completes, V.34 is entered, and the engine emits a
non-conforming wideband multitone that never converges.** The open question is
why the datapump produces tones at 400/600 Hz spacing reaching 6–7.8 kHz rather
than V.34's 150 Hz within 3750 Hz.

### What the engine thinks it is doing during V.34

Read through the diagnostics channel (`HSF_DIAG=1 HSF_DIAG_POLL=1
HSF_DIAG_TRACE=0xffffffff` — note `diag_block` is only set when
`HSF_DIAG_TRACE` is present, so the poll is silent without it):

- Both modems reach **`DIAG_TRAINING` (MODEM_STATE 9) and stay there**
  indefinitely. `TERMINATION_CAUSE` stays 0: they never fail and never time
  out, they simply transmit forever.
- `TX_SYMBOL_RATE`, `RX_SYMBOL_RATE`, `TX_CARRIER_FREQ` and `RX_CARRIER_FREQ`
  are **all 0 on both ends** throughout. The engine is transmitting without
  having selected any V.34 parameters. (These may legitimately read 0 until
  training completes, so this is corroborating rather than conclusive.)
- `CALL_SETUP_RES` on the originator reads `DataAns(7)`, so it did detect a
  data answer.

### Round-trip delay: properly tested, and a clean negative

`CHAN_DELAY_MS` applies to each direction, so 50 gives a 100 ms round trip.
Verified in the capture rather than assumed — measured during the **V.8** phase,
because the V.34 signal has an exact 40-sample period and 800 samples (50 ms) is
exactly 20 periods, so correlation on the V.34 phase cannot distinguish it from
zero delay:

    answerer TX  -> originator RX: +800 samples = 50.0 ms
    originator TX -> answerer RX: +800 samples = 50.0 ms

Still `connect=0/0` at 0, 20, 50 and 89 ms.

### The 16 kHz rate is the blob's own, not ours

`../hsfmodem/modules/imported/include/testdebug.h:1495` names the V.34 QAM
transmitter's fifth stage `V34QamTx5_InterpTo16K` — the datapump interpolates
**to** 16 kHz internally, and the receiver runs at 8 K decimating to 9.6 K.
Nothing in the GPL half, the NVM surface or ComCtrl carries a sample rate; the
driver's own `rates = {16000}` entries mirror what the blob programs. So 16 kHz
is correct and not configurable, which closes the rate question for good.

### The CFGMGR code numbering in the blob is off by one

`docs/reference/cfgmgr-codes.txt` was compiled with **our** `#ifdef` set, not
the blob's. From ~403 onward the blob's numbering is one lower. By struct
fingerprint against the request sizes:

| blob code | size | record |
|---|---|---|
| 400 | 2 | `BUFFERS_DELAY` |
| 403 | 8 | `OEM_HWDATA` (`HW_DATA` is 8 bytes) |
| 404 | 1 | `OEM_DAATYPE` (BYTE) |
| 405-407 | 99 | the three `CAESAR_PARAMS` |
| 409 | 4 | `HW_ADAPTER_TYPE` |

**The earlier "supplying OEM board params changes nothing" test is therefore
invalid** — it fed 404/405 believing they were HWDATA/DAATYPE when they are
DAATYPE and a Caesar struct.

## The real defect: one corrupted sample in every 40

Found 2026-08-24, and it supersedes the "non-conforming tone set" reading above.

### Correction: legacy DOES reach CONNECT 33600 on this loopback

`captures/20260824-212323-legacy-v34/` contains `+MCR: V34`, `+MRR: 33600, 33600`,
**`CONNECT 33600`** — over the plain `exchange` path, 3000 blocks. An earlier
note here said legacy did not complete a call over `exchange`; that was wrong,
the result was in `err.log` and only `out.log` was checked. **The harness, the
transport and the 16 kHz rate are all capable of V.34 at 33600.**

### What the originator is actually transmitting

Not a malformed tone set. It is an **exact 1200 Hz sine of amplitude ~14104 —
the correct V.34 Phase 2 Tone B — with exactly one sample in every 40 replaced
by a constant −21579.**

    2399 spikes in a 6 s window, 100.0% at phase 39 (mod 40)
    spacing exactly 40 samples for 2398 of 2399 gaps
    only 6.3% share a phase mod 128, so it is NOT a block artefact

16000/40 = 400 Hz, and that impulse train **is** the "400 Hz comb with tones to
6 kHz" reported earlier. Deglitching collapses the comb and leaves a pure
1200 Hz line. The comb was an artefact of the corruption, not a tone set.

The same spike test over the legacy capture that reached CONNECT 33600 finds
**zero** spikes. The answering OEM modem shows no spikes either — its symptom is
different, broadband noise at rms ~10168 with 52.7 % of energy above 4 kHz.

Because 128 and 40 share only a factor of 8, the glitch phase within a block
cycles with a period of 5 blocks — so whatever produces it maintains a
**continuous 40-sample counter across block boundaries**. The value is constant
and reproduces bit-identically across independent runs, which argues systematic
rather than racy.

### What this rules in and out

The blob's V.34 machinery is **not** at fault, established independently:
`freqs` (the 21-tone 150 Hz probe set), the phase-inversion flags, `ProbTone`,
the six symbol rates `2400/2743/2800/3000/3200/3429` and the carrier table are
all **byte-identical** between the old named `v34module.o` and the new blob, and
both bind 16000.0f as Fs. The old module's probe synthesis
(`InitLineProbing__6CTxV34`, `GenToneReal__8CGentone`) and the new blob's
(`hsfengine4692_`, `hsfengine5074_`) are the same code with the same immediates.

`txLine` is caller-allocated — the engine's own buffer, at a 64 KB-aligned
address well separated from the other rings — and `hwloop` only ever reads it.
So the corruption is in what the engine wrote, or in how our adapter drives the
engine, not in our copy.

**Next: find what has a 40-sample period.** The two candidates are the engine
being driven wrongly by the newer adapter (`newer_mode.c`, `newer_services.c`,
and the starved periodic worker), and a stride contract between the engine's
16 kHz output and our 128-sample pump.

## The corruption mechanism, exactly — and why it is level-marginal

Solved 2026-08-25. This supersedes the "one corrupted sample in every 40"
description above, which was right about the cadence and wrong about the shape,
the width and the cause.

### It is a 15-sample burst, not one sample

Fitting a 1200 Hz sine to the period while excluding a widening window:

| excluded | residual rms of the rest |
|---|---|
| one sample | 986.6 |
| \|i\| <= 4 | 228.7 |
| **\|i\| <= 7** | **1.26** |

So the ring carries an exact 1200 Hz sine of amplitude **13691.9** plus a
**15-sample even-symmetric burst**. Only its centre is conspicuous.

That burst is **exactly -2x a 16-tap coefficient table** in the blob —
`hsfengine1982_` at `.data+0xd1e0`:

    [0, 250, -336, -194, 754, 134, -1947, -926, 17635, -926, -1947, 134, 754, -194, -336, 250]

bound as a 16-tap filter in `CTxV34::Init` (`hsfengine4766_`) at `.text+0x91ebe`.
Tap-by-tap the measured burst divided by the table gives -1.994 ... -2.000.

### The cause is an int16 overflow at the positive crest

Deconvolving the capture through that filter recovers the pre-filter signal: a
clean **±32768** sine, i.e. full-scale Q15. Two independent routes confirm the
scale — `H(1200 Hz)` of the raw table is 13691.57 against a measured tone
amplitude of 13691.886 (0.002 %), and the implied input error is -65537 ≈ -2^16.

`INT16_MAX` is 32767, so the **positive** crest is one count out of range and
stores as `0x8000`. The negative crest at -32768 is representable, which is
exactly why one crest per period is hit and not two. The TX filter then smears
that single out-of-range sample into the 15-tap burst. Predicted centre value
`13691.57 - 2 x 17635 = -21578.4`, against -21578/-21579 observed.

### The 40-sample cadence is not a counter anywhere

Clear negative: 40 is not a buffer, frame or counter in the blob. It is three
cycles of the 1200 Hz tone at 16 kHz (16000/1200 = 40/3). Every "one in 40"
observation follows from the tone's own periodicity, so there was never an
adapter-side 40-sample counter to find.

### The real defect: the newer engine runs Tone B 10.6 dB hot

Same harness, same capture point:

| | Tone B amplitude | whole-file rms |
|---|---|---|
| legacy (reaches CONNECT 33600) | **4040.2** | 2162 |
| newer OEM | **13691.9** | 8874 |

The tone amplitude immediates are **identical** in both objects
(`0x45a1e8cd` @1200 Hz, `0x45904d48` @2400 Hz, `0x4510a4ff` @1800 Hz), so this
is downstream gain, not tone parameters. The newer engine drives Phase 2 at
0 dBFS internally.

**Therefore the defect is level-marginal, not deterministic.** The phase
increment is `0x13333333`, and `0x13333333 / 2^22 = 76.79999995`, so the crest
lands a hair *under* index 256 rather than exactly on it. Whether a given sample
rounds to 32768 or 32767 is decided by accumulated phase LSBs and by x87
rounding and precision state — which is why normalising the FPU
(`OsFloatPrefix`) can move the symptom on its own.

**Headroom at HEAD, measured (3 runs per arm, deterministic):**

| `HSF_MON_2015` | connect | rate | spikes | ring peak | headroom |
|---|---|---|---|---|---|
| **1 (default)** | **3/3** | CONNECT 2400 | **0** | 28661-28891 | **~3900** |
| 0 | 0/3 | no-connect | 2400 | 27613 | 5154 |

So in the *connecting* configuration the ring peaks near 28900 with roughly
3900 counts of headroom, not the ~1 count measured in a non-connecting
configuration. The marginality warning is therefore **not** live on the working
path -- but the mechanism is still level-dependent, so keep it in mind if TX
gain or FPU handling changes.

The A/B also confirms monitor 2015 is the lever at HEAD and deterministically
so: 3/3 connect with 0 spikes against 0/3 with 2400 spikes.

### V.34-specificity is now a measurement

The earlier `x == -21579` test could only ever fire on this tone at this phase,
so it could not have shown V.21 to be clean. A structural test — 12-tap linear
predictor, residual binned by `n mod 40` — gives a max/median ratio of **1.9
(noise)** across the V.21/V.8 region against **33.8** across the tone region.

## The exchange rang before the caller had dialled

Found 2026-08-25 by listening to `captures/latest`, not by measurement — the
audible order in `originate.wav` was dial tone, a click, the far end's ANSam,
and only then the DTMF digits.

The cause: the engine emits a **single sample of value 20000** when it goes
off-hook — an off-hook click. The exchange decided dialling had begun with
`nonzero(tx)`, which is true for one non-zero sample, so that click latched
`dialled` and started the ring cadence. The far end then answered roughly
**1.5 s before the caller sent any digits**.

    before: originator dials 4.86 s, answerer off-hook 3.33 s, ANSam 3.46 s
    after:  originator dials 4.86 s, answerer off-hook 5.89 s, ANSam 6.02 s

Fixed by requiring two consecutive *voiced* blocks (32 ms) where a voiced block
has at least `DIAL_MIN_SAMPLES` = 8 non-zero samples. A DTMF digit runs about
100 ms (six blocks), so the margin against a one-sample click is wide.

This is independent of `HSF_DIAL_QUIET_BLOCKS`, which defaults to 0 and
therefore disabled the existing `dial_done` gate entirely
(`l[i].dial_done = l[i].dialled`).

### The 2400 connect depended on the broken sequencing

Measured immediately after the off-hook-click fix: **0 of 6** runs connect
(3 with V.34 pinned, 3 on automode), where before the fix the same
configuration connected at `CONNECT 2400`.

So the 2400 result was an artefact of the far end answering ~1.5 s before the
caller dialled. With the correct order the call does not complete at all. That
is a more honest starting point, not a regression to undo: the previous number
was never a real V.22bis fallback, it depended on the answerer being already
off-hook and transmitting when the caller started.

What the modems do now, from the diagnostics: V.8 completes (`CALL_SETUP_RES
DataAns(7)` on the originator, so it correctly heard a data answer tone), both
reach `DIAG_TRAINING` (state 9), and both stall there with `TERMINATION_CAUSE`
0 -- transmitting indefinitely, neither failing nor timing out. Phil's reading
of the audio was that "both modems think they're controlling the training
process", which is consistent with both sitting in TRAINING and neither
yielding.

### The clicks are relay clicks — deliberately left in place

The single sample of value 20000 that each engine emits when it goes off-hook is
the **DAA relay click**, and it is real modem behaviour, not a defect. It stays
in the audio; only the exchange's *interpretation* of it was wrong (see above).
Anything that inspects the transmit stream for activity must tolerate it.

**Open question: what does hangup look like?** We have never characterised the
on-hook transition, so we do not know whether it produces a matching click, a
different marker, or nothing.

### Why one side reported CONNECT 2400 while the other failed

Phil's reading, and it fits the evidence better than a genuine fallback: both
modems complete V.8/V.8bis, settle on V.34, and then hang in V.34 line training.
The 2400 was most likely **one modem interpreting the other's steady tone as a
2400 bps carrier**, not a negotiated V.22bis fallback. That is consistent with
the asymmetric `connect=1/1 ... data=0/1 reply=1/0` results, with the diagnostic
showing both ends in `DIAG_TRAINING`, and with the connect disappearing entirely
once the call sequencing was corrected.

### What each side actually emits during the stall

From `captures/20260824-232400-oem-seqfix` (correct sequencing, V.34 pinned):

- **Caller**: Tone B at 1200 Hz, with **exactly one phase reversal, at t=11.39 s**
  — i.e. it does perform the spec's `11.2.2.2.2 1st B ->Bbar` transition, once,
  and then transmits steadily forever.
- **Answerer**: a multitone with components at 6600 (strongest), 3000, 2400,
  1200, 5400, 4200, 5800 and 3400 Hz. Tone A at 2400 Hz **is** present (0.68
  relative). Its dominant component at **6600 Hz is far outside the telephone
  band** and is the unexplained part.
- The answerer shows **no overflow signature** — zero isolated spikes, 12321
  counts of headroom, no `0x8000` samples — so its out-of-band content is a
  different problem from the caller's Q15 crest overflow.

## Where the two engines diverge in V.34 Phase 2

Established 2026-08-25 by comparing the *same phase* in a legacy call that
reached CONNECT 33600 against an OEM call that stalls.

ITU-T V.34 Phase 2, from the spec: the answer modem sends **Tone A (2400 Hz)**
and a phase reversal; the call modem detects it and answers with a **Tone B
(1200 Hz) phase reversal**, timed so that receiving A's reversal to emitting
B's is **40 +/- 1 ms**; it then sends Tone B for 10 ms more, **goes silent**,
and waits for a **second Tone A reversal**, from which it computes round-trip
delay as (B reversal -> second A reversal) - 40 ms. Then L1/L2 line probing.

**The caller behaves correctly.** It emits Tone B, performs one phase reversal
at 10.888 s, and then goes silent -- rms 0 at 20, 50, 100 and 300 ms after the
reversal -- which is exactly the specified "10 ms more, then silence, condition
the receiver for the second Tone A reversal". It resumes about 1 s later and
then transmits indefinitely.

**The answerer's line probe is out of band.** Same phase, same harness:

| | legacy (33600) | OEM (stalls) |
|---|---|---|
| INFO0 | multitone 1656-1875 Hz | same |
| silence | yes | yes |
| line probe | multitone n=55, peaks 750 / 2250 / 3750 Hz, **all in band** | **wideband, peaks 3000 / 6594 Hz, 46-73 % above 4 kHz** |
| after | 1797 Hz INFO, then training (n=150-190, peaks <= 3672 Hz) | never progresses |

Legacy keeps everything below ~3750 Hz, the top probe tone. The OEM answerer
puts about half its energy above 4 kHz, peaking near 6594 Hz.

**Candidate mechanism:** the probe table `hsfengine1576_` (.data+0xcd00) holds
the 21 real tones (150-3750 on a 150 Hz grid) **followed by 21 mirror entries
(4250-7850 = 8000 - f)** intended for RX-side DFT bins. A transmit path that
walks past the first 21 into the mirrors would produce exactly this out-of-band
energy. Not yet confirmed -- the observed peaks (6600, 5400, 4200) sit close to
but not exactly on the mirror values (6650, 5450, 4250), and the FFT resolution
here is 15.6 Hz, so the discrepancy is real and needs explaining.

### Retracted

"The answerer never transmits Tone A" -- measured as zero windows that are a
clean 2400 Hz tone. **The legacy pair that reached 33600 gives the same answer**
by that metric, so it does not discriminate; the "clean tone" test (<= 3
components above 25 %) is too strict for a real signal. Both reach a relative
E(2400) of 1.00 at some point.

## The answerer's line probe is generated 4x too high in frequency

Measured 2026-08-25. Testing each of the 21 ITU-T probe tones at its correct
frequency and at 4x (folding anything above 8 kHz):

    14 of 21 predicted 4x positions carry energy > 2%
    control:  3 of 21 CORRECT probe positions carry energy > 2%

Tone by tone: 150->600, 300->1200, 600->2400, 750->3000, 1050->4200,
1350->5400, 1500->6000, **1650->6600** (the strongest component in the whole
signal), 1950->7800. The apparent "600 Hz grid" is simply the 150 Hz grid
multiplied by four, and the out-of-band energy is the upper part of that
stretched comb.

**Not an interpolation image.** Tested explicitly: ratios of S(f) to S(8000-f)
range from 0.46 to 195 and the log-spectrum correlation between 250-3750 Hz and
the mirrored 4250-7750 Hz band is **0.129**. A missing anti-image filter would
give a consistent ratio; this is a straight frequency scaling with no mirror.

**Not the mirror table either.** `hsfengine4692_` (InitLineProbing) at
`.text+0xb4930` loops exactly 21 times -- `cmp esi,0x14; jle` -- and indexes
`freqs`, the 21-entry table at `.data+0x100a0`, not the 42-entry `ProbTone`
mirror table at `.data+0xcd00`. It cannot walk into the mirrors.

**And the sample rate passed in is correct.** `CTxV34::Init` (`hsfengine4766_`)
takes Fs as its third argument (`edi = [ebp+0x10]`) and stores it at
`this+0x2e3c`, which is exactly what InitLineProbing reads back and passes to
the tone generator. Both call sites push `0x467a0000` = **16000.0f**.

So: correct table, correct loop bound, correct Fs argument, and yet the emitted
tones are 4x high. The remaining candidates are the object identity of the
`this` InitLineProbing reads `+0x2e3c` from (a different or uninitialised
instance would hold a stale rate), and the sample-consumption rate of the
generated probe buffer -- generating at 4 kHz and emitting at 16 kHz multiplies
every frequency by 4 **without** producing images, which matches what is
measured.

## The V.34 Phase 2 state machine, and exactly where we are stuck

Mapped 2026-08-25 from the blob, anchored against the named twin in
`third_party/olitec/PCI_56K_V2/v34module.o`, which carries the original mangled
names as strings (`SM_CallB__6CTxV34Ps`, `received event RX_GOT_A_ABAR`).

Each modem runs a TX and an RX state machine coupled by **two** `CMsg`
mailboxes with independent index spaces: RX->TX at `CRxV34+0x5da8` /
`CTxV34+0x2df8` (this one gates TX progress), and TX->RX at `CTxV34+0x2df4` /
`CRxV34+0x5da4`. `CMsg::ReadEvent` (`hsfengine4031_`) is **destructive**.

**The answerer leads.** Phase 2 entry is unconditional on both sides, chosen by
the role flag `CTxV34+0x2e4c` (1 = originate, 0 = answer), so there is **no
deadlock at entry** -- a clear negative. After that every caller transition is
reactive:

| caller state | waits on | meaning |
|---|---|---|
| `SM_CallB` | ev0 | saw **A -> Abar** |
| `SM_CallWaitAAbar` | ev2 | saw **Abar -> A** |
| `SM_CallWaitL1L2` | ev13 | its own CProbing finished receiving L1+L2 |
| `SM_CallSecondB` | ev3 | saw 2nd **A -> Abar** |

The answerer's first move, `AnsA -> AnsABar`, is itself gated on ev5 (it heard
the caller's steady tone B). So the caller cannot advance until the answerer
emits **a clean 2400 Hz tone A held unbroken for at least 20 ms** -- the new
blob's shared tone detector `hsfengine4449_` requires **160 consecutive** hits
(counter at `CRxV34+0x6054`, reset to 0 on any miss); the old blob required
100, i.e. 12.5 ms.

**Where we are: the caller is parked in `SM_CallB`**, emitting 1200 Hz at
constant magnitude with no phase reversals, having never received even ev1 (saw
tone A). Its RX never left `CALL_ADETECT1`.

**And the answerer never emits tone A.** Measured: 2400 Hz energy IS present at
a steady 0.58 relative, but it does not vary and it is accompanied by 6600 Hz
at 0.97 -- it is the **4x image of probe tone 600 Hz**, a component of the
stretched comb, not a tone A emission. Tone A aliased to 6400 Hz is absent
(0.16). The answerer emits the L1/L2 probe continuously from the moment V.8
ends, at 4x frequency, and never emits the pure tone the caller is waiting for.

### There are no Phase 2 timeouts, and that is correct

No Phase 2 TX state has a timeout; `SM_CallB` exits only on ReadEvent(0) or
sample-block exhaustion. The single bail-out in `SM_CALL_ADETECT1` is armed only
when `config[+0x34c]==5 && config[+0x668]==1`, the **retrain** path, which is
not taken on first-time training. The generic `StandardTimeout__9CRxV34Symfii`
is referenced only from Phase 3/4 states. **So "our modems never time out" is
correct behaviour, not a missing tick** -- do not go looking for an undelivered
timer.

### The concrete lead: which CTxV34 vtable the answerer gets

There are three CTxV34-family vtables, and one of them bypasses answer-side
Phase 2 entirely:

| vptr slot | `.884` (`hsfengine5374_`, full V.34) | `.802` (`hsfengine5310_`) |
|---|---|---|
| +0xac AnsA exit | `4734_` = ReadEvent(5) | `2732_` |
| +0xdc -> AnsL1 | `4749_` | `2736_` = **"Tx_Info1"**, straight to INFO |

`.884` is installed by the CTxV34 constructors at `0x92440 / 0x92610 / 0x927e0
/ 0x929c0`; `.802` is installed at `0x5aa10 / 0x5acf0 / 0x5afd0 / 0x60c10 /
0x60d20`, the V.90 / quick-connect paths. **A CTxV34 carrying `.802` never emits
tone A or the probe.** Establishing which vtable the answerer's object receives
is the next step.

### The symmetric deadlock waiting behind this one

Once tone A works, expect `CallWaitL1L2` (silent, waiting ev13 from its own
CProbing) against `AnsL2` (**probing forever**, waiting ev7 = the caller's 2nd
tone B). `SM_AnsL2` is event-gated with no maximum length, so if the caller's
CProbing stalls anywhere between `L1Start` and `EndOfL2`, ev13 never fires, the
caller never starts its 2nd B, ev7 never fires, and the answerer probes
indefinitely -- signature: "answerer emits broadband multitone forever, caller
silent". That is worth knowing in advance.

## The probe generator is exonerated — by execution, not by reading

Established 2026-08-25 by running `hsfengine4692_` (InitLineProbing) **inside the
live answerer process under gdb**, on a synthetic object with `16000.0f` planted
at `+0x2e3c`, then reading back all 21 `CGentone` phase increments:

    tone  0  f=150.0   inc=  40265318  implied 150.000
    tone  8  f=1650.0  inc= 442918502  implied 1650.000
    tone 20  f=3750.0  inc=1006632960  implied 3750.000     (all 21 exact)

So `freqs`, the 21-iteration loop, `CGentone::Init`, `CTone::Init` and the 2^32
scale are all correct. The **sine table is correct too**: `hsfengine898_`
(`.bss+0x43d8`), 1024 entries x 8 bytes filled with step 2*pi/1024 as (cos, sin)
pairs; read live, `tbl[1] = (0.999981, 0.006136)` and `tbl[256] = (0, 1)`.

Both stated hypotheses are therefore **negative**:

- **Object identity / stale Fs.** There are **four** `CTxV34::Init` call sites,
  not two (`0x4bf11`, `0x4c09c`, and the V.90/quick-connect pair `0x5a1e3`,
  `0x5a3d7`), and **all four push `0x467a0000` = 16000.0f**. The object is the
  same one `Apply` is driven on (`modem+0xe0`). Only two writers of `+0x2e3c`
  exist, neither introducing a factor, no wide store spans the field, and no
  `4000.0f` constant reaches it.
- **Sample consumption.** Every stage emits exactly one output short per
  `GenLineProbing` call, structurally identical to the old module, with stride 1
  in the state driver. No decimation, no 4-per-sample.

### Correction to reasoning used earlier in this document

"The other tones come out right, so the tone path is fine" is **invalid**.
Runtime trace of `CTone::Init` in the answerer shows the V.8 and detector tone
generators running in an **8 kHz rate domain** and still landing correctly in a
16 kHz capture:

    f=1750.0 Fs=8000.0   f=2100.0 Fs=8000.0   f=2400.0 Fs=8000.0
    f=2225.0 Fs=8000.0   f=1200.0 Fs=8000.0   f=980.0  Fs=16000.0

The rate domains are separate, so a correct ANSam is **no alibi** for the V.34
transmit path.

### Two secondary defects

1. **The answer-side entry into L1 does not reset the state sample counter.**
   The call-side transition `hsfengine4742_` @ `0x93c90` clears `[ebx+0xa50]`
   right after `InitLineProbing`, matching old `SM_Call_Trans_ExitToL1`. The
   answer-side transition `hsfengine4749_` @ `0x94680` **does not**, whereas the
   old `SM_AnsSecondA__6CTxV34Ps` does (`mov [esi+0x4668],0` @ `0x1fa4d`). If
   `[+0xa50]` already exceeds `0x9ff` on entry, `SM_AnsL1` emits a single sample
   and falls straight through to L2. The capture supports this: L1 carries a
   1.9953 (+6 dB) scale, yet the probe onset shows **no 6 dB step at all** --
   the level is uniform from the first sample.
2. **The vtable table earlier in this document is wrong about `.802`.**
   `hsfengine2736_` (`0x5f960`) is *not* "straight to Tx_Info1" -- it tail-jumps
   to `hsfengine4749_` (AnsL1) when `[[this+0x3420]+0x9c] == 0`, and only goes to
   INFO otherwise.

### The 4x grid is reproducible at HEAD

On-grid versus off-grid median energy ratio (the `v34probe.py` method, which
does not suffer the degenerate-threshold problem):

| capture | 150 Hz grid | 600 Hz grid (4x) | verdict |
|---|---|---|---|
| HEAD | 1.63 | **7.56** | 4x grid |
| earlier seqfix capture | 1.63 | 7.56 | identical, deterministic |
| legacy (reached 33600) | **1.09** | 0.60 | correct grid |

### The reported sample count does not drive the probe frequency either

`HSF_SAMPLES_N_MUL` scales the count handed to the engine's samples callback
without changing how many samples actually move. On-grid/off-grid medians:

| MUL | 150 Hz grid | 600 Hz grid (4x) |
|---|---|---|
| 1 (baseline) | 1.52 | **6.85** |
| 0.25 | 1.11 | 0.93 |
| 0.5 | 1.03 | 0.95 |
| 2 | 0.93 | 0.91 |

If `n` drove the tone phase advance, `MUL=0.25` would have moved the comb onto
the correct 150 Hz grid. It does not: every non-unity value simply destroys the
comb (both ratios ~1, no structure). **Negative.**

### Status of the 4x defect

Confirmed, deterministic, reproducible at HEAD, and specific to the newer blob
(legacy on the same harness is on the correct grid). Eliminated so far: the
`freqs` table, the 21-iteration loop bound, the `ProbTone` mirror table,
`CGentone`/`CTone::Init` and the 2^32 scale, the sine table, the `Fs` argument
at all four call sites, object identity, per-call sample emission, and the
reported sample count.

Still unexplained. The most promising remaining threads are the two secondary
defects above -- particularly the answer-side L1 counter that is never reset,
which would make `SM_AnsL1` fall through to `SM_AnsL2` after a single sample and
leave the answerer probing indefinitely, which is exactly the observed
behaviour.

## Chasing the L1 counter: the asymmetry is real, its consequence is not established

Verified 2026-08-25 directly in the disassembly. Both transitions call
`hsfengine4717_` (GotoState) then `hsfengine4692_` (InitLineProbing), and write
the destination state name -- `'CallL1'` at `.rodata.str1.1+0x298e`, `'AnsL1'`
at `+0x29f1`. The difference is one instruction:

    CALL side, hsfengine4742_ @ 0x93c90:
        93cb4:  call  <InitLineProbing>
        93cb9:  mov   DWORD PTR [ebx+0xa50],0x0     <-- resets the counter

    ANSWER side, hsfengine4749_ @ 0x94680:
        9469b:  call  <GotoState>
        946aa:  jmp   <InitLineProbing>             <-- tail-call, no reset

`SM_AnsL1` (`hsfengine4775_` @ `0x946b0`) then emits one sample per iteration,
increments `[+0xa50]`, and leaves when it exceeds `0x9ff` -- 2560 samples =
160 ms at 16 kHz, the spec's L1 duration -- with **no reset on entry**.

**But the counter is shared, and other states reset it.** `[+0xa50]` is written
in nine places in the CTxV34 range, including `hsfengine4729_` (SM_TxSyncCount,
the Phase 2 entry state) which both increments it and clears it at `0x932e3`,
and `AnsThirdA` uses the same counter with a limit of 799. So the missing reset
shortens L1 by whatever the previous state left behind; it only collapses L1 to
a single sample if that value already exceeds 2559.

**The evidence offered for the collapse does not discriminate.** L1 carries a
+6 dB scale (`ds:0x6a8` = 1.9953), so a full L1 should show 160 ms about 6 dB
above the level that follows. Measured at probe onset:

| | first 160 ms vs later |
|---|---|
| OEM (stalls) | -0.27 dB |
| legacy 47360 (**reached CONNECT 33600**) | -0.00 dB |
| legacy 47361 (**reached CONNECT 33600**) | +0.79 dB |

**No capture shows the step, including the two that trained successfully.** So
the absence of a +6 dB step says nothing about whether L1 ran, and the
fall-through inference from it is withdrawn.

The asymmetry against the old module is still a real divergence worth keeping on
file -- old `SM_AnsSecondA__6CTxV34Ps` does clear its equivalent counter
(`mov [esi+0x4668],0` @ `0x1fa4d`) -- but it is not established as the cause of
anything we observe, and it does not explain the 4x frequency error at all.

# IDENTIFIED: why the OEM engine cannot exceed 2400

Established 2026-08-25 by instrumenting the blob's own state machine at runtime.

## The instrumentation that settled it

`GotoState` (`hsfengine4717_` @ `.text+0x90a40`) stores the state index at
`this+0xa14` and then **tail-calls `OsStrnCpy(this+0xa18, "<StateName>", 50)`**
-- and `OsStrnCpy` is *our* function. So every V.34 state transition announces
itself through the adapter. `HSF_STATE_TRACE=1` logs them, giving a complete
runtime trace of a state machine that is otherwise invisible from outside.

    ANSWER:    TxSyncCount -> ANS_BDETECT1 -> Tx_Info0 -> AnsA -> ANS_WAIT1
               -> ANS_BDETECT1 -> Tx_Info0 -> ANS_WAIT1 -> ANS_BDETECT1 -> ...
               (cycles ANS_WAIT1 <-> ANS_BDETECT1 indefinitely)
    ORIGINATE: TxSyncCount -> CALL_ADETECT1 -> Tx_Info0 -> CallB   (and stays)

**The answerer never detects the caller's Tone B.** It enters `AnsA` once, fails
to confirm tone B, restarts Phase 2 back to `Tx_Info0`, and then cycles its
receiver forever.

## The causal chain

1. The newer engine drives V.34 Phase 2 **Tone B at ~12300-13700 amplitude**
   against the legacy engine's **4040** -- 10.6 dB hotter -- which puts the
   pre-filter signal at full-scale Q15.
2. The **positive crest overflows int16**: it wants +32768, `INT16_MAX` is
   32767, so it stores as `0x8000`. The negative crest at -32768 is
   representable, so exactly one crest per period is hit.
3. The 16-tap TX filter `hsfengine1982_` (`.data+0xd1e0`) smears that single bad
   sample into a **15-sample even-symmetric burst** of -2x the filter taps.
4. 1200 Hz at 16 kHz repeats every **40 samples**, so this recurs every 40
   samples. Measured: 7.50 % of samples corrupted, **longest clean run 35
   samples**.
5. The far end's tone detector `hsfengine4449_` requires **160 consecutive hits
   and resets to zero on any miss** (counter at `CRxV34+0x6054`). 35 < 160, so
   **it can never confirm the tone**.
6. The answerer therefore never leaves `AnsA`, restarts Phase 2, and cycles
   `ANS_BDETECT1 <-> ANS_WAIT1`. The caller stays parked in `SM_CallB` emitting
   Tone B forever.
7. **No Phase 2 state has a timeout**, so neither side ever gives up:
   `TERMINATION_CAUSE` stays 0 and both transmit indefinitely.

The 2400 bps connects seen earlier were one modem mistaking the other's steady
tone for a carrier, and they disappeared once the call sequencing was corrected.

## Why the "4x probe" reading was wrong

The answerer's transmission is **aperiodic** -- 0.01 % of samples identical at
lag 80 and 0.04 % at lag 320, against legacy's **87 % identical at lag 320**,
which is the 150 Hz grid period. A 600 Hz-grid comb would be exactly periodic at
lag 80; this is not. The on-grid/off-grid ratio that suggested a 4x comb was an
artefact of a structured-but-aperiodic spectrum. What the answerer actually
emits is repeated **INFO0**, because that is the state it keeps restarting into.

## The fix direction

The defect is **transmit level**, not tone generation: the generator, tables,
Fs, sine table and per-call emission are all verified correct, and the tone
amplitude immediates are byte-identical between the old and new objects. The
difference is downstream gain, and the engine is running Phase 2 at 0 dBFS with
no headroom for the crest.

Worth pursuing: `tagCtryPrmsStruct` carries `CntryTxlevelStructure Txlevel`, and
we report **all** country data missing (see the DAA relay section above). An
engine with no country transmit level may default to full scale. That would tie
this defect to the same unanswered configuration surface as the DAA relay.

## Pulling the transmit-level thread

### The designed level, from the blob

`CTxV34::Init` (`hsfengine4766_`) branches on the role flag at `this+0x2e4c`
(`cmp ...,0x1; je 0x91f24`) and initialises the Phase 2 gentones:

| role | offset | frequency | amplitude |
|---|---|---|---|
| **originate** (`0x91f30`) | `+0x2e04` | **1200.0 Hz (Tone B)** | **5181.1** |
| answer (`0x91d64`) | `+0x2e04` | 2400.0 Hz (Tone A) | 4617.7 |
| answer (`0x91d82`) | `+0x2e1c` | 1800.0 Hz | 2314.3 |

The shared emitter `hsfengine4731_` reads the same role flag: **originate emits
`+0x2e04` alone; answer emits `+0x2e04` plus `+0x2e1c` summed** (`faddp`).
`SM_CallB` then stores the generator's return **directly as an integer** --
`mov WORD [esi+edx*2],ax`, no float multiply -- unlike `SM_AnsL1`, which applies
`fmul ds:0x6a8` (1.9953) first. **So Tone B gets no scaling from the state
machine.**

**Designed 5181.1; measured 12322-13692.** About 2.6x too hot, and enough to put
the pre-filter signal at full-scale Q15 where the crest overflows.

### Three levers tested, all negative

- **Country transmit level.** `CFGMGR_TXLEVELS` (code 336) carries the 13-byte
  `CntryTxlevelStructure` (Tx data/fax/voice min-max-default, `TxLvlAdj`). **The
  engine never requests it** -- there is no 13-byte record anywhere in the
  request list -- so the unanswered country surface is *not* how transmit level
  reaches this engine. That disconnects this defect from the DAA-relay finding.
- **S91**, the conventional PSTN transmit-level register: `ATS91?` returns
  **ERROR**. Not supported by this engine.
- **Monitor code 2013**, which our own adapter comments describe as the
  gain-table index and an admitted guess. Swept 0..4 via `HSF_GAIN_IDX`:
  **bit-identical results at every value** (amplitude 12322.6, 7.50 % corrupted,
  longest clean run 35). It does not drive the transmit level.

The Conexant HxF manual documents transmit level only as a *diagnostic* field
("Transmit signal power level, in -dBm (e.g., 0-17)"), and
`CSDIAG_TX_SIGNAL_POWER` reads 0 throughout the stall because those fields only
populate after training completes.

So the 2.6x is real, measured against the blob's own design constant, and not
reachable through any configuration surface found so far.

# THE MECHANISM: an over-large transmit gain in the TX state driver

Found 2026-08-25. This is the specific instruction and field.

## The gain, and where it is applied

The V.34 TX state driver `hsfengine4699_` (`.text+0x90950`) runs the current
state -- which writes raw samples into the output buffer -- and then **rescales
every sample it just wrote**:

    9096d:  call  DWORD PTR [eax+0xc]      ; run TX state, writes samples
    90980:  fild  WORD PTR [edi+ebx*2]     ; reload sample
    90983:  fmul  DWORD PTR [esi+0x2e34]   ; * TRANSMIT GAIN
    9098f:  call  <float -> int>
    90997:  mov   WORD PTR [edi+ebx*2],ax  ; store back
    9099b:  inc   ebx                      ; ... for every sample

So `CTxV34+0x2e34` is a blanket transmit gain over everything Phase 2 and Phase 3
emit -- tones, probes and INFO alike.

## Where the gain comes from

`CTxV34::Init` sources it from a second object:

    91d17:  mov  eax,[esi+0x8b8]
    91d20:  mov  eax,[eax+0xb4]
    91d26:  mov  [esi+0x2e34],eax     ; gain = *(*(this+0x8b8) + 0xb4)

## The measurement

Everything upstream is verified correct, so the gain can be read off the wire.
The caller's Tone B is designed at **5181.1** (`CTxV34::Init` pushes
`0x45a1e8cd` with `0x44960000` = 1200.0 Hz at `.text+0x91f30`), `CGentone::Init`
stores that amplitude **unchanged** at `CGentone+0x14` (`mov [ebx+0x14],eax`),
`GenToneReal` multiplies by exactly that field (`fmul [ebx+0x14]`) after a
correctly-scaled Taylor interpolation (`0x30c90fdb` = 1.4629e-9 = 2*pi/2^32,
verified), and `SM_CallB` stores the result with no scaling of its own.

| | emitted Tone B | designed | implied gain |
|---|---|---|---|
| **OEM** | ~14050 | 5181.1 | **2.712** |
| **legacy (reaches CONNECT 33600)** | ~4040 | 5181.1 | **0.780** |

**The OEM build's transmit gain is 3.48x the legacy build's**, and it is the
only stage between a verified-correct generator and the wire.

## The complete chain

1. Transmit gain `CTxV34+0x2e34` is **2.712** where legacy uses **0.780**.
2. `hsfengine4699_` applies it to every emitted sample, driving Tone B from its
   designed 5181 to ~14050 and putting the pre-filter signal at full-scale Q15.
3. The positive crest overflows int16 -- wants +32768, `INT16_MAX` is 32767 --
   and stores as `0x8000`. The negative crest at -32768 is representable, so
   exactly one crest per period is hit.
4. The 16-tap TX filter `hsfengine1982_` (`.data+0xd1e0`) smears that single bad
   sample into a **15-sample burst** of -2x its taps.
5. 1200 Hz at 16 kHz repeats every **40 samples**, so this recurs every 40:
   measured **7.50 % of samples corrupted, longest clean run 35**.
6. The far end's tone detector `hsfengine4449_` needs **160 consecutive hits and
   resets on any miss**. 35 < 160, so **Tone B can never be confirmed**.
7. The answerer never leaves `AnsA`, restarts Phase 2, and cycles
   `ANS_BDETECT1 <-> ANS_WAIT1`; the caller stays in `SM_CallB` forever.
8. **No Phase 2 state has a timeout**, so `TERMINATION_CAUSE` stays 0 and both
   modems transmit indefinitely. V.34 can never train, and the only "connects"
   ever seen were a steady tone mistaken for a 2400 bps carrier.

## What is left to fix it

Identify what populates `*(CTxV34+0x8b8) + 0xb4`. It is not the country
transmit level (`CFGMGR_TXLEVELS`, never requested), not S91 (`ERROR`), and not
monitor code 2013 (`HSF_GAIN_IDX` swept 0..4, bit-identical output).

## What populates the gain field — and why it is NOT the defect

Read at runtime 2026-08-25, without a debugger. `GotoState` passes
`d = this+0xa18` to `OsStrnCpy`, which is our function, so the `CTxV34` base is
`d - 0xa18` and every field can be read from the adapter as the state machine
runs. `HSF_STATE_TRACE=1` now prints the transmit gain, the active gentone and
the role flag at each transition:

    role=originate CallB  txgain=3.1623 tone=1200.0Hz amp=5181.1 product=16384.1 roleflag=1
    role=answer    AnsA   txgain=3.1623 tone=2400.0Hz amp=4617.7 product=14602.3 roleflag=0

**The gain is 3.1623 = sqrt(10) = +10.00 dB exactly**, identical on both modems,
present from the first Phase 2 state and constant thereafter. It is zero before
Phase 2 and is populated when Phase 2 begins.

**It is sourced from a constructor argument.** `CTxV34::Init` reads it as
`*(*(this+0x8b8) + 0xb4)` (`.text+0x91d17`), and `this+0x8b8` is written in
exactly two places -- `hsfengine4792_+0x1c9` and `hsfengine4794_+0x1c9`, the
CTxV34 constructors -- both as `mov eax,[ebp+0x30]; mov [esi+0x8b8],eax`, i.e.
straight from the 11th constructor argument. So the gain lives in a
shared parameters object handed to CTxV34 at construction, not in anything the
adapter answers. The setters for that field (`hsfengine918_/920_/921_`, all
`mov [edx+0xb4],eax` differing only in `+0xb0`) have a single reachable caller
in `hsfengine966_`, and no float near 2.7 or 0.78 exists anywhere in `.data` or
`.rodata` in either blob, so the value is computed rather than compiled in.

### Correction: the gain is correct, and the earlier "2.712 vs 0.780" was wrong

**`5181.1 x 3.1623 = 16384.1 = 2^14` exactly -- precisely half full scale.** The
tone amplitude constant is evidently chosen so that the +10 dB gain lands on
half scale with 6 dB of headroom. The gain is by design, not a misconfiguration,
and the "implied gain 2.712 against legacy's 0.780" figure recorded above was
inferred from an emitted amplitude rather than read, and is **withdrawn**.

The measured emission is consistent with the design: the 16-tap TX filter
`hsfengine1982_` has a peak gain of 26717/32768 = 0.815, so 16384 x 0.815 =
13355 against the ~13692 measured. Nothing in this path is 2.6x hot.

**So the open question narrows sharply.** The design puts Tone B at 16384, but
deconvolving the captured burst through the TX filter recovers a pre-filter
signal of **+/-32768** -- exactly **2x** the design. Something doubles the
signal between the state driver's scale loop and the filter. That doubling, not
the gain, is what removes the headroom and overflows the crest.

## Confirmed by experiment: the transmit level is the mechanism

`HSF_TXGAIN_SCALE` multiplies the transmit gain in place, using the same
`OsStrnCpy` handle on the `CTxV34` object. Measured on the caller's Tone B:

| scale | Tone B amp | peak sample | corrupted | longest clean run |
|---|---|---|---|---|
| 1.0 (as shipped) | 12322.6 | **21578** | **7.50 %** | **35** |
| **0.5** | 3423.0 | 3424 | **0.00 %** | **64000** (whole window) |
| 0.25 | 855.6 | 856 | 0.00 % | 64000 |

**Halving the transmit gain removes the corruption entirely** -- not reduces it,
eliminates it -- which confirms the overflow is a level problem and that the
headroom really is exhausted at the shipped gain.

(The amplitude figures at scale 1.0 are inflated by the bursts themselves: a
least-squares sine fit is pulled by the corruption, so 12322.6 is not a clean
measurement of the underlying tone.)

Note the float-to-int conversion in this path **does not saturate**:
`hsfengine2509_` does `fistp QWORD` and the caller takes the low 16 bits
(`mov WORD PTR [edi+ebx*2],ax`), so a value above 32767 **wraps** rather than
clipping. That is why a marginal overshoot produces a full-amplitude negative
spike instead of a flattened peak.

The state driver itself is clean: `ebx` is reset to the current output index at
the top of each outer iteration (`0x90965`), so only newly written samples are
scaled and there is no double-application of the gain.

## The doubling, and the off-by-one at full scale

Confirmed by the gain-scaling experiment plus the state traces.

The design puts Tone B at `amp x gain = 5181.1 x 3.1623 = 16384` -- exactly
2^14, half scale. The signal is then **doubled** somewhere downstream, giving
**32768 -- exactly one count above `INT16_MAX`**. Because the float-to-int
conversion on this path does **not saturate** (`hsfengine2509_` does
`fistp QWORD`, caller takes the low 16 bits), 32768 wraps to **-32768**, and the
16-tap TX filter smears that single wrapped sample into the 15-sample burst.

The arithmetic is confirmed by which scales work:

| scale | product | doubled | result |
|---|---|---|---|
| 1.0 (shipped) | 16384 | **32768** | **overflows by exactly 1** |
| 0.9 | 14746 | 29492 | clean |
| 0.5 | 8192 | 16384 | clean, but too quiet to detect |

So the transmit path targets **exactly full scale** and lands one count over.

### The handshake progresses once the overflow is gone

State traces with the gain scaled to 0.9 -- both sides advance far beyond the
shipped behaviour:

    ANSWER    (shipped): AnsA -> ANS_WAIT1 -> ANS_BDETECT1 -> Tx_Info0 -> restart
    ANSWER    (0.9x):    AnsA -> ANS_WAIT1 -> AnsABar -> ANS_WAIT2 -> ANS_B_BBARDETECT1
    ORIGINATE (0.9x):    CallB -> CALL_A_AbarDetect1 -> CALL_WAIT1 -> CallBCount40
                          -> CallBBAR -> CallWaitAAbar -> CALL_Abar_ADetect1

The caller now detects **A -> Abar**, counts the specified 40 ms, emits
**B -> Bbar**, and waits for **Abar -> A** -- the exact ITU-T V.34 section
11.2.2.2 sequence, which never happened at the shipped level. The answerer
correspondingly reaches `AnsABar` and waits on the caller's B reversal.

At 0.5x the caller stalls after five states: the tone is clean but too quiet for
the far end's detector. **The usable window is narrow and sits just below the
shipped level**, which is consistent with a design that intends to run at full
scale and is defeated by a one-count overshoot.

### Correction: the gain-scaling experiment was confounded

`HSF_TXGAIN_SCALE` **multiplied** the gain at every state transition, so it
compounded across transitions rather than applying once. The consequences are
visible in a robust fit (iteratively rejecting the corrupted samples) of the
caller's Tone B:

| scale | robust amp | clean samples | ratio to prediction |
|---|---|---|---|
| 1.0 | 13872.6 | 92.5 % | 2.03 |
| 0.9 | **13872.6** | **92.5 %** | 2.25 |
| 0.5 | 3423.0 | 100 % | 1.00 |
| 0.25 | 855.6 | 100 % | 0.50 |

Scale 0.9 gives **byte-identical** output to 1.0, and 0.5 to 0.25 is a factor of
four rather than two. Neither is consistent with a single linear scaling, so the
earlier conclusions drawn from it -- "halving the gain eliminates the
corruption" and "the handshake progresses at 0.9" -- **are not safely
attributable to the transmit level** and are withdrawn pending a clean
measurement. The variable has been replaced with `HSF_TXGAIN`, which sets an
absolute value.

What does survive from that experiment, because it does not depend on the
scaling being linear: at some reduced level the corruption disappears entirely
(100 % clean samples at both 0.5 and 0.25) and the state machines progress
further than they ever do as shipped. The level is still implicated; the
quantitative relationship is not yet established.

### The gain field is not the lever, but the doubling is quantified

`HSF_TXGAIN` sets `CTxV34+0x2e34` absolutely, and the write **persists** --
readback confirms the new value, and the following transition reads it back
unchanged:

    [hsf-new:gain] role=originate wrote 1.5000 readback 1.5000 (was 3.1623)
    [hsf-new:gain] role=originate wrote 1.5000 readback 1.5000 (was 1.5000)

Yet the emitted Tone B is **byte-identical** at 3.1623, 2.5, 2.0 and 1.5
(amplitude 13872.6, peak 21578, 92.5 % clean). **So `+0x2e34` is not the gain
that reaches the emitted tone**, and the earlier identification of it as "the
transmit gain" is withdrawn -- as is the `HSF_TXGAIN`/`HSF_TXGAIN_SCALE` lever,
which is inert.

The arithmetic nevertheless pins the doubling:

    emitted Tone B (robust fit)  = 13872.6
    16-tap filter gain @ 1200 Hz = 0.4178
    => pre-filter signal         = 33203      (INT16_MAX = 32767)
    designed tone amplitude      = 5181.1
    => effective gain            = 6.4085
    gain field CTxV34+0x2e34     = 3.1623 = sqrt(10)
    ratio                        = 2.03

The signal reaching the int16 conversion is **~33203, just over full scale**,
and the effective gain is **almost exactly twice** the sqrt(10) in the gain
field. So the doubling is real and measured -- but it is applied somewhere other
than the `fmul [esi+0x2e34]` in `hsfengine4699_`, since overwriting that field
changes nothing.

## The CTxV34 tone path is eliminated as the source of the level

Two independent in-place writes, both verified to persist, both with **zero**
effect on the emitted signal:

| lever | field | values tried | emitted Tone B |
|---|---|---|---|
| `HSF_TXGAIN` | `CTxV34+0x2e34` (the `fmul` in `hsfengine4699_`) | 3.1623, 2.5, 2.0, 1.5 | 13872.6 every time |
| `HSF_TONE_AMP` | `CGentone+0x14` = `CTxV34+0x2e18` (the `fmul [ebx+0x14]` in `GenToneReal`) | 5181.1, 2590.5, 1295.3 | 13872.6 every time |

Peak 21578 and 92.5 % clean samples in **all seven runs**, byte-identical.

The object is definitely the right one: `GotoState` passes `d = this+0xa18`
(`.text+0x90a64: add ecx,0xa18`), and reading back through that base gives
exactly the expected layout -- `+0x2e34` = 3.1623, `+0x2e04+0x4` decodes to
1200.0 Hz, `+0x2e18` = 5181.1, `+0x2e4c` = the role flag. The writes read back
correctly and survive to the following transition.

**So the emitted 1200 Hz tone is not produced through the CTxV34 gentone path
at all**, and neither the gentone amplitude nor the `hsfengine4699_` gain is the
"excessive transmit gain". The whole chain
`GenToneReal -> SM_CallB -> hsfengine4699_ scale loop` is eliminated as the
source of the level, and with it the arithmetic built on it -- the "designed
5181.1", the "amp x gain = 16384 = 2^14", and the "effective gain 6.4 = 2 x
sqrt(10)" -- which described a path the signal does not take.

### What is still solid

The *symptom* is unchanged and independently measured: the caller emits a clean
1200 Hz tone of amplitude ~13872.6 carrying a 15-sample burst every 40 samples,
7.5 % of samples corrupted, longest clean run 35 against a far-end detector that
needs 160 consecutive. That is what stops V.34, and it does not depend on any of
the withdrawn arithmetic.

### Where to look next

Since the state machine announces `CallB` while the audio does not respond to
`CallB`'s generator, the next step is to find what else writes the transmit
buffer -- a second CTxV34-family instance (`hsfengine4791_` @ `0x8f720` is a
field-by-field clone, so a template/working-copy split is plausible), or a
separate emission path that bypasses the Phase 2 state generators entirely.

## THE CAUSE: the transmit gain is +10 dB where it should be -10 dB

Established 2026-08-25, and proved causal by pass rate rather than a single run.

### The gain field is the lever -- deterministically

An earlier entry withdrew this on the strength of audio measurements that could
not distinguish the two outcomes. That withdrawal was wrong. Counting how deep
the answerer's state machine gets, four runs per arm:

| `HSF_TXGAIN` | reached `AnsL1` |
|---|---|
| default (3.1623) | **0 / 4** |
| 1.5 | **4 / 4** |

Deterministic in both directions. The audio comparison failed because the
captures are **bimodal** -- seven runs produced only two distinct files, and the
steady-state windows sampled at t=13-17 s are identical in both modes -- so
identical rms/peak figures did not mean identical runs.

At 1.5 the answerer completes the whole Phase 2 sequence, states never reached
as shipped:

    AnsABarCount40 -> AnsSecondA -> AnsL1 -> AnsL2 -> ANS_BDETECT2
    -> ANS_WAIT4 -> AnsThirdA -> AnsSecondABar -> AnsWaitPR -> ANS_WAIT5

### Why the value is wrong

The gain is **3.1622777 = sqrt(10) = 10^(+10/20)**, i.e. **+10 dB**. The
constant `0x404a62c2` appears as an immediate six times in the blob, alongside
`0x40c00000` (6.0) and `0x41400000` (12.0) -- plainly dB values feeding a
dB-to-linear conversion.

A modem transmit level is conventionally expressed in **-dBm**. The correct
linear gain for a 10 dB level is `10^(-10/20) = 0.31623`, and
`0x3ea1e89b` is that value. **The engine is applying +10 dB where -10 dB is
intended: a sign inversion on the level, a factor of 10 (20 dB) too hot.**

That is what puts the signal past full scale, and because the float-to-int
conversion on this path does not saturate (`hsfengine2509_` does `fistp QWORD`
and the caller keeps the low 16 bits), the crest **wraps** instead of clipping,
producing the 15-sample burst every 40 samples that defeats the far end's
160-consecutive-sample tone detector.

### The chain, end to end

1. Transmit gain = `sqrt(10)` (+10 dB) instead of `1/sqrt(10)` (-10 dB).
2. The V.34 Phase 2 tone therefore exceeds full scale.
3. The non-saturating conversion wraps the positive crest to `0x8000`.
4. The 16-tap TX filter smears it into a 15-sample burst.
5. 1200 Hz at 16 kHz repeats every 40 samples, so the burst recurs every 40:
   7.5 % of samples corrupted, longest clean run **35**.
6. The far end's detector needs **160 consecutive** clean samples and resets on
   any miss, so Tone B is never confirmed.
7. The answerer never leaves `AnsA`, restarts Phase 2 and cycles; the caller
   stays in `SM_CallB`. With no Phase 2 timeouts, both transmit forever.
8. V.34 never trains, and the only "connects" were a steady tone mistaken for a
   2400 bps carrier.

### Validation: reducing the gain lets Phase 2 complete

`Tx_Info1` is the **exit** from Phase 2 (`AnsFourthA -> [ev8] -> Tx_Info1`), so
reaching it means the whole of Phase 2 succeeded. Deepest answerer state
reached, two runs per level, identical in both:

| `HSF_TXGAIN` | deepest ANS state | Phase 2 |
|---|---|---|
| **3.1623 (shipped, +10 dB)** | `AnsA` | **never starts** |
| 2.0 | `AnsABar` | partial |
| 1.5 | **`Tx_Info1`** | **completes** |
| 1.0 | **`Tx_Info1`** | **completes** |
| **0.31623 (-10 dB)** | **`Tx_Info1`** | **completes** |

Monotonic in the gain, and the -10 dB value predicted by the sign-inversion
reading works. This is the validation of the diagnosis: **at the shipped gain
V.34 Phase 2 cannot even begin; at a sane transmit level it runs to completion.**

**Still `connect=0/0` at every level** -- Phase 3 does not complete -- so there
is at least one further defect behind this one. That is a separate problem from
the transmit level, and it was previously invisible because nothing ever got
past Phase 2 to expose it.

### Two limitations of the HSF_TXGAIN diagnostic

**It only reaches the V.34 path.** Writing `CTxV34+0x2e34` attenuates what the
V.34 state machine emits and nothing else. Measured on the -10 dB capture:

| phase | rms | dB rel. DTMF |
|---|---|---|
| DTMF dialling | 7765 | 0.0 |
| V.34 Tone B | 9994 | +2.2 |
| V.34 late (20-22 s) | 1130 | **-16.7** |
| V.34 end (30-32 s) | 1147 | **-16.6** |

So the capture has an unrealistic ~17 dB step between the dialling/V.8 portion
and the V.34 datapump. This is an artefact of the lever, not a property of the
engine, and a real fix must set the level consistently across all transmit
paths rather than override one field. (Usefully, the asymmetry is itself
confirmation that the V.34 path *does* consume that gain field, which an earlier
entry wrongly doubted.)

**The default capture is far too short for V.34.** `NEWER_BLOCKS=4193` is
4193 x 128 / 16000 = **33.5 s**, and with the observed retrain loop
(`TxReTrainWait75ms` then a restart from `ANS_BDETECT1`) a full negotiation
needs considerably longer. Any conclusion about whether the call "never
completes" drawn from a 33 s capture is unsafe -- it may simply have been cut
off mid-retrain.

# THE OEM ENGINE REACHES CONNECT 33600

2026-08-25. First V.34 connection from the newer blob in this harness.

    CONNECT 33600
    +MRR: 33600, 33600
    [newer exchange] line 1 CONNECT
    [newer modem] answer CONNECT
    [newer exchange] blocks=18000 connect=0/1 data=0/0 reply=0/0

Capture: `captures/20260825-123720-oem-minus10dB-long`, 143.6 s.

Two things were needed, and Phil identified both from listening to the audio:

1. **A sane transmit level.** `HSF_TXGAIN=0.31623` (-10 dB) instead of the
   engine's `sqrt(10)` (+10 dB). At the shipped gain the Tone B crest wraps and
   the far end's tone detector can never confirm it, so Phase 2 never starts.
2. **A long enough capture.** The default `NEWER_BLOCKS=4193` is **33.5 s**, and
   this negotiation goes through **7 `TxReTrainWait75ms` cycles** before
   succeeding. Every previous "it never connects" conclusion was drawn from a
   capture that stopped mid-retrain.

**Status: `connect=0/1`.** The answerer reports `CONNECT 33600`; the originator
has not yet, and no data was exchanged (`data=0/0 reply=0/0`). So this is a
one-sided V.34 connection at the target rate, not a completed bidirectional
session -- but the rate ceiling that defined this whole investigation is gone.

`HSF_TXGAIN` remains a **diagnostic**: it writes the engine's gain field from
outside and reaches only the V.34 path, leaving a ~17 dB step against the
untouched DTMF and V.8 stages. A real fix must set the transmit level
consistently across every transmit path.

## Getting both sides to connect: current state

`tools`-style helper: `scratchpad/round.sh <blocks> <gain> <tag>` runs one
negotiation into `captures/`, updates the `latest` symlink and reports the
outcome plus each side's final states.

| round | blocks | gain | result | originator ends | answerer ends |
|---|---|---|---|---|---|
| r1 | 30000 | 0.31623 | `connect=0/1`, `CONNECT 33600` | `Tx_MD` | `DEMY` |
| r2 | 20000 | 1.5 | `CONNECT 33600` | `Tx_MD` | `Tx_MD` |
| r3 | 45000 | 1.5 | `connect=0/1`, `CONNECT 33600` | `Tx_MD` | `DEMY` |

**Longer runs do not help, because the modems stop on their own.** Activity
envelope over the 360 s r3 capture:

    originate: active  41 s of 359 s; last activity t=58 s
    answer:    active  56 s of 359 s; last activity t=69 s

Everything after ~70 s is silence, so block counts beyond about 10000 add
nothing. The negotiation runs for roughly a minute, the answerer reaches
`CONNECT 33600`, the originator does not, and both give up.

The consistent asymmetry is that **the answerer connects and the originator
parks in `Tx_MD`** (modulation determination) having already passed
`CallWaitJ` and `CallWaitAfterRxGotJ`, i.e. it received the J signal and
completed Phase 3 entry. In r2 each state was visited exactly twice, so both
sides walk the whole Phase 2 + Phase 3 sequence twice before stopping.

Residual corruption is intermittent rather than gone: at gain 1.5 the answerer
still shows 3918 spikes in the t=38 s window while every other sampled window on
both sides is clean.

## Round 4 and what the audio shows

Phil's three observations from listening, all confirmed by measurement.

### The modems do hang up

Two `NO CARRIER` results in the run. The AT-level hangup happens exactly as
expected. Note the engine reports `NO CARRIER` **without ever driving the DAA
relay**, consistent with the relay finding earlier in this document -- there is
no hardware on-hook behind the result code.

### The level is about half, and that is inherent to the workaround

Measured against the DTMF dialling on the originator's transmit channel:

| phase | rms | dB rel. DTMF |
|---|---|---|
| DTMF dial | 6014 | 0.0 |
| V.34 Tone B | 9995 | +4.4 |
| **V.34 probe** | 2506 | **-7.6** |
| **V.34 late** | 2236 | **-8.6** |

The usable gain ceiling is ~1.5 (native `sqrt(10)` = 3.1623 overflows, and 2.0
regresses to `AnsABar`), which is **-6.5 dB below native**. So clamping the gain
costs about half the level by construction. **This is a workaround, not a fix**:
the real defect is that the crest wraps instead of saturating, and the only
lever we have is to back the whole V.34 output away from full scale.

### Four training attempts, all dying in the same place

`AnsA` entries: 5 on the answerer, 4 on the originator; `TxReTrainWait75ms`: 4
and 3 respectively; then `DEMY`. Every attempt walks the **complete** Phase 2
and Phase 3 sequence and stops at the same state:

    AnsA -> AnsABar -> AnsABarCount40 -> AnsSecondA -> AnsL1 -> AnsL2
     -> AnsThirdA -> AnsSecondABar -> AnsWaitPR -> ANS_L1PROBING
     -> ANS_L2PROBING -> ANS_INFO1C -> AnsFourthA -> ANS_INIT_FOR_PH_3
     -> Tx_Info1 -> ANS_WAIT_FOR_INFO1A -> AnsWait70ms -> Tx_MD
     -> ANS_ABSTRACTSTATE -> TxReTrainWait75ms -> (retry)

**`Tx_MD` -- modulation determination -- is the consistent failure point**, and
it is invariant across gains 0.31623, 1.0, 1.5 and block counts 12000-45000. So
the remaining blocker is neither level nor time.

## The OEM connection is physical-layer only -- no LAPM

Reading the DTE dialogue properly (the logs use CR line endings, so `grep` with
`$` anchors silently misses content -- use `tr '\r' '\n'` first):

    +MCR: V34
    +MRR: 33600, 33600
    +ER: NONE
    +DR: NONE
    CONNECT 33600
    [newer modem] answer CONNECT
    <binary garbage>
    NO CARRIER
    NO CARRIER

Against the legacy pair that reaches the same rate:

| | `+ER` | `+DR` | CONNECT |
|---|---|---|---|
| legacy (works) | **LAPM** | **V.42B** | **both sides** |
| OEM | **NONE** | **NONE** | answerer only |

So the OEM link negotiates **no error correction and no compression**, where
legacy gets LAPM and V.42bis on both ends. That is consistent with the rest of
the picture: the answerer completes the modulation, reports `CONNECT 33600`,
receives garbage because the far end is not in data mode, and drops to
`NO CARRIER`. V.42 requires both ends, so a one-sided physical connect cannot
produce it.

This makes the remaining defect sharper: it is not that the modem fails to
train -- it demonstrably reaches V.34 at 33600 -- but that only one end
completes, so nothing above the physical layer can come up.

## Why the originator never completes: a symmetric Tx_MD timeout

The state trace now carries timestamps (`HSF_STATE_TRACE`, monotonic seconds
from the first `GotoState`). **Caveat: that clock starts when V.34 begins, while
the audio clock starts at capture start, so there is roughly a 5 s offset
between the two -- do not map states onto audio without establishing it.**

    attempt 1: originate Tx_MD at  6.26s -> TxReTrainWait75ms at 12.88s  (6.6 s)
               answer    Tx_MD at  3.86s -> TxReTrainWait75ms at 13.59s  (9.7 s)
    attempt 2: originate Tx_MD at 18.78s -> retrain at 25.40s
    attempt 3: originate Tx_MD at 31.31s -> ...
    cycle ~12.5 s, four attempts, then DEMY

**It is not the originator lagging -- the failure is symmetric.** Both sides
reach `Tx_MD` within a couple of transitions of each other on every attempt:

    answer #31 Tx_MD    originate #33 Tx_MD    -> both retrain
    answer #62 Tx_MD    originate #65 Tx_MD    -> both retrain
    answer #93 Tx_MD    originate #97 Tx_MD    -> both retrain
    answer #124 Tx_MD   originate #129 Tx_MD   -> answer DEMY

The originator's sequence is **identical and complete on every attempt**, ending
`... Tx_Info1 -> CallWaitJ -> CALL_INFO1A -> CallWaitAfterRxGotJ ->
CallWaitPh3_10ms -> Tx_MD -> CALL_ADETECT1 -> TxReTrainWait75ms`. Note the state
after `Tx_MD` is `CALL_ADETECT1` -- the receiver going back to tone-A detection,
i.e. a full restart rather than a step forward.

**Neither side is ever traced beyond `Tx_MD`.** No Phase 4 states (S, Sbar, PP,
TRN, J) appear in the trace at all, which is consistent with Phase 3/4 living in
`CRxV34Sym` and not passing through this `GotoState`. So the answerer's
`CONNECT 33600` is reported by the AT layer without the trace ever showing it
leave `Tx_MD`.

Each side waits 6-10 s in `Tx_MD` before retraining -- a patient wait, not a
crash -- which is the signature of each end waiting on something from the other.

# CORRECTION: training COMPLETES -- both sides reach data mode

2026-08-25. The `Tx_MD` diagnosis was wrong, and so was the instrumentation
that produced it.

## Why the trace lied

The `OsStrnCpy` hook can only see **two of the blob's four state setters**.
The CTxV34 **symbol-rate** machine `hsfengine4718_` (`.text+0x904c0`) takes the
same 5-argument signature and its callers still push the state name -- it simply
**discards it**. So the entire final-training band was invisible:

    invisible: Tx_S(0x20) Tx_SBar(0x21) Tx_PreMD(0x22) Tx_PP(0x24)
               Tx_Trn_Phase3(0x25) Tx_WaitForResEchoCalc(0x26) Tx_J(0x27)
               Tx_Jtag(0x28) Tx_Trn_Phase4(0x29) Tx_MP(0x2a) Tx_E(0x2b)
               Tx_B1(0x2c) Tx_Data(0x2d) TxDown(0x2e)

`Tx_MD` (0x23) is merely the **last visible state**, so
`Tx_MD -> TxReTrainWait75ms` looked identical whether it hung there or sailed
through everything and failed later. **It could not discriminate**, and my
"symmetric failure at Tx_MD" conclusion rested on it.

`Tx_MD` in fact has **no `ReadEvent` and no receive dependency at all** -- it is
a fixed-length generator bounded at `127 x 560 = 71120` samples = 4.445 s. It
cannot hang.

## What actually happens

Both machines maintain a live state index at `CTxV34+0xa14`. Polling it every
two blocks (`newer_state_poll`) recovers the invisible sequence, and both roles
run the **complete** V.34 training every attempt:

    Tx_MD -> Tx_S -> Tx_SBar -> Tx_PP -> Tx_Trn_Phase3
     -> Tx_WaitForResEchoCalc -> Tx_J -> Tx_Trn_Phase4 -> Tx_MP -> Tx_B1
     -> Tx_Data -> TxReTrainWait75ms -> (restart)

**Deepest index reached: 0x2d = `Tx_Data`, on BOTH roles.** Training is not the
problem. The modems complete V.34, enter data mode, and immediately retrain out
of it -- four times -- before giving up with `NO CARRIER`.

## Also fixed: a real bug in the hook

`base = d - 0xa18` is only valid for CTxV34 names. `CRxV34::GotoState`
(`hsfengine4434_`) passes `d = this+0x5d60`, so every RX-state line
(`ANS_WAIT2`, `ANS_INFO1C`, `ANS_ABSTRACTSTATE`, ...) was reading gain, role and
gentone from unrelated memory. Those columns were meaningless on RX lines. The
hook now validates the role flag before trusting the base.

# CORRECTION: the newer engine DOES drive the DAA relay

2026-08-25. The long-held finding that "the newer engine never drives the DAA
relay" was **an artefact of our own hardware table**, not a property of the
engine.

## The bug

The engine calls hardware-table **slot 16** for relay operations. Our
`NewExportFunctions` had `HW_SetExternalSpeaker` there --
`{ (void)self; (void)on; return 1; }` -- which was **the only entry in the
41-slot table without a `T()` trace**. Every relay call landed on it and
vanished silently. `HW_SetDAARelay` sat at slot 17, where the engine expects
`GetDAARelay`, which it never calls.

Proven at runtime with gdb (`set follow-fork-mode child`, because the modems are
forked children -- which is why earlier breakpoint attempts caught nothing):
breakpoints on the two `call *0x40(%eax)` sites in `DevMgr_Control`
(`hsfengine644_`) show

    code=5 (ONHOOK_PHONETOLINE_NOCALLID) at device open
    code=3 (OFFHOOK_PHONEOFFLINE)        on ATDT

the same `SetDAARelay(hw,0,relays[0])` then `SetDAARelay(hw,code,...)` shape the
legacy engine uses. Statically, slot 16's thunk resolves to `vtable+0x5c` =
`hsfpcibasic2121_`, unmistakably `SetDAARelay` (3 args, `code==0` stores at
`this+0x2b4`, DaaType check at `+0x68`, GPIO regs `0x24`/`0x28`). Slot 17 is
`vtable+0x60` = `GetDAARelay`.

**After the fix, the relay calls appear immediately** -- 14 per run, including
`code=3 [OFF-HOOK]` at dial.

## What this retracts

Everything in this document derived from "the engine never drives the relay" is
wrong, including the reasoning that the DAA/country configuration surface must
be gating it. `CFGMGR_RELAYS`, `OEM_DAATYPE`, `OEM_HWDATA` and
`SMARTDAA_PARAMS` are **clear negatives** for this symptom -- the relay never
needed them. The earlier claim that slot 17 resolves to an adjustor thunk was
also wrong: it assumed sequential vtable entries instead of reading the thunk
bodies.

## Remaining slot uncertainty

Slots 18-23 came from the same bad analogy and are now **generic traced slots**
rather than renamed on another guess. Measured: the engine **never calls any of
them**, so nothing is lost. Two cautions recorded for later:

- Slot 21 may be `BufferSwitch` (its target takes a 16-bit argument, the
  signature of `BufferSwitch(this, short)`); `hwloop.c` had it at 22. One cue,
  not proof.
- **`HW_Wakeup`'s ring-cursor reset has never fired for the newer engine.** It
  sits at slot 15 and no engine call site uses that slot. Its comment says the
  reset exists to stay in sync with `SignalMgrReset` at call setup -- that sync
  has never happened here.

Fixing the relay does **not** change the outcome: still `connect=0/1` with the
data-mode retrain. It is a correctness fix and the removal of a false belief,
not a fix for the remaining defect.

## Why they retrain after data mode: what is established, and two rejected causes

Data mode is entered and held for a **measured 1.048 s** (originate) / 1.190 s
(answer), reproducibly, then both retrain:

    originate Tx_Data  t=11.841 -> TxReTrainWait75ms t=12.888   (1.048 s)
    answer    Tx_Data  t=12.412 -> TxReTrainWait75ms t=13.602   (1.190 s)
    originate Tx_Data  t=24.364 -> TxReTrainWait75ms t=25.411   (1.048 s)
    answer    Tx_Data  t=24.935 -> TxReTrainWait75ms t=26.125   (1.190 s)

Identical to the millisecond across attempts, so it is a deterministic timeout,
not a quality-dependent decision.

### The DTE never learns the call connected

The originator reaches `Tx_Data` internally but **never reports `CONNECT` to its
DTE**; only the answerer does. Writing DTE data while in data mode
(`HSF_FORCE_DATA`, gated on the engine actually being in `Tx_Data`) causes an
**immediate `NO CARRIER` on both ends** rather than a retrain -- because from the
AT layer's point of view the modem is still in command mode, so the payload is
parsed as a bad AT command and aborts the call. That is a clear signal the
AT/DTE layer is not being told the datapump connected.

### Rejected: the ring-cursor reset at call setup

`HW_Wakeup` (slot 15) resets the ring cursor and its comment warns that without
it "we desynchronise from the engine at exactly the moment a call starts". The
newer engine **never calls slot 15**, so that reset has never fired -- an
attractive explanation, since training is self-synchronising and tolerant of a
cursor offset while data mode is not. Applying the reset at the off-hook relay
call (the natural call-setup marker) makes things **strictly worse**:

| `HSF_OFFHOOK_RESET` | connect | `Tx_Data` entries | retrains |
|---|---|---|---|
| 1 (applied) | **0/0** | **0** | 0 |
| 0 (default) | 0/1 | 6 | 14 |

With the reset the engine never reaches data mode at all. **Rejected**, left in
place disabled as a documented negative.

### Rejected: giving the DTE traffic to carry

Sending a payload at a fixed block count disrupts training outright
(`connect=0/0`, no `Tx_Data`); sending it gated on real data mode disconnects
both ends immediately, as above. Neither keeps the modems in data mode.

## The answerer was hearing the caller's DTMF while still on-hook

Phil heard a DTMF digit in `answer.wav`'s **receive** channel about 5 s in, before
the answering modem had any business hearing anything. Confirmed: at t=4.75 s the
answerer's RX carried **696 + 1208 Hz** -- DTMF digit "1" -- at rms 7332, while
its own TX was still silent.

Cause: `HSF_DIAL_QUIET_BLOCKS` defaulted to **0**, which disables the
`dial_done` gate entirely (`l[i].dial_done = l[i].dialled`). So `dial_done`
became true the moment dialling *started* rather than when it finished, ringing
began mid-DTMF, and the far end answered while the caller was still dialling:

    line 0 (originate) OFF-HOOK at block 251 = 2.0 s
    originate >> ATDT1
    line 1 (answer)    OFF-HOOK at block 613 = 4.9 s   <-- during the DTMF

Fixed by defaulting the gate to **25 blocks (200 ms) of quiet**. Measured:

| `HSF_DIAL_QUIET_BLOCKS` | answer off-hook | DTMF windows in answerer RX |
|---|---|---|
| 0 (old default) | block 613 | **1** |
| **25 (new default)** | block 648 | **0** |

After the fix the answerer's receive channel is **silent until it goes off-hook**
at block 648, with its own TX starting at t=5.75 s and RX still zero.

This is the second sequencing defect of the same family: the first was the
engine's single-sample off-hook click being read as "dialling has begun"
(fixed earlier by requiring two voiced blocks); this one is the quiet gate
never having been enabled, so "dialling has finished" meant "dialling has
started".

**It does not fix the connection** -- still `connect=0/1` with the data-mode
retrain -- but a modem receiving DTMF while on-hook is wrong regardless, and it
was polluting the answerer's detectors during call setup.

# THE DEFECT: the originator's RECEIVER never enters data mode

2026-08-25, established by tracing both endpoints simultaneously under gdb.

## Correction: "both sides reach data mode" was only true of the transmitters

`CTxV34+0xa14`, which `newer_state_poll()` reads, is the **TX** state machine.
Modem events on the two endpoints:

    [originate] 1000 TX_STARTED_DATA  x3
    [originate] 1001 RX_STARTED_DATA  x0     <-- NEVER
    [answer]    1000 x3, 1001 x3, 1002 STARTED_DATA x3  -> CONNECT

**The originator's V.34 receiver never enters data mode**, and everything else
follows from it.

## How CONNECT is gated

`CModemEventCallBack` = `hsfengine2540_` @ `.text+0x22960`, jump table at
`.rodata+0x1530`, index `eventCode-0x3e8` (events 1000..1062):

    1000 TX_STARTED_DATA -> elem+0x94 = 1
    1001 RX_STARTED_DATA -> elem+0x90 = 1
    0x22bdd  if (elem+0x94 == 1)             /* TX started */
    0x22c15     if (elem+0x90 != 1) goto ... /* *** THE GATE: needs RX too *** */
                post 1002 STARTED_DATA -> Notify(devmgr, 0, 1)

then `DevMgr` 0x39 -> `DataSessionEventHandler` (`hsfengine564_` @ `0x8d50`) ->
`UpdateCarrierInfo(fNotify=1)` (`hsfengine579_` @ `0x7700`) -> AT event 0x10008
-> `AtEventsMonitoring` (`hsfengine31_` @ `0x2bf40`) -> `DteReportCarrier`
(`+MCR:`, `+MRR:`) and `DteReportConnect` (`+ER:`, `+DR:`, `CONNECT <rate>`).

With RX never starting, the gate at `0x22c15` never opens on the originator, so
`UpdateCarrierInfo` is never called at all and the AT layer never sees 0x10008.

## The 1.048 s "timeout" is not a timer

It is the interval from the TX machine entering `Tx_Data` to the element giving
up because RX never joined, at which point it issues `STARTED_RETRAIN` (1011).
No V.42 detection window, MP/E timeout or data watchdog is involved.

**Data mode is already sustainable.** Confirmed independently here:

| `HSF_WORKER_MIN_MS` | Tx_Data entries | retrains | result |
|---|---|---|---|
| 250 | 2 | **0** | data mode held, no CONNECT |
| 500 | 6 | 14 | `CONNECT 33600`, `connect=0/1` |
| 1000 | 0 | 0 | never reaches data mode |

So worker pacing selects *which* failure occurs, not whether RX starts.

## V.42 is a consequence, not a cause

The EC config reader `hsfengine2213_` @ `0xb7f0` prints
`>>>EC_ERROR: QueryConfiguration(CFGMGR_EC_PARAMS) FAILED` on failure, and
**that string appears in no capture** while other `OsDebugPrintf` output does
reach stderr. `+ER: NONE` is printed because LAPM has not come up at carrier
time -- and it cannot, because V.42 needs both ends. No config record we refuse
is gating it.

Note an architectural divergence from the 2000 driver: there, AT event 1
(CONNECT) is raised only from the V.42/EC completion path, with carrier separate.
The newer engine **merges both into AT code 0x10008 raised from the carrier
path**, with one-shot latches at `atp+0x278` (carrier) and `atp+0x27c` (connect).

## What must happen

**The originator's V.34 receiver must reach data mode and raise modem event
1001.** Nothing else is required: with 1000 and 1001 both set the element posts
1002, the notification chain runs, and the DTE prints CONNECT.

## Instrumentation caution

An attempt to reach `CRxV34Sym` by treating `CTxV34+0x2e00` as a CMsg pointer
mated to `CRxV34Sym+0x388c` is **wrong** -- it read index 0 and dereferencing it
killed the modem child mid-call (run ended at block 1911 of 12000). The RX
*pre-symbol* machine is reachable: `CRxV34::GotoState` passes `d = this+0x5d60`
with the live index at `this+0x5d58`, giving originator states 0x05-0x15 and
answerer states 0x17-0x28.

## The retrain trigger: a CFredMachine receive-quality watchdog

Found 2026-08-25. Not a timer, not V.42, and not in the TX machine.

`CFredMachine::DiscretiseInput` = `hsfengine3170_` @ `.text+0xc9640`:

    c9666:  mov eax,[ebx+0x4]            ; FRED state
    c966c:  mov eax,[ebx+eax*4+0x528]    ; hang[state]        <-- LIMIT
    c9698:  mov edi,[ebx+0x518]          ; state entry time
    c96a1:  sub esi,edi                  ; now - entry        <-- COUNTER
    c96a6:  setge al                     ; -> timeout

`now` is `[CRxV34Sym+0x4]`, the RX **symbol** counter. Limits are filled by
`SetHangTimes` (`hsfengine3162_` @ `.text+0xca1d0`) from `V34Config+0x16c/0x170/
0x174`, whose compiled defaults are **Freeze = 0.2 f** (`0x3e4ccccd`) and
LowMse/HighMse = 1.5 f -- in force precisely because our `NVM_Read` reports every
record missing.

**Condition:** in state 5 FREEZE, `timeout=1` and event in {1,2,3} ->
`TransitionToTraining` -> `OnRetrain` -> CMsg event 1 -> `CTxV34::StartRetrain`
(TX to 0x19) **and** `CRxV34::AcknowledgeRetrain` (RX to `CALL_ADETECT1` /
`ANS_ABSTRACTSTATE`) -- exactly the simultaneous pair the trace shows. Event 3 is
"MSE above the top threshold"; events 1/2 are received power outside
P-5 dB..P+6 dB.

That the TX cannot self-exit is confirmed three ways: `SM_Tx_Data` has no
counter, limit or compare; `CTxV34+0xa4c` (the `cont` column in our trace) says
the programmed successor to `Tx_Data` is `0x2a` (`Tx_MP`) while the observed
successor is `0x19`; so the TX was forced out from outside.

**So it is a receive-quality watchdog**: "MSE stayed above the retrain threshold
for 0.2 s while frozen". It only looks unconditional because MSE is pinned high
from the first evaluation -- `event 0` at timeout would return to NORMAL instead.
MSE is accumulated in `SM_DATA` (`hsfengine5278_` @ `.text+0x58f40`) over
1024-symbol windows into `[CRxV34Sym+0x4648]`.

**The asymmetry is one constant, not two.** Measured from the capture audio
independently of the state log: the symbol rate is **3429 baud in both
directions**, which kills any rate-scaling explanation; data-mode end boundaries
are originate 36.53 s and answer 36.80 s, and the starts differ by 0.128 s.
`0.270 - 0.128 = 0.142 = 1.190 - 1.048`. The originator decides first; the
answerer then loses the originator's carrier and follows 0.2 s (FREEZE) plus
~0.07 s later.

### This agrees with the receiver finding

The originator's receiver never raises `RX_STARTED_DATA`, and FRED retrains
because its MSE never drops. Same fault seen from two directions: **the
originator's receiver cannot decode the answerer's data-mode signal.** The
equaliser trains fine -- all of Phase 3/4 completes -- so the fault is in the
data-mode datapath itself, not in training.

Raising `V34Config+0x16c` only postpones the retrain; clearing the
retrain-enable flag at `CFredMachine+0x3fc` suppresses the symptom, not the
cause.

# WHY THE RECEIVER NEVER ENTERS DATA MODE, AND HOW TO RESOLVE IT

## The mechanism, established

1. `CONNECT` is gated on **both** modem events: 1000 `TX_STARTED_DATA`
   (`elem+0x94`) and 1001 `RX_STARTED_DATA` (`elem+0x90`), tested at
   `.text+0x22c15`. Only then is 1002 `STARTED_DATA` posted, which drives
   `DevMgr` 0x39 -> `DataSessionEventHandler` -> `UpdateCarrierInfo(fNotify=1)`
   -> AT 0x10008 -> `+MCR:`/`+MRR:`/`+ER:`/`+DR:`/`CONNECT`.
2. **The originator raises 1000 but never 1001.** Its V.34 receiver never enters
   data mode, so the gate never opens and `UpdateCarrierInfo` is never called.
3. The retrain is not a timeout but `CFredMachine`'s **receive-quality
   watchdog**: MSE above the top threshold (or received power outside
   P-5..P+6 dB) for the FREEZE hang of 0.2 s. So the receiver is not achieving a
   decodable constellation.
4. The equaliser trains correctly -- all of Phase 3/4 completes, `Tx_S`,
   `Tx_PP`, `Tx_Trn_Phase3`, `Tx_J`, `Tx_Trn_Phase4`, `Tx_MP`, `Tx_B1`,
   `Tx_Data` -- so **the fault is in the data-mode datapath, after training**.

## Eliminated, all by measurement

| candidate | test | result |
|---|---|---|
| transmit level | gain 0.31623 / 1.0 / 1.414 / 1.5 / 3.1623 | invariant |
| V.34 rate | max 4800 / 9600 / 19200 / 33600 | **identical** in all four |
| round-trip delay | 0 / 8 / 25 / 50 ms per leg | **identical** in all four |
| worker pacing | 125 / 250 / 500 / 1000 ms | 125 & 250 sustain data mode with **zero** retrains, but RX still never starts |
| V.42 / EC config | blob's `EC_ERROR` string | never printed in any capture |
| clipping | scan of both Tx channels | **no sample above 32000** anywhere |

Every condition gives the same `Tx_Data=6, retrains=7, connect=0/1`. That
invariance is the strongest evidence that the fault is **structural**, not a
signal-quality or timing problem.

Also confirmed: without `CONNECT` the DTE path is unusable regardless of the
datapump. Forcing a payload while genuinely in sustained data mode
(worker=250, zero retrains) still gives `NO CARRIER`, because the AT layer is in
command mode and parses it as a bad command.

## Potential resolutions, ranked

1. **Read the receiver's MSE directly.** It is accumulated in `SM_DATA`
   (`hsfengine5278_` @ `.text+0x58f40`) over 1024-symbol windows into
   `[CRxV34Sym+0x4648]`; the FRED state is `[fred+0x4]` and its hang table
   `[fred+0x528]`. This turns "the receiver cannot decode" from inference into a
   number, and says whether MSE is marginal or catastrophic.
   **A safe route to `CRxV34Sym` is still needed** -- deriving it as
   `CTxV34+0x2e00 - 0x388c` is WRONG and killed the modem child. The verified
   anchor is `CRxV34 = d - 0x5d60` from RX state names; find `CRxV34Sym` from a
   confirmed field of `CRxV34` rather than by guessing an offset.
2. **Confirm FRED is the actuator** by supplying `V34Config+0x16c` (Freeze,
   compiled default 0.2 f) through NVM so the hang is not the compiled default.
   This postpones rather than fixes, but proves the path.
3. **Check whether `Tx_E` is genuinely skipped.** It is never observed even
   polling every block (8 ms), and the sequence runs `Tx_MP -> Tx_B1 ->
   Tx_Data`. V.34's E sequence can be ~6 ms, so sampling cannot exclude it --
   a non-sampling method is needed. If it really is skipped, the far end's
   `E_DET` cannot complete, which would explain the receiver never reaching
   DATA.
4. **Mask, for diagnosis only**: clearing the retrain-enable flag at
   `CFredMachine+0x3fc` suppresses the retrain. Useful only to test whether the
   link is otherwise usable; it does not address the cause.

# THE MOST LIKELY OUTCOME: the E sequence is never transmitted

Phil's framing is the right one: **multiple retrains on a bit-exact channel is
itself the red flag.** The slmodem core negotiates in one pass under the same
harness and channel model. A modem that trains correctly on a perfect channel
connects first time, so the retrain is not a marginal-link symptom -- it is
evidence of a structural fault in the sequence.

## Tx_E is gated on an RX->TX event that never arrives

`hsfengine4782_` @ `.text+0x96230` is the `Tx_MP` state. Its path to `Tx_E`:

    96323:  push 0xb                  ; ReadEvent(RX->TX msg, event 11)
    96336:  jne  96390                ; if 11 set -> branch away
    9633a:  push 0xc                  ; ReadEvent(RX->TX msg, event 12)
    9634d:  je   9639d                ; if 12 NOT set -> fall through, no Tx_E
    9634f:  cmp  [edi+0xa4c],0x2e
    96362:  push 0x2afb               ; -> "Tx_E"

**`Tx_E` requires RX->TX event 12.** The fallback at `0x9639d` makes a virtual
call and returns without transitioning, and the observed sequence is
`Tx_MP -> Tx_B1 -> Tx_Data` -- E is skipped.

## Event 12 comes from the receiver's E detector

Of the four `SetEvent(msg, 12, ...)` sites, one is decisive:

    0x58dc0  hsfengine5287_ = SM_E_DET   <-- the E-sequence detector
    0x53b89  hsfengine5227_
    0x596b6  hsfengine5230_  (also sets event 14)
    0xa7d7d  hsfengine4489_

So the transmitter only sends E once the receiver has raised an event that the
**E detector** produces. Neither side ever enters `Tx_E`, so event 12 is never
raised, so neither side transmits E, so neither receiver can complete `E_DET`.

## The resulting chain

1. Neither side transmits the E sequence.
2. Neither receiver completes `E_DET`, so neither reaches RX DATA.
3. The originator never raises modem event 1001 `RX_STARTED_DATA`, so the
   CONNECT gate at `0x22c15` never opens and the DTE is never told.
4. The receiver's MSE never drops, so `CFredMachine` freezes and, after its
   0.2 s hang, forces a retrain of BOTH machines.
5. Repeat four times, then `DEMY` and `NO CARRIER`.

This explains every measurement, including the invariance that defeated the
earlier hypotheses: level, V.34 rate, round-trip delay and worker pacing all
leave the outcome identical because **none of them can raise event 12**.

## Caveat

`Tx_E` is *not observed* even polling every block (8 ms), and V.34's E sequence
can be ~6 ms, so sampling alone cannot prove it is skipped -- but the static
gate above shows the transition is conditional and the condition is an event our
runs never produce. What event 12 means at the other three setters is not
established, and `SM_E_DET` raising it does not by itself prove a circular
dependency: a real peer might raise it by another path.

## Where to take it

Establish whether the RX symbol machine ever reaches `E_DET` (state 24). If it
does not, the question moves one step earlier -- to whether the MP/MP' exchange
completes -- and that is the next thing to instrument. A safe route to
`CRxV34Sym` is the prerequisite (see the caution above; deriving it from
`CTxV34+0x2e00` kills the modem child).

## The worker floor was masking a healthier state -- removed

Phil's point that **multiple retrains on a bit-exact channel is itself the red
flag** turned out to be the useful lever. The 500 ms `HSF_WORKER_MIN_MS` floor
dates from before the adapter's contract with the engine was fixed (hardware
slot 16, monitor 2015, the DMA page-order bug, FPU normalisation). Retested with
those in place:

| `HSF_WORKER_MIN_MS` | Tx_Data | retrains |
|---|---|---|
| 500 (old default path) | 6 | **7-14** |
| 10 | 2 | **0** |
| **0 (blob's own request, new default)** | 2 | **0** |

**The retrains are gone.** Real hardware ticks the RTMgr at 10-20 ms; starving
it 50x was never defensible, and the floor was not merely unnecessary but
harmful. Default is now 0, i.e. honour what the blob asks for.
`make check` passes.

## Still open, and tested clean this round

The receiver still never raises `RX_STARTED_DATA`, so there is still no
`CONNECT`. Tested and **rejected** as the cause, each a legitimate
external-surface candidate rather than an internal hack:

| candidate | lever | result |
|---|---|---|
| ring lag between Tx read and Rx write | `HSF_RX_LAG` = 0 / +1 / -1 | identical |
| monitor 2017 answered 0 | `HSF_MON_2017=1` | identical |
| monitor 2012 answered 0 | `HSF_MON_2012=1` | **worse** (never reaches data mode) |
| device capability range | `HSF_HW_CAPABLE` = 0 / 1 | identical |

The `HSF_RX_LAG` lever stays: the offset between the play and record cursors is
a real hardware property we had guessed at, and having it settable is worth
keeping even though 0 is apparently right.

**Not done, and explicitly rejected as an approach:** forcing RX->TX event 12
from the adapter to drive `Tx_E`. The engine's own receiver is supposed to raise
it; forging it would manufacture a connection that could not exist against real
hardware.

## External-surface candidates tested this round -- all negative

Working from the premise that the OEM core works against OEM hardware, so any
defect must be on our side of the interface:

| candidate | lever | result |
|---|---|---|
| worker floor starving the RTMgr | `HSF_WORKER_MIN_MS` | **FIXED** -- retrains 7-14 -> **0** |
| ring lag, Tx read vs Rx write | `HSF_RX_LAG` 0/+1/-1 | identical |
| monitor 2017 answered 0 | `HSF_MON_2017=1` | identical |
| monitor 2012 answered 0 | `HSF_MON_2012=1` | worse |
| device-capability range | `HSF_HW_CAPABLE` 0/1 | identical |
| `ModemConfigure` return | `HSF_CFG_RET` 1/0 | identical |
| hardware-table misalignment on the critical path | see below | **eliminated** |

### The critical-path slots are correctly assigned

The real module's exported table was resolved from its `.data` relocations --
a 29-entry contiguous run of thunk pointers, each thunk of the form
`mov 0xNN[eax],reg ; jmp reg`, giving slot -> vtable offset. **That table is a
different contract from the 41-slot one this engine uses** (29 entries, and its
slot 6 resolves to a one-argument function that checks DaaType, i.e. an
on/off-hook primitive), so it must not be mapped onto ours.

For the engine we actually drive, the call shapes settle it directly:

    New ModemMonitor code=27, 2012, 2013, 2015, 2017
    ModemControl    code=2002, 2007
    ModemConfigure  code=90002, 90003
    SetDAARelay     code=0, 3, 5

Codes arrive as argument 2 on slots 6/7/8, and `HSF_MON_2015` provably changes
datapump behaviour, so those three are genuinely the 4-argument
monitor/control/configure. Slot 16 is genuinely `SetDAARelay`. **No misalignment
remains on any slot the engine calls.**

## Status

Two instances of the OEM core do **not** yet connect. The answerer reaches
`CONNECT 33600`; the originator's receiver never raises `RX_STARTED_DATA`, so
the gate at `.text+0x22c15` never opens.

The single next step, from the analysis rather than from guessing, is to
establish **whether the RX symbol machine ever reaches `E_DET` (state 24)**.
That decides between two very different faults: if it does not reach `E_DET`,
the problem is earlier, in the MP/MP' exchange; if it does and still never
raises the event, the problem is in what it is being fed. The prerequisite is a
**safe route to `CRxV34Sym`** -- the verified anchor is `CRxV34 = d - 0x5d60`
from an RX state name, and `CRxV34Sym` must be found from a confirmed field of
`CRxV34`, not by guessing an offset (deriving it from `CTxV34+0x2e00` killed the
modem child mid-call).

## 2026-08-25: the capture truncation was a crash, and the RX object was never found

Two adapter defects, both fixed, both independent of the modem's internals.

### The RX state classifier matched everything

`OsStrnCpy` is hooked to catch state names. `CTxV34::GotoState` passes
`d = this+0xa18`; `CRxV34::GotoState` passes `d = this+0x5d60`. The two were
told apart by reading a role flag and a gain through the *TX* offsets and
sanity-checking them:

    int is_tx = (role <= 1) && (gain == 0.0f || (gain > 0.01f && gain < 100.0f));

Applied to an RX-derived pointer those offsets land on unrelated memory that
happens to satisfy both tests, so **every** name classified as TX, the `else`
branch never ran, and `newer_rx_obj` stayed NULL for the whole run. That is why
the receiver instrumentation produced zero lines.

Both kinds of name arrive with the same `n` (50), so length is no help --
confirmed by logging every `OsStrnCpy` call:

    n=50 s=AnsA            n=50 s=ANS_BDETECT1
    n=50 s=CallB           n=50 s=CALL_ADETECT1
    n=50 s=Tx_Info0        n=50 s=ANS_WAIT1
    n=50 s=TxSyncCount

The name itself is the reliable discriminator: TX names are CamelCase, RX names
are all upper case with underscores. "Contains a lower-case letter" separates
them exactly, and costs nothing.

### The 19.7 s captures were a segfault, not a timeout

Runs asked for 8000 blocks and produced 2457 (19.7 s of audio), with the log
ending mid-negotiation -- no `CONNECT`, no `NO CARRIER`, and **no
`[newer modem] ... exit blocks=` line**, which every clean child exit prints.
The parent's `link_read_all` was failing and taking `goto done`, i.e. a child
had died. `timeout` was never the cause; it was set to 220 s for a run whose
audio is 64 s.

The cause is the `CRxV34Sym` poll racing the engine. `CRxV34Sym = *(CRxV34 +
0x2cc)` is written by `hsfengine4421_` and cleared by the destructor at
`.text+0x893c0`, so between teardown and the next poll the field can be freed
memory. Alignment and magnitude checks do not catch that.

The fix is to validate the range in the kernel instead of trusting it:

    static int hsf_readable(const void *p, size_t len)
    {
        ...
        ssize_t n = write(devnull, p, len);   /* EFAULT, not SIGSEGV */
        return n == (ssize_t)len;
    }

With both fixes a 12000-block run produces the full **95.8 s** and exits
cleanly.

### HSF_TXGAIN is inert -- so it cannot be what makes runs differ

A run with defaults gave `Tx_Data=0` and one with `HSF_TXGAIN=1.0` gave
`Tx_Data=2`, which briefly looked like the transmit level mattering. It cannot
be: this document already records, over seven runs, that writing `+0x2e34`
leaves the emitted tone **byte-identical** at 13872.6 with peak 21578. The
lever is inert, so the difference is run-to-run variance, and any claim built
on a single run of each arm is worthless -- the standing rule in
`measure-pass-rate-before-claiming-a-fix`.

What survives from the level work is the arithmetic, which is unchanged: the
signal reaching the int16 conversion is **~33203 against an INT16_MAX of
32767**, so the engine clips *before* the adapter ever sees a sample, and no
downstream scaling in the adapter can undo it.

### Correction: "HSF_TXGAIN is inert" was wrong

The retraction earlier in this file is itself withdrawn. The sweep behind it
used 3.1623, 2.5, 2.0 and 1.5 -- **every one of which clips**, since the
pre-filter signal is ~33203 against an INT16_MAX of 32767. Identical output
across a set of values that all saturate is what clipping looks like, not
evidence that the field is unused. Below the clipping point the same lever does
work: 0.5 and 0.25 give 100 % clean samples, and 0.31623 is what produces
`CONNECT 33600`.

Dropping `HSF_TXGAIN` on that false conclusion cost 17 consecutive
non-connecting runs (8000-30000 blocks, `HSF_WORKER_MIN_MS` 0 and 500, RX poll
on and off) before the known-good configuration was re-read from this document
and reproduced first time.

### The originator's receiver reaches E_DET and then gives up

With the RX classifier and the `CRxV34Sym` poll both working, the discriminator
that has been open since the receiver question was first posed is now answered.
Distinct symbol-machine states, in order of first appearance:

| side | states reached |
|---|---|
| answer | ... 21 SECOND_TRN, **24 E_DET**, 25, **26 DATA**, 28 IDLE |
| originate | ... 21 SECOND_TRN, **24 E_DET**, **28 IDLE** |

Both receivers detect **E**. The answerer then advances 24 -> 25 -> 26 DATA and
reports `CONNECT 33600`. The originator reaches 24 and falls straight to 28
IDLE, never entering DATA -- so modem event 1001 `RX_STARTED_DATA` is never
raised and the CONNECT gate at `.text+0x22c15`, which needs both `elem+0x94`
(TX) and `elem+0x90` (RX), never closes on that side.

The fault is therefore **not** in the MP/MP' exchange, which was the other
branch: the originator gets as far as E detection. It is the single step
between 24 and 26 -- the state the answerer passes through as 25 and the
originator never enters.

Configuration that reproduces this, first time, every time so far:

    HSF_TXGAIN=0.31623 HSF_WORKER_MIN_MS=500 HSF_NEWER_BLOCKS=20000 \
      HSF_STATE_TRACE=1 HSF_RXSYM=1 HSF_DIAL=1 ./build/hsfuser-oem newer-exchange

### What state 25 is, and why it matters

The symbol-machine state field `CRxV34Sym+0x38c0` has exactly **one** writer,
`hsfengine5258_(this, state, a, b)` @ `.text+0x520e0`, which also sets `+0x38ac`
and `+0x38b0`. Of its 41 call sites, exactly **one** passes 25: `.text+0x593c3`,
inside `hsfengine5286_`.

`hsfengine5286_` is the **E_DET (24) handler**, and it leaves for 25 on either
of two conditions:

    59352:  cmp    %eax,0x4(%esi)      ; counter esi+0x4  vs deadline esi+0x45d8
    59355:  jg     59376               ; deadline passed -> forced path
    5935f:  push   $0xe                ; else poll mailbox esi+0x3898 for event 14
    5936c:  jne    593a6               ; event 14 present -> take the transition
    ...
    593a6:  mov    0x4(%esi),%eax
    593ac:  mov    %eax,0x45ac(%esi)   ; stamp the entry time
    593c0:  push   $0x19               ; state 25
    593c3:  call   hsfengine5258_

So the step out of E_DET requires **mailbox event 14**, or a sample-count
deadline expiring. State 25 then programs an interval (`0x20be` = 8382) and
clears `+0x383c`, `+0x14a0`, `+0x14a8`, `+0x14b4` before DATA (26).

The answerer takes this transition; the originator does not -- it leaves E_DET
downward to 28 IDLE instead. So the question is now narrow and specific:
**why does the originator's receiver never see event 14 in mailbox `+0x3898`,
and what aborts it out of E_DET before the deadline?**

Confirmed over **4 connected runs out of 4** with the known-good invocation.
The reached-state sets are *identical* in every run, so this is a deterministic
property of the configuration, not a sampling artefact:

    originate  {0,2,3,4,6,8,9,11,12,14,15,16,17,18,21,24,28}
    answer     {1,2,4,8,14,15,16,17,19,20,21,24,25,26,28}

The originator reaches 24 and 28 and never 25 or 26, every time. Note also that
the configuration itself is deterministic: 4/4 reached `CONNECT 33600`, against
0/17 without `HSF_TXGAIN`.

## The retrains are a consequence of the RX failure, not a line-quality verdict

Phil's reading -- repeated retrains mean the modem thinks the line is poor --
is the right instinct, and it was worth testing properly rather than inferring.
Three measurements, all with the working `HSF_TXGAIN=0.31623` configuration:

**1. The line is mathematically perfect.** Correlating the answerer's RX
channel against the originator's TX channel over a 6 s window in the middle of
training:

    best lag = 0 samples, correlation = 1.000000
    error power = 0.000000  -> SNR = infinite
    samples differing at all: 0 of 96000

Not "clean" -- *bit-exact*. There is no impairment for the modem to measure.

**2. Transmit level is eliminated across the whole non-clipping range.**

| `HSF_TXGAIN` | retrains | Tx_Data | result | originator RX states |
|---|---|---|---|---|
| 0.31623 | 7 | 6 | `CONNECT 33600`, `0/1` | identical |
| 0.5 | 7 | 6 | `CONNECT 33600`, `0/1` | identical |
| 0.7 | 7 | 6 | `CONNECT 33600`, `0/1` | identical |
| 1.0 | 7 | 6 | `CONNECT 33600`, `0/1` | identical |

Clipping was separately confirmed absent: 0.00 % of samples at or above 32700
across the entire call, in every second of both directions.

**3. Propagation delay is eliminated, and this time the knob was verified to
apply.** `newer_mode.c` cross-connects with zero delay where the legacy
`exchange.c` that reached 33600 both ways has delay, line model, echo and
drift -- a real external-surface difference, and a good suspect.

| channel | measured lag | retrains | result |
|---|---|---|---|
| none | 0.00 ms | 7 | `CONNECT 33600`, `0/1` |
| `CHAN_DELAY_MS=8` | 8.00 ms | 7 | `CONNECT 33600`, `0/1` |
| `CHAN_DELAY_MS=30` | **30.00 ms** (480 samples, corr 1.000000) | 7 | `CONNECT 33600`, `0/1` |

### What the retrain timing actually shows

    entered Tx_Data          left for TxReTrainWait75ms      dwell
    t=13.530 originate       t=14.633                        1.103 s
    t=14.269 answer          t=15.531                        1.262 s
    t=26.712 originate                                       1.103 s
    t=39.886 originate                                       1.103 s

The cycle is **exactly periodic at 13.18 s** and the data-mode dwell is
**identical to the millisecond** every time -- 1.103 s and 1.262 s. A modem
reacting to measured line quality does not produce a constant to three decimal
places on a channel that is bit-exact.

This matches the mechanism already established in this file: the interval from
the TX machine entering `Tx_Data` to the element giving up **because RX never
joined**, at which point it issues `STARTED_RETRAIN` (1011).

**So the retrains are downstream of the real fault, not evidence of it.** The
root cause remains the originator's receiver stalling at `E_DET` (24) and
falling to `IDLE` (28) instead of taking the transition to 25 -- which needs
mailbox event 14 at `+0x3898`, or a sample-count deadline. Fixing that removes
the retrains; nothing done to the line will.

### Tracing event 14 to its source

`hsfengine5286_` (the E_DET handler) polls its **own embedded** mailbox at
`CRxV34Sym+0x3898` for event 14, via `hsfengine4031_` (destructive ReadEvent).

Of the 160 call sites of the setter `hsfengine4030_`, exactly **9** raise event
14. They split by which mailbox they target:

| site | function | mailbox source |
|---|---|---|
| `0x57cb4`, `0x5824f` | `hsfengine5268_`, `hsfengine5253_` | `*(ebx+0x3890)` |
| `0x596a2` | `hsfengine5230_` | `edi` |
| `0x5c172` | `hsfengine2657_` | `*(esi+0x5da4)` |
| `0x9e78d`, `0x9e7b4` | **`hsfengine4544_`** | `*(ebx+0x5da8)` |
| `0x9e861`, `0x9e88d` | **`hsfengine4520_`** | `*(ebx+0x5da8)` |
| `0x9ebbe` | `hsfengine4558_` | `*(ebx+0x5da8)` |

`+0x5da8` is a field of **`CRxV34`** (the same object whose `+0x2cc` holds the
`CRxV34Sym`), so these are the receiver signalling its own symbol machine.

`hsfengine4544_` raises event 14 on **both** of its paths -- the branch on
`*(*(this+0xec28)+0x3c)` only selects what happens *first* (raise events 6 and 9
on `+0xec40`, versus call through `+0x2cc`). So the flag is not the
discriminator; whether the function runs at all is.

*(A claim that these two are "consecutive slots in a dispatch table" was written
here and is withdrawn: `.text` begins at file offset 0x40, so the `R_386_32`
relocations at section offsets 0xb8/0xbc fall inside
`cnxthsf_7800206oem_ComCtrl_Configure`, not in a handler table. Two relocation
entries do not establish a dispatch mechanism.)*

Rather than derive whether the raiser runs on the originator, **observe it**:
the `CMsg` at `CRxV34Sym+0x3898` can be read directly, read-only. Note that
`hsfengine4031_` is **destructive**, so the poll must never call it -- consuming
the event the engine is waiting for would be exactly the kind of interference
that is off limits.

## The originator misses its E_DET deadline by 8 symbols

`hsfengine5286_` leaves E_DET (24) on event 14, **or** when the counter at
`CRxV34Sym+0x4` passes the deadline at `+0x45d8`. Both are plain fields and can
be read passively -- no call to the destructive `hsfengine4031_`.

Measured over a full connected run:

| side | deadline | max counter reached | shortfall |
|---|---|---|---|
| answer | 33345 | 30007 | 3338 symbols (973 ms) |
| **originate** | **32319** | **32311** | **8 symbols (2 ms)** |

`PASSED` never appears in the log: **neither side ever crosses its deadline.**
The answerer does not need to -- it leaves via event 14 nearly a second early.
The originator gets no event 14, falls back on the deadline, and misses it by
**8 symbols out of 32319 -- 0.025 %**.

The counter is in V.34 symbols: it advances 27-28 per 128-sample block, and
3429 baud x 128/16000 = 27.4. So the shortfall is **less than one block**. The
originator would cross on the very next block, but the element's give-up timer
(the fixed 1.103 s dwell measured earlier) fires first and resets it to IDLE.

This reframes the whole failure. It is not that the originator's receiver
cannot finish -- it is that our block granularity and the give-up timer straddle
the deadline, and the deadline loses by one block. Both of those are properties
of the harness, not the modem: the engine on real hardware is not fed 128-sample
blocks by a worker paced from `HSF_WORKER_MIN_MS`.

### Worker pacing does not close the 8-symbol gap

The obvious lever -- move the give-up timer by repacing the worker -- does not
work, and 500 ms remains a narrow sweet spot:

| `HSF_WORKER_MIN_MS` | reached E_DET | originator shortfall | result |
|---|---|---|---|
| 400 | yes | 2698 symbols | no connect |
| **500** | yes | **8 symbols** | `CONNECT 33600`, `0/1` |
| 550 | **never** | -- | `connect=0/0` |
| 600 | **never** | -- | `connect=0/0` |
| 700 | **never** | -- | `connect=0/0` |

Above 500 the receiver never reaches E_DET at all. So the give-up timer and the
deadline cannot be separated by repacing; the gap has to be closed from the
other side -- by what feeds the counter, or by the granularity of the blocks
that advance it.

## Locking the timer to the audio (Phil's suggestion)

The two-clock problem is the real shape of the E_DET failure: the deadline at
`CRxV34Sym+0x45d8` is set in **V.34 symbols** (`deadline = counter + duration`,
counter at `+0x4`), while the give-up timer that beats it by 8 symbols runs on
the **worker/wall clock**. Nudging the wall clock with `HSF_BLOCK_US` does not
close the gap -- it destabilises everything:

| `HSF_BLOCK_US` | originator reached | result |
|---|---|---|
| 8000 (default) | 24 (shortfall 8) | `CONNECT 33600`, `0/1` |
| 7950 | only 14 | `connect=0/0` |

Phil's proposal removes the mismatch instead of tuning around it: advance the
timer from the audio, so a block of samples *is* a tick. That is also what real
hardware does -- the codec interrupt is the clock, so timers and sample counters
advance in lockstep by construction, and no ratio between them can drift.

The harness already implements it (`HSF_TIMER_CLOCK=sample`):
`newer_time_advance(LINK_BLOCK_SAMPLES)` runs once per block in the audio loop
and does `sample_clock_ms += samples * 1000 / 16000` -- exactly 8 ms per
128-sample block, no truncation -- and `OsGetSystemTime` returns that. The
periodic timer's eligibility is decided by `sample_clock_ms` rather than a host
deadline. It had simply never been tried with the configuration that connects.

First results, with `HSF_TXGAIN=0.31623`:

| timer | worker | retrains | originator RX | note |
|---|---|---|---|---|
| wall | 500 | 7 | 24, then **28 IDLE** | `CONNECT 33600`, `0/1` |
| sample | 500 | 0 | never reaches the receiver | `connect=0/0` |
| sample | **0** | **0** | reaches **24 and stays** | run truncated |

The sample/worker=0 row is the interesting one: **the give-up reset stops
happening**. The receiver reaches E_DET and is never knocked back to IDLE, and
there are no retrains at all -- the symptom Phil identified from the audio is
gone. The counter was still climbing (29623 against a deadline of 32322, ~100
blocks short) when the run hit the harness's own 600 s timeout, because
sample-clock mode decouples audio from wall time and the run takes much longer
in wall-clock terms. That truncation is a test-harness artefact, not a modem
result; re-running with a longer timeout.

### Why sample-clock mode stalls: a lock cycle, not a modem failure

The long re-run did not connect either, but the reason is a harness defect that
must be fixed before the idea can be judged at all. The counter froze at
**exactly 29623** -- the same value as the short run, so it was never a timeout.
Thread states at the stall:

| process | state |
|---|---|
| parent exchange | `unix_stream_data_wait` -- waiting for audio from a child |
| **originator child** | **both threads `futex_do_wait`** |
| answerer child | `unix_stream_data_wait` -- waiting for audio that never comes |

The cycle:

1. `sample_clock_ms` advances **only** from `newer_time_advance()`, called by
   the main audio loop once per block.
2. The timer thread decides eligibility from `sample_clock_ms`, then invokes the
   engine callback while holding `newer_engine_lock()`.
3. The callback blocks inside the engine waiting for time to pass.
4. Time cannot pass, because advancing it requires the main loop to process a
   block, and the main loop is waiting for the engine lock the callback holds.

In wall-clock mode step 4 never arises: the host clock advances regardless of
who holds which lock. Tying time to the audio removes that independent source,
so **the sample clock must be advanced outside the engine lock**, or the
callback must not be dispatched while the audio loop is starved.

So the result is "not yet tested", not "does not work". What *was* observed
before the stall is still worth having: with `HSF_TIMER_CLOCK=sample` and
`HSF_WORKER_MIN_MS=0`, the originator reached E_DET and **stayed there --
retrains 0, no knock-back to IDLE** -- where the wall clock gives 7 retrains and
a reset to IDLE every cycle. That is the symptom Phil identified from the audio
disappearing, which is the first encouraging sign from this direction.

## Correction: the stall is the instrumentation, and the trace is load-bearing

Two findings that change how every result here must be read.

### Who holds the lock

The earlier account -- "the timer thread dispatches the callback holding the
engine lock, and the callback waits for time" -- is **wrong**, and it was a
guess. `HSF_LOCKTRACE` (logging want/hold/drop with the thread id, since
`ptrace_scope` blocks attaching a debugger to these children) shows the
opposite:

    tid=4075395904 hold   <- main audio thread, never drops
    tid=4075399424 want   <- timer thread, blocked

The **main** thread holds the lock and is stuck inside an engine call. Since the
main thread is also the only thing that advances `sample_clock_ms`, time stops.

### It stalls only when instrumented

`HSF_STEPTRACE` names the last engine call entered under the lock. Run without
`HSF_STATE_TRACE`/`HSF_RXSYM`/`HSF_MBOX`, sample-clock mode **completes all
20000 blocks** -- 40002 loop iterations across both children, no stall at all --
and ends `connect=0/0`. The stall is caused by the diagnostic polls: they run
*inside* the engine lock and do syscalls (the `write(2)` readability probe,
`fprintf`), and with the sample clock a long-held lock starves the timer thread
until time stops advancing.

So sample-clock mode is **not deadlocked by design**; it is not yet a working
configuration either (`connect=0/0`), and it cannot be instrumented the way the
wall-clock path is. Any future poll on that path must run outside the lock.

### The trace is part of the working configuration

Worse, and important for every measurement in this document: with
`HSF_TXGAIN=0.31623 HSF_WORKER_MIN_MS=500` and **no** trace flags, the wall
clock gives `connect=0/0`. Adding `HSF_STATE_TRACE=1 HSF_RXSYM=1` restores
`CONNECT 33600` / `+MRR: 33600, 33600`. The per-block cost of the tracing is
part of what makes the call succeed.

That is consistent with the 8-symbol race: the connect depends on how much CPU
time each block takes, which is exactly the quantity a per-block `fprintf`
changes. It also means the harness is balanced on a knife edge, and no result
here should be compared across runs with different trace settings.

### The captures are bit-identical, and that is real

A freshly generated capture with the working configuration has the **same MD5**
as the one taken hours earlier (`ced3b40d14095570bda06e1f800d06ce`). The run is
deterministic to the sample, which is why successive WAVs look unchanged --
they are unchanged, not stale.

## A lock-free, sample-driven clock

Phil's proposal, implemented properly. The previous `HSF_TIMER_CLOCK=sample`
path had a mutex around `sample_clock_ms`, which is the wrong shape for a clock:

- The mutex was taken on **both** the engine's timer thread and the audio
  thread, coupling them, so the timer thread could be made to wait on whoever
  held it. **Time itself must never block.**
- Four separate sites did `lock(sample_clock); due_ms = sample_clock_ms + delay;
  unlock` *while already holding* `t->lock`, a lock-order hazard.

The replacement is a single-writer atomic. The audio path is the only writer, so
a release store publishes it and every reader does an acquire load:

    void newer_time_advance(UINT32 samples)
    {
        uint64_t total = sample_clock_frac + (uint64_t)samples * 1000;
        sample_clock_frac = total % 16000;          /* writer-private carry */
        __atomic_store_n(&sample_clock_ms, ... + total / 16000, __ATOMIC_RELEASE);
    }

Sub-millisecond remainders are **carried, not truncated** -- at 128 samples per
16 kHz block a tick is exactly 8 ms, but nothing should depend on the block size
dividing evenly. `sample_clock_lock` is gone entirely (0 references), and the
advance happens outside the engine lock, driven by the block that just crossed
the line.

### Result

| configuration | retrains | originator RX | outcome |
|---|---|---|---|
| sample, worker 0, traced | **0** | reaches 24, **never 28** | no connect (hit harness timeout) |
| sample, worker 0, clean | **0** | -- | `connect=0/0` |
| sample, worker 500 | **0** | -- | `connect=0/0` |
| **wall, worker 500 (control)** | 7 | 24 then **28 IDLE** | `CONNECT 33600`, `0/1` |

Two things are now true that were not before:

1. **The stall is gone.** Sample-clock mode with the diagnostic polls enabled
   used to freeze with the RX counter stuck at exactly 29623; it now runs.
2. **The retrains are gone, and so is the knock-back to IDLE.** Every
   sample-clock run reports `retrains=0`, and the originator's receiver reaches
   E_DET and *stays* there, where the wall clock resets it to IDLE seven times.
   That is the symptom Phil identified from the audio, and one clock removes it.

It still does not connect, so this is not a fix -- but it is the first change
that removes the retrain cycle rather than rearranging it, and it does so for a
principled reason rather than by landing on a lucky constant.

### Still one stall left, and it is now *later*

The lock-free clock removed the lock-coupled hang, but a stall remains, and the
RX symbol counter freezes at **29623 in every sample-clock run** -- the same
value every time, so it is deterministic and not a scheduling race.

What is different is *where* it stops. The answerer now gets further than it
ever does on the wall clock without retraining:

    [hsf-new:txstate] t=12.420 role=answer idx=0x2c Tx_B1
    [hsf-new:txstate] t=12.459 role=answer idx=0x2d Tx_Data

The answerer reaches **Tx_Data at t=12.46 s with zero retrains**, the
originator's receiver is sitting in E_DET, and then the whole exchange stops
advancing -- the children are alive, but the parent's block loop makes no
further progress (its last output is `line 1 dialling complete at block 1296`).

So the sequence is now: answerer into data mode, originator's RX in E_DET, and
the harness stops feeding them. That is a better position than the wall clock
reaches -- there, the answerer only gets into data mode after seven retrains --
but the run cannot finish, so it is still not a connect.

The next thing to find is what stops the block loop *after* the answerer enters
data mode, with `HSF_LOCKTRACE` enabled on both children this time (it was set
only on the earlier run). The candidates are the same two as before: a blocking
engine call under the lock, or the socket round trip in `hwloop_exchange`.

### The pump must not be hostage to the engine lock

`HSF_LOCKTRACE` on both children finally named the cycle, and it is the one
originally guessed -- but only in this configuration:

| thread | last event |
|---|---|
| originator **timer** | `hold` -- holds the engine lock, never drops |
| originator **main** | `want` -- blocked |
| answerer (both) | `drop` -- idle, waiting for audio that never comes |

The worker callback blocks inside the engine holding the lock, waiting for time
to pass. The audio thread advanced the clock once, then blocked on that same
lock, so it can never advance it again. The callback is waiting for a clock only
the thread it is blocking can turn.

On real hardware this cannot happen: the codec keeps clocking samples in and out
regardless of what the driver's worker is doing. The harness had the audio pump
hostage to the engine lock instead.

The fix is to time-bound the acquire (`newer_engine_lock_timeout`, 2 ms) so the
pump keeps cycling -- exchanging audio and advancing the clock -- when the lock
is unavailable. Skipping the engine-side work for one block costs a poll and a
delivery; blocking costs the whole call.

**Both** regions of the loop must be bounded. Bounding only the second one moved
the stall rather than removing it: a miss there does `continue`, which loops
straight into the *first* `newer_engine_lock()`, still a plain blocking acquire,
and the audio stopped exactly as before. The trace showed this precisely --
last step `cap-done`, last lock event a plain `want`, only 2 recorded misses.

### Result

| configuration | retrains | originator RX | outcome |
|---|---|---|---|
| sample, worker 0 | **1** | reaches 24, never 28 | `connect=0/0`, **runs to completion** |
| wall, worker 500 (control) | 7 | 24 then 28 IDLE | `CONNECT 33600`, `0/1` |

The stall is gone -- the sample-clock run now finishes all 20000 blocks and
prints its summary, where every previous attempt froze with the RX counter stuck
at 29623. The control is unaffected, so nothing regressed.

It still does not connect. What the sample clock demonstrably buys is the
retrain behaviour: 1 retrain against 7, and the originator's receiver is never
knocked back to IDLE. What it does not yet buy is the transition out of E_DET.

### Correction: "runs to completion" was the parent, not the originator

The claim above that the sample-clock run "finishes all 20000 blocks" is true of
the **parent exchange** and false of the originator child. The audio shows it
immediately, which the summary line did not:

| capture | length |
|---|---|
| sampleclock originate | **20.7 s** |
| sampleclock answer | 158.8 s |
| wallclock originate | 159.8 s |
| wallclock answer | 158.8 s |

The originator stops producing audio at 20.7 s -- about block 2590 -- while the
parent and the answerer carry on to block 20000. The single `NO CARRIER` in that
run (the wall-clock run has two) comes from the answerer alone.

So the time-bounded lock removed the *whole-harness* deadlock -- nothing hangs
now -- but the originator child still dies early under the sample clock, and
`retrains=1` and `connect=0/0` are properties of a run whose originator was
absent for seven eighths of it. Those numbers should not be compared against the
wall-clock row as though both sides were present throughout.

**Check the per-side capture lengths before reading any outcome from a
sample-clock run.** The parent's summary line reports its own block count and
says nothing about whether both children survived.

## Transmit level closer to the DTMF/V.8 level

Phil asked for the V.34 level brought up towards the DTMF and V.8 stages, which
`HSF_TXGAIN=0.31623` leaves ~20 dB below. Measured as V.34 rms against the DTMF
rms **in the same capture** (DTMF window 4-11 s, V.34 window 20-26 s):

| `HSF_TXGAIN` | V.34 rms | vs DTMF | clipped | retrains | E_DET shortfall | result |
|---|---|---|---|---|---|---|
| 0.31623 | 1114 | -19.2 dB | 0.000 % | 7 | 8 | `CONNECT 33600`, `0/1` |
| 0.75 | 2647 | -11.7 dB | 0.000 % | 7 | -- | `CONNECT 33600`, `0/1` |
| **1.0** | 3516 | **-9.3 dB** | 0.000 % | 7 | -- | `CONNECT 33600`, `0/1` |
| 1.3 | 3119 | -10.3 dB | 0.000 % | 7 | -- | `CONNECT 33600`, `0/1` |
| 1.6 | 3750 | -8.8 dB | 0.000 % | 7 | 8 | `CONNECT 33600`, `0/1` |
| 1.8 | -- | -- | -- | 7 | **17** | `CONNECT 33600`, `0/1` |
| 2.0 | 6201 | -4.3 dB | 0.000 % | 0 | -- | `connect=0/0` |
| 2.5 | -- | -- | -- | 0 | none | `connect=0/0`, RX never leaves state 2 |

### The clipping claim in this document is withdrawn

**Nothing clips at any level** -- 0.000 % of samples at or above 32700, measured
over the whole capture, at every gain including 2.0. The earlier statement that
1.5 and above saturate, and the arithmetic deconvolving a pre-filter 33203
against an INT16_MAX of 32767, are not supported by direct measurement of the
emitted audio. The gain field scales the output cleanly and linearly
(0.31623 -> 1114, 0.75 -> 2647, 1.0 -> 3516: within 1 % of proportional).

### Raising the level does not help, but it does no harm either

- **The retrains do not move.** Exactly 7 at every level that connects, from
  -19.2 dB to -8.8 dB. Level has no influence on the retrain cycle.
- **The E_DET shortfall does not close.** 8 symbols at 0.31623 and 8 at 1.6 --
  and 17 at 1.8, slightly worse. Level does not touch the actual fault.
- **Above ~2.0 V.34 breaks entirely.** At 2.5 the receiver never gets past
  state 2, so there is an upper bound between 1.8 and 2.0.

The useful outcome is that **0.31623 is not special**: anything from 0.31623 to
1.8 gives an identical result, so `HSF_TXGAIN=1.0` can be used instead. That is
**-9.3 dB against the DTMF stage instead of -19.2 dB**, halving the step between
the V.34 path and the rest of the transmit path for free. It is still a
diagnostic write to an engine field, but it is a less distorted starting point
for whatever eventually sets the level properly.

## The trace was never load-bearing -- it was gating the gain

An earlier section here concluded that the per-block `fprintf` cost was part of
what made the call connect, on the evidence that dropping the trace flags gave
`connect=0/0`. That is wrong, and the mechanism is embarrassing rather than
subtle: the entire `OsStrnCpy` hook block, **including the `HSF_TXGAIN` write**,
was inside

    if (n == 50 && s && *s && getenv("HSF_STATE_TRACE")) {

so `HSF_STATE_TRACE` decided whether the transmit gain was set at all. "No trace
flags" meant "no gain", not "less overhead".

With the gain write moved out of that condition and defaulted to 1.0, a run with
**no trace flags whatsoever** gives:

    CONNECT 33600
    +MRR: 33600, 33600
    connect=0/1

So the warning that runs with different trace settings cannot be compared is
lifted, and the working configuration collapses to

    HSF_WORKER_MIN_MS=500 HSF_DIAL=1 ./build/hsfuser-oem newer-exchange

with no diagnostic environment at all.

## The originator does not die at 20 s -- the recording does

Phil noted the sample-clock originator capture stops at 20.7 s against the
answerer's 158.8 s, right where a calling modem would mute its speaker and start
passing data. The timing is a coincidence: **the child does not die.** Its tick
counter reaches the end of the run:

    [newer modem] originate tick 20000

What stops is the *capture*. `hwloop_capture()` -- which writes the WAV -- lives
in the first engine-lock region, and the time-bounded acquire added to break the
sample-clock deadlock skips that whole region on a miss. Counting them:

| child | cap-done | cap-skipped | captured |
|---|---|---|---|
| **originate** | 2627 | **17374** | **13.1 %** |
| answer | 19876 | 125 | 99.4 % |

2583 recorded blocks is exactly the 20.7 s file. The audio was never missing;
it was never written.

**On the wall clock -- the configuration that connects -- capture is 100 %**, so
no capture in this document before the timed-lock change is affected:

| clock | originate captured | answer captured | callbacks orig/answ |
|---|---|---|---|
| wall (working config) | **100.0 %** | 99.4 % | 317 / 315 |
| sample | 13.1 % | 99.4 % | 960 / 6608 |

### But the starvation underneath it is real, and it is one-sided

Raising the capture region's bound from 2 ms to 50 ms only moved it from 13.1 %
to 24.8 %. So the originator's engine lock is unavailable **for longer than
50 ms on about three quarters of its blocks**, while the answerer's is free
99.8 % of the time -- and measured callback duration is under 0.01 ms on both.
Short, infrequent callbacks cannot hold a lock for 50 ms, so something else on
the originator is holding it, and only under the sample clock.

That asymmetry is worth pursuing: it is the same side that never leaves E_DET.
It is *not* the cause of the wall-clock failure, though, because there the
originator gets 100 % of its blocks and still fails -- so this is a property of
the sample-clock path, not the underlying V.34 fault.

## Item 3: the originator is ~550 ms AHEAD, and that is why it fails

Timestamping the RX symbol-machine transitions so they can be interleaved with
the TX states makes the asymmetry obvious. One cycle of a connecting run:

    11.388  TX originate  Tx_MP
    11.801  RX originate  E_DET (24)      <- arrives, and waits
    11.809  TX originate  Tx_B1
    11.840  TX originate  Tx_Data         <- originator in data mode
    11.936  TX answer     Tx_MP           <- answerer still ~550 ms behind
    12.356  RX answer     E_DET (24)      <- arrives, peer ALREADY in data mode
    12.356  TX answer     Tx_B1
    12.396  TX answer     Tx_Data
    12.436  RX answer     25              <- advances after only 80 ms
    12.745  RX answer     26 DATA         -> CONNECT 33600
    12.880  RX originate  28 IDLE         <- gives up, 1.08 s after E_DET
    12.880  TX originate  TxReTrainWait75ms

The two receivers are not being treated differently by the engine. They are
arriving at E_DET at different points **relative to what the far end is
sending**:

- The **answerer** enters E_DET at 12.356, by which time the originator has been
  transmitting in data mode for 516 ms. Its peer is already saying what it needs
  to hear, so it advances 24 -> 25 in **80 ms**.
- The **originator** enters E_DET at 11.801, when the answerer is still in
  `Tx_MP` and does not reach `Tx_B1` until 12.356 -- **555 ms later**. It then
  has only 12.396 to 12.880 = **484 ms** of the peer's data-mode signal before
  its own give-up timer fires, and that is not enough.

So the originator is not missing a capability; it is **early**. It reaches every
phase first and then waits for a peer that is not ready yet, and the wait is
longer than the give-up allows. That also explains the 8-symbol result cleanly:
the E_DET deadline lands about 1.08 s after entry and the give-up fires ~40 ms
before it, so the originator loses by a hair on a race it only has to run
because it got there first.

This reframes item 3. The question is not "what raises event 14 on the answerer"
-- it is **why the two sides are 550 ms out of step**, and whether anything on
the external surface is giving the originator a head start it should not have.
One candidate is visible immediately: the originator goes off-hook at block 251
and the answerer at block 565, a **314-block (2.5 s) head start** that V.8 is
supposed to absorb.

### Where the 550 ms comes from: the Phase 3 -> 4 handover

`HSF_ANSWER_RINGS` is not the lever -- 1, 2 and 3 give identical off-hook blocks
(251 / 648), an identical **0.563 s** lag and an identical outcome. So the 2.5 s
off-hook head start is absorbed, as V.8 is supposed to absorb it.

Comparing when each side first enters every Phase 2-4 transmit state shows the
answerer is **ahead for most of the call** and loses it all at one handover:

| TX state | orig | answ | answ - orig |
|---|---|---|---|
| `Tx_S` | 6.206 | 3.809 | **-2.397** |
| `Tx_SBar` | 6.984 | 3.841 | **-3.143** |
| `Tx_PreMD` | 6.246 | 3.849 | -2.397 |
| `Tx_MD` | 6.261 | 3.857 | -2.404 |
| `Tx_PP` | 6.992 | 4.587 | -2.405 |
| `Tx_Trn_Phase3` | 7.071 | 4.666 | -2.405 |
| `Tx_WaitForResEchoCalc` | 8.722 | 6.063 | -2.659 |
| `Tx_J` | 8.738 | 6.079 | -2.659 |
| **`Tx_Trn_Phase4`** | 9.499 | 9.801 | **+0.302** |
| `Tx_MP` | 11.388 | 11.936 | +0.548 |
| `Tx_B1` | 11.809 | 12.356 | +0.547 |
| `Tx_Data` | 11.840 | 12.396 | +0.556 |

The crossover is between `Tx_J` and `Tx_Trn_Phase4`:

    answerer    Tx_J 6.079 -> Tx_Trn_Phase4 9.801   = 3.72 s
    originator  Tx_J 8.738 -> Tx_Trn_Phase4 9.499   = 0.76 s

The answerer sits for **3.7 s** between J and Phase 4 training while the
originator takes **0.76 s**. It is waiting for the originator, which is 2.7 s
behind at that point. When the originator finally arrives, the answerer starts
Phase 4 **0.30 s after** it, and that gap widens to 0.55 s by MP -- which is the
0.563 s lag measured at E_DET.

So the sequence is: the originator is slow through Phases 2 and 3, the answerer
waits for it, and the act of waiting leaves the answerer permanently ~0.3 s
behind from Phase 4 onwards -- after which the originator reaches E_DET first
and times out waiting for a peer it left behind.

Two questions follow, and they are different from item 3 as originally posed:

1. **Why is the originator 2.4 s slower through Phases 2 and 3?** That is the
   root of the whole thing; the Phase 4 lag is a consequence of it.
2. **Why does the handover cost 0.3 s?** If the answerer resumed in step with
   the originator rather than 0.3 s behind, the originator would not out-run it.

## RETRACTION: the cross-role timing comparisons are not valid

The two preceding sections -- "the originator is ~550 ms AHEAD" and "where the
550 ms comes from: the Phase 3 -> 4 handover" -- compare timestamps that are not
on a shared time base. They must not be relied on.

`src/newer_services.c` has **three separate time origins**, each a
function-static initialised on first use:

    line 405  static struct timespec t0;    -> [hsf-new:state]
    line 675  static struct timespec t0;    -> [hsf-new:txstate]
    line 653  static struct timespec r0;    -> [hsf-new:rxsym]

and the originator and answerer are **separate processes**, so each holds its
own copy of each. The originator's `t=0` is its own first state transition; the
answerer's is its first, which happens later in absolute terms because the
originator goes off-hook and dials first -- off-hook at block 251 against block
565, about **2.5 s** apart.

That 2.5 s is almost exactly the "2.4 s" offset reported across every Phase 2
and 3 state, and a near-constant offset across an entire phase is precisely what
a shifted origin looks like rather than a protocol effect. So:

- The claim that the answerer is 2.4-2.7 s ahead through Phases 2 and 3 is
  **unverified** and probably an artefact.
- The 0.302 s handover cost and its growth to 0.548 s are **unverified** for the
  same reason.
- The interleaved RX/TX timeline is worse: it mixed the `rxsym` and `txstate`
  origins **within a single process** as well as across the two, so "the
  receiver reached E_DET while the peer was still in Tx_MP" does not follow
  from that data either.

What survives:

- **`dwell=` is still sound.** It is a delta against the previous timestamp in
  the same stream, so the constant 1.103 s / 1.262 s data-mode dwell and the
  ~13.18 s retrain period stand.
- **The E_DET counter and deadline are sound.** They are engine fields in
  symbols, read directly, not host timestamps -- so the 8-symbol shortfall
  stands.
- **The state SEQUENCES are sound.** Which states each side reaches, and in what
  order within one stream, does not depend on the origin. The originator
  reaching 24 then 28 while the answerer reaches 24, 25, 26 is unaffected.

The fix is a shared base. The **block counter** is the right one: the parent
drives both children one block per iteration, so "block N" is the same moment in
both children. Nothing derived from cross-role wall-clock timestamps should be
believed until re-measured against it.

## Re-measured on a shared clock: the lead-lag story is dead

The retraction above was right that the timestamps were not comparable, but
wrong about the size and the direction of the error. Re-measured three
independent ways -- a block counter published by the parent loop, stderr
write-ordering (both children write unbuffered to the same fd, so file order is
a global time order), and the audio itself -- all three agree, and the origin
skew is **-0.50 s, not -2.5 s, and it goes the other way**. Correcting it makes
the Phase-3 gap **larger**: 2.397 s becomes **2.920 s**.

The skew is also **config-dependent** -- -0.500 s at `HSF_WORKER_MIN_MS=500`,
-0.750 s at 250 -- so it must be re-derived per run and never hardcoded.

### The two sides ARE in step through V.8 and Phase 2

On the block clock, to zero blocks:

| event | answ blk | orig blk | diff |
|---|---|---|---|
| engine init (idx 0x00) | 1419 | 1482 | +63 blk (the clock skew itself) |
| V.8 start (idx 0x01) | 1546 | 1546 | **0** |
| tone A / tone B | 1554 | 1554 | **0** |

Nothing is lost before `Tx_S` and nothing accumulates within Phase 2. The
"originator is 2.4 s slower through Phases 2 and 3" premise is therefore wrong:
**it is not slow, it starts later.**

### The 2.92 s is V.34 Phase-3 sequencing, and it decomposes exactly

    answ Tx_S 1899 -> answ Tx_J 2185 = 286 blk (2.288 s)  answerer transmits Phase 3
    answ Tx_J 2185 -> orig Tx_S 2264 =  79 blk (0.632 s)  JDET + CallWaitAfterRxGotJ
                                       ---------
    answ Tx_S 1899 -> orig Tx_S 2264 = 365 blk (2.920 s)

Nothing is left over. The originator emits **exact digital silence for 3.215 s**
while the answerer trains, and the answerer is silent for 2.954 s while the
originator trains; each side's Phase-3 burst is the same length (3.05 s vs
3.14 s). The blob names the wait itself: `CallWaitJ` (0x1a) ->
`CallWaitAfterRxGotJ` (0x1b) -> `CallWaitPh3_10ms` (0x1c) -> `Tx_S`.

**The lock is exact in all 4 cycles, to the block** -- 286 / 79 / 71 blocks
every time. So the retrains are not timing drift.

*Unverified:* that this ordering is V.34's mandated Phase 3 (answer modem sends
S/Sbar/PP/TRN/J first, call modem waits for J). It is recall, not checked against
the spec. If it is spec behaviour the offset leaves the investigation for good;
if it is blob-specific it stays a candidate.

### Commit 13e09a1 does not survive

"The originator fails because it is 550 ms AHEAD" carried the same origin error.
On the block clock:

- orig E_DET at blk 2969, answ E_DET at blk 2976 -- **7 blocks (56 ms) apart,
  not 550 ms.**
- The originator had its peer in `Tx_Data` from blk 2981 until its own IDLE at
  blk 3105 -- **124 blk = 0.992 s of peer data-mode signal.**
- The answerer advanced 24 -> 25 in **10 blk (80 ms)**, with its peer in
  `Tx_Data` for only **2 blk (16 ms)**.

So the originator had roughly **twelve times** the peer-signal exposure the
answerer needed, and still failed. "Loses by a hair because it got there first"
is dead, and so is the 484 ms figure it rested on.

What replaces it is cleaner and harder to explain away: **both receivers enter
E_DET within ~56 ms of each other, both with the peer in data mode, and only one
of them advances.** The fault is now fully separated from any timing story.

### Also confirmed

The transport is exactly what it claims to be: `answerTX(+2560) ==
originatorRX` and `originatorTX(-2560) == answerRX`, sample-for-sample, over
10 s windows at 20 s, 40 s and 100 s -- zero differing samples, a pure 20-block
file offset, zero transport delay. And the added instrumentation is
non-perturbing: the run carrying it still reached `CONNECT 33600`.

## The exchange ran 0.8 % fast, and fixing it moves the receiver

`newer_mode.c` computed the real-time period of one block as

    (1000000L / LINK_RATE) * LINK_BLOCK_SAMPLES

`1000000/16000` is **62.5**, truncated by integer division to 62, so the period
was `62 * 128` = **7936 us instead of 8000**. The exchange ran **0.8 % fast**,
and the blob's wall-clock timers therefore saw 0.8 % less wall time per block of
audio than real hardware would deliver. Multiplying before dividing fixes it:

    (1000000L * LINK_BLOCK_SAMPLES) / LINK_RATE

That is not cosmetic. With the correct 8000 us period, on an otherwise identical
run:

| | 7936 us | 8000 us |
|---|---|---|
| originator RX states reached | ..., 21, 24, **28 IDLE** | ..., 21, 24, **25** |
| retrains | 7 | **1** |
| answerer | `CONNECT 33600` | `CONNECT 33600` |

**The originator's receiver leaves E_DET for the first time in this
investigation**, and the knock-back to IDLE stops. It still does not reach 26
DATA and the call still ends `NO CARRIER`, so this is not the whole fault -- but
it is the first change that moves the receiver rather than rearranging the
symptoms, and it is a plain harness bug rather than a tuning constant.

### Corrections this brings with it

- **The 0.302 s handover cost does not exist.** It was the same origin artefact:
  the two streams' origins are 63 blocks = 0.500 s apart, and reconstructing the
  whole table as `(delta_blocks * 7.936 ms) + 500 ms` reproduces **every row to
  <= 1 ms**. On the shared clock the answerer enters Phase 4 **25 blocks
  (0.20 s) AHEAD** and never falls more than 56 ms behind.
- **`D` is not a constant** -- measured 63, 63, 63, 64, 62, 102 blocks across
  configurations -- so it must never be applied as a fixed 0.5 s correction.
- **The E_DET failure is not a lead/lag race and not starvation.** The
  originator sits in E_DET for 136 blocks (1.088 s) with the peer transmitting
  in data mode for **124 of them**; the answerer leaves after 10 blocks having
  had only 12 blocks of peer data mode. With +100 ms one-way delay the
  originator's lead doubles and nothing changes. Retire "the originator is early
  and times out".
- **My worry about intra-process comparisons was wrong.** The first `rxsym` and
  first `txstate` land on the *same block* in every run, so `r0 == t0` and
  intra-process rxsym/txstate comparisons were sound. The correct warning is
  narrower: lines from the two processes interleave in the shared stderr, so
  pair them by `role=`, never by adjacency.
- The transport is symmetric to the sample: orig->answ **+20.0 blocks**,
  answ->orig **-20.0 blocks**, both at correlation **1.000000**. The +/-20 is a
  capture-*file* offset -- the answerer drops 19-20 capture blocks around
  off-hook (originator drops 0), all before block 1000 and none in the V.34
  window.
- **The "propagation delay 0-30 ms" elimination should be rechecked** if it was
  measured by comparing the two children's WAVs, since that baseline was off by
  ~160 ms.

### Timers separated by what clock they run on

Sample-counted, identical at 7936 and 8000 us and at both worker rates -- so not
wall-clock timers: answerer entry->`SECOND_TRN` floor **41 blocks**;
`SECOND_TRN`->`MP` **228** (answerer) / **233** (originator); originator's own
J->P4 **96**. Model, exact in every configuration tested:

    answ SECOND_TRN = max(own P4 + 41, peer P4 TX + one_way_delay + 16)

measured 41 / 47 / 54 blocks at 0 / 50 / 100 ms one-way delay. The only
wall-clock-sensitive quantity in the handover is the answerer's peer-J -> Phase-4
reaction (71 / 75 / 83 blocks across configurations), so that one runs through
the worker/RTMgr rather than the symbol clock -- and it alone sets the sign of
the MP offset. **Still open.**
