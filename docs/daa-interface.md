# The DAA and modem control/monitor interface in the 2000 driver

Reverse-engineered from the shipped relocatable objects:

* `PCI_56K_V2/mod_basic2.o`      — the original hardware backend (`CBasic2Hardware`)
* `PCI_56K_V2/mod_dev_mgr.o`     — the caller (`DevMgr_*`, `SignalMgr*`, ring detector)
* `PCI_56K_V2/mod_session_ctrl.o`— the AT/session layer (`Dialer*`, `Answer*`, `DataSession*`)
* `PCI_56K_V2/lin_hsf.inf`       — the country/OEM parameter file

All addresses below are section-relative offsets inside the named `.o`, as printed by
`objdump -d -r`. Names are as demangled by `c++filt`.

Confidence is stated per finding as **CONFIRMED** (read directly off the disassembly),
**STRONG** (a chain of two or three direct observations with no competing reading),
**INFERRED** (consistent with the code but no call site proves it) or
**NOT DETERMINED**.

---

## 0. Executive summary — the three things that matter

1. **`HW_GetDAARelay` is dead code.** It is never called, anywhere, by either
   `mod_dev_mgr.o` or `mod_session_ctrl.o`. The driver does **not** poll for line
   presence, loop current or ring through it. Whatever we return is irrelevant.
   Inbound ring arrives through the `HW_Init` *status* callback with
   `CommonStatus == 0x3FD` (1021). So hypothesis 2 in the task brief is disproven —
   a bad `GetDAARelay` answer cannot be why we never transmit.

2. **`HW_VoiceChannelsSupported` in our `hwloop.c` is wrong and is a real bug.**
   The original returns **0**; ours returns **1**. The return value is written
   straight into `SignalMgr[0]`, which gates the voice FIFO path in the per-interrupt
   prologue/epilogue. We therefore enable a voice path that our tick never feeds,
   producing a `CFifo::Read: ActualCnt != Cnt` underflow on every interrupt.
   See §5.

3. **The observed `code=4` on the ATDT modem is the *failure* path, not normal
   operation.** `DialerEndDial` — the only caller that issues relay code 4 during
   dialling — is reached exclusively from `DialerNoDialtone`, `DialerCarrierTimeout`,
   `DialerGotBusy` and `DialerAbort`. The dial gave up and hung up. A believable
   phone-line model must first make dialling *succeed*: dial tone on going off-hook,
   then an answer tone / carrier from the far end.

---

## 1. Where the HW interface is actually used

`GetBasic2Funcs()` returns `ExportFunctions`, `mod_basic2.o` `.data+0x20`, 24 pointers.
`DevMgr_Open` stores that pointer at `devmgr+0x38` and the `HW_Create()` handle at
`devmgr+0x3c` (`mod_dev_mgr.o` `807: mov %edx,0x38(%esi)` / `829: mov %eax,0x3c(%esi)`).
Every call therefore looks like `mov 0x38(%dev),%tbl; mov 0x3c(%dev),%self; call *0xNN(%tbl)`.

Index ↔ byte offset inside the table (index × 4):

| idx | table off | function                     | called from                                         |
|----:|----------:|------------------------------|-----------------------------------------------------|
| 0   | 0x00      | `HW_Create`                  | `DevMgr_Open@827`                                   |
| 1   | 0x04      | `HW_Destroy`                 | `DevMgr_Close@aed`                                  |
| 2   | 0x08      | `HW_HookInterrupt`           | **never**                                           |
| 3   | 0x0c      | `HW_UnhookInterrupt`         | **never**                                           |
| 4   | 0x10      | `HW_Init`                    | `DevMgr_Open@a6c`                                   |
| 5   | 0x14      | `HW_ModemMonitor`            | `DevMgr_ActivateMsParams@1d9b` (code 25)            |
| 6   | 0x18      | `HW_ModemControl`            | **never**                                           |
| 7   | 0x1c      | `HW_ModemConfigure`          | `DevMgr_Open@9fb` (90002), `@a12` (90003)           |
| 8   | 0x20      | `HW_EnableInterrupts`        | **never**                                           |
| 9   | 0x24      | `HW_DisableInterrupts`       | **never**                                           |
| 10  | 0x28      | `HW_SetSpeakerVolume`        | `ElementsCallBack@30f`, `DevMgr_Control@d8f`, `DevMgr_SetDialMode@135f`, `DevMgr_ConfigureMsParams@1a8c` |
| 11  | 0x2c      | `HW_Sleep`                   | `DevMgr_Open@aa6`, `DevMgr_Control@e03`             |
| 12  | 0x30      | `HW_Wakeup`                  | `DevMgr_Control@dd4`                                |
| 13  | 0x34      | `HW_SetExternalSpeaker`      | **never**                                           |
| 14  | 0x38      | `HW_SetDAARelay`             | `DevMgr_Control@e2e`, `@e3f`                        |
| 15  | 0x3c      | `HW_GetDAARelay`             | **never**                                           |
| 16  | 0x40      | `HW_SetD3`                   | **never**                                           |
| 17  | 0x44      | `HW_SetACPIState`            | **never**                                           |
| 18  | 0x48      | `HW_ArmWakeOnRing`           | **never**                                           |
| 19  | 0x4c      | `HW_BufferSwitch`            | `HW_IntHandler@45a`, `@4d1`                         |
| 20  | 0x50      | `HW_Mute`                    | **never**                                           |
| 21  | 0x54      | `HW_ConnectHandset`          | **never**                                           |
| 22  | 0x58      | `HW_VoiceChannelsSupported`  | `DevMgr_Open@a8e`                                   |
| 23  | 0x5c      | `HW_SetMemoryAllocator`      | `DevMgr_Open@820`                                   |

