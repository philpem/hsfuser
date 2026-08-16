# The HSF sample-pump contract (year-2000 PCI_56K_V2 driver)

Reverse-engineered for interoperability: what the modem engine expects from the
hardware layer, so a synthetic backend can feed PCM instead of PCI DMA.

## Sources

| file | role |
|---|---|
| `PCI_56K_V2/mod_basic2.o` | the hardware backend (`CBasic2Hardware : CHardware`), full symbols |
| `PCI_56K_V2/mod_dev_mgr.o` | **the caller** — `DevMgr_Open`, `HW_IntHandler`, `HWEventDetected`, `SignalMgr*`, `CFifo`, full symbols |
| `hsfmodem/modules/imported/include/dpaloem.h` | 2010 headers: `BOARD_PARAMS`, `HW_DATA` (primary source) |
| `hsfmodem/modules/imported/include/osmemory_ex.h` | `OsMemDMAAllocate` prototype (primary source) |
| `hsfmodem/modules/snd-hda-codec-hsfmodem.c`, `GPL/hda/patch_conexant.c`, `osdcp.c` | 2010 GPL: modem PCM rate/format (primary source) |

All addresses below are section-relative offsets in the named `.o`, as printed by
`objdump -dr`. `mod_basic2.o` addresses are unqualified; `mod_dev_mgr.o` addresses are
marked *(dm)*.

### vtable decode key

`CBasic2Hardware`'s vptr lives at **object offset 0x1ec** (GCC 2.x puts it after the
data members). The vtable symbol `__vt_15CBasic2Hardware` at `.rodata+0x3e0` *is* the
address point, entries are 4 bytes. Cross-check: `HW_Init` dispatches
`mov 0x1ec(%ebx),%edx / mov 0x14(%edx),%eax` (`29a9`, `29e1`) and `.rodata+0x3e0+0x14 =
0x3f4`, whose relocation is `Init__9CHardware…`. Exact hit. Slots used below:

| byte off | method | | byte off | method |
|---|---|---|---|---|
| 0x0c | HookInterrupt | | 0x7c | GetDMATime |
| 0x14 | Init | | 0x88 | HWActivate |
| 0x34 | EnableInterrupts | | 0x8c | HWDeactivate |
| 0x38 | DisableInterrupts | | 0x94 | HWInitRegs |
| 0x40 | LinuxISRIrq | | 0x68 | Mute |
| 0x44 | SharedHardwareIntHandler | | 0x78 | VoiceChannelsSupported |

---

## 1. `MEM_BUFFER_PAIR`

```c
typedef struct MEM_BUFFER_PAIR {   /* 16 bytes */
/* +0x00 */ UINT32   PhysAddr;    /* bus/physical address of the DMA ring   [PROVEN] */
/* +0x04 */ UINT16  *pBuffer;     /* kernel-virtual address of the same ring[PROVEN] */
/* +0x08 */ UINT32   unknown;     /*                                  [NOT DETERMINED] */
/* +0x0c */ void   (*pCallback)(void);  /* per-pair callback           [MEDIUM] */
} MEM_BUFFER_PAIR;
```

**Size 16 — from the caller's stack frame.** Restricting the local-variable census to
`DevMgr_Open` proper (dm `6e8`–`ac9`), every `-N(%ebp)` reference in the function is one
of:

```
-0x100 -0xf4 -0xf0 -0xec -0xe8 -0xe4 -0xe0   (pointers/scalars)
-0xda -0xd8 -0xd5 -0xd4 -0xd0 -0xce -0xcc     (scalars)
-0xc8 -0xc4 -0xc0 -0xb8 ......... -0x44       (the BOARD_PARAMS local, see §2)
-0x40 -0x30 -0x20 -0x10                       (the four MEM_BUFFER_PAIRs)
-0x14 -0x4                                    (their +12 fields)
```

The `BOARD_PARAMS` local starts at `-0xc8` and its last member is written at `-0x44`
(= +132), i.e. it ends at `-0x40`. **The four pairs then tile `[-0x40, 0)` exactly:
64 bytes ÷ 4 = 16.** Nothing at `-0x8`, `-0xc`, `-0x18`, `-0x1c`, `-0x28`, `-0x2c`,
`-0x38`, `-0x3c` — the caller leaves +0, +4 and +8 of each pair to the callee and writes
only +12.

**The pair is (physical address, virtual address) of one and the same buffer.** That is
the whole point of the name.

### Offset 0 — physical address. Confidence: **proven**

`SignalMgrMonitor` *(dm `2884`–`28ec`)* fills the caller's struct:

```
2884:  mov 0x2004(%ebx),%eax     ; the "DMA Rx Line fifo" CFifo*
288a:  push %eax
288b:  call FifoGetPhysAddr
2890:  mov %eax,(%esi)           ; pair->PhysAddr  = phys
...
28e5:  call FifoGetVirtAddr
28ea:  mov %eax,0x4(%esi)        ; pair->pBuffer   = virt
```

`HWInitRegs` reads **only** offset 0 from each of the four pairs (`e1c`–`e46`):

```
e1c: mov 0x14(%ebp),%eax ; mov (%eax),%eax ; mov %eax,0x29c(%ebx)
e27: mov 0x18(%ebp),%eax ; mov (%eax),%eax ; mov %eax,0x2a0(%ebx)
e32: mov 0x1c(%ebp),%eax ; mov (%eax),%eax ; mov %eax,0x2a4(%ebx)
e3d: mov 0x20(%ebp),%eax ; mov (%eax),%eax ; mov %eax,0x2a8(%ebx)
```

and `WakeupRegisters` programs exactly those four dwords into the four DMA base
registers (`21df`, `21fe`, `221d`, `223a`) — so offset 0 is unambiguously a bus address.

### Offset 4 — kernel virtual address. Confidence: **proven**

`FifoGetVirtAddr` *(dm `9860`)* returns `pFifo->[0x144]`; `CFifo::Init` *(dm `6459`)*
obtained it from

```
6448: lea 0x144(%esi),%eax ; push        ; ppBuffer
644f: push %esi                          ; pMemHandle
6450: lea 0x140(%esi),%eax ; push        ; ppPhysAddr
6457: push $0x1                          ; nPages
6459: call OsMemDMAAllocate
```

