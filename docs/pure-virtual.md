# `pure virtual method called` — root cause

The answering side logs `pure virtual method called` dozens of times during the
call-answer path. This document identifies the exact class, the exact method,
the exact object, and why it happens.

**Verdict in one line:** it is **not** a gap in `src/hwloop.c`. It is a latent
defect in the original `fbks_mod.o` — `GetModemInstance` caches the V.32
datapump in a *module-global* singleton (`pV32`), so our two ComCtrl instances
share one `CV32` object; when the originating side tears its copy down, the
answering side keeps calling `Apply` on the destroyed object, whose vptr the
destructor has reset to the abstract base `__vt_6CModem`.

Confidence: **very high** — proven by a runtime experiment that removes the
cache and takes the count from 89 to 0 while `CONNECT` and the data test still
pass (§8).

Addresses are given as **`.o` file offsets** (stable) for anything load-bearing.
Runtime addresses are from one particular `build/hsfuser` and are marked as such;
they move on every rebuild.

---

## 1. What `__pure_virtual` is in this build

`__pure_virtual` is defined (`T`, i.e. a full function, not an import) in seven
of the eleven driver objects: `fbks_mod`, `fsks_mod`, `mod_basic2`,
`mod_dev_mgr`, `tones_mod`, `v34module`, `v90_mod`. All seven copies are
byte-identical apart from the `.rodata` offset of the message string.
`mod_dev_mgr.o` at `.text+0xdb60`:

```
0000db60 <__pure_virtual>:
    db60:  55                    push   %ebp
    db61:  89 e5                 mov    %esp,%ebp
    db63:  68 08 43 00 00        push   $0x4308      # R_386_32 .rodata  -> "pure virtual method called"
    db68:  e8 fc ff ff ff        call   printk       # R_386_PC32 printk
    db6d:  89 ec                 mov    %ebp,%esp
    db6f:  5d                    pop    %ebp
    db70:  c3                    ret
```

**It does not abort.** No `panic`, no `BUG`, no infinite loop. It prints and
returns; `%eax` on return is whatever `printk` left there (a character count),
which the caller sees as the "return value" of the virtual call. Execution
continues normally. This is why training still completes.

Confidence: **certain** (all seven copies disassembled, identical).

---

## 2. Every `__vt_*` table containing a `__pure_virtual` entry

Slot index = byte offset / 4. Slots 0 and 1 are the GCC 2.x vtable header
(both zero here); slot 2 is the first virtual method. `V` means the table lives
in a `.gnu.linkonce.d.*` section (template/COMDAT-style dedup).