Method: for every `call *%reg` in both objects, resolve the load of `%reg` and check
that its base register was itself loaded from `0x38(%something)`. Two independent
passes (one keyed on the table-pointer dataflow, one keyed on the
`0x38(...)`/`0x3c(...)` pairing that every call site must contain) agree.
`mod_session_ctrl.o` never touches the HW table at all — it goes through
`DevMgr_Control`. **CONFIRMED.**

Two apparent hits at `TimerThreadFunction@37f9` and `Element_CToneConfigure@9e48` are
false positives: their `0x38(%ecx)` is a callback pointer in a timer/element struct,
not the HW table (`TimerThreadFunction` at `37f6: mov 0x38(%ecx),%ecx` immediately
before `call *%ecx`, with `%ecx` = the timer object from `0x8(%ebp)`).

---

## 2. `DAA_RELAY_CODE` — `HW_SetDAARelay(self, code, arg)`

### 2.1 The caller: `DevMgr_Control(dev, 10, code)`

`mod_dev_mgr.o` `DevMgr_Control` (`0xcf8`), case `ctl == 0xa`:

```
     d28:  cmp    $0xa,%ebx                 ; ebx = control code (arg 2)
     d2b:  jne    f83
     d31:  mov    0x0(,%esi,4),%ebx         ; R_386_32 gRelays   -> ebx = gRelays[code]
     d38:  and    0x0,%ebx                  ; R_386_32 gRelays   -> ebx &= gRelays[0]
     d3e:  cmp    $0x3,%esi                 ; esi = relay code (arg 3)
     d41:  jne    d94
     ...                                    ; code==3 only: speaker decision, see below
     d94:  lea    -0x2(%esi),%eax
     d97:  cmp    $0x1,%eax
     d9a:  jbe    db0                       ; code 2,3
     d9c:  cmp    $0x9,%esi ; je db0        ; code 9
     da1:  cmp    $0xa,%esi ; je db0        ; code 10
     da6:  cmp    $0xb,%esi ; je db0        ; code 11
     dab:  cmp    $0x8,%esi ; jne de4       ; code 8
     db0:  call   LinuxScrWakeup
     dbc:  call   SignalMgrReset
     dc5:  call   BufSchemeReset
     dd4:  call   *%eax                     ; HwIf[0x30] = HW_Wakeup(self)
     dda:  call   BufSchemeProlongDelay
     de2:  jmp    e19
     de4:  lea    -0x4(%esi),%eax
     de7:  cmp    $0x1,%eax
     dea:  jbe    df6                       ; code 4,5
     dec:  cmp    $0x7,%esi ; je df6        ; code 7
     df1:  cmp    $0x6,%esi ; jne e19       ; code 6
     df6:  ...
     e03:  call   *%eax                     ; HwIf[0x2c] = HW_Sleep(self)
     e0c:  call   BufSchemeReset
     e11:  call   LinuxScrSleep
     e19:  mov    0x0,%eax                  ; R_386_32 gRelays -> eax = gRelays[0]
     e24:  push   %eax
     e25:  push   $0x0
     e2a:  push   %eax                      ; self
     e2e:  call   *%eax                     ; HwIf[0x38] = HW_SetDAARelay(self, 0, gRelays[0])
     e36:  push   %ebx                      ; gRelays[code] & gRelays[0]
     e37:  push   %esi                      ; code
     e3b:  push   %eax                      ; self
     e3f:  call   *%eax                     ; HwIf[0x38] = HW_SetDAARelay(self, code, pattern)
```

So the sequence for **every** relay change is, in order:

1. wake or sleep the hardware (or neither, for codes 0 and 1);
2. `SetDAARelay(self, 0, gRelays[0])`;
3. `SetDAARelay(self, code, gRelays[code] & gRelays[0])`.

**CONFIRMED.** This exactly reproduces the observed trace
(`code=0 arg=255` immediately before `code=3 arg=250` / `code=4 arg=253`).

### 2.2 `gRelays` — the source of `arg`

`mod_dev_mgr.o` `.data+0x00`, `objdump -t` reports `00000000 g O .data 00000030 gRelays`
— 12 × `unsigned long`:

```
 0000 ff000000 ff000000 fe000000 fa000000     [0]=0xff [1]=0xff [2]=0xfe [3]=0xfa
 0010 fd000000 ff000000 f9000000 fb000000     [4]=0xfd [5]=0xff [6]=0xf9 [7]=0xfb
 0020 fa000000 fb000000 00000000 00000000     [8]=0xfa [9]=0xfb [10]=0x00 [11]=0x00
```

`gRelays[0] = 0xFF = 255`, `gRelays[3] & 0xFF = 0xFA = 250`, `gRelays[4] & 0xFF = 0xFD = 253`
— an exact match for the observed `arg` values. **CONFIRMED.**

`gRelays` is defined only in `mod_dev_mgr.o` and referenced only from the three
relocations inside `DevMgr_Control` (`d34`, `d3a`, `e1d`), all of which are *reads*.
No module in the shipped tree writes it. **The `RELAYS` table in `lin_hsf.inf` is
therefore dead for this Linux driver** — the compiled-in defaults are always used.
**CONFIRMED** (`nm`/`objdump -r` over all 13 objects: only `mod_dev_mgr.o` mentions it).

