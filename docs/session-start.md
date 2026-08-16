# What gates the start of a modem session

Reverse-engineered from `PCI_56K_V2/{mod_dev_mgr,mod_session_ctrl,mod_octopus,mod_basic2}.o`
(32-bit ELF relocatables, GCC 2.x, full symbols).

Address convention: bare hex = section-relative offset in the named object, as printed by
`objdump -dr`. `(dm)` = `mod_dev_mgr.o`, `(sc)` = `mod_session_ctrl.o`,
`(oc)` = `mod_octopus.o`, `(b2)` = `mod_basic2.o`.

---

## 0. Executive summary

| # | finding | confidence |
|---|---|---|
| A | `HW_HookInterrupt` / `HW_EnableInterrupts` are **never supposed to be called** by a synthetic backend. Not a symptom. | **proven** |
| B | `HW_ModemMonitor`/`ModemControl`/`ModemConfigure` need to do **nothing**. The real `mod_basic2` implementations are near-no-ops and never write through their pointers. Our stubs are already correct. | **proven** |
| C | Tx Line silence is *produced deliberately* by `SignalMgrEpilogue` whenever no element called `SignalMgrTxBuffUpdated`. "Tx ring all zero" means **no element is producing**, not that the pump is dead. Between ATD and dial tone the only active element is a *detector*, so zeros are the **correct** output there. | **proven** |
| D | `DevMgr_Control(dev, 0xA, relay)` — the off-hook call — runs `SignalMgrReset` (which zeroes **all four FIFO cursors** and re-prefills Tx with 256) and then `HW_Wakeup`, *before* it calls `HW_SetDAARelay`. `hwloop.c` ignores `HW_Wakeup`, so **our ring cursors permanently desynchronise from the engine's at the moment of ATA/ATD**. | **proven** |
| E | `hwloop.c`'s `HW_VoiceChannelsSupported` returns **1**; the real one returns **0**. That sets `sigmgr[0] = 1` and turns on every voice code path with a voice sample count of 0. | **proven** |
| F | NO DIALTONE is a plain timeout (`DialtoneWaitTime`, config item `0x10F`, × 100 ms) armed by `DialerDialString`, cancelled only by a **tone detector firing on received samples**. **ATX has no effect on it in this build** — the `X` value lives in config item `0x14B` and is read only by the DTE result-code formatter. | **proven** |
| G | `ATA` without a prior RING does **not** answer: `AnswerStart` requires `S1 != 0` or a live ring indication, otherwise it arms a ring-burst notification and waits. | **proven** |

---

## 1. `HookInterrupt` (export slot 2) and `EnableInterrupts` (slot 8): a red herring

The export table is confirmed from `mod_basic2.o`'s `.data` relocations (`+0x20`…`+0x7c`,
`GetBasic2Funcs` returns `pExportFunctions` at `b2 200`). Slot order in `hwloop.c` is
correct.

```
00000028 R_386_32  HW_HookInterrupt__FPc          <- slot 2
00000040 R_386_32  HW_EnableInterrupts__FPc       <- slot 8
```

**Nothing outside `mod_basic2.o` ever calls them.** In the original driver they are reached
only through `CBasic2Hardware`'s own C++ vtable, from inside `mod_basic2`:

* `CHardware::Init` (b2 `3c8`) calls `vtable[0x0c]` = `HookInterrupt` and `vtable[0x38]` =
  `DisableInterrupts` at its tail (b2 `45e`ff), i.e. *inside* `HW_Init`.
* `CBasic2Hardware::HWActivate` (b2 `1204`) calls `vtable[0x34]` = `EnableInterrupts` at
  b2 `129f`; `HWActivate` is reached from `Wakeup` (b2 `2041`), i.e. *inside* `HW_Wakeup`.

`EnableInterrupts` itself (b2 `18fc`) only pokes PCI register 8 with `m_IntMask`;
`DisableInterrupts` (b2 `1924`) is `push %ebp; mov %esp,%ebp; pop %ebp; ret` — an empty
stub.

Corroboration from the caller side: an exhaustive scan of `mod_dev_mgr.o` finds no
`call *%eXX` whose register was loaded from `hwIf + 0x08` or `hwIf + 0x20`. The 12
hardware slots actually used are the ones already listed in
`docs/sample-pump-contract.md` §5.1.

> **Action: none.** Delete this from the suspect list. A synthetic backend owns its own
> "interrupt" source, so the driver has no reason to ask for one.

---

## 2. How Tx samples get into the Tx Line ring — and why ours are zero

### 2.1 The per-tick loop

`HW_IntHandler` (dm `3dc`), called once per 128-sample block:

```
415: SignalMgrPrepareFifos(dev->sigMgr, nLine, nVoice)
4a4: while ((n = SignalMgrProlouge(dev->sigMgr)) != 0) {
420-45c:  once: delay = SignalMgrGetSwitchDelay(...); if (delay) hwIf[19](hwObj, delay)
470-48c:  for (i = 0; i <= 9; i++)
             if (*(int*)(dev + 0x50 + 12*i) == 1)      /* elem[i].active */
                 ElementApply(*(void**)(dev + 0x48 + 12*i));
495:      SignalMgrEpilogue(dev->sigMgr)
     }
```

Element slot layout, stride 12, base `dev+0x48`: `{ +0 = element*, +4 = type, +8 = active }`.
`Epilogue`'s return value is **discarded** (`49a: add $0x4,%esp`, no test).

### 2.2 The loop *does* run — `CSampleRegulator` proves it

`SignalMgrProlouge` (dm `29c0`) returns `SamplerRegGetNumOfSamplesToSend`, i.e.
`GetNumOfSamplesToSend__16CSampleRegulator` (dm `9968`):

```
996e: edx = this->[0x10]         ; pending samples
9971: if (edx < 0) return edx
9980: if (edx < this->[0x04]) return 0      ; threshold = 0x20 = 32   (mode 1)
9990: eax = this->[0x08]                    ; max       = 0x100 = 256 (mode 1)
9993: if (edx < eax) eax = edx & ~(this->[0x0c] - 1)   ; quantise to 16
999e: edx -= eax ; this->[0x10] = edx ; return eax
```

`Init__16CSampleRegulator` (dm `9880`) sets `[0]=0x40, [0xc]=0x10` then `SetMode(1)` →
`[4]=0x20, [8]=0x100`. `InsertSamples` (dm `992c`) does `this->[0x10] += n`.