| object | vtable | slots | pure slot indices |
|---|---|---|---|
| `fbks_mod.o` (linked) | `__vt_6CModem` | 26 | **2, 3, 4, 7, 8** |
| `fbks_mod.o` (linked) | `__vt_3CTx` | 5 | 3, 4 |
| `fsks_mod.o` (linked) | `__vt_6CModem` | 26 | 2, 3, 4, 7, 8 |
| `fsks_mod.o` (linked) | `__vt_13CToneDataPump` | 18 | 2, 3, 4, 5 |
| `tones_mod.o` (linked) | `__vt_6CModem` | 26 | 2, 3, 4, 7, 8 |
| `tones_mod.o` (linked) | `__vt_13CToneDataPump` | 18 | 2, 3, 4, 5 |
| `mod_dev_mgr.o` (linked) | `__vt_6CModem` | 26 | 2, 3, 4, 7, 8 |
| `mod_dev_mgr.o` (linked) | `__vt_17CGlobalsInterface` (V) | 5 | 2, 3, 4 |
| `v34module.o` (linked) | `__vt_6CModem` | 26 | 2, 3, 4, 7, 8 |
| `v34module.o` (linked) | `__vt_3CTx` | 5 | 3, 4 |
| `v34module.o` (linked) | `__vt_15CINFO1Generator` | 10 | 2–8 |
| `v34module.o` (linked) | `__vt_9CINFOBase` (V) | 10 | 2–9 |
| `v34module.o` (linked) | `__vt_7CMPBase` | 7 | 4, 5 |
| `v34module.o` (linked) | `__vt_12CMPDetection` (V) | 7 | 3, 4, 5 |
| `v34module.o` (linked) | `__vt_15CViterbiGeneric` | 8 | 5 |
| `v34module.o` (linked) | `__vt_15CPeriodicTrnSeq` (V) | 3 | 2 |
| `v34module.o` (linked) | `__vt_17CGlobalsInterface` (V) | 5 | 2, 3, 4 |
| `v90_mod.o` (linked) | `__vt_6CModem` | 26 | 2, 3, 4, 7, 8 |
| `v90_mod.o` (linked) | `__vt_12CK56Abstract` | 26 | 7, 8 |
| `v90_mod.o` (linked) | `__vt_14CRxAbstractK56` | 42 | 27–41 |
| `v90_mod.o` (linked) | `__vt_18CK56AbstractConfig` | 10 | 8, 9 |
| `v90_mod.o` (linked) | `__vt_3CTx` | 5 | 3, 4 |
| `v90_mod.o` (linked) | `__vt_15CINFO1Generator` | 10 | 2–8 |
| `v90_mod.o` (linked) | `__vt_9CINFOBase` (V) | 10 | 2–9 |
| `v90_mod.o` (linked) | `__vt_7CMPBase` | 7 | 4, 5 |
| `v90_mod.o` (linked) | `__vt_12CMPDetection` (V) | 7 | 3, 4, 5 |
| `v90_mod.o` (linked) | `__vt_15CViterbiGeneric` | 8 | 5 |
| `v90_mod.o` (linked) | `__vt_15CPeriodicTrnSeq` (V) | 3 | 2 |
| **`mod_basic2.o` (NOT linked)** | `__vt_9CHardware` | 38 | **8–37** |
| `mod_octopus.o`, `mod_session_ctrl.o`, `myserial.o`, `dbgscr_mod.o` | — | — | none |

`CModem`'s five pure slots, named from a concrete subclass
(`__vt_4CV21` in `fsks_mod.o`, which overrides all five):

| slot | method |
|---|---|
| 2 | `Init()` |
| **3** | **`Apply(short*, int, short*, int)`** |
| 4 | `Close()` |
| 7 | `GetMonitor(MONITOR*)` |
| 8 | `GetConnectionType()` |

Confidence: **certain** (enumerated mechanically from the relocation tables).

---

## 3. Which one actually fires: exactly one site, in `fbks_mod`

Because `build.sh` localises each module's symbols, the linked binary contains
six distinct `__pure_virtual` functions — one per loaded module — so the module
is identifiable from the address alone. Breakpoints on all six, over a complete
`./build/hsfuser pair` run:

```
COUNTS fsks=0 tones=0 v34=0 v90=0 fbks=87 devmgr=0
```

(87 in that run, 89 in another — the count varies slightly with training
timing. `mod_basic2`'s copy cannot fire: `mod_basic2.o` is not in `build.sh`'s
`MODULES` list, so `__vt_9CHardware` is not in the binary at all.)

Every hit has the same backtrace:

```
#0  __pure_virtual                  (fbks_mod's copy)
#1  Element_DataModemApply          (mod_dev_mgr)
#2  ElementApply                    (mod_octopus)
#3  Element_AutomodeApply           (mod_dev_mgr)
#4  ElementApply                    (mod_octopus)
#5  HW_IntHandler                   (mod_octopus)
#6  hwloop_tick()                   src/hwloop.c:350
```

So: none of `CTx`, `CINFOBase`, `CMPDetection`, `CToneDataPump`,
`CRxAbstractK56`, `CK56Abstract`, `CViterbiGeneric`, `CPeriodicTrnSeq`,
`CGlobalsInterface`, `CK56AbstractConfig`, `CMPBase`, `CINFO1Generator` is ever
invoked through a pure slot. Only `CModem`, only slot 3, only in `fbks_mod`.

Confidence: **very high** (measured, all six sites instrumented simultaneously).

---

## 4. The call site

`Element_DataModemApply`, `mod_dev_mgr.o .text+0x6008`. The dispatch:

```
    6096:  8b 53 24              mov    0x24(%ebx),%edx     # edx = elem->modem   (this)
    6099:  8b 45 fc              mov    -0x4(%ebp),%eax
    609c:  8b 8a b0 00 00 00     mov    0xb0(%edx),%ecx     # ecx = this->vptr    (offset 0xb0!)
    60a2:  50                    push   %eax                #   arg4 txLen
    60a3:  8b 45 f8              mov    -0x8(%ebp),%eax
    60a6:  50                    push   %eax                #   arg3 txBuf
    60a7:  56                    push   %esi                #   arg2 rxLen
    60a8:  57                    push   %edi                #   arg1 rxBuf
    60a9:  52                    push   %edx                #   this
    60aa:  8b 41 0c              mov    0xc(%ecx),%eax      # eax = vtable slot 3
    60ad:  ff d0                 call   *%eax               # CModem::Apply(...)
    60af:  83 c4 14              add    $0x14,%esp          # return value in %eax is DISCARDED
```

Observed arguments at the breakpoint (this build): `this=0xf7a582e8`,
`rxBuf=0xf7a57a78`, `rxLen=0x40`, `txBuf=0xf7a4e73c`, `txLen=0x40` — 64 samples,
consistent with `Apply(short*, int, short*, int)`.

The vptr is at object offset `0xb0`, not 0: GCC 2.x placed `CModem`'s vptr after
its data members. `CModem::CModem` in `fbks_mod.o .text+0x1ef10`:

```
   1ef1a:  c7 83 b0 00 00 00 ..  movl   $__vt_6CModem,0xb0(%ebx)
```

At every hit the vptr read at `this+0xb0` resolves to **`__vt_6CModem` in
`fbks_mod`**, and slot 3 of that table is `__pure_virtual`. Confirmed by
dumping all 26 slots at the breakpoint.

Confidence: **certain**.

---

## 5. Root cause: the `pV32` module-global singleton

`fbks_mod.o` exports one symbol, `GetFallBackInterface`, returning
`FallBackExportedFunctions` = `{ GetModemInstance, CloseModemInstance,
GetCModemVersion, GetCAppGlobengVersion, SetMemoryAllocator }`.
`Element_DataModemCreate` (`mod_dev_mgr.o .text+0x5450`) resolves a module by id
and then calls `iface->GetModemInstance(dpId)`, storing the result in
`elem->modem` at `+0x24` (`.text+0x559e`).

`fbks_mod.o GetModemInstance` (`.text+0x90`), dispatching on `dpId` 0x0c–0x15:

```
      c0:  a1 00 00 00 00        mov    pV32,%eax          # R_386_32 pV32
      c5:  85 c0                 test   %eax,%eax
      c7:  75 20                 jne    e9                 # <-- return the CACHED object
      c9:  6a 22                 push   $0x22
      cb:  68 c0 00 00 00        push   $.rodata           # file/line for the allocator
      d0:  68 84 70 00 00        push   $0x7084            # sizeof(CV32)
      d5:  e8 fc ff ff ff        call   __nw__FUiPci
      da:  50                    push   %eax
      db:  e8 fc ff ff ff        call   __4CV32
      e0:  a3 00 00 00 00        mov    %eax,pV32          # cache it
```

Dispatch table (`.rodata+0x114`):

| dpId | handler |
|---|---|
| 0x0c, 0x0d, 0x15 | `new CV22bModem` — **fresh every call**, not cached |
| **0x10, 0x11** | **`CV32` — module-global singleton `pV32`** |
| 0x0e, 0x0f, 0x12–0x14 | return `NULL` |

`CV32` (dpId 0x10 / 0x11) is the **only** singleton anywhere in the datapump
set: `fsks_mod`'s `GetModemInstance` always `new`s (`CV23Modem`, `CV8`, `CV21`),
and `v34module`/`v90_mod`'s `GetModemInstance` are one-line `new CV34` /
`new CV90`.

`CloseModemInstance` (`.text+0xf0`) clears the cache and destroys the object it
is *handed* — it does not check ownership:

```
     120:  c7 05 .. 00 00 00 00  movl   $0x0,pV32
     12a:  85 d2                 test   %edx,%edx
     12c:  74 08                 je     136
     12e:  6a 03                 push   $0x3              # __in_chrg = in-charge + delete
     130:  52                    push   %edx
     131:  e8 fc ff ff ff        call   _._4CV32
```

`~CV32` (`.text+0x29c`) writes `__vt_4CV32` to `+0xb0` on entry and tail-calls
`~CModem` (`.text+0x1ef5c`), which writes the **abstract base** vtable back and
then frees:

```
   1ef64:  c7 86 b0 00 00 00 ..  movl   $__vt_6CModem,0xb0(%esi)   # <-- the pure-virtual vtable
   ...
   1ef8d:  f6 c3 01              test   $0x1,%bl                   # __in_chrg bit 0
   1ef90:  74 06                 je     1ef98
   1ef92:  56                    push   %esi
   1ef93:  e8 fc ff ff ff        call   __builtin_delete
```

That last store is the whole mystery: **a destroyed `CV32` has
`__vt_6CModem` in its vptr slot, and `__vt_6CModem` slot 3 is
`__pure_virtual`.**

Confidence: **certain** (static), corroborated by a hardware watchpoint on
`this+0xb0` that caught every write with a backtrace.

---

## 6. The runtime timeline

`Element_DataModemCreate`'s element-type table (`.rodata+0x2f00`, index =
`elemType - 6`) maps `elemType 8 -> dpId 0x10` (V.32), `elemType 9 -> dpId 0x11`,
`elemType 11 -> dpId 0x0d` (V.22bis), `elemType 16 -> dpId 0x1e` (V.34/V.90).

Instrumented `./build/hsfuser pair` run (`dev=0xf7a408f0` is modem 1, the
**answering** side; `dev=0xf7b418f0` is modem 0, the **originating** side):

```
[CREATE  V.32] elem=0xf7a57a38 modem=0xf7a582e8 dev=0xf7a408f0   PV so far 0
                 ^ answering side: AM_StartAnswer -> AM_StartElement -> ElementCreate
                   -> Element_DataModemCreate -> GetModemInstance(0x10) -> new CV32, pV32 = it

[CREATE  V.32] elem=0xf7b8bb9c modem=0xf7a582e8 dev=0xf7b418f0   PV so far 0
                 ^ originating side gets the SAME object back from the cache

[DESTROY elem=0xf7b8bb9c modem=0xf7a582e8 dev=0xf7b418f0 type=0x8]  PV so far 0
  [operator delete] ptr=0xf7a582e8
                 ^ AM_StopElement -> ElementDestroy -> Element_DataModemDestroy
                   -> CloseModemInstance -> ~CV32 -> ~CModem: vptr := __vt_6CModem

        ... 89 x "pure virtual method called" ...
            answering side's elem 0xf7a57a38 still holds modem = 0xf7a582e8
            and calls Apply on it once per HW_IntHandler tick

[DESTROY elem=0xf7a57a38 modem=0xf7a582e8 dev=0xf7a408f0 type=0x8]  PV so far 89
  [operator delete] ptr=0xf7a582e8
                 ^ answering side finally drops it; messages stop
TOTAL PV = 89
```

Note the inversion worth stating plainly: the messages **appear on the
answering side**, but the **originating side's teardown** is what causes them.
The answering side is the victim, not the culprit.

Confidence: **very high** (direct measurement, reproducible across runs).

---

## 7. Is it harmless? Mostly — with one caveat that is currently masked

**The pure call itself is harmless.** `__pure_virtual` returns (§1) and
`Element_DataModemApply` discards the return value (`add $0x14,%esp` at
`.text+0x60af`, §4). The `rxBuf`/`txBuf` the dead datapump was handed are simply
left untouched: the answering side's V.32 automode element produces no output
and consumes no input from that point on. Since both ends negotiate V.90/V.34,
V.32 is never selected and `CONNECT 115200` is unaffected — and the data test
passes.

**The object is not merely destructed, it is *deleted*.** `~CModem` calls
`__builtin_delete` (§5), which in `fbks_mod.o .text+0x20460` is:

```
   20463:  8b 0d 00 00 00 00     mov    ghMemMgrInstance,%ecx
   20470:  8b 15 00 00 00 00     mov    gpMemMgrIf,%edx
   20477:  a1 00 00 00 00        mov    ghMemMgrClient,%eax
   2047e:  8b 42 2c              mov    0x2c(%edx),%eax
   20481:  ff d0                 call   *%eax                 # Free(hInstance, hClient, ptr)
```

`ghMemMgrInstance` / `ghMemMgrClient` are **module-global** and are re-pointed at
the current modem instance by `SetModemInstanceGlobals`, called at the top of
every `Element_DataModem*` entry point. So `operator delete` frees against
*whichever instance is currently executing*.

`0xf7a582e8` is therefore freed **twice**, against two different heaps:

```
[MemMgr_Free] hInst=0x81a21b0 hClient=0x8204730 ptr=0xf7a582e8   <- originating side's heap: WRONG owner
[MemMgr_Free] hInst=0x81a71c0 hClient=0x81af1b0 ptr=0xf7a582e8   <- answering side's heap: correct owner
```

The block was allocated from the answering instance's arena, so the *first*
free — the one that starts the 89 pure calls — is against a heap that does not
own it, and it is **explicitly rejected**. `MemMgr_Free` (one definition in the
whole build, `mod_octopus.o .text+0x1b54`) range-checks the block header against
the arena before touching it:

```
   +0xc2 (1c16):  8b 4d e0        mov    -0x20(%ebp),%ecx   # ecx = arena base
   +0xc5 (1c19):  39 4d d8        cmp    %ecx,-0x28(%ebp)   # -0x28(%ebp) = ptr - 8 (block header)
   +0xc8 (1c1c):  72 07           jb     +0xd1              #   below base   -> reject
   +0xca (1c1e):  01 ca           add    %ecx,%edx          # edx = base + arena size
   +0xcc (1c20):  39 55 d8        cmp    %edx,-0x28(%ebp)
   +0xcf (1c23):  76 0c           jbe    +0xdd              #   inside arena -> proceed to LL_SearchNode
   +0xd1 (1c25):  8b 45 08        mov    0x8(%ebp),%eax     # reject path: take the lock handle...
   +0xd4 (1c28):  8b 40 7c        mov    0x7c(%eax),%eax
   +0xd7 (1c2b):  50              push   %eax
   +0xd8 (1c2c):  e9 ..           jmp    +0x197
   +0x197(1ceb):  e8 fc ff ff ff  call   OSCriticalSectionRelease
   +0x19c(1cf0):  b8 01 00 00 00  mov    $0x1,%eax          # ... release, return 1 (error), free NOTHING
```

So the first free is a no-op by design, not by luck. A watchpoint on
`this+0xb0` for a whole run shows only one zeroing pass (`OsMemSet` from
`MemMgr_Free`), and it happens after the *second* free, by which point no
element references the object any more. The block is then recycled
(`MemMgrCommitPages` hands pieces of `0xf7a58…–0xf7a5f36c` to later
allocations) — safely, because nothing points at it.

So the correct wording is **benign in this scenario, with a real latent
hazard**: the only reason 89 stale `Apply` calls read an intact vptr rather than
recycled memory is that the cross-instance free was rejected by that range check.
Nothing about the *element* logic prevents it. If both instances shared one
arena — or if the object had been allocated from whichever instance frees it
first — `Element_DataModemApply` would load a vptr out of reallocated memory and
`call *` an arbitrary word. That is a crash, not a log line.

Confidence: **high** — the double free, the wrong-heap rejection and the single
zeroing pass were all directly observed, and the rejection is confirmed in the
disassembly rather than inferred from absence. The claim is scoped to this
scenario and this build; nothing here proves a *different* element/instance
ordering could not free the block while it is still referenced.

---

## 8. Proof: remove the cache, the messages disappear

Non-destructive runtime experiment — patch the process image in gdb at `main`,
NOPing the `jne` that returns the cached object (`75 20` -> `90 90`), so every
`GetModemInstance(0x10)` allocates a fresh `CV32`. Nothing on disk was touched.