matching the published prototype in `osmemory_ex.h:242`:
`OsMemDMAAllocate(UINT32 nPages, PUINT16* ppPhysAddr, HANDLE* pMemHandle, PUINT16* ppBuffer)`.
Note the type: **`PUINT16`**. `OsMemDMAAllocate` *(dm `302c`)* `kmalloc`s 4096 bytes,
retrying until the pointer is 64 KiB-aligned (`3067: cmpw $0x0,(%edx,%edi,1)`), and
derives `phys = virt & 0x3FFFFFFF` (`307d`).

> **Load-bearing for a software backend:** `mod_basic2` itself only ever touches offset 0,
> but a synthetic backend must move samples through **offset 4**, which is proven to be
> the same 4096-byte `kmalloc` region the engine's FIFOs read and write.

### Offset 12 — per-pair callback. Confidence: **medium**

In `DevMgr_Open`, the four pairs are stack locals at `-0x10`, `-0x20`, `-0x30`, `-0x40`
(`861`, `876`, `837`, `84c`) — a 16-byte stride. Immediately after populating them:

```
8b2: movl $0x0,-0x4(%ebp)     reloc → VoiceRx_CallBack   ; = (-0x10) + 12
8b9: movl $0x0,-0x14(%ebp)    reloc → VoiceTx_CallBack   ; = (-0x20) + 12
```

`-0x10` is the *Rx Voice* pair and `-0x20` is the *Tx Voice* pair (see §2), so the
callback assigned to each is the matching one. That is the argument. The competing
reading — an 8-byte struct plus two ordinary locals GCC happened to park there — is not
excluded, but the exact +12/+12 coincidence at the exact stride, with nothing at −0x8 or
−0xc, favours the field reading.

Both callbacks are **empty stubs** *(dm `530`, `544`)*, consistent with
`VoiceChannelsSupported` returning 0 on this board (`283c`: `xor %eax,%eax; ret`).

### Offset 8 — **not determined.** Nothing in either object reads or writes it.

### Size 16 — confidence **high** (exact tiling of `[-0x40, 0)` in the caller frame, plus
the +12 use). Nothing rules out a 5th field past +12 that is simply never touched, but
there is no room for one inside 16 bytes.

---

## 2. `HW_Init` — full argument list

Export table entry 4 (`.data+0x30` of `mod_basic2.o`). `HW_Init` *(`2994`)* is a pure
forwarder: null-check `this`, re-push all 12 arguments unchanged, `call *0x14(vptr)` →
`CHardware::Init` (`3c8`).

Call site: `DevMgr_Open` *(dm `a1a`–`a6e`)*, `call *0x10(%edx)` where `%edx = dev->hwIf`.

| # | ebp off in `CHardware::Init` | type | value at the call site | meaning |
|---|---|---|---|---|
| 1 | 0x08 | `char* self` | `dev->[0x3c]` | object from `HW_Create` |
| 2 | 0x0c | `unsigned short` | **128** | **samples per interrupt block** |
| 3 | 0x10 | `void(*)(void*,u16,u16,int)` | `HW_IntHandler` | **the samples handler** |
| 4 | 0x14 | `void(*)(void*,CommonStatus,int,int)` | `HWEventDetected` | async status/event callback |
| 5 | 0x18 | `MEM_BUFFER_PAIR*` | SignalMgrMonitor(0) | **"DMA Rx Line fifo"** |
| 6 | 0x1c | `MEM_BUFFER_PAIR*` | SignalMgrMonitor(1) | **"DMA Tx Line fifo"** |
| 7 | 0x20 | `MEM_BUFFER_PAIR*` | SignalMgrMonitor(2) | **"DMA Rx Voice fifo"** |
| 8 | 0x24 | `MEM_BUFFER_PAIR*` | SignalMgrMonitor(3) | **"DMA Tx Voice fifo"** |
| 9 | 0x28 | `unsigned short` | **1024** | **total samples in each ring** |
| 10 | 0x2c | `unsigned long` | `dev->[0xc0]` | stored at `this+0x8`; never read in this object |
| 11 | 0x30 | `BOARD_PARAMS*` | `-0xf0(%ebp)` | copied by value, **136 bytes** |
| 12 | 0x34 | `unsigned long` | **0** | not read anywhere in `mod_basic2.o` |
| 13 | 0x38 | `void*` | `%esi` = the DevMgr device object | **context passed back as arg 1 of both callbacks** |

The names in the last column for args 5–8 are literal `.rodata` strings passed to
`FifoInit` *(dm `25a0`–`2603`, strings at `.rodata` 0x166/0x177/0x188/0x19a)*:
`"DMA Rx Line fifo"`, `"DMA Tx Line fifo"`, `"DMA Rx Voice fifo"`, `"DMA Tx Voice fifo"`.
Confidence **proven**.

Args 2 and 9 come from `SignalMgrMonitor` cases 4 and 5 *(dm `28f0`, `28f7`)*:

```
28f0: movw $0x80,(%esi)      ; 128   -> HW_Init arg 2
28f7: movw $0x400,(%esi)     ; 1024  -> HW_Init arg 9
```

### What `CHardware::Init` does with them (`3c8`–`4ab`)

```
3d7: mov %ecx,0x10(%ebx)          ; this->m_SamplesHandler = arg3
3dd: mov %ecx,0x150(%ebx)         ; this->m_pContext       = arg13
3f0: mov %eax,0x8(%ebx)           ; this->[0x08]           = arg10
3fd: mov %esi,0x14(%ebx)          ; this->m_StatusHandler  = arg4
400: mov %cx,0x4(%ebx)            ; this->[0x04]           = arg2 (128)
404: lea 0x154(%ebx),%edi
40e: mov $0x22,%ecx
413: rep movsl                    ; copy 34 dwords = 136 bytes of BOARD_PARAMS
41b: mov %ecx,0x1dc(%ebx)         ; this->m_pHwData = &copy[132]
...
44e: mov -0x4(%ebp),%eax          ; arg9  = 1024
454: divw -0x2(%ebp)              ; / arg2 = 128   ->  8
45e: push $0x80                   ; 128
     call vtable[0x94]            ; HWInitRegs(this, 128, 8, a, b, c, d)
     call vtable[0x0c]            ; HookInterrupt
     call vtable[0x38]            ; DisableInterrupts   (a no-op stub, 1924)
```