So with our 128 samples/tick: first iteration returns 128 (`128 & ~15 = 128`), second
returns 0 (`0 < 32`). **Exactly one element pass per tick.** Confidence: proven.

### 2.3 Where silence comes from

`SignalMgrEpilogue` (dm `2a74`):

```
2a96: cmpl $0x0,0x3090(%ebx)      ; "Tx line buffer was updated" flag
2a9d: jne  2ab8
2aa9-2ab0: OsMemSet(sigmgr+4, 0, 2 * [0x2020])    ; ZERO the Tx working buffer
2ae7-2af3: FifoWrite(txLineFifo, [0x2020], sigmgr+4)
```

`0x3090` is written `$0` by `SignalMgrProlouge` (dm `2a29`) at the start of every pass and
`$1` **only** at dm `2ccd`, inside `SignalMgrTxBuffUpdated` (dm `2ca4`).

`SignalMgrTxBuffUpdated` has exactly two call sites, both element `Apply` functions:

| caller | call site |
|---|---|
| `Element_DataModemApply` (dm `6008`) | dm `60e4` |
| `Element_CToneApply` (dm `9ed0`) | dm `9fc3` |

and `SignalMgrGetBuff` (dm `2b4c`) at dm `605f`, `6075`, `9f2f`, `9f5f`, `9f8f`.
`SignalMgrGetBuff(sigmgr, id, &pBuf, &nSamples)` (jump table at `.rodata+0x1c4`):

| id | buffer | count field |
|---|---|---|
| 0 | Rx Line, 16 kHz — `sigmgr+0x804` | `[0x201c]` |
| 1 | **Tx Line** — `sigmgr+4` (or `+0x3098` once updated) | `[0x2020]` |
| 2 | Rx Voice — `sigmgr+0x1804` | `[0x2014]` |
| 3 | Tx Voice — `sigmgr+0x1004` (or `+0x3898`) | `[0x2018]` |
| 4 | Rx Line **decimated** — `CInputDecimator_Apply` into `sigmgr+0x2078` (dm `2c22`) | `[0x3080]` |
| 5 | Rx Voice decimated — `sigmgr+0x2878` (dm `2c6f`) | `[0x3084]` |

**Conclusion (proven):** the Tx Line ring is filled with zeros on every tick unless an
element with `active == 1` runs and reaches its `SignalMgrTxBuffUpdated` call. An
all-zero Tx ring is *correct behaviour* while no element is active. The question is not
"why is Tx zero" but "why is no element active".

### 2.4 Who sets `elem[i].active = 1`

Exhaustive: only three writes of `$1` and one of `$0` to `dev+0x50+12i` exist in
`mod_dev_mgr.o`.

Slot field layout is proven by `FindPlaceOf` (dm `1ec`): it walks `ecx = base+4` comparing
`(%ecx)` against the requested **type** while requiring `(%ebx,%edx,1)` (the **element
pointer** at +0) to be non-NULL, stride 12. `FindFreePlace` (dm `1cc`) scans the same
stride for a NULL element pointer. So `{+0x48 elem*, +0x4c type, +0x50 active}` is
confirmed.

| site | function | element |
|---|---|---|
| dm `147c` (`$1`) | `DevMgr_SetDialMode` | `ElementCreate(dev+0x2fc, **2**)` — the **dialer** (dm `13c2`) |
| dm `1872` (`$1`) | `DevMgr_V8bisSet` | V.8bis element |
| dm `1df3` (`$1`) | `DevMgr_ActivateMsParams` | the **data modem**, type **0**, created by `DevMgr_ConfigureMsParams` (dm `1a9a`) |
| dm `207b` (`$1`) | `DevMgr_StartToneDetector` | the **tone detector**, type **3**, created by `DevMgr_CreateToneDetector` (dm `1eca`) — see below |
| dm `2152` (`$0`) | `DevMgr_StopToneDetector` | — |
| dm `1aba` (`$0`) | `DevMgr_V8bisCancel` | — |
| dm `eba` (`$0`) | `DevMgr_Control` code 9 | teardown |
| dm `1626`/`1643` (`$0`) | `DevMgr_CancelDialMode` | teardown |

The tone-detector case is easy to miss because it is written through an alias.
`DevMgr_CreateToneDetector` does **not** return an opaque handle — it returns the address
of the slot itself:

```
1f04: mov %esi,(%ebx,%edx,1)          ; slot.elem = element        (edx = dev+0x48)
1f0a: movl $0x3,0x4c(%ebx,%edx,1)     ; slot.type = 3              (edx = dev)
1f1b: lea 0x48(%edx,%ebx,1),%eax      ; RETURN &dev->elemSlot[i]
```

and `DevMgr_StartToneDetector(dev, hTone)` writes through that pointer on its success path:

```
1f49: mov 0xc(%ebp),%ecx ; 1f4f: mov %ecx,-0x20(%ebp)   ; hTone = &slot
1f71: mov (%ecx),%esi                                   ; esi = slot.elem
2031: ElementControl(slot.elem, 0, .data+0xf0 /* == 1 */)  ; arm the element
2039: test %eax,%eax ; je 2078                          ; non-zero -> unwind, return 1
207b: movl $0x1,0x8(%ecx)              ; *** slot.active = 1 -> dev->elem[i].active ***
```

`DevMgr_StopToneDetector` clears it symmetrically at dm `2152`.
`ElementControl(e, 0, &1)` reaches `Element_CToneControl` (dm `9e88`) code 0, which calls
`CInterpolator_InitParams(e->[0x14])` and sets `e->[0x830] = 1` — precisely the field
`Element_CToneApply` (dm `9eee`) requires to be non-zero before it does anything.

**So the tone-detector element is active and is applied on every tick.** Confidence:
**proven**.

---

## 3. The AT → hardware path, function by function

### 3.1 Common prologue (already working in the harness)

```
ComCtrlWrite (sc 9b30) -> ATPPutTxData -> AtInputThread / AtParseCmdLine (sc 4ee4)
    -> AtParseCmd (sc 4f2c) -> ParseTable (sc .rodata 0xf08) -> CmdATx
```

`atp+0x30` = SessionMgr interface, `atp+0x34` = session handle. SessionMgr interface slot
7 (`+0x1c`) = `SessionMgrControl`.