For reference, the INF's France `RELAYS` (12 × 2 bytes, LE) would have been
`FFFF, FFDF, FFD0, FFD0, FFDD, FFDF, FFD9, FFDB, FFD3, FFD7, FFD3, FFD3`. Note the
structural agreement with the defaults at indices 0/1/5 (index 1 == index 5 in both;
index 0 = "all bits set" in both) but *not* the bit assignment — see §2.5.

### 2.3 The hardware side: `CBasic2Hardware::SetDAARelay` (`mod_basic2.o` `0x13b4`)

```
    13c3:  test   %eax,%eax                 ; eax = code
    13c5:  jne    13f0
    ; ---- code == 0 ----
    13c7:  mov    %ebx,0x204(%esi)          ; m_RelayMask = arg  (write-only, never read)
    13cd:  cmpw   $0x1,0x164(%esi)          ; m_DaaType == 1 ?
    13d7:  push   $0x8807                   ;   yes: force 0x8807
    13e0:  push   %ebx                      ;   no : use arg
    13e1:  push   $0x28
    13e4:  call   dwSetBasic2Mask(this, 0x28, value)
    13e9:  jmp    1479                      ; return; register 0x24 untouched
    ; ---- code != 0 ----
    13f0:  add    $0xfffffff8,%eax
    13f3:  cmp    $0x1,%eax
    13f6:  jbe    1404                      ; code 8 or 9 -> skip MuteSpeaker
    13fa:  call   MuteSpeaker(this, arg)    ; returns arg with bit 8 forced per mute state
    13ff:  mov    %eax,%ebx
    1404:  push   $0x24
    1407:  call   wGetBasic2Reg(this, 0x24) ; edi = current GPIO word
    1411:  cmpw   $0x2,0x164(%esi)          ; m_DaaType == 2 ?
    141b:    mov  0x1dc(%esi),%eax          ;   country-parameter block
    1421:    testb $0x4,0x1(%eax)
    1425:    jne  1452
    1427:    test $0x20,%bl                 ;   arg bit 5
    142c:    dwSetBasic2Mask  (this, 0x1c, 0x2000)
    1440:    dwResetBasic2Mask(this, 0x1c, 0x2000)
    1452:    and  $0xfb,%bh ; or $0x8,%bh   ;   force word bit 10 clear, bit 11 set
    1458:  test   %di,%di
    145b:  jge    1462
    145d:  or     $0x80,%bh                 ; preserve bit 15 of the live register
    1462:  and    $0x7f,%bh
    146b:  call   wSetBasic2Reg(this, 0x24, (unsigned short)arg)
    1473:  mov    %ebx,0x200(%esi)          ; m_LastRelayWord = the word just written
```

Reading:

* **Register 0x24 is a 16-bit GPIO / relay-drive output register.** `arg` *is* the word
  written to it, with two fix-ups: bit 8 is owned by the speaker-mute logic
  (`MuteSpeaker`/`UnmuteSpeaker` set/clear `bh` bit 0 = bit 8 of the same register), and
  bit 15 is copied from the live register value so it is never disturbed. **CONFIRMED.**
* **Register 0x28 is the GPIO output-enable / direction mask**, programmed only by
  `code == 0`. `HWInitRegs@e96` and `WakeupRegisters@2189` also write it. **STRONG.**
* `m_DaaType` (`this+0x164`) selects between three DAA variants. `lin_hsf.inf` has
  `HKR,OEM,DAAType,1,00` → **type 0**, so neither the `==1` (`0x8807`) branch nor the
  `==2` (`0x1dc` country-block) branch is taken on this board. The whole of the
  `1411..1457` block and the `13d7` override are dead for us. **CONFIRMED.**
* `SetDAARelay` never sets a return value on either exit path, and `DevMgr_Control`
  ignores `%eax` at both `e2e` and `e3f`. Our stub's `return 1` is harmless. **CONFIRMED.**

### 2.4 The enum

| code | evidence | meaning | confidence |
|-----:|----------|---------|------------|
| 0 | `mod_basic2.o@13c7-13e9`: writes reg **0x28** (output-enable mask), never touches reg 0x24. `DevMgr_Control@e2e` always issues it first with `gRelays[0]`. | *Program the relay GPIO mask / direction*, not a relay state. `gRelays[0]` doubles as the AND-mask applied to every other pattern. | **CONFIRMED** (function). Name is a guess — call it `DAA_RELAY_MASK`/`DAA_RELAY_INIT`. |
| 1 | reachable: `ComCtrlControl@9a90` case 0 → `DevMgr_Control(dev,10,1)`. `gRelays[1] = 0xFF` = same word as `gRelays[0]`, i.e. all relays released. Not in the wake group nor the sleep group. | plausibly "idle / released", but nothing proves it | **NOT DETERMINED** |
| 2 | never passed by any caller in either object | — | **NOT DETERMINED** |
| 3 | `AnswerStartTraining@55e3` (answering a call) and `DialerDialString@7d5f` (start of dialling) both pass 3; `DevMgr_Control` special-cases 3 to read config item `0x14F` and turn the speaker on for values 1/2 and off for 0/3 — textbook `ATM` semantics (M0 off, M1 on until carrier, M2 always, M3 on after dial); it is in the `HW_Wakeup` group. | **OFF-HOOK / seize line** | **STRONG** |
| 4 | `DataSessionRealHangup@b5ce` (hang up) and `DialerEndDial@8a90` (only reached from the four dial-failure entry points) both pass 4; it is in the `HW_Sleep` group. | **ON-HOOK / release line** | **STRONG** |
| 5 | never passed | — | **NOT DETERMINED** |
| 6, 7 | never passed; both in the `HW_Sleep` group | — | **NOT DETERMINED** |
| 8, 9 | never passed. The *only* codes special-cased in `SetDAARelay` (`13f0: add $0xfffffff8,%eax; cmp $0x1,%eax; jbe`) — they skip the `MuteSpeaker` re-application, which is exactly what you want when toggling a relay tens of times per second. In both the default and the INF table, `gRelays[8]` and `gRelays[9]` differ in a *single* bit (`0xFA`↔`0xFB`, bit 0; `FFD3`↔`FFD7`, bit 2), and both are in the `HW_Wakeup` group. | pulse-dial **make** (8) / **break** (9) | **INFERRED** — no call site; do not build anything that depends on it |
| 10, 11 | never passed; `gRelays[10] = gRelays[11] = 0` in the built-in table (i.e. no sensible default), while the INF gives them the same word as index 8 | — | **NOT DETERMINED** |