Note the literal `$0x80` at `45e`: the "128 samples per block" figure is **hardcoded in
the base class as well as supplied by the caller**. `arg9/arg2 = 8` is the number of
blocks in the ring.

`BOARD_PARAMS` is 136 bytes in this build (from the `rep movsl` count), independently
confirmed by the caller's stack frame: the local starts at `-0xc8(%ebp)` and its last
member is written at `-0x44(%ebp)` = +132, ending at `-0x40`. It ends with a 4-byte
`HW_DATA` bitfield at offset 132, whose address is cached at `this+0x1dc`.

Field identifications, matching `dpaloem.h`'s declaration order exactly
(`BOOL, BOOL, BOOL, DWORD, WORD wDAAType`):

| off | `dpaloem.h` name | written by `DevMgr_Open` | used by `mod_basic2.o` |
|---|---|---|---|
| 0 | `BOOL f3VoltsIA` | `945`: `mov %ecx,-0xc8(%ebp)` | `9c9`, `a39`: `cmpl $0,0x154(%edx)` → adds codec gain |
| 4 | `BOOL fSpkMuteHWPresent` | `950`: `mov %ecx,-0xc4(%ebp)` | — |
| 8 | `BOOL fSpkMuteHWPolarity` | `964`: `mov %ecx,-0xc0(%ebp)` | — |
| 0x10 | `WORD wDAAType` | `92e`: `mov %ax,-0xb8(%ebp)` | compared to 1 and 2 at `862`, `b60`, `1f7b`, `217d`, … |
| 0x7c | `BYTE VoiceCodecMicGain` (medium) | — | `8cf`: values 0/10/15/20 → codec field 0/0x200/0x400/0x600 |
| 0x84 | `HW_DATA HwData` | `8eb`/`91e`: 4-byte config read (item `0x17E`) into `-0x44(%ebp)` | `41b` (`m_pHwData`) |

`HW_DATA` bit uses in `mod_basic2.o`, all matching `dpaloem.h:137`:

| bit | name | use |
|---|---|---|
| 0 | `VoiceCodecPresent` | `fa9`: selects `CalcNumOfVSamples`; `a51`: sample-IRQ mask 8 vs 2 |
| 1–3 | `ModemMicGain` | `9e3`: `shr $1; and $7` |
| 4 | `ModemMicAttenuation` | `9af`: `testb $0x10` |
| 5–7 | `DACInputSource` | `9e3`: `shr $5; and $7` |
| 9 | `OSCOff` | `1fde`: `testb $0x2,0x1(%eax)` in `Sleep` |
| 10 | `Riptide` | `c3d`, `930`, `2359`: selects 49.152 MHz vs 28.224 MHz master clock |
| 13 | `CharlemagneHandset` | `214e`: `testb $0x20,0x1(%eax)` |

---

## 3. The sample-pump protocol

### 3.1 There are no ping-pong halves

This is the headline correction. The four DMA channels are **free-running circular
rings of 1024 samples each**, and the driver does not track halves at all — it reads the
hardware's *current-address* register and computes the true delta each interrupt.

`CalcNumOfSamples(int fPeek)` (`113c`):

```
1144: mov 0x240(%ebx),%eax   ; reg offset 0x180 = Tx-Line current addr
114c: call dwGetBasic2Reg    -> %esi
1153: mov 0x244(%ebx),%eax   ; reg offset 0x184 = Rx-Line current addr
115b: call dwGetBasic2Reg    -> %ecx
1164: sub 0x2b0(%ebx),%edx   ; minus the saved previous Rx-Line address
116a: sar $0x2,%edx          ; -> dwords consumed
116d: jns 117a
1171: mov 0x2be(%ebx),%ax    ; ring size in dwords (=512)
1178: add %eax,%edx          ; wrap
117c: add %ax,%ax            ; result = 2 * dwords = number of 16-bit samples
117f: cmpl $0x0,0xc(%ebp)
1183: jne 1191               ; fPeek != 0 -> do not commit
1185: mov %ecx,0x2b0(%ebx)   ; commit new Rx-Line position
118b: mov %esi,0x2ac(%ebx)   ; commit new Tx-Line position
1198: and $0xffff,%eax
```

`CalcNumOfVSamples` (`11a0`) is byte-for-byte the same on registers `0x188`/`0x18c` and
saved positions `0x2b4`/`0x2b8`.

Ring geometry, from `HWInitRegs` (`e4a`–`e82`) with `(arg1,arg2) = (128, 8)`:

```
e4a: mov %si,0x2bc(%ebx)     ; m_nBlocks     = 8
e53..e5d: eax = (128 * 8) >> 2 = 256
e6a: mov %ax,0x2be(%ebx)
e7b: shlw $1,0x2be(%ebx)     ; m_RingDwords = 512
```

i.e. `m_RingDwords = nBlocks * samplesPerBlock / 2 = 512` dwords = **2048 bytes =
1024 samples**. This matches `CFifo::Init` *(dm `6478`)* exactly:

```
6478: movl $0x400,0x13c(%esi)   ; CFifo ring length = 1024 *samples*
```

(The `kmalloc` is 4096 bytes; only the first 2048 are used as the ring.)

The size/threshold register written by `WakeupRegisters` (`2257`–`2279`) is

```
2257: mov 0x2be(%ebx),%ax   ; 512
2261: divw 0x2bc(%ebx)      ; / 8  -> 64
226a: shl $0x10,%esi        ; 64 << 16
226f: mov 0x2be(%ebx),%ax
2276: shl $0x2,%eax         ; 512 * 4 = 2048
2279: or  %eax,%esi         ; 0x00400800
```

→ **interrupt every 64 dwords = 256 bytes = 128 samples; ring wraps at 2048 bytes.**

### 3.2 Who calls the samples handler