### 3.2 `ATD`

```
CmdATD (sc f0c)
  f18: if (atp->[0xcc] != 0) return 1                 ; already dialling
  copies the dial string to atp+0x1dc
  fb8: atp->[0x10] iface slot 6 -> ...Monitor(handle, 0, &x)
  fc3: atp->[0xc8] = 3 ; fd6: AtSetState(atp, 3)
  fe8: SessionMgrControl(session, 2, dialString)      ; *** code 2 = DIAL ***

SessionMgrControl (sc a190), jump table sc .rodata+0x1784, 12 entries:
  code 0 -> a1b0   code 1 -> a1f0   code 2 -> a240   code 3 -> a248
  code 4 -> a260   code 5 -> a228   code 6 -> a210   code 7 -> a283
  code 8 -> a2c0   code 9 -> a2c5   code 10 -> a2f7 (returns 2) code 11 -> a2f0

  code 2 (a240): CallProgressControl(cp, 0x0D, dialString)
  code 3 (a248): CallProgressControl(cp, 0x0E, arg)          ; ATA
  code 7 (a283): DataSessionControl(ds, 7, arg)              ; START TRAINING

CallProgressControl (sc 5ad0), jump table sc .rodata+0x1330, 17 entries
  code 0x0D (5b92):
      5b9c: ConfigMgr_UpdateConfiguration(cfg, 0x114, &1, 4)
      5bb0: DevMgr_Control(devHandle, 5, 1)                  ; originate = 1
      5bc2: DialerDialString(cp, dialString)
  code 0x0E (5bd0):
      5bda: ConfigMgr_UpdateConfiguration(cfg, 0x114, &0, 4)
      5bee: DevMgr_Control(devHandle, 5, 0)                  ; answer = 0
      5bff: AnswerStart(cp)
```

`DevMgr_Control` (dm `cf8`) accepts **only** codes 5, 9 and 10; everything else returns 2.
Code 5 (dm `e50`) is nothing but `ConfigMgr_UpdateConfiguration(cfg, 0x114, &arg, 4)`.

`DialerDialString` (sc `7b40`) — the whole ATD gate chain, in order:

| addr | step | failure effect |
|---|---|---|
| `7b69` | `CPReadConfiguration(cp)` | non-zero → return 1, nothing happens |
| `7b7a` | `StopRingDetector(cp)` | — |
| `7b91` | `ConfigMgr_QueryConfiguration(cfg, **0x10F**, &b, 1)` → **DialtoneWaitTime** | non-zero → cleanup, return 1 |
| `7bb2` | `CPPrepareCadenceDetector(block, cp->[0x3c], 0x1B, 0)` → `cp->[0x54]` | 0 → cleanup |
| `7be5` | `CPStartDebouncer(block, cp->[0x3c], 0x1B, *(u16*)cp->[0x8c], 1, **DialerGotDialtone** (`7e54`), cp)` → `cp->[0x60]` | 0 → cleanup |
| `7c0c` | `CdncDetMonitor(cp->[0x54], 0, &x)`; `x == 0` → cleanup | |
| `7c3c` | register StatMgr notification `{code 4, cb DialerGotBusy (8914)}` → `cp->[0x74]` | 0 → cleanup |
| `7c57` | `CdncDetControl(cp->[0x54], 0, 0)` | non-zero → cleanup |
| `7cc6`/`7ce8` | create two RT timers → `cp->[0xcc]`, `cp->[0xc8]` | 0 → cleanup |
| `7d29` | **start timer `cp->[0xcc]` with `{timeout = b*100 ms, cb = DialerNoDialtone (88d8)}`** | non-zero → cleanup |
| `7d3e` | `DevMgr_CreateToneDetector(devHandle, 0)` → `cp->[0x48]` | 0 → cleanup |
| `7d55` | `DevMgr_StartToneDetector(devHandle, cp->[0x48])` | — |
| `7d65` | **`DevMgr_Control(devHandle, 0x0A, 3)` — go off-hook** | non-zero → cleanup |
| `7d74` | `CPSetSpeaker(cp, 1)`, return 0 | |

The timeout constant: `7c92-7cb0` computes `(b*5)*5*4 = b*100`, i.e.
**`DialtoneWaitTime` is in units of 100 ms**. 5 s observed ⇒ the NVM default is 50.

If the tone detector never fires, `DialerNoDialtone` (sc `88d8`) →
`DialerEndDial(cp, 4)` (sc `8a78`):

```
8a86: CPSetSpeaker(cp, 0)
8a90: DevMgr_Control(devHandle, 0x0A, 4)     ; *** relay 4 = on-hook ***
8aa0: DevMgr_Control(devHandle, 9, 0)        ; destroy element
8ad2: reason 4 -> StatMgr event 9  = NO DIALTONE
      reason 3 -> event 0xC  (BUSY)   reason 2 -> event 0xA (NO CARRIER)
8afa: DialerComplete(cp)
```

**This resolves the "code=4 on the originating side" observation.** Relay 3 (off-hook)
*must* have been issued first at `7d65`; relay 4 is the NO DIALTONE hang-up five seconds
later. Confidence: proven by construction — the NO DIALTONE timer is armed at `7d29`,
strictly before the relay-3 call at `7d65`, and every earlier failure path tears the timer
down at `7d8a`.

On success the flow continues
`DialerGotDialtone (7e54) → DevMgr_SetDialMode (7f82, DevMgr iface +0x6c) →
DialerDialDigit (7ffc) → … → DialerComplete`, and eventually
`SessionMgrControl(session, 7, …)`.

### 3.3 `ATA`

```
CmdATA (sc 105c) -> SessionMgrControl(session, 3, ...) -> CallProgressControl(cp, 0x0E)
   -> AnswerStart (sc 5400)
```

`AnswerStart`:

```
540b: CPReadConfiguration(cp)                      ; non-zero -> return 1
5424: ConfigMgr_QueryConfiguration(cfg, 0x0D, &s1, 1)   ; item 0x0D == S-register S1
5443: StatMgr Monitor(handle, cp->[0x3c], 0x1A, &ringInfo)  ; non-zero -> return 1
5466: create RT timer -> cp->[0x44]                ; 0 -> return 1
5479: if (s1 != 0)      goto AnswerRingSeenGoToTraining
547f: if (ringInfo != 0) goto AnswerRingSeenGoToTraining
5490: else register notification {0x1A, AnswerRingBurstGone (550c)} -> cp->[0x40]
      and RETURN 0 — the modem is now just waiting for a ring, silently.
```