The 2000 Linux stack therefore only ever uses **0, 1, 3, 4**.

### 2.5 What `arg` means

`arg` is **an opaque, board-specific GPIO bit pattern**, not a bitmask with portable
meaning, not a duration, and not a count. It is `gRelays[code] & gRelays[0]` and it is
written verbatim to relay register 0x24.

Proof that the bit assignment is board/country specific: the bit that distinguishes
`gRelays[8]` from `gRelays[9]` (the presumed pulse make/break pair) is **bit 0** in the
compiled-in table (`0xFA` vs `0xFB`) but **bit 2** in the INF's France table
(`0xFFD3` vs `0xFFD7`). Likewise index 6 has bit 0 set in the default table but its
loop bit energised in the INF table. Any model that keys on individual bits of `arg`
will be wrong on some other board.

Polarity: `HWGoOffHook@1364` does `wResetBasic2Mask(this, 0x24, 7)` and
`HWGoOnHook@138c` does `wSetBasic2Mask(this, 0x24, 7)`, i.e. **0 = relay energised**
for the low three bits, and all-ones = on-hook. That is consistent with
`gRelays[0] = 0xFF` being the "everything released" pattern. **But note these two
functions are vtable slots only (`__vt_15CBasic2Hardware+0x18`/`+0x1c`) and are not in
`ExportFunctions` — nothing calls them.** Treat the polarity as **INFERRED**, and make
sure nothing in our backend depends on it.

> **Rule for our backend: switch on `code`, ignore `arg`.**

---

## 3. `tagGPIO_TYPE` and `HW_GetDAARelay`

```
00001484 <GetDAARelay__15CBasic2Hardware12tagGPIO_TYPE>:
    1484:  push   %ebp
    1485:  mov    %esp,%ebp
    1487:  mov    0x8(%ebp),%eax            ; self
    148a:  mov    %ebp,%esp
    148c:  mov    0x200(%eax),%eax          ; m_LastRelayWord
    1492:  pop    %ebp
    1493:  ret
```

* It **ignores its `tagGPIO_TYPE` argument entirely** — `0xc(%ebp)` is never read.
  So `tagGPIO_TYPE` cannot be recovered from this object. **NOT DETERMINED**, and
  inventing values would be pure fiction.
* It returns `this+0x200`, which is written only by `SetDAARelay@1473` and
  `UnmuteSpeaker@1527` — i.e. the **last 16-bit word written to relay register 0x24**,
  not the last *code*. Our stub returning the saved *code* is wrong in form. **CONFIRMED.**
* It reads nothing from hardware. There is no line-present, loop-current or
  ring-detect path through it. **CONFIRMED.**
* It is never called (see §1). **CONFIRMED.**

### How ring detection actually works

`mod_dev_mgr.o` `HWEventDetected` (`0x4ec`) — the *status* callback handed to
`HW_Init` as argument 4 (`DevMgr_Open@a51: push $0x0 R_386_32 HWEventDetected`):

```
     4fb:  cmp    $0x3fd,%ebx               ; ebx = CommonStatus (arg 2)
     501:  jne    51f
     506:  mov    0x34c(%eax),%edx          ; devmgr->m_pRingDetector
     50c:  test   %edx,%edx ; je 51f
     510:  mov    0x10(%ebp),%eax           ; arg 3
     513:  push   %eax
     514:  push   $0x0
     516:  push   %edx
     517:  call   RingDetRingDetected
```

So: to signal a ring, a backend calls
`statusCb(ctx, /*CommonStatus*/ 0x3FD, ringPolarityOrLevel, x)`.
`DevMgr_SetRingDetect@1174` creates the `CRingDetector` and programs frequency and
debounce durations from config items `0x119`; the detector's `SM_LOOK4RINGON` /
`SM_LOOK4RINGOFF` state machine then debounces the events into `RING` results.
**CONFIRMED** for the delivery mechanism; the exact meaning of the two int arguments
is **NOT DETERMINED** and is not needed for an outbound/answer test.

---

## 4. `HW_ModemMonitor` / `HW_ModemControl` / `HW_ModemConfigure`

### 4.1 `ModemMonitor` (`mod_basic2.o` `0x17c4`) — a stub in the original

```
000017c4 <ModemMonitor__15CBasic2HardwareUlPvT2>:
    17c4:  push %ebp ; mov %esp,%ebp ; mov %ebp,%esp
    17c9:  mov    $0x1,%eax
    17ce:  pop %ebp ; ret
```

It returns 1 and **writes nothing through `p1`/`p2`**. **CONFIRMED.**

The single call site, `DevMgr_ActivateMsParams` (`mod_dev_mgr.o`):