```
PCI IRQ
  └─ LinuxIntHandler(irq, dev_id, regs)        (0x94)   ; dev_id -> devdata -> CBasic2Hardware*
      └─ LinuxGlobalISR(pHw)                   (0x250)  ; vtable[0x40]
          └─ CBasic2Hardware::LinuxISRIrq()    (0x10e4)
               reg 0x04 -> this->[0x1f4]  (int status)
               reg 0x40 -> this->[0x1f8]
               if (status & this->[0x2c0] /*m_IntMask*/):
                   dwSetBasic2Mask(0x04, status)      ; ack
                   dwSetBasic2Reg (0x40, 0xffffffff)  ; ack
               └─ LinuxBH(pHw)                (0x26c)  ; called DIRECTLY, not deferred
                    crit_section_start()
                    └─ SharedHardwareIntHandler(this, 0, 0)   (0xf14) ; vtable[0x44]
                    crit_section_end()
```

`SharedHardwareIntHandler` (`f14`), sample path:

```
f20: mov 0x1f4(%esi),%eax
f26: and 0x2c0(%esi),%eax          ; masked status; bail if zero
f80: and 0x27c(%esi),%eax          ; sample-tick bit: 8 if VoiceCodecPresent else 2
f86: je  1046                      ; not a sample interrupt
f8c: incl IntCnt
f92: push $0 ; call CalcNumOfSamples(this, 0)     ; commit
f9a: mov %ax,-0x2(%ebp)
f9e: mov %eax,%edi                                ; edi = line sample count
fa9: testb $0x1,(%eax)                            ; HwData.VoiceCodecPresent
fae:   call CalcNumOfVSamples(this, 0)
fb6:   mov %ax,-0x2(%ebp)                         ; overrides the *second* argument only
fc4: call vtable[0x7c]                            ; GetDMATime()  (accumulates elapsed µs)
fcc: cmp $0x80,%di                                ; expected == 128
fd1: je  fde
fd8:   add %ebx,StrangeSamples                    ; .data+0x18
fde: incl count                                   ; .data+0x1c
fec: mov 0x10(%esi),%edx                          ; m_SamplesHandler
fef: test %edx,%edx ; je 1032                     ; -> PrintError("*** Did not call m_SamplesHandler ***")
ff8: add $0xff8c,%di ; cmp $0x18,%di ; jbe 101a    ; log if count outside [116,140]
101a: push $0x0                                   ; arg4
101c: movzwl -0x2(%ebp),%eax ; push                ; arg3 = voice sample count
1023: push %ebx                                   ; arg2 = line sample count
1024: push 0x150(%esi)                            ; arg1 = m_pContext (HW_Init arg 13)
102b: call *%edx
```

**Exactly one call per interrupt:**

```c
m_SamplesHandler(pContext,
                 (unsigned short) nLineSamples,   /* nominally 128 */
                 (unsigned short) nVoiceSamples,  /* == nLineSamples when voice absent */
                 0);
```

The driver's own sanity checks pin the expected value: `cmp $0x80,%di` (`fcc`) counts
deviations from 128, and `(n - 116) > 24` (`ff8`/`ffc`) logs anything outside **116…140**.
So the contract is "**128 samples per callback, jitter tolerated within ±12**".

The remaining branches of the handler use the status callback:

```
1086: test $0x200000,%edx ; -> m_StatusHandler(ctx, 0x3fe, 1, 0)      (1095)
10b0: and  0x210(%esi),%edx
10bf: cmpl $0,0x1fc(%esi)  ; only when off-hook flag set
10c8:                      ; -> m_StatusHandler(ctx, 0x3fd, 1, 0)     (10c8)
```