> **This is the answering-side gate.** With no ring ever delivered and `S1 == 0`, `ATA`
> returns no result code and emits nothing — exactly the reported symptom. Note `ringInfo`
> (`-0x1c(%ebp)`) is **not initialised before the call**; if a stubbed StatMgr Monitor
> returns 0 without writing it, the branch is decided by stack garbage. That is a plausible
> explanation for the answering side having reached relay 3 in one run and being able not
> to in another. Confidence for the gate: proven. For the uninitialised-local theory:
> medium (the disassembly shows no initialising store; whether our StatMgr stub writes it
> is a harness question).

`AnswerStartTraining` (sc `55cc`):

```
55d9: CPSetSpeaker(cp, 2)
55e9: DevMgr_Control(devHandle, 0x0A, 3)      ; off-hook  <-- the observed code 3
5636: start timer {S7 * 1000 ms, cb AnswerCarrierTimeout (56bc)}
564e: SessionMgrControl(session, 7, 0)        ; -> DataSessionControl(ds, 7, 0)
```

### 3.4 `DataSessionControl(ds, 7, …)` — the last mile to the datapump

Jump table sc `.rodata+0x1858`; code 7 → sc `ad40`. Gates in order:

| addr | step | on failure |
|---|---|---|
| `ad4d` | `ConfigMgr_DirectQueryConfiguration(cfg, **1**, &pMsConfig)` | → `abdf`, return 1 |
| `ad6d` | `ConfigMgr_DirectQueryConfiguration(cfg, **0x118**, &p2)` | → return 1 |
| `ad7d-adcc` | builds the 9-dword MS-params block at `-0x38(%ebp)` from those two pointers | |
| `ade3`,`adf0` | `StreamMgrConfigure(ds->[0x44], 1, …)`, `(…, 2, 0x10)` | |
| `ae07` | `DevMgr_Monitor(devHandle, **0x14**, &ds+0x34, 4)` | → return 1 |
| `ae26` | `ConfigMgr_QueryConfiguration(cfg, **0x16** = S10, &ds+0x54, 1)` | → return 1 |
| `ae34` | `DataSessionStartCarrierDetect(ds)` | → return 1 |
| `ae55` | **`DevMgr_ConfigureMsParams(devHandle, &msParams)`** (DevMgr iface `+0xa0`) | |
| `ae64` | **`DevMgr_ActivateMsParams(devHandle)`** (DevMgr iface `+0xb0`) | |

`DevMgr_Monitor` code `0x14` (dm `c2c`, table `.rodata+0x90`, index `0x14-6 = 0xe`) lands
at dm `c50`: `*pOut = dev->[0x10]`, `esi` stays 9 so no `ElementMonitor` is attempted, and
it always returns 0. **Not a gate.** (Codes 9, 0xA, 0xB, 0x10–0x13 return 2.)

`DevMgr_ConfigureMsParams` (dm `1a20`):

```
1a3c: FindFreePlace(dev+0x48)      ; == 10 -> return 1
1a61: ConfigMgr_QueryConfiguration(cfg, 0x14F, &b, 1)    ; 0x14F = bSpeakerM (ATM value)
      b == 0 || b == 3  ->  hwIf[10] HW_SetSpeakerVolume(hwObj, 0)
      else              ->  hwIf[10] HW_SetSpeakerVolume(hwObj, 1)
1a9a: ElementCreate(dev+0x2fc, **0**)   ; type 0 = data modem;  0 -> return 1
1aae: dev->elem[i] = e ; type = 0 ; active = 0
1ac9: ElementConfigure(e, 4, msParams)
1ad5: ElementConfigure(e, 8, dev->[0x1c])
1ae1: ElementConfigure(e, 0x12, dev->[0x44])
```

`DevMgr_ActivateMsParams` (dm `1b4c`):

```
1b73: FindPlaceOf(dev+0x48, 0)      ; == 10 -> return 1  (needs the type-0 element)
1bc9: ElementCommonConfigure(dev, e)
1bd5: ElementInit(e)                ; non-zero -> ElementClose, return 1
1c05: ElementMonitor(e, 0, &h)
      three StatMgr notification registrations: codes 0x00, 0x17, 0x3A
1d8c: hwIf[5] HW_ModemMonitor(hwObj, **0x19**, NULL, &val)   ; val pre-set to 0 at 1b55
1da0: if (val == 0) val = 0x100                              ; <<< DEFAULTED
1dba: ElementControl(e, 4, &val)
1dcd: ElementControl(e, 0, .data+0xf0 /* == 1 */)            ; non-zero -> return 1
1df3: dev->elem[i].active = 1        ; *** the datapump now runs every tick ***
```

`ElementCommonConfigure` (dm `384`) is what hands the element the sample plumbing:

```
396: ElementConfigure(e, 0, dev->[0x40])   ; the SignalMgr object
3a5: ElementConfigure(e, 3, dev->[0x348])
3ae: ElementConfigure(e, 7, dev)
3be: ElementConfigure(e, 5, DevMgrWriteCallBack)
3cb: ElementConfigure(e, 6, DevMgrReadCallBack)
```

---

## 4. `HW_ModemMonitor` / `ModemControl` / `ModemConfigure` — nothing is expected

This is the clean answer to question 3. **Confidence: proven, from `mod_basic2.o` itself.**

### `CBasic2Hardware::ModemMonitor` (b2 `17c4`)

```
17c4: push %ebp ; mov %esp,%ebp ; mov %esp,%ebp
17c9: mov $0x1,%eax
17ce: pop %ebp ; ret
```

Six instructions. It ignores the code and **never writes through either pointer**. The
only call site in the whole driver is `DevMgr_ActivateMsParams` dm `1d9b` with code
`0x19`, and dm `1da0`–`1da6` explicitly substitutes `0x100` when the output is left at 0:

```
1d89: lea -0x1c(%ebp),%ebx        ; local, set to 0 at 1b55
1d92: push $0x19                  ; code
1d9b: call *%eax                  ; hwIf[5]
1da0: cmpl $0x0,-0x1c(%ebp)
1da4: jne  1dad
1da6: movl $0x100,-0x1c(%ebp)     ; the hardware always leaves it 0, so this always fires
```