```
    1b55:  movl   $0x0,-0x1c(%ebp)          ; local pre-zeroed
    ...
    1d89:  lea    -0x1c(%ebp),%ebx
    1d8f:  push   %ebx                      ; p2
    1d90:  push   $0x0                      ; p1 = NULL
    1d92:  push   $0x19                     ; code = 25
    1d97:  push   %eax                      ; self
    1d9b:  call   *%eax                     ; HwIf[0x14]
    1da0:  cmpl   $0x0,-0x1c(%ebp)
    1da4:  jne    1dad
    1da6:  movl   $0x100,-0x1c(%ebp)        ; default 256
    1dad:  push   %ebx ; push $0x4 ; call ElementControl
```

Code **25** asks the hardware for a `DWORD` written through **`p2`** (`p1` is NULL).
The caller pre-zeroes the local and substitutes **0x100 (256)** if the hardware leaves
it at zero — which the real hardware always does. The value is then passed to
`ElementControl(element, 4, &value)`. **CONFIRMED.**

> Consequence: leaving `p1`/`p2` untouched is exactly right. Writing anything non-zero
> would *change* driver behaviour. Do not "helpfully" fill it in.

No other `ModemMonitor` codes exist as far as this driver is concerned.

### 4.2 `ModemControl` (`mod_basic2.o` `0x17d0`) — never called

Two codes are implemented, both operating on the Si20410 codec:

* **`0x7D2` (2002)** — guarded by `((*(WORD*)this->0x1dc) & 0x101) == 0x100` and
  `this->0x224 != 0`. Reads codec register `0x8000` via
  `Get20410Ctrl(this, 1, 0x8000)`, then
  `newval = ((*(int*)p1 != 0) ? 0xC0 : 0x80) | (old & 0x3F)`, and writes it back with
  `Set20410Ctrl(this, 1, 0x8000, newval)`. `p1` points to an `int` boolean; `p2` unused.
* **`0x7D3` (2003)** — reads codec register `0x4000`, then sets bit 4 if
  `*(int*)p1 == 1`, clears it otherwise, and writes it back. `p1` points to an `int`;
  `p2` unused.
* Anything else returns 0.

**CONFIRMED** for the shape; the *semantics* of codec bits `0x8000:7..6` and
`0x4000:4` are **NOT DETERMINED** (they would be in the Si20410 datasheet).
Since no caller exists in either object, a no-op returning 1 is safe. Returning 0
would also be faithful for unknown codes, but nothing observes it.

### 4.3 `ModemConfigure` (`mod_basic2.o` `0x189c`) — PCI identity

```
    18a8:  cmp    $0x15f92,%eax             ; 90002
    18ad:  je     18b8
    18af:  cmp    $0x15f93,%eax             ; 90003
    18b4:  je     18d3
    18b6:  jmp    18f1                      ; anything else: ignore
    18b8:  test   %edx,%edx ; je 18f1       ; edx = p1, NULL-checked
    18bc:  mov    (%edx),%ax
    18bf:  mov    %ax,0x14c(%ecx)           ; m_wDeviceId  = *(WORD*)p1
    18c8:  ... printk(".rodata+0x360", val)
    18d3:  test   %edx,%edx ; je 18f1
    18d7:  mov    (%edx),%ax
    18da:  mov    %ax,0x14e(%ecx)           ; m_wVendorId  = *(WORD*)p1
    18e3:  ... printk(".rodata+0x3a0", val)
    18f1:  mov    $0x1,%eax ; ret           ; always returns 1
```

The two format strings confirm the naming:

```
 0360 "CBasic2Hardware::ModemConfigure device id 0x%x\n"
 03a0 "CBasic2Hardware::ModemConfigure vendor id 0x%x\n"
```

and they are genuinely consumed — `CHardware::LinuxGetResources` (`0x384`) does

```
     397:  mov    0x14e(%ebx),%ax           ; vendor
     3a1:  mov    0x14c(%ebx),%ax           ; device
     3b4:  call   LinuxGetBasic2PciRes(&m_pPciDev, &m_Irq, device, vendor)
```

and `LinuxGetBasic2PciRes` (`0x20`) calls `pci_find_device(vendor, device, NULL)`.

So: **`ModemConfigure(90002, &wDeviceId, NULL)` and `ModemConfigure(90003, &wVendorId, NULL)`
tell the backend which PCI device to bind to.** `p1` is a pointer to a 16-bit value,
`p2` is NULL. Both are issued from `DevMgr_Open` immediately before `HW_Init`.
Nothing is written back through `p1`/`p2`. Return value is `1` and is not checked.
**CONFIRMED.**

For us these are purely informational — there is no PCI device. Log them and return 1.

---

## 5. `HW_VoiceChannelsSupported` — we have a bug here

The original:

```
0000283c <VoiceChannelsSupported__15CBasic2HardwareP15MEM_BUFFER_PAIRT1>:
    283c:  push %ebp ; mov %esp,%ebp ; mov %ebp,%esp
    2841:  xor    %eax,%eax                 ; return 0
    2843:  pop %ebp ; ret
```

**It returns 0.** **CONFIRMED.**

Our `hsfuser/src/hwloop.c` `HW_VoiceChannelsSupported` has the comment
"Report no voice channels" but the body is `return 1;`.

Why it matters — the full chain, all in `mod_dev_mgr.o`:

```
DevMgr_Open:
     a7f:  push   -0xe8(%ebp)               ; MEM_BUFFER_PAIR #2  (Rx Voice)
     a86:  push   -0xec(%ebp)               ; MEM_BUFFER_PAIR #3  (Tx Voice)
     a87:  push   0x3c(%esi)                ; self
     a8e:  call   *%eax                     ; HwIf[0x58]
     a90:  push   %eax                      ; <- return value
     a91:  push   $0x0
     a93:  push   0x40(%esi)                ; the SignalMgr
     a97:  call   SignalMgrControl

SignalMgrControl (0x2914), code 0:
    2932:  mov    0x10(%ebp),%eax
    2935:  mov    %eax,(%edx)               ; SignalMgr[0] = value

SignalMgrCreate (0x2519):  movl $0x0,(%eax)  ; default 0

gated on SignalMgr[0] == 1:
    SignalMgrPrepareFifos  298f:  cmpl $0x1,(%esi)   ; then FifoPut/FifoGet on the voice FIFOs
    SignalMgrProlouge      2a0a:  cmpl $0x1,(%ebx)   ; then FifoRead (voice Rx fifo 0x200c)
    SignalMgrEpilogue      2afd:  cmpl $0x1,(%ebx)   ; then FifoWrite(voice Rx fifo 0x200c)
```

The four FIFO handles and their names, from `SignalMgrInit` (`0x2580`) and
`.rodata+0x166..0x19a`:

| field | name |
|---|---|
| `sig+0x2004` | `DMA Rx Line fifo` |
| `sig+0x2008` | `DMA Tx Line fifo` |
| `sig+0x200c` | `DMA Rx Voice fifo` |
| `sig+0x2010` | `DMA Tx Voice fifo` |

Note what `SignalMgrProlouge` does when voice is enabled: it reads
`0x2014(%ebx)` samples — the count derived from the **line** path
(`SamplerRegGetNumOfSamplesToSend`) — out of the **voice** Rx FIFO (`0x200c`). Our
`hwloop_tick()` calls `samples(ctx, n, 0, 0)`, i.e. `nVoice = 0`, so
`SignalMgrPrepareFifos` puts *zero* voice samples in each tick. Every interrupt then
short-reads the voice FIFO, and `SignalMgrEpilogue@2b20` short-writes it back.
`CFifo::Read` (`Read__5CFifoUlPs` `0x67f0`) and `CFifo::Write` (`Write__5CFifoUlPs`
`0x66f8`) both clamp to what is available/free and log:

```
 31c0 "%s: ,,,CFifo::Read: ActualCnt != Cnt, %d != %d"
 3180 "...CFifo::Write..."
```

**How far the damage propagates — checked, and it is bounded.** `SignalMgrEpilogue`
does return failure when its voice `FifoWrite` short-writes
(`2b27: cmp 0x2018(%ebx),%edi; jne 2b37` → `mov $1,%eax`), but `HW_IntHandler`
**discards that return value** (`495: call SignalMgrEpilogue; 49a: add $0x4,%esp` —
no `test`). The interrupt loop is driven by `SignalMgrProlouge`'s return
(`4ac: test %eax,%eax; jne 420`), which comes from the *line* path. So the wrong
voice setting does **not** by itself stall the sample pump.

It is still unambiguously a fidelity break — it runs a code path the original never
ran, on every single interrupt, feeding the elements' voice input buffer
(`sig+0x1804`) permanently stale data and spamming the debug screen. **Fix it:
return 0.** Do not treat it as the proven cause of "never transmits"; §6 has a much
better candidate.

The two `MEM_BUFFER_PAIR*` arguments are the *voice* pairs: `p1` is the
`SignalMgrMonitor` id-3 buffer (= `HW_Init` argument 8, our `txVoice`) and `p2` is the
id-2 buffer (= `HW_Init` argument 7, our `rxVoice`) — note the reversed order relative
to `HW_Init`. The original never touches them. **CONFIRMED.**

For the record, `SignalMgrMonitor` (`0x2858`) also pins the sample-pump geometry:
case 4 → `movw $0x80,(%esi)` (128 samples per block), case 5 → `movw $0x400,(%esi)`
(1024-sample rings) — matching `sample-pump-contract.md`.

---

## 6. The call-flow the session layer actually drives

```
ATA  (answer):
    AnswerStartTraining@55da  CPSetSpeaker(cp, 2)
                      @55e3  DevMgr_Control(dev, 10, 3)   -> off-hook, stays off-hook

ATDT (originate):
    DialerDialString  @7d5f  DevMgr_Control(dev, 10, 3)   -> off-hook
    ... dial digits, wait for dial tone / answer tone / carrier ...
    success           -> nothing further; the modem stays off-hook on code 3
    failure           -> DialerNoDialtone(4) | DialerCarrierTimeout(2)
                       | DialerGotBusy(3)    | DialerAbort(6)
                          each -> DialerEndDial:
                               @8a86  CPSetSpeaker(cp, 0)
                               @8a90  DevMgr_Control(dev, 10, 4)   -> ON HOOK
                               @8aa6  DevMgr_Control(dev,  9, 0)
                               status 0x0c / 0x09 / 0x0a to the DTE
                               DialerComplete

hangup:
    DataSessionRealHangup
                      @b5ce  DevMgr_Control(dev, 10, 4)   -> ON HOOK
```

`DialerEndDial` has exactly four callers (`88e1`, `8908`, `891d`, `8a6d`), all of them
failure paths — `DialerNoDialtone` (reason 4), `DialerCarrierTimeout` (2),
`DialerGotBusy` (3), `DialerAbort` (6). **CONFIRMED.**