`HWEventDetected` *(dm `4ec`)* handles only `0x3fd`, forwarding to
`RingDetRingDetected` — so **`CommonStatus 0x3fd = RING detected**. `0x3fe` is raised but
ignored by the device manager (confidence: proven for 0x3fd, "unused" for 0x3fe).

### 3.3 What the engine does with the callback

`HW_IntHandler(void* dev, u16 nSamples, u16 nVSamples, int)` *(dm `3dc`)*:

```c
short delay = 0; int done_switch = 0;
SignalMgrPrepareFifos(dev->sigMgr, nSamples, nVSamples);   /* advance FIFO pointers */
while ((count = SignalMgrProlouge(dev->sigMgr)) != 0) {
    if (!done_switch) {
        delay = SignalMgrGetSwitchDelay(dev->sigMgr, dev->bufScheme);
        if (delay) dev->hwIf[19](dev->hwObj, delay);        /* HW_BufferSwitch */
        done_switch = 1;
    }
    for (i = 0; i <= 9; i++)
        if (dev->elemActive[i] == 1) ElementApply(dev->elem[i]);
    SignalMgrEpilogue(dev->sigMgr);
}
if (delay) dev->hwIf[19](dev->hwObj, -delay);
```

`SignalMgrPrepareFifos` *(dm `2940`)* is the crux — it only moves indices:
`SamplerRegInsertSamples(n)`, `FifoPut(rxLineFifo, n)`, `FifoGet(txLineFifo, n)` (and the
voice pair when `sigmgr[0] == 1`). **The DMA engine is assumed to have physically written
`n` new samples into the Rx ring and consumed `n` samples from the Tx ring since the last
interrupt.** That assumption is the entire contract a synthetic backend must honour.

### 3.4 `CFifo` cursor semantics — which index belongs to whom

Confidence: **proven**. Members (from `CFifo::Init` dm `6478`–`649d` and the four
accessors):

| off | meaning |
|---|---|
| 0x130 | `m_Count` — fill level in samples |
| 0x134 | `m_WriteIdx` — sample index |
| 0x138 | `m_ReadIdx` — sample index |
| 0x13c | `m_Size` = **1024** samples |
| 0x140 / 0x144 | phys / virt of the buffer |

All four start at 0 except `m_Size`.

| call | touches | copies data? | role |
|---|---|---|---|
| `Put(n)` *(dm `661c`)* | `m_Count += n`, `m_WriteIdx += n mod Size` | **no** | *hardware* produced n |
| `Get(n)` *(dm `668c`)* | `m_Count -= n`, `m_ReadIdx += n mod Size` | **no** | *hardware* consumed n |
| `Write(n, short*)` *(dm `66f8`)* | `m_Count += n`, `m_WriteIdx += n mod Size` | yes, into `buf[m_WriteIdx]` | *software* produced n |
| `Read(n, short*)` *(dm `67f0`)* | `m_Count -= n`, `m_ReadIdx += n mod Size` | yes, from `buf[m_ReadIdx]` | *software* consumed n |

Both `Put`/`Write` clamp `n` to `m_Size - m_Count` and both `Get`/`Read` clamp to
`m_Count`, printing a debug message when they clamp (`663f`, `66a9`, `671f`, `6811`).
**A clamp permanently desynchronises the hardware cursor from the software cursor**, so a
backend must pass a count the FIFO can absorb — one more reason to keep it at a constant
128.

Consequences for the two line rings:

- **Rx Line** — hardware side uses `Put`, software side uses `Read`. Both cursors start at
  0. On tick 1 the backend must have filled `buf[0..127]` before calling the handler,
  because `PrepareFifos` does `Put(128)` and `Prolouge` then `Read`s from `m_ReadIdx = 0`.
  The backend's Rx write cursor is therefore `(tick × 128) mod 1024`.
- **Tx Line** — hardware side uses `Get`, software side uses `Write`. `SignalMgrInit`
  *(dm `26bd`)* calls `FifoPut(txLineFifo, 0x100)` — which, per the table above, advances
  `m_Count` and `m_WriteIdx` to **256 without copying anything**, over a buffer that
  `CFifo::Init` had just `OsMemSet`-ed to zero *(dm `6465`)*. So `m_ReadIdx` starts at 0
  and `m_WriteIdx` starts at 256: **the backend's Tx read cursor starts at 0** and reads
  256 samples (16 ms) of pre-zeroed silence before the engine's first `Write` (which lands
  at index 256) comes round. The lead is deliberate; it is the loop delay.

The same pre-fill is applied to the Tx Voice FIFO *(dm `26ce`)*.

### 3.5 `BufferSwitch(short)` — not a buffer switch, and dead in this build

`CBasic2Hardware::BufferSwitch(short)` (`25c8`):

```
25d4: cmpl $0x865,0x314(%ecx)   ; m_Basic2Version must be > 0x865
25de: jbe  26d5                 ; else return 0
25e4: cmpl $0x0,0x30c(%ecx)     ; and this->[0x30c] must be non-zero
25eb: je   26d5                 ; else return 0
25f1..25fb: %ax = arg / 128     ; signed, rounds toward zero
2606: %edx = this->[0x318]      ; current state: 0, 0x10000 … 0x50000
      hysteresis: ax > 1  -> (0x50000, 0x5000000)
                  ax == 1 -> (0x30000, 0x3000000)
                  ax <= -10 -> (0, 0)
                  otherwise keep