```
[patched] pV32 cache check NOPed
[CV32 ctor] this=0xf7a582e8      <- answering side
[CV32 ctor] this=0xf7b8c44c      <- originating side gets its OWN object
modem 0: [\r\nCONNECT 115200 \r\n]
modem 1: [\r\nRING\r\n\r\nCONNECT 115200 \r\n]
0 -> 1: VERIFIED (256 bytes byte-for-byte)
1 -> 0: VERIFIED (256 bytes byte-for-byte)
PV COUNT (patched) = 0
```

89 → 0, with the call and the data path unaffected. The singleton is the whole
cause.

Confidence: **very high**.

---

## 9. The `CHardware` hypothesis is disproven

It was reasonable to suspect that the engine wanted hardware virtuals beyond our
flat 24-entry `HW_*` table: `__vt_9CHardware` has 30 pure slots (8–37), more
than any other table in the driver. `__vt_15CBasic2Hardware` names them —
`HWGoOffHook`, `HWGoOnHook`, `ModemMonitor`, `ModemControl`, `ModemConfigure`,
`EnableInterrupts`, `DisableInterrupts`, `SetSpeakerVolume`, `LinuxISRIrq`,
`SharedHardwareIntHandler`, `Sleep`, `Wakeup`, `SetExternalSpeaker`,
`SetDAARelay`, `GetDAARelay`, `SetD3`, `SetACPIState`, `ArmWakeOnRing`,
`BufferSwitch`, `Mute`, `ConnectHandset`, `GetCpuFreq`, `VoiceChannelsSupported`,
`GetDMATime`, `AllocateInterrupt`, `DeallocateInterrupt`, `HWActivate`,
`HWDeactivate`, `HWHook`, `HWInitRegs` (and `HWClose` at slot 38).

It is not the answer, for two independent reasons:

1. Both `__vt_9CHardware` and its `__pure_virtual` live in `mod_basic2.o`, which
   `build.sh` does **not** link (`MODULES` omits it). Neither symbol is in
   `build/hsfuser`. That vtable cannot be reached.
2. The per-module counters (§3) show `fbks=87, everything else 0`. Nothing
   outside `fbks_mod` calls a pure slot at all.

`CHardware` is `CBasic2Hardware`'s *internal* base class, private to
`mod_basic2`. The engine never sees it: it only ever sees the flat `HW_*` table
returned by `GetBasic2Funcs`, which `src/hwloop.c` implements in full. This is
the same reason `HW_HookInterrupt` / `HW_EnableInterrupts` are never called on us
(already recorded in `README.md`).

Confidence: **certain**.

---

## 10. Verdict

The task offered (a) a gap in our backend, (b) an artefact of an object we
construct differently, (c) something the original driver did on real hardware
too. None fits cleanly; the honest answer is a fourth category:

> **A latent defect in the original `fbks_mod.o`, unreachable on the hardware it
> shipped for, exposed by our harness running two modem instances against one
> copy of the module.**

- **Not (a).** Nothing about `hwloop.c` is involved. The object is a `CV32`
  datapump, constructed and destroyed entirely inside `fbks_mod`/`mod_dev_mgr`;
  `hwloop.c` only supplies the tick that drives `HW_IntHandler`. There is no
  hardware virtual the engine wants and we do not provide (§9).
- **Not (b).** We do not construct this object at all — the device manager does,
  through the driver's own factory, with the driver's own arguments.
- **Not (c) as stated.** On the hardware this driver shipped for — one PCI HSF
  card, one `ComCtrl` instance, one copy of `fbks_mod.o` — `GetModemInstance(0x10)`
  is called once per element lifetime and the singleton is never contended. The
  messages would not have appeared. The bug was *there*, but dormant.
- It is nonetheless a **genuine driver bug**, not a harness invention: two HSF
  cards in one machine would have hit it in 2000, because `pV32` is module-scope,
  not instance-scope. Our two-instances-in-one-process harness reproduces exactly
  that configuration.