So on real hardware the value handed to `ElementControl(e, 4, &val)` is *always* `0x100`.
`hwloop.c`'s stub is byte-for-byte equivalent. **No change required.**

### `CBasic2Hardware::ModemConfigure` (b2 `189c`)

Handles exactly two codes and always returns 1:

```
18a8: cmp $0x15F92 -> stores *(u16*)pIn at this+0x14C, printk
18af: cmp $0x15F93 -> stores *(u16*)pIn at this+0x14E, printk
      anything else: fall through, return 1
```

Those are precisely the two calls `DevMgr_Open` makes (dm `9ef`, `a06`), with values taken
from config items around `0x17D`. Neither field is read anywhere else in `mod_basic2.o`
except as a codec constant. **No change required.**

### `CBasic2Hardware::ModemControl` (b2 `17d0`)

Handles codes `0x7D2` and `0x7D3` only, both of which just rewrite bits of codec control
registers `0x8000` / `0x4000` via `Get20410Ctrl` / `Set20410Ctrl`. Returns **1** when
handled, **0** otherwise (b2 `1890`). Additionally gated on
`HwData & 0x101 == 0x100` and `this+0x224 != 0`. **`HW_ModemControl` is not called at all
from `mod_dev_mgr.o`** (confirmed by the two-step indirect-call scan). Optional cosmetic
change: return 0 for unrecognised codes.

---

## 5. `DevMgr_Control(dev, 0x0A, relay)` — the off-hook path in full

dm `d28`–`e44`. `gRelays` is a 12-dword table at `mod_dev_mgr.o` `.data+0`:

```
ff 00 00 00  ff 00 00 00  fe 00 00 00  fa 00 00 00
fd 00 00 00  ff 00 00 00  f9 00 00 00  fb 00 00 00
fa 00 00 00  fb 00 00 00  00 00 00 00  00 00 00 00
```
i.e. `gRelays[0..11] = {0xFF,0xFF,0xFE,0xFA,0xFD,0xFF,0xF9,0xFB,0xFA,0xFB,0,0}`.

```
d31: ebx = gRelays[relay]
d38: ebx &= gRelays[0]                  ; = 0xFF

d3e: if (relay == 3) {                                  ; off-hook only
d58:     ConfigMgr_QueryConfiguration(cfg, 0x14F, &b, 1)   ; bSpeakerM = ATM value
d67:     hwIf[10] HW_SetSpeakerVolume(hwObj, (b == 0 || b == 3) ? 0 : 1)
     }

d94: if (relay in {2,3,8,9,10,11}) {
db0:     LinuxScrWakeup()
dbc:     SignalMgrReset(dev->[0x40])           ; <<<<<< see 5.1
dc5:     BufSchemeReset(dev->[0x44])
dd4:     hwIf[12] HW_Wakeup(hwObj)             ; <<<<<< see 5.1
dda:     BufSchemeProlongDelay(dev->[0x44])
     } else if (relay in {4,5,6,7}) {
e03:     hwIf[11] HW_Sleep(hwObj)
e0c:     BufSchemeReset(dev->[0x44]) ; LinuxScrSleep()
     }

e2e: hwIf[14] HW_SetDAARelay(hwObj, 0,     gRelays[0])   ; the observed "code 0"
e3f: hwIf[14] HW_SetDAARelay(hwObj, relay, ebx)          ; the observed 3 / 4
```

Relay-code semantics, inferred from usage (confidence **high**, not proven from an enum):
`3` = off-hook (`DialerDialString` `7d65`, `AnswerStartTraining` `55e9`),
`4` = on-hook (`DialerEndDial` `8a90`). The Wakeup/Sleep partition above is **proven**.

### 5.1 `SignalMgrReset` resets the FIFO cursors — and we ignore it

`SignalMgrReset` (dm `26ec`):

```
26fa: FifoReset(txLineFifo)     2706: FifoReset(rxLineFifo)
2712: FifoReset(txVoiceFifo)    271e: FifoReset(rxVoiceFifo)
272f: FifoPut(txLineFifo,  0x100)
2740: FifoPut(txVoiceFifo, 0x100)
274f: SamplerRegReset(sigmgr->[0x2074])
```

`FifoReset` (dm `9800`) → `CFifo::Reset` (dm `64f0`):

```
64f6: this->[0x13c] = 0x400     ; m_Size    = 1024
6500: this->[0x138] = 0         ; m_ReadIdx = 0
650a: this->[0x134] = 0         ; m_WriteIdx= 0
6514: this->[0x130] = 0         ; m_Count   = 0
```

The ring **contents are not cleared**, only the cursors.

Consequence: at the moment the modem goes off-hook, the engine's view of every ring snaps
back to the state described in `sample-pump-contract.md` §3.4 — Rx Line read index 0, Tx
Line read index 0 / write index 256. In the original driver the matching hardware-side
reset happens inside `HW_Wakeup` → `CBasic2Hardware::Wakeup` → `HWActivate`
(b2 `1213`–`1237` set all four DMA positions back to the ring base).

`hwloop.c`'s `HW_Wakeup` (line 211) is `return 1;` and `hwloop_tick` (line 297) keeps
`h->cursor` free-running. **After ATA/ATD our deposit/fetch cursors are offset from the
engine's by `(ticks_since_start * 128) mod 1024`.** Even once an element starts producing,
we would be fetching from the wrong quarter of the ring, and the engine would be reading
our Rx block from the wrong place. Confidence: **proven** (both halves of the reset are in
the disassembly; the omission is visible in our source).

---

## 6. NO DIALTONE, and why ATX3 does not help

### 6.1 The config-item dictionary

`mod_octopus.o`'s NVM defaults are registered by a long run of
`RegisterConfigItem(handle, itemId, &default, size)` calls (`oc 2181`–`2ac7`, the tail of
the `NVMMgr_RestoreAllConfig` compilation unit; each is
`push size ; push $.data+N ; push itemId ; push %esi ; call *%edi`). 54 items recovered.
Because the default data is symbolled, this is a complete item dictionary. Key entries:

| item | default at `mod_octopus.o .data` | size | meaning |
|---|---|---|---|
| `0x01` | `0x82c` `MsConfig` | 24 | modulation/speed config |
| `0x02` | `0x200` `ECConfig` | 20 | error control |
| `0x03` | `0x848` `DsConfig` | 16 | data session |
| `0x0C … 0x18` | `0x800` `bSRegs` + 0…12 | 1 | **S0 … S12** |
| `0x0C` | `bSRegs[0]` | 1 | **S0** — auto-answer ring count |
| `0x0D` | `bSRegs[1]` | 1 | **S1** — ring counter (the ATA gate) |
| `0x13` | `bSRegs[7]` | 1 | **S7** — wait for carrier, seconds |
| `0x16` | `bSRegs[10]` | 1 | **S10** — carrier loss |
| `0x10F` | `0x1f0` **`DialtoneWaitTime`** | 1 | × 100 ms |
| `0x110` | `0x1f4` `DialMode` | 4 | tone/pulse (ATT/ATP write it) |
| `0x113` | `0x1e8` | 8 | |
| `0x115` | `0x114` `CallProgressTimingConfig` | 8 | |
| `0x116` | `0x110` `CallProgressFlags` | 4 | |
| `0x117` | `0x862` | 4 | read by `CPReadConfiguration` |
| `0x118` | `0x868` | 12 | read by `DataSessionControl` code 7 |
| `0x14A` | `0x1f9` `DTEEcho` | 1 | ATE |
| `0x14B` | `0x1fa` `DTEConfig` | 4 | **ATQ/ATV/ATX/ATW live here** |
| `0x14E` | `0x828` `bSpeakerL` | 1 | ATL |
| `0x14F` | `0x829` `bSpeakerM` | 1 | ATM |
| `0x150` | `0x82a` `bPulseMB` | 1 | |
| `0x154` | `0x130` `DtmfGenParams` | 8 | |
| `0x156` | `0x140` `BusyCad` | 72 | busy cadence |
| `0x15A` | `0x1a0` `FaxCallCadence` | 72 | |
| `0x15C` | `0x874` `OEM_Flags` | 4 | |
| `0x17E` | `0xa98` `HwData` | 4 | matches `sample-pump-contract.md` §2 |
| `0x17F` | `0xa9c` `DaaType` | 1 | |

(Caveat: the extractor matched only the exact five-instruction
`push size / push $.data+N / push id / push %esi / call *%edi` shape. A registration site
with a different register allocation would be invisible to it. `CntryToneParams` `0x8a0`,
`OemToneParams` `0x8e0`, `ConstToneParams` `0x980` and `CntryTxlevelStruct` `0x878` were
**not found by this scan** — that is not the same as "not registered".)

### 6.2 What ATX actually does

`CmdATX` (sc `e30`):

```
e4d: ConfigMgr_QueryConfiguration(cfg, 0x14B, &dw, 4)   ; DTEConfig
e52: al = atp->[0x260]        ; the parsed X value
e5b: if (al > 4) return 1     ; ERROR
e5f: *((char*)&dw + 2) = al   ; byte 2 of DTEConfig
e74: ConfigMgr_UpdateConfiguration(cfg, 0x14B, &dw, 4)
```

Item `0x14B` is read at exactly four other places in `mod_session_ctrl.o`, all of them the
DTE result-code layer: `CmdATQ`/`CmdATV`/`CmdATW` (sc `d30`, `d54`, `d88`, `dac`, `de4`,
`e08`, `e68`), `CmdAmperV` (sc `1367`), and `DteReport` / `DteReportCarrier` /
`DteReportConnect` (sc `3f85`, `4051`, `41f5`). **It is never read by `DialerDialString`,
`CallProgressControl`, or anything else on the call-setup path.**

`DialerDialString` unconditionally arms the dial-tone debouncer (sc `7be5`) and the
`DialerNoDialtone` timeout (sc `7d29`). There is no branch on X.

> **Conclusion (proven):** in this build ATX only selects which result codes the DTE layer
> is allowed to print. It does **not** enable blind dialling. The only knob that shortens
> or removes the dial-tone wait is config item `0x10F` (`DialtoneWaitTime`), and nothing
> in the AT parser writes it.

### 6.3 What dial-tone detection depends on

`CPStartDebouncer(block, cp->[0x3c], **0x1B**, *(u16*)cp->[0x8c], 1, DialerGotDialtone, cp)`
(sc `7be5`) sits on top of `CreateDebouncer`/`debStart` (sc `106f0`, `10974`) and
`CdncDet*` (sc `ffec`…`1030c`), which in turn hang off the tone-detector element created
by `DevMgr_CreateToneDetector` (dm `1e8c`) — an element that receives the SignalMgr via
`ElementCommonConfigure` and whose `Apply` (`Element_CToneApply`, dm `9ed0`) pulls the
**decimated Rx Line** buffer with `SignalMgrGetBuff(sigmgr, 4, …)` (dm `9f2f`).

Per §2.4 that element **is** marked active by `DevMgr_StartToneDetector` (dm `207b`), so it
runs on every tick from the moment `DialerDialString` reaches sc `7d55`.

So dial-tone detection is **sample-driven**: it analyses what we put into the Rx Line ring.
It is *not* a timer, and it is *not* satisfied by a country profile alone (the profile only
supplies the expected frequencies/cadence). With an all-silence Rx ring it can never fire,
so `DialerNoDialtone` is inevitable. Confidence: **high** for "sample-driven" (proven that
the element is active and that its `Apply` consumes `SignalMgrGetBuff` id 4; the DSP inside
`tones_mod.o` was not disassembled). The exact tone parameters for detector type `0x1B`
and the origin of `cp->[0x8c]` are **not determined**.

Corollary, and it matters: during the dial-tone wait the only active element is a
*detector*, and `Element_CToneApply`'s detection branches never call
`SignalMgrTxBuffUpdated`. **An all-zero Tx Line ring on the originating side between ATD
and dial-tone detection is therefore correct, expected behaviour** — not evidence of a
broken pump.

---

## 7. Answers to the four questions

1. **`HookInterrupt`/`EnableInterrupts` call sites.** Only `CHardware::Init` (b2 `45e`
   region, `vtable[0x0c]`) and `CBasic2Hardware::HWActivate` (b2 `129f`, `vtable[0x34]`) —
   both *inside* `mod_basic2.o`, reached from within `HW_Init` and `HW_Wakeup`. No caller
   exists in `mod_dev_mgr.o` or `mod_session_ctrl.o` through `hwIf+0x08` / `hwIf+0x20`.
   Their never being called is correct and expected. **Stop investigating this.**