26a6: dwGetBasic2Reg(0x30)
26b2: and $0xf8f8ffff          ; clear bits [18:16] and [26:24]
26bc: or  new state
26c9: dwSetBasic2Reg(0x30, …)  ; only if the state actually changed
```

So the `short` argument is a **signed sample-count delay**, quantised to blocks of 128,
driving a hysteretic 3-bit code into register 0x30 bits [18:16] and [26:24]. The caller
supplies `SignalMgrGetSwitchDelay(...)` and then undoes it with the negated value at the
end of the tick — a latency trim, nothing to do with buffer halves.

**It is dead code in this build.** `this+0x30c` is written *only* as `movl $0x0` at `bfd`
(`InitHwData`) — grep over the whole object finds one write (`bfd`) and two reads (`12d3`
in `HWDeactivate`, `25e4` here). It is never set non-zero, so `BufferSwitch` always takes
the early `xor %eax,%eax` return. A synthetic backend can implement it as `return 0`.

---

## 4. Sample format and rate

**16000 Hz, 16-bit signed little-endian, mono, one `short` per sample instant.**
Confidence: **proven**, by three independent routes.

**(a) 2 bytes per sample — from the code that touches the buffers.**
`CFifo::Read`/`Write` are mangled `Read__5CFifoUlPs` / `Write__5CFifoUlPs` — `short*`.
Inside `Read__5CFifoUlPs` *(dm `67f0`)*:

```
6858: lea (%eax,%edx,2),%eax     ; base + index*2
684c: add %ebx,%ebx              ; sample count -> byte count
```

`SignalMgrEpilogue` *(dm `2aa7`)* does `OsMemSet(buf, 0, 2*count)`. The published
`OsMemDMAAllocate` prototype types the buffer `PUINT16`. And the ring length constant is
`0x400` *samples* *(dm `6478`)* over a 2048-byte DMA region — 2 bytes each. All agree.

**(b) 16000 Hz — from `GetDMATime` and the CPU-rate calibration.**
`GetDMATime` (`2848`) accumulates the Tx-Line DMA advance in 16-bit-word units into
`this+0x324` and returns

```
288c: mov 0x324(%ebx),%edx
2892: shr $0x4,%edx          ; acc / 16
289d..28ab: eax = 1000 * (acc/16)
```

i.e. `62.5 × acc`. `CHardware::CalcCpuRate` (`6fc`) uses it as the time base:

```
726: rdtsc                                  ; t0
72b: call vtable[0x7c]  -> edi              ; d0 = GetDMATime()
740: call vtable[0x7c]  -> ecx              ; d1
751: rdtsc                                  ; t1
753: ebx = d1 - d0
75a: cmp $0x752f,%ebx  (30001)              ; window must be <= 30001 units
788: cmp $0x4e1f,%ebx  (20001)              ; and  > 20001 units
7a9: div %ebx          -> edi = (t1-t0)/ebx
7b0: lea -0x85(%edi),%eax ; cmp $0x363,%eax ; accept only 133 <= edi <= 1000
7d5: mov $0x14d,%edi                        ; else default 333
```

`tsc_cycles / unit ∈ [133, 1000]` with a 333 default — those are CPU **MHz** for a
year-2000 machine, which forces the unit to be **one microsecond**. Corroborated by
`HWInitRegs` (`dd3`) seeding `m_CpuFreq = 0x1f4 = 500` with a `0x42 = 66` floor, both
plainly MHz, and returned verbatim by `GetCpuFreq` (`282c`). If a unit is 1 µs, then
`62.5 µs` per 16-bit word ⇒ **16000 words/s**, and one word is one sample by (a).
The measurement window is then 20–30 ms, which is sensible; the half-rate alternative
would make it 40–60 ms and put the CPU at 66–500 MHz — possible, hence the next check.

**(c) 16000 Hz — primary source, 2010 GPL tree.**
`hsfmodem/modules/snd-hda-codec-hsfmodem.c:294-300` and
`GPL/hda/patch_conexant.c:296-302`:

```c
static struct hda_pcm_stream conexant_modem_pcm = {
        .substreams = 1,
        .channels_min = 1,
        .channels_max = 1,
        .rates   = SNDRV_PCM_RATE_16000,
        .formats = SNDRV_PCM_FMTBIT_S16_LE,
        .maxbps  = 16,
```

and `osdcp.c:27`: `#define DCP_SAMPLE_RATE 16000`, `DCP_SAMPLE_SIZE sizeof(INT16)`.

Read this as **strong corroboration, not a description of this chip**: these files
describe the 2010 HDA modem codec, a later part in the same Conexant HSF family, not the
2000 PCI "Basic2" device. The rate claim does not depend on them — (a) and (b) are derived
entirely from the 2000 objects, and both master clocks in the 2000 code
(49 152 000 and 28 224 000 Hz, `c43`/`c50`) divide exactly by 16000 (3072 and 1764). What
the GPL sources add independently is the **signedness, endianness and channel count**
(`SNDRV_PCM_FMTBIT_S16_LE`, `channels_min = channels_max = 1`), which the 2000 objects only
imply via `short*`.

Consistency note: both master clocks in `CalcCpuRate__15CBasic2Hardware` (`c43`, `c50`)
— 49 152 000 Hz (`Riptide` set) and 28 224 000 Hz (clear) — divide exactly by 16000
(3072 and 1764).

### Caution: the datapump does **not** run at 16 kHz

`mod_dev_mgr.o` contains `CInputDecimator` (`DownSample__15CInputDecimatorPsiT1Pi`,
`Decimate__15CInputDecimatorPsiT1Pi`) and `CInterp2` (`Apply__8CInterp2PsiT1`), created
and initialised by `SignalMgrInit` *(dm `2645`, `2664`)*. The 16 kHz figure above is the
**hardware/codec interface rate** — the rate at which a synthetic backend must produce and
consume samples. The internal modulation rate is lower and is out of scope for this
document. Do not build an 8 kHz backend on the strength of the decimator's existence.

At 16 kHz, 128 samples per interrupt = **8.000 ms per tick**, 125 ticks/s, and the
1024-sample ring holds 64 ms.

---

## 5. What a minimal synthetic backend must do

### 5.1 The interface to implement

24 exported `HW_*` functions (`.data+0x20 … +0x7c` of `mod_basic2.o`, see the export
table relocations). `GetBasic2Funcs()` returns a pointer to that table.

Only these are ever called through `dev->hwIf` (offset 0x38 of the DevMgr device object)
in `mod_dev_mgr.o`, per a two-step base-resolution scan over every `call *%eXX` in the
object (see the caveat after the table):

| idx | function | caller |
|---|---|---|
| 23 | `HW_SetMemoryAllocator` | `DevMgr_Open` `81d` |
| 0 | `HW_Create` | `DevMgr_Open` `827` |
| 7 | `HW_ModemConfigure` | `DevMgr_Open` `9fb`, `a12` |
| 4 | `HW_Init` | `DevMgr_Open` `a6c` |
| 22 | `HW_VoiceChannelsSupported` | `DevMgr_Open` `a8e` |
| 11 | `HW_Sleep` | `DevMgr_Open` `aa6`, `DevMgr_Control` `e03` |
| 12 | `HW_Wakeup` | `DevMgr_Control` `dd4` |
| 10 | `HW_SetSpeakerVolume` | `DevMgr_Control` `d8f`, `ElementsCallBack` `30f`, … |
| 14 | `HW_SetDAARelay` | `DevMgr_Control` `e2e`, `e3f` |
| 5 | `HW_ModemMonitor` | `DevMgr_ActivateMsParams` `1d9b` |
| 19 | `HW_BufferSwitch` | `HW_IntHandler` `45a`, `4d1` |
| 1 | `HW_Destroy` | `DevMgr_Close` `aed` |

*Caveat on the scan:* it resolves `call *%eR` → `mov 0xNN(%eB),%eR` → `mov 0x38(...),%eB`
within a 30-instruction window, so a base register already live from an earlier load could
be missed. The one candidate it flagged with an unresolved base —
`DevMgr_ConfigureStreamObject` dm `110a`, which would have been index 2 — was inspected by
hand and is a **false positive**: `ecx` there comes from `-0x20(%ebp)`, loaded at `10b0`
from `0x21c(%esi)`, a *stream object* method pointer, not `hwIf`.

`HW_HookInterrupt` / `HW_EnableInterrupts` and friends are therefore **not** invoked from
`mod_dev_mgr.o`; they belong to the OS glue layer, which for a synthetic backend you own.

**`GetDMATime`, `CalcNumOfSamples`, `CalcNumOfVSamples`, `HWInitRegs`, `HWActivate` and
`BufferSwitch`'s internals are vtable-only — they are not in the 24-entry export table.**
A synthetic backend written at the `HW_*` level never has to implement any of them. This
is a large simplification: the entire DMA-pointer arithmetic of §3.1 exists only to
*derive* the sample count that the real hardware cannot report directly. A software
backend knows the count exactly.

### 5.2 Start-up sequence, as `DevMgr_Open` performs it

1. Engine resolves the hardware interface table (module id `0x65`) → `dev->hwIf`
   *(dm `7fe`)*.
2. `HW_SetMemoryAllocator(...)` *(dm `81d`)*.
3. `HW_Create()` → `dev->hwObj` *(dm `827`)*.
4. `SignalMgrCreate` / `SignalMgrInit` allocate the four `CFifo`s; each `kmalloc`s a
   64 KiB-aligned 4096-byte buffer and sets its ring length to 1024 samples. The Tx Line
   and Tx Voice FIFOs are pre-loaded with 256 samples of silence *(dm `26bd`, `26ce`)* —
   this is the initial loop delay.
5. Six `SignalMgrMonitor` queries fill the four `MEM_BUFFER_PAIR`s and the two shorts
   (128, 1024) *(dm `840`–`8ae`)*.
6. `HW_ModemConfigure(...)` twice *(dm `9fb`, `a12`)*.
7. **`HW_Init(...)`** *(dm `a6c`)* — must return 1, or `DevMgr_Open` fails *(dm `a71`)*.
8. `HW_VoiceChannelsSupported(hwObj, pTxVoicePair, pRxVoicePair)` *(dm `a8e`)* →
   result stored via `SignalMgrControl(sigmgr, 0, n)`. Return **0** unless you implement
   voice; that clears `sigmgr[0]` and switches off every voice code path.
9. `HW_Sleep()` *(dm `aa6`)*.

Streaming is started later by `HW_Wakeup()` *(dm `dd4`, from `DevMgr_Control`)* and
stopped by `HW_Sleep()`.

`CBasic2Hardware::Wakeup` (`2000`) is the real "start" and shows exactly what the state
reset must include:

```
2009: call WakeupRegisters      ; program codec + all four DMA base/size registers
2020: movl $0x0, IntCnt         ; .data+0x14
202a: movl $0x0, StrangeSamples ; .data+0x18
2041: call vtable[0x88]         ; HWActivate
204f: call vtable[0x68]         ; Mute(0x80)
2060: poll reg 0x30 & 0x8080000 == 0x8080000, up to 200 x 1 ms   ; "DMA is running"
```

`HWActivate` (`1204`) is the point where streaming state is latched:

```
1213: this->[0x2b0] = this->[0x29c]   ; Rx Line  position := ring base
121f: this->[0x2ac] = this->[0x2a0]   ; Tx Line  position := ring base
122b: this->[0x2b8] = this->[0x2a4]   ; Rx Voice position := ring base
1237: this->[0x2b4] = this->[0x2a8]   ; Tx Voice position := ring base
1267: this->[0x324] = 0               ; GetDMATime accumulator
1277: this->[0x328] = 0               ; GetDMATime last position
128b: dwSetBasic2Mask(0x00, 0xF000F)  ; enable the 4 block IRQs + 4 more
129f: call vtable[0x34]               ; EnableInterrupts
```

`CBasic2Hardware::Sleep` (`1ecc`) calls `HWDeactivate` (`12b0`) which calls
`DisableInterrupts` and clears the same mask bits.

### 5.3 The minimum a software backend must do

**In `HW_Init`:**

1. Save `arg3` (`m_SamplesHandler`), `arg4` (`m_StatusHandler`) and `arg13` (`pContext`).
   Nothing else in the tuple is needed to make samples flow.
2. Save `arg5→pBuffer` (offset 4) and `arg6→pBuffer` as your **Rx Line** and **Tx Line**
   `short*` rings, each `arg9 = 1024` samples long. Ignore offset 0 (physical address) —
   there is no DMA engine.
3. Ignore `arg7`/`arg8` (voice) and return **0** from `HW_VoiceChannelsSupported`.
4. Take note of `arg2 = 128` as the block size, but the hardcoded 128 in
   `CHardware::Init` means the engine expects that value regardless.
5. Return **1**.

**Per tick (every 8.000 ms of stream time):**

```c
/* You are impersonating the DMA engine, so:
     r = the cursor at which you DEPOSIT inbound samples into the Rx Line ring
     w = the cursor from which you FETCH outbound samples from the Tx Line ring
   both counted in samples, both wrapping modulo 1024, both starting at 0.
   The engine's own cursors are the mirror image (see &sect;3.4).               */

for (i = 0; i < 128; i++)
    RxLine[(r + i) & 1023] = <next inbound sample from the line, s16le>;
for (i = 0; i < 128; i++)
    <next outbound sample to the line> = TxLine[(w + i) & 1023];
r = (r + 128) & 1023;
w = (w + 128) & 1023;

m_SamplesHandler(pContext, 128, 128, 0);
```

That is the whole pump. Note the ordering: the engine's `SignalMgrPrepareFifos` advances
its FIFO indices *on the strength of the count you pass*, so the samples must already be
in place when the callback runs.

**Caveats to respect:**

- Pass `128` for both the second and third arguments. `HW_IntHandler` masks both to 16
  bits and hands them to `SignalMgrPrepareFifos`; the third is only consumed when
  `sigmgr[0] == 1`, which requires `HW_VoiceChannelsSupported != 0`.
- The engine tolerates 116–140 but only logs outside that; a constant 128 is safest.
- **`w` really does start at 0** — verified in §3.4. `SignalMgrInit`'s `FifoPut(tx, 256)`
  moves only the FIFO's *write* index (and its fill count); the *read* index the hardware
  side owns stays at 0. So you read 256 samples (16 ms) of pre-zeroed silence before the
  engine's first real output arrives. That is the intended loop delay, not an error.
- `HW_BufferSwitch` → `return 0`. It is dead in the reference driver (§3.4).
- `HW_Sleep`/`HW_Wakeup` must stop/start the tick, and `HW_Wakeup` must reset the
  cursors to 0 (that is what `HWActivate` does).
- The callback runs in the reference driver from hard IRQ context via
  `LinuxISRIrq → LinuxBH` (**not** deferred — `LinuxMarkBH` exists at `130` but is not on
  this path), wrapped in `crit_section_start/end` *(`278`, `290`)*. Whatever context you
  use must be serialised the same way.

### 5.4 If instead you emulate the PCI register file

Then note `dwSetBasic2Reg` (`192c`) **writes then reads back and compares**:

```
1945: call LinuxWritel(base + reg, value)
194c: call dwGetBasic2Reg(reg)
1951: cmp %esi,%eax ; je ok
1955..196a: also OK if reg is 0x04, 0x20, 0x40 or 0x200 (volatile)
1973: xor %eax,%eax   ; otherwise return failure
```

and `WakeupRegisters` aborts the whole bring-up on any failure (`21f8`, `2217`, `2234`,
`2251`, `228e`, `22a3`, `22b6`, `22c9`). Every non-volatile register must read back
exactly what was written.

Register map recovered from `InitHwData` (`a98`–`b5d`) and `WakeupRegisters`:

| offset | role |
|---|---|
| 0x00 | interrupt-enable mask (`HWActivate` sets `0xF000F`) |
| 0x04 | interrupt status (volatile; `LinuxISRIrq` reads and acks) |
| 0x08 | interrupt mask register (`EnableInterrupts` writes `m_IntMask`) |
| 0x0c / 0x10 | calibration timer reload (16-bit) |
| 0x1c | main control |
| 0x20, 0x40 | volatile status |
| 0x24, 0x28, 0x2c | control/config |
| 0x30 | codec & `BufferSwitch` field register; bits 0x8080000 = "DMA running" |
| 0x100 / 0x104 / 0x180 | **Tx Line** base / size+threshold / current address |
| 0x108 / 0x10c / 0x184 | **Rx Line** base / size+threshold / current address |
| 0x110 / 0x114 / 0x188 | **Tx Voice** base / size+threshold / current address |
| 0x118 / 0x11c / 0x18c | **Rx Voice** base / size+threshold / current address |

size+threshold value = `(dwordsPerBlock << 16) | totalBytes` = `0x00400800`.
Interrupt-status bits: 1, 2, 4, 8 for the four channels (`b06`–`b35`); the sample tick is
bit 1 (`0x2`, Rx Line) or bit 3 (`0x8`, Rx Voice) when `VoiceCodecPresent` (`a51`–`a65`).
BAR is `ioremap`'d for `0x10000` bytes (`de0`).

---

## 6. Confidence summary

| claim | confidence | basis |
|---|---|---|
| `MEM_BUFFER_PAIR+0` = physical address (u32) | **proven** | `SignalMgrMonitor` `2890`; `HWInitRegs` `e1f`; `WakeupRegisters` `21df` |
| `MEM_BUFFER_PAIR+4` = kernel virtual `UINT16*` | **proven** | `SignalMgrMonitor` `28ea`; `osmemory_ex.h:242` |
| `MEM_BUFFER_PAIR+12` = per-pair callback | medium | `DevMgr_Open` `8b2`/`8b9` at +12 of a 16-byte stride |
| `MEM_BUFFER_PAIR+8` unknown | — | never referenced |
| `sizeof(MEM_BUFFER_PAIR) == 16` | high | the four pairs tile `[-0x40, 0)` of `DevMgr_Open`'s frame exactly |
| `HW_Init` args 3/4 are samples / status callbacks | **proven** | `HW_IntHandler`, `HWEventDetected` passed by name at `a51`/`a56` |
| args 5–8 are Rx/Tx Line, Rx/Tx Voice **in that order** | **proven** | `FifoInit` name strings, `SignalMgrMonitor` case order |
| arg 2 = 128 = samples/block, arg 9 = 1024 = ring samples | **proven** | `SignalMgrMonitor` `28f0`/`28f7`; `HWInitRegs` arithmetic |
| arg 13 = context echoed to both callbacks | **proven** | `3dd` stores at `0x150`; `1024` and `109e` push it |
| args 10 and 12 unused by `mod_basic2` | high | only written to `this+0x8`; no reads found |
| `BOARD_PARAMS` is 136 bytes ending in `HW_DATA` | **proven** | `rep movsl $0x22` at `40e`; `m_pHwData = base+132` at `41b`; caller frame `-0xc8 … -0x40` |
| `BOARD_PARAMS` field names (offsets 0, 4, 8, 0x10, 0x84) | **proven** | caller writes at `945`/`950`/`964`/`92e`/`8eb` match `dpaloem.h` order and widths; `HW_DATA` bit uses all match |
| no ping-pong halves; free-running 1024-sample ring | **proven** | `CalcNumOfSamples` `1164`–`117c`; `CFifo::Init` `6478` |
| 128 samples per callback (tolerance 116–140) | **proven** | `fcc`, `ff8`/`ffc`; threshold register `2257`–`2279` |
| exactly one samples-handler call per interrupt | **proven** | `SharedHardwareIntHandler` `102b` |
| samples handler signature `(ctx, u16, u16, int)` | **proven** | mangled name + pushes at `101a`–`102b` |
| `CommonStatus 0x3fd` = RING | **proven** | `HWEventDetected` `4fb`→`RingDetRingDetected` |
| `CommonStatus 0x3fe` raised but unused by the engine | high | `1095`; no handler branch in `HWEventDetected` |
| 16-bit samples, 2 bytes each | **proven** | `Read__5CFifoUlPs`, `6858`, `2aa7`, `PUINT16` prototype |
| 16000 Hz | **proven** | `GetDMATime`/`CalcCpuRate` chain (2000 objects, self-contained); corroborated by 2010 GPL |
| signed, little-endian, mono | high | 2010 GPL `conexant_modem_pcm` (later part, same family); `short*` in the 2000 objects |
| `CFifo` cursor roles; backend Tx cursor starts at 0 | **proven** | `Put`/`Get`/`Read`/`Write` at dm `661c`/`668c`/`67f0`/`66f8`; `FifoPut(tx,256)` at dm `26bd` copies nothing |
| 8.000 ms per interrupt | **proven** | 128 / 16000 |
| `BufferSwitch(short)` = quantised sample-delay trim | high | `25f1`–`26c9` |
| `BufferSwitch` is dead code in this build | **proven (negative)** | `this+0x30c` written only as `$0x0` at `bfd`; sole gate at `25e4` |
| callback runs in hard-IRQ context, not a bottom half | high | `LinuxISRIrq` `112d` calls `LinuxBH` directly; `LinuxMarkBH` unreferenced on this path |
| register map (0x100/0x104/0x180 family) | high | `InitHwData` `a98`–`b5d`, `WakeupRegisters` `21df`–`22bf` |
| `0x27c` tick bit = Rx Line (2) or Rx Voice (8) | medium-high | `a51`–`a65`; channel-order inference from the base-register order |