**Could a single instance hit it?** `dpId 0x10` and `0x11` share the same `pV32`
slot, and `Element_DataModemCreate` maps `elemType 8 -> dpId 0x10` and
`elemType 9 -> dpId 0x11`. So one instance would hit the same bug if it ever had
elemType 8 and 9 elements live at once. Checked statically: `AM_StartElement`
(`mod_dev_mgr.o .text+0x791c`) has 14 call sites; nine pass a constant
(`0x08` ×3, `0x0b` ×2, `0x0f`, `0x0e`, `0x10` ×2) and five pass a register.
elemType 9 **is** reachable — `AM_V8EventCB .text+0x7d68` (`mov $0x9,%eax`,
whose `else` arm at `+0x7d70` is `mov $0x8,%eax`) and `FM_ModulationStart
.text+0x95c7` — but at every such site 8 and 9 are the two arms of one
either/or selection, never both. Where the type is forwarded
(`AM_OrgStartDataModulation`, `AM_AnsStartDataModulation`), the code explicitly
stops the previous data-modem element first: `.text+0x8a94` and `.text+0x8fab`
are both `AM_StopElement(tag, 8, …)` immediately followed by
`AM_StartElement(tag, %esi, 1)`. No site starts 9 without stopping 8.

So: reachable, but never concurrent at any site examined. The single-instance
dormancy claim stands. (The `push $0x9` at `.text+0x8bb2` is a `TIMER_TYPE`
argument to `AM_RestartTimer`, not an `ELEMENT_TYPE` — it is not a counter-example.)
In the traced run only elemTypes 7, 8, 11 and 16 were ever created.

---

## 11. Recommendation

**Document it as benign for the current test, and optionally neutralise the
cache at build time. Do not change `src/hwloop.c` — there is nothing there to
fix.**

### Do this to the docs

Replace the open item in `docs/README.md` ("`pure virtual method called` is
logged repeatedly during the answer path … something's vtable slot is
unimplemented") with a pointer to this file, and add it to the "things that
turned out to be false" list: the vtable slot is not unimplemented by *us* — it
is the abstract base's slot, reached because the object had already been
destroyed.

### Optional fix, if the log noise or the latent hazard is worth removing

Neutralise the singleton in the **build copy** of the object, leaving
`PCI_56K_V2/` untouched. `build.sh` already rewrites each module into
`build/obj/` (`objcopy --localize-symbols`, then `tools/depriv.py`); add the
patch as one more step there, applied to `build/obj/fbks_mod.o`:

- locate the symbol `GetModemInstance` in `fbks_mod.o` (it is at `.text+0x90` in
  the September-2000 object, but resolve it from the symbol table — do not
  hard-code that);
- verify the byte pattern at **`GetModemInstance + 0x30`**:
  `a1 00 00 00 00` (`mov pV32,%eax`, carrying an `R_386_32 pV32` relocation on
  its operand), then `85 c0` (`test %eax,%eax`) at `+0x35`, then `75 20` (`jne`)
  at `+0x37`;
- write `90 90` over the two bytes at **`GetModemInstance + 0x37`**. Refuse to
  patch if the pattern does not match.

Effect: `GetModemInstance(0x10 | 0x11)` allocates a fresh `CV32` every call and
still stores it in `pV32` (now merely a vestigial "last created" pointer, read by
nobody). `CloseModemInstance` continues to destroy the pointer it is *handed*,
not `pV32`, so each instance destroys its own object exactly once. Verified
equivalent by the gdb experiment in §8: 0 pure calls, `CONNECT 115200` on both
ends, 256 bytes verified byte-for-byte in each direction.

Guard it behind an environment variable or a build flag and log when it is
applied — it is a deliberate deviation from the shipped driver, and the "things
that turned out to be false" section of `README.md` exists precisely because
unevidenced changes cost time later.

### The more faithful alternative

Run **one modem per process**. That is what the original driver actually was:
one card, one instance, one copy of each module's globals. It removes this bug
and every other module-global aliasing hazard between the two instances at once
— `pV32` is unlikely to be the only one, since `ghMemMgrInstance`,
`ghMemMgrClient` and `gpMemMgrIf` (§7) are module-globals swapped per call by
`SetModemInstanceGlobals`, an approach that is only safe while exactly one
instance is mid-call. Two processes talking over a socket instead of
`src/pair.c` would cost a little plumbing and buy structural correctness.