**Therefore the observed `code=4` on the ATDT modem is the dial timing out and hanging
up, not a normal dialling step.** The originating modem went off-hook (code 3), heard
nothing, and gave up. Whether it was "no dial tone" or "no carrier" cannot be told from
the relay trace alone; the DTE result code (`NO DIALTONE` vs `NO CARRIER`) distinguishes
them, and `ATX0` would suppress the dial-tone check.

`ComCtrlControl` (`0x9a50`, jump table at `.rodata+0x158c` = `9a90, 9a90, 9ab0, 9ab0,
9af8, 9ad0, 9ae0`) maps its case 0 → `DevMgr_Control(dev, 10, 1)` and case 1 →
`DevMgr_Control(dev, 10, 0)`; the meaning of those two ComCtrl control codes is
**NOT DETERMINED** from these objects (`comctrl_ex.h` from the 2010 tree would name them).

One ordering note: `HW_Sleep`/`HW_Wakeup` are issued *before* the relay writes
(`dd4`/`e03` precede `e2e`/`e3f`), and `WakeupRegisters` (`0x2098`) does **not** restore
register 0x24 from `this+0x200` — the driver relies on the relay write that follows.
Also, `DevMgr_Open@aa6` calls `HW_Sleep` as its last act, so the device is "asleep"
until the first off-hook. A no-op `Sleep`/`Wakeup` is safe for us.

---

## 7. Recommended implementations for our stubs

These replace the corresponding bodies in `hsfuser/src/hwloop.c`. (Not applied here —
this document is the deliverable; `hsfuser/src/` was off-limits for this task.)

Add to `struct hwloop`:

```c
    int      offhook;        /* 1 after SetDAARelay(3), 0 after SetDAARelay(4)   */
    unsigned relay_mask;     /* last arg seen with code 0 (GPIO output enable)   */
    unsigned relay_word;     /* last pattern written for a non-zero code         */
    unsigned relay_code;     /* last non-zero code, for tracing only             */
    uint16_t pci_device;     /* from ModemConfigure(90002), informational        */
    uint16_t pci_vendor;     /* from ModemConfigure(90003), informational        */
```

and one hook, called whenever `offhook` changes, where the line model lives:

```c
/* Called from HW_SetDAARelay after h->offhook has been updated. Start/stop
 * dial tone, arm/disarm the cross-connect to the peer instance, etc. */
static void hwloop_line_hook_changed(struct hwloop *h);
```

### 7.1 `HW_SetDAARelay` — switch on `code`, never on `arg`

```c
/* DAA_RELAY_CODE, decoded from mod_dev_mgr.o DevMgr_Control case 10 and
 * mod_basic2.o CBasic2Hardware::SetDAARelay @0x13b4.
 *   0        - program the relay GPIO output-enable mask (reg 0x28). Not a state.
 *   3        - OFF HOOK  (AnswerStartTraining, DialerDialString)
 *   4        - ON  HOOK  (DataSessionRealHangup, DialerEndDial)
 *   8, 9     - believed pulse-dial make/break; never issued by this driver.
 *   1,2,5,6,7,10,11 - never issued by this driver; meaning not determined.
 * `arg` is an opaque board-specific GPIO bit pattern (gRelays[code] & gRelays[0]);
 * its bit assignment differs between the built-in table and the INF table, so
 * nothing here may key on individual bits of it.
 * The original sets no return value and DevMgr_Control ignores it. */
enum { DAA_RELAY_MASK = 0, DAA_RELAY_OFFHOOK = 3, DAA_RELAY_ONHOOK = 4 };

static int HW_SetDAARelay(void *self, int code, unsigned long arg)
{
    struct hwloop *h = self;
    if (!h) return 1;

    if (code == DAA_RELAY_MASK) {
        /* Real hardware writes this to GPIO output-enable (reg 0x28) and does
         * NOT touch the relay data register. Record it and return. */
        h->relay_mask = (unsigned)arg;
        T("SetDAARelay MASK arg=0x%02lx", arg);
        return 1;
    }

    h->relay_code = (unsigned)code;
    h->relay_word = (unsigned)arg;          /* what reg 0x24 would now hold */

    switch (code) {
    case DAA_RELAY_OFFHOOK: h->offhook = 1; break;
    case DAA_RELAY_ONHOOK:  h->offhook = 0; break;
    default:
        /* 1,2,5,6,7,8,9,10,11 - never issued by the 2000 driver, meaning not
         * determined. Leave the hook state alone rather than guessing; in
         * particular do NOT map the suspected pulse make/break pair (8/9) to
         * hook state, since that would rest on the relay-polarity inference
         * that section 2.5 says not to depend on. If a trace ever shows one of
         * these, come back and decode it properly. */
        T("SetDAARelay: undecoded code %d - hook state unchanged", code);
        break;
    }
    T("SetDAARelay code=%d arg=0x%02lx -> %s",
      code, arg, h->offhook ? "OFF-HOOK" : "ON-HOOK");
    hwloop_line_hook_changed(h);            /* tell the line model */
    return 1;
}
```

`hwloop_line_hook_changed()` is where the phone-line model hooks in; see §8.

### 7.2 `HW_GetDAARelay` — mirror the saved *word*, not the code

```c
/* CBasic2Hardware::GetDAARelay @0x1484 ignores its tagGPIO_TYPE argument and
 * returns this+0x200 - the last 16-bit word written to relay register 0x24.
 * The 2000 driver never calls this; it is kept only for shape fidelity. */
static int HW_GetDAARelay(void *self, int gpio_type)
{
    struct hwloop *h = self;
    (void)gpio_type;
    return h ? (int)h->relay_word : 0;
}
```

Do **not** invent `tagGPIO_TYPE` values.

### 7.3 `HW_ModemConfigure`