2. **ATD/ATA path.** See §3. `ComCtrlWrite → AtParseCmd → CmdATD/CmdATA →
   SessionMgrControl(2|3) → CallProgressControl(0x0D|0x0E) → DialerDialString | AnswerStart
   → … → SessionMgrControl(7) → DataSessionControl(7) → DevMgr_ConfigureMsParams +
   DevMgr_ActivateMsParams → element active → `Element_DataModemApply` produces Tx.`
   The originating side stops at `DialerNoDialtone` (sc `88d8`), five seconds after
   `DialerDialString` armed the timer at sc `7d29`. The answering side stops at
   `AnswerStart` sc `5490` (waiting for a ring) unless S1 or the ring monitor says
   otherwise.

3. **What the driver requires before it transmits.** An element with `active == 1`, which
   requires `DevMgr_ActivateMsParams` to have run to dm `1df3`. Nothing at all is required
   from `HW_ModemMonitor`/`ModemControl`/`ModemConfigure` — the reference implementations
   are no-ops and the one output the driver reads is explicitly defaulted (§4). Nothing on
   the paths traced in §3 reads a "loop current" or "line in use" indication back from the
   hardware layer — the DAA relationship is one-directional: the driver *tells* the DAA to
   go off-hook, it never asks. (Scope of that claim: every gate listed in §3.2–§3.4 plus
   all 12 `hwIf` call sites in `mod_dev_mgr.o`. `mod_session_ctrl.o` does contain
   `cdCheckPolarity` (sc `10520`) and `debIsCorrectPolarity` (sc `109e4`), but
   `cdCheckPolarity` compares a cadence detector's expected on/off status codes
   (`cd->[0x60]`/`cd->[0x64]`) against a reported status, or `OsMemCmp`s a buffer of length
   `cd->[0x5c]` — tone-status matching, not line polarity or loop current.)

4. **NO DIALTONE.** A timer, armed unconditionally by `DialerDialString`, with the timeout
   from config item `0x10F` (`DialtoneWaitTime`) × 100 ms; cancelled only by a
   sample-driven tone detector. ATX3 is irrelevant on this path (§6.2).

---

## 8. Prioritised changes to `hsfuser/src/hwloop.c` (and the harness)

Nothing below has been applied — `hsfuser/src` was left untouched as instructed.

### P0 — first, run the experiment that decides everything else

**Apply the two `hwloop.c` fixes immediately below this one first** (`HW_VoiceChannelsSupported`
→ 0, and `HW_Wakeup`/`HW_Sleep` cursor reset). Both are a handful of lines, both are proven
wrong against the reference today, and neither can break anything that currently works.
Running the decisive experiment on a backend with two known-wrong behaviours makes a
zero-Tx result uninterpretable — it could be the pump, or it could be finding D.

No element has ever been active in any harness run so far, which means **the sample pump
has never been exercised end to end**. Every other item below is speculative until one
element produces one non-zero sample. Bypass both call-setup gates at once by calling
`SessionMgrControl(session, 7, 0)` directly on both modems instead of
`SessionMgrControl(2)` / `SessionMgrControl(3)`:

* The session handle is reachable from the ComCtrl/AT-parser object at `atp+0x34`, with the
  interface at `atp+0x30`, slot 7 (`+0x1c`) = `SessionMgrControl` (§3.1).
* Code 7 is sc `a283`: `DataSessionInterface[0x14](ds, 1, streamMgr)`,
  `CallProgressConfigure(cp, 2, streamMgr)`, `StreamMgrConfigure(streamMgr, 0, dev)`,
  then `DataSessionControl(ds, 7, 0)` → `DevMgr_ConfigureMsParams` +
  `DevMgr_ActivateMsParams` → `elem[i].active = 1`.
* This is exactly what `AnswerStartTraining` does at sc `564e` and what the dialer
  eventually reaches; it needs neither a ring nor a dial tone.

**Two caveats.**

1. It does *not* go off-hook, so `SignalMgrReset` + `HW_Wakeup` never run. Nothing in
   `DevMgr_ConfigureMsParams` (dm `1a20`) or `DevMgr_ActivateMsParams` (dm `1b4c`) checks
   hook state, so it should still work — but issuing `DevMgr_Control(dev, 0x0A, 3)` first
   makes the cursor state match a real call, which is why the Wakeup fix has to be in
   place before you try this.
2. It skips `CallProgressControl(0x0D)`/`(0x0E)` entirely, so config item `0x114` — the
   originate/answer orientation — is never written (sc `5b9c` writes 1, sc `5bda` writes
   0). If both ends come up believing they are the answerer, training fails even with a
   perfect pump. Mirror those two calls first: `DevMgr_Control(dev, 5, 1)` on modem 0 and
   `DevMgr_Control(dev, 5, 0)` on modem 1 (sc `5bb0` / `5bee`; `DevMgr_Control` code 5 is
   dm `e50` and does nothing but `ConfigMgr_UpdateConfiguration(cfg, 0x114, &arg, 4)`).

Reading the result:

* **Tx goes non-zero** → the pump contract is sound. The remaining work is exactly the
  cursor fix below plus the two audio-injection problems (ring, dial tone). Proceed.
* **Tx stays zero** → the pump contract itself is wrong, and the fixes below are premature;
  instrument the §8 P1 gate list instead.

### P0 — `HW_VoiceChannelsSupported` must return 0