```c
/* CBasic2Hardware::ModemConfigure @0x189c.
 *   90002 (0x15f92): *(uint16_t*)p1 = PCI device id  -> m_wDeviceId (this+0x14c)
 *   90003 (0x15f93): *(uint16_t*)p1 = PCI vendor id  -> m_wVendorId (this+0x14e)
 * Both NULL-check p1; p2 is NULL. Nothing is written back. Always returns 1.
 * The real driver feeds these to pci_find_device(); we have no PCI device. */
#define HW_CFG_DEVICE_ID 90002
#define HW_CFG_VENDOR_ID 90003

static int HW_ModemConfigure(void *self, unsigned long code, void *p1, void *p2)
{
    struct hwloop *h = self;
    (void)p2;
    if (h && p1) {
        if (code == HW_CFG_DEVICE_ID) h->pci_device = *(uint16_t *)p1;
        else if (code == HW_CFG_VENDOR_ID) h->pci_vendor = *(uint16_t *)p1;
    }
    T("ModemConfigure code=%lu val=0x%04x", code,
      p1 ? *(uint16_t *)p1 : 0);
    return 1;                                /* the original always returns 1 */
}
```

### 7.4 `HW_ModemMonitor` — must stay a no-op

```c
/* CBasic2Hardware::ModemMonitor @0x17c4 is `mov $1,%eax; ret` - it writes
 * NOTHING through p1/p2. The one caller (DevMgr_ActivateMsParams@1d9b, code 25)
 * pre-zeroes its output DWORD at 1b55 and substitutes 0x100 at 1da6 when the
 * hardware leaves it zero. Writing anything here would CHANGE driver behaviour. */
static int HW_ModemMonitor(void *self, unsigned long code, void *p1, void *p2)
{ (void)self; (void)p1; (void)p2; T("ModemMonitor code=%lu (no-op)", code); return 1; }
```

### 7.5 `HW_ModemControl` — no-op is safe

Never called by this driver. Keep `return 1`. If we ever want fidelity: code
`0x7D2` and `0x7D3` read an `int` from `p1` and poke Si20410 codec registers
`0x8000` / `0x4000`; every other code returns 0.

### 7.6 `HW_VoiceChannelsSupported` — **change to 0**

```c
/* CBasic2Hardware::VoiceChannelsSupported @0x283c is `xor %eax,%eax; ret`.
 * DevMgr_Open@a8e feeds the result to SignalMgrControl(sig,0,n) -> SignalMgr[0],
 * which gates the voice FIFO path (`cmpl $0x1,(...)` at SignalMgrPrepareFifos
 * @298f, SignalMgrProlouge @2a0a, SignalMgrEpilogue @2afd). Returning 1 while our
 * tick reports nVoice=0 underflows the voice FIFO on every interrupt
 * (CFifo::Read "ActualCnt != Cnt"). MUST be 0. */
static int HW_VoiceChannelsSupported(void *self, void *p1, void *p2)
{ (void)self; (void)p1; (void)p2; T("VoiceChannelsSupported -> 0"); return 0; }
```

### 7.7 `HW_Sleep` / `HW_Wakeup`

Keep them as no-ops returning 1. They are called around every relay change
(`DevMgr_Control@dd4`/`@e03`) and at the end of `DevMgr_Open` (`@aa6`). The original
`WakeupRegisters` does not restore the relay register, so no state needs re-asserting.
If we ever want to idle the tick while "asleep", note that `HW_Sleep` fires *before*
the relay write, so the pump must still be alive for the following call.

---

## 8. What a believable line model now has to do

The DAA interface gives us exactly one usable signal — **hook state, from
`SetDAARelay` code 3 / code 4** — and one usable event channel — the `HW_Init` status
callback. Everything else the modem knows about the line arrives as *audio in the Rx
Line ring*. So:

1. **On code 3 (off-hook): start injecting dial tone into that instance's Rx Line
   ring.** This is the highest-priority gap: today the originating modem goes off-hook,
   hears silence, and `DialerEndDial` hangs it up (the observed `code=4`). Dial tone is
   a continuous dual tone (350 + 440 Hz in North America; the INF's per-country
   `TONEPARAMS`/`CADENCE` blocks carry the local values and the detector's expected
   cadence).
2. **Stop the dial tone once dialling starts**, then present ringback (or nothing) and
   finally the far end's audio.
3. **Cross-connect the two instances only while both are off-hook.** `hwloop_tick()`
   hands each instance's Tx Line block to the transport callback; the cross-connect
   itself is `crossbar()` in `src/pair.c`, which today copies instance 0's previous Tx
   block into instance 1's Rx and vice versa **unconditionally** — no hook-state gate,
   so the answering modem is fed the originator's transmit while still on-hook, and
   both are fed the peer's silence instead of dial tone. `crossbar()` is the right
   place for the gate; it needs the per-instance `offhook` flag exported from
   `hwloop.c` (e.g. `int hwloop_is_offhook(int idx);` alongside the existing
   `hwloop_is_running`).
4. **On code 4 (on-hook): stop feeding that instance anything** and, if the peer is
   still off-hook, drop its carrier so it sees `NO CARRIER` instead of hanging.
5. **Ring** (only if we want to test unsolicited `RING`/`ATA`): call the saved status
   callback with `CommonStatus = 0x3FD` at the ring cadence. Not needed for an
   `ATDT` ↔ `ATA` script driven from the DTE side.

Nothing in the DAA path requires modelling loop current, polarity reversal, ground
start or caller-ID relays: the driver has no way to ask about any of them.