`hwloop.c:251-257` returns 1. The real one is `xor %eax,%eax; ret` (b2 `283c`).
`DevMgr_Open` dm `a8b`/`a8e` (`mov 0x58(%edx),%eax`, slot 22) pushes the return straight
into `SignalMgrControl(sigmgr, 0, ret)`, which stores it at `*(int*)sigmgr` (dm `2932`).
`sigmgr[0] == 1` enables the voice branches at dm `298f`, `2a0a`, `2afd`, `2b02`, so every
tick does `FifoRead(rxVoiceFifo, 128, …)` on a FIFO whose `m_Count` is 0 — a permanent
clamp/desync plus debug spam — and `FifoWrite(…, 128, …)` on the same FIFO until it is
full. Change to `return 0;`.
Impact: removes a whole class of noise; not by itself the cause of silence.
*(`Epilogue`'s return value is discarded at dm `49a`, so this cannot hard-block the loop.)*

### P0 — honour `HW_Wakeup` / `HW_Sleep` and reset the cursor

`hwloop.c:210-211` are bare `return 1`. Per §5.1, `DevMgr_Control(dev, 0x0A, 3)` calls
`SignalMgrReset` (all FIFO cursors → 0, Tx re-prefilled to 256) immediately before
`HW_Wakeup`. Required behaviour, mirroring `CBasic2Hardware::HWActivate` (b2 `1213`-`1237`):

```c
static int HW_Wakeup(void *self) { struct hwloop *h = self;
    if (h) { h->cursor = 0; h->running = 1; }  return 1; }
static int HW_Sleep(void *self)  { struct hwloop *h = self;
    if (h) h->running = 0;                     return 1; }
```

and `hwloop_tick` should skip instances with `!h->running`. Without this the backend's
ring cursors are permanently offset from the engine's from ATA/ATD onwards.
*(Optional but harmless: also zero the four rings on Wakeup. The original does **not** —
`CFifo::Reset` leaves the data — so if you want bit-exact behaviour, don't.)*

### P1 — pass `nVoice = blockSamples`, not 0

`hwloop.c:318` passes 0 as the third argument. `sample-pump-contract.md` §5.3 and the
reference `SharedHardwareIntHandler` (b2 `fb6`) both pass the line count when there is no
voice codec. With P0 applied the value is ignored, but matching the reference costs
nothing and removes a latent trap.

### P1 — instrument the gates, in this order

Add a one-line trace at each and re-run the pair test. This is the fastest way to convert
the remaining unknown into a fact:

1. `Element_DataModemApply` entry (dm `6008`) — is any element applied at all?
   Equivalent cheap proxy from our side: log the first tick on which the Tx ring becomes
   non-zero.
2. `DevMgr_ActivateMsParams` return value (dm `1de2` = 1 fail / `1e04` = 0 ok).
3. `DataSessionControl(ds, 7, …)` return value (sc `abdf` = 1 fail / `af57` = 0 ok).
4. `AnswerStart` return value (sc `54fc` = 1 / `5503` = 0) and which branch it took at
   sc `5479`/`547f`.
5. **Cheap and possibly decisive for the run-to-run inconsistency:** print what the
   harness's StatMgr `Monitor` stub does when called with code `0x1A` (sc `544b`). The
   caller's output local at sc `-0x1c(%ebp)` is never initialised (§3.3). A stub that
   returns 0 without writing it leaves `AnswerStart`'s answer/wait decision to stack
   garbage — which would explain the answering side reaching relay 3 in one run and not in
   another.

### P1 — give the answering side a RING (or S1)

`AnswerStart` sc `5479`/`547f`. Three options, best first:

* **Deliver a real ring.** `HWEventDetected` (dm `4ec`) forwards `CommonStatus 0x3fd` to
  `RingDetRingDetected`; `mod_basic2` raises it from `SharedHardwareIntHandler` b2 `10c8`.
  Our backend already stores the status callback (`h->status`, `hwloop.c:131`) but never
  invokes it. Call `h->status(h->ctx, 0x3fd, 1, 0)` in a ring-cadence pattern before ATA.
  This also exercises `StartRingDetector`/`RingBurstSeen`/`RingBurstGone` and makes S1
  count up naturally, which is what the rest of the state machine expects.
* Write config item `0x0D` (S1) non-zero before ATA (`ATS1=1` will not do it — S1 is
  read-only-ish in most firmwares; use `ConfigMgr_UpdateConfiguration` directly, or
  `ATS0=1` + a ring).
* Verify the harness's StatMgr `Monitor` stub actually writes its output parameter — the
  local at sc `-0x1c(%ebp)` is never initialised, so a stub that returns 0 without writing
  leaves the answer branch to stack garbage.

### P2 — give the originating side a dial tone

`DialerDialString` will always wait `DialtoneWaitTime × 100 ms` for a sample-driven
detection (§6.3). Options:

* **Best:** make the harness's "line" behave like a PSTN — when a modem asserts relay 3
  and the far end is on-hook, feed it dial tone in the Rx Line ring. Frequencies should
  come from the country tone tables (`CntryToneParams` `mod_octopus .data+0x8a0`,
  `OemToneParams` `+0x8e0`); those are **not decoded here**, so start with the classic
  US precise tone 350 Hz + 440 Hz at roughly −13 dBm0 each and iterate against the
  detector.
* For a first end-to-end test, use the P0 bypass above instead.
* Do **not** try to use ATX to suppress the wait — §6.2.

Good news for this item: the tone-detector element is genuinely active and stepped every
tick from sc `7d55` onwards (§2.4), so it *will* see whatever we put in the Rx Line ring.
Injecting a plausible dial tone is a real experiment, not a shot in the dark.

### P3 — cosmetic fidelity

* `HW_ModemControl` (`hwloop.c:185`) should `return 0` for codes other than `0x7D2`/`0x7D3`
  (b2 `1890`). Nothing reads it today.
* `HW_BufferSwitch` (`hwloop.c:239`) returns 1; the original returns 0 in this build
  (`sample-pump-contract.md` §3.5). `HW_IntHandler` ignores the return, so this is
  documentation only.
* `HW_GetDAARelay` currently returns the last relay code; the original returns a GPIO
  level. No caller in `mod_dev_mgr.o`. Leave it.

### Explicitly *not* worth changing

* `HW_ModemMonitor` / `HW_ModemConfigure` — proven equivalent to the originals (§4).
* Anything to do with `HookInterrupt` / `EnableInterrupts` (§1).

---

## 9. Open questions (not determined)

* Where `cp->[0x8c]` (the debouncer threshold source) and the detector-`0x1B` tone
  parameters come from; `CntryToneParams`/`OemToneParams` are not in the config-item
  registration run of §6.1.
* The exact `DAA_RELAY_CODE` enum. Codes 3 (off-hook) and 4 (on-hook) are inferred from
  usage with high confidence; the Wakeup/Sleep partition `{2,3,8,9,10,11}` vs `{4,5,6,7}`
  is proven from dm `d94`-`df4`.
* Whether the harness's StatMgr/RTMgr stubs satisfy the notification-registration calls in
  `DevMgr_ActivateMsParams` (dm `1c66`, `1cf5`, `1d81`) — each must return non-NULL or
  the element is never activated.
