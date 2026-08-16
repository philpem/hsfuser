# Conexant HSF NVM blob format (`test.dat`) — reverse-engineered

Target: the file produced by `PCI_56K_V2/inf2bin` from `lin_hsf.inf`, read by the
driver via `NvmOpen`/`NvmRead` in `mod_octopus.o`. Reference artefact throughout is
the 432-byte `hsfuser/build/root/root/test.dat`.

Both sides carry full symbols, and the encoder (`inf2bin`) additionally carries
stabs debug info. Every claim below is tagged with its evidence and a confidence
level. Experiments were run in a scratch copy; nothing in `PCI_56K_V2/` was modified.

**Headline result:** the format is fully understood and we can author blobs
ourselves. But the file is far smaller in scope than the INF suggests — `inf2bin`
encodes exactly **18 hard-coded keys** and silently discards everything else,
**including the entire `[Country]` section**.

---

## 1. File header

| Offset | Size | Field | Value in `test.dat` |
|---|---|---|---|
| `0x00` | 4 | `NumOfCodes` — number of index entries | 18 |
| `0x04` | 4 | `TotalOffset` — total payload size in bytes | 208 |

All integers are **little-endian**, 4 bytes, unaligned-safe (everything happens to
be 4-aligned anyway).

```
file_size      = 8 + 12*NumOfCodes + TotalOffset
payload_base   = 8 + 12*NumOfCodes          (0xE0 for NumOfCodes=18)
```

For `test.dat`: `8 + 12*18 + 208 = 432` ✓ (exact file size).

**Evidence (encoder):** `main` at `0x8048864`–`0x80489e6` writes, in order:
`fwrite(&NumOfCodes,4,1,f)`, `fwrite(&TotalOffset,4,1,f)`, a loop of
`fwrite(entry,12,1,f)` bounded by `NumOfCodes`, then
`fwrite(TotalBuffer,1,TotalOffset,f)`. Globals `NumOfCodes` (`0x804a944`) and
`TotalOffset` (`0x804a948`) are adjacent in `.data`, which is why one 8-byte
header write covers both conceptually.

**Evidence (decoder):** `NvmOpen` (`mod_octopus.o` `.text+0x5be0`) reads 4 bytes
into `num_of_codes`, 4 bytes into a stack local, then loops `num_of_codes` times
reading **12 bytes** each into `IndexData`, then reads the stack local's worth of
bytes into `TotalBuffer`. Relocations at `0x5cb1`, `0x5d2c`, `0x5d6d` name
`num_of_codes`, `IndexData`, `TotalBuffer`.

Confidence: **certain** (both sides agree; arithmetic exact; verified by
experiment — see §7).

The driver opens the file by the hard-coded path in `mod_octopus.o` `.rodata+0xba8`
via `filp_open(..., 0x42, 0)`.

---

## 2. Index table

`NumOfCodes` entries of **12 bytes** each, starting at file offset `0x08`.
No padding, no alignment beyond the natural 4.

| Offset in entry | Size | Field |
|---|---|---|
| `+0` | 4 | `CfgCode` — the driver's config-code enum value |
| `+4` | 4 | `Offset` — byte offset of the record **within the payload area** |
| `+8` | 4 | `Size` — record length in bytes |

`Offset` is relative to `payload_base`, **not** to the start of the file.

**Evidence:** encoder `main` writes `entry.offset` at `-0x4ac(%ebp)` and
`entry.size` at `-0x4a8(%ebp)`, i.e. `+4` and `+8` from the entry base at
`-0x4b0(%ebp)`; the handlers write `movl $code,(%ebx)` / `mov %eax,0x4(%ebx)` /
`movl $size,0x8(%ebx)` (e.g. `ProcessMS` at `0x8048ea3`–`0x8048eb0`).
Decoder `NvmRead` (`0x5d9c`) walks entries with stride `0xc`, compares
`entry[+0]` against the requested code (`0x5db3`), and on match does
`OsMemCpy(dest, TotalBuffer + entry[+4], entry[+8])` (`0x5dc0`–`0x5dd4`).

Confidence: **certain**.

### 2.1 String vs binary reads

`NvmRead(code, dest, flag)` — if `flag == 0` the decoder appends a NUL after the
copied bytes (`0x5ddc`: `cmpl $0x0,0x10(%ebp)` … `movb $0x0,(%eax,%edx,1)`).
**Strings are therefore stored without a terminator**; the length lives only in
the index `Size` field. `flag == 1` is used for binary records.

Confidence: **certain**.

---

## 3. The 18 config codes

`inf2bin` recognises exactly 18 INF keys, from two static tables:

- `DirectTable` @ `0x804a8b4`, 12 entries × 8 bytes = `{const char *key, long code}` — verbatim string values.
- `InDirectTable` @ `0x804a914`, 6 entries × 8 bytes = `{const char *key, int (*handler)()}` — parsed binary values.

Both were dumped from `.data` and the key pointers dereferenced in `.rodata`
(`0x8049480`–`0x804956c`). The mapping is **independently confirmed from the
decoder side**: `NVMMgr_RestoreAllConfig` in `mod_octopus.o` calls
`NvmRead(code, &symbol, flag)` once per code, and each destination is a named
symbol.

| Code (dec/hex) | INF key | Encoder path | Decoder destination | Size |
|---|---|---|---|---|
| 0 / `0x000` | `HKR,OEM,AT+MSSTR` | `ProcessMSSTR` | `MsModulation` | 4 (fixed) |
| 1 / `0x001` | `HKR,OEM,AT+MS` | `ProcessMS` | `MsConfig` | 24 (fixed) |
| 12 / `0x00C` | `HKR,OEM,SREGS` | `ProcessSregs` | `bSRegs` | 40 (fixed) |
| 316 / `0x13C` | `HKR,OEM\ATI,000` | direct | `szMsgATI0` | strlen |
| 319 / `0x13F` | `HKR,OEM\ATI,003` | direct | `szMsgATI3` | strlen |
| 320 / `0x140` | `HKR,OEM\ATI,004` | direct | `szMsgATI4` | strlen |
| 323 / `0x143` | `HKR,OEM\ATI,007` | direct | `szMsgATI7` | strlen |
| 324 / `0x144` | `HKR,OEM\ATPLUSID,GMI` | direct | `szMsgGMI` | strlen |
| 325 / `0x145` | `HKR,OEM\ATPLUSID,GMM` | direct | `szMsgGMM` | strlen |
| 326 / `0x146` | `HKR,OEM\ATPLUSID,GMR` | direct | `szMsgGMR` | strlen |
| 327 / `0x147` | `HKR,OEM\ATPLUSID,GSN` | direct | `szMsgGSN` | strlen |
| 328 / `0x148` | `HKR,OEM\ATPLUSID,GOI` | direct | `szMsgGOI` | strlen |
| 329 / `0x149` | `HKR,OEM\ATPLUSID,GCAP` | direct | `szMsgGCAP` | strlen |
| 348 / `0x15C` | `HKR,OEM,FLAGS` | `ProcessOemFlags` | `OEM_Flags` | 4 (fixed) |
| 380 / `0x17C` | `HKR,ID,DEVICE` | direct | → `Osatoi` → `wDeviceId` | strlen |
| 381 / `0x17D` | `HKR,ID,VENDOR` | direct | → `Osatoi` → `wVendorId` | strlen |
| 382 / `0x17E` | `HKR,OEM,HwData` | `ProcessOemHwData` | `HwData` | 4 (fixed) |
| 383 / `0x17F` | `HKR,OEM,DAAType` | `ProcessOemDaaType` | `DaaType` | 1 (fixed) |

Confidence: **certain** for every row. The `GSN`/`GOI` pair — indistinguishable
from the payload because both values are empty strings — is pinned by two
independent sources: `DirectTable` entry 8 is `{"OEM\ATPLUSID\GSN", 0x147}`, and
`NVMMgr_RestoreAllConfig` calls `NvmRead(0x147, szMsgGSN, 0)`.

`ID,VENDOR` / `ID,DEVICE` are stored as **ASCII text** (`"127A"`, `"2014"`) and
converted by the driver with `Osatoi` at load time (`0x2091`, `0x20ac`), not as
binary u16s.

### 3.1 Codes the enum has but `inf2bin` never emits

`OEM\ATI\001` is present in `lin_hsf.inf` but is **not** in `DirectTable`, so
codes `0x13D`/`0x13E` (ATI 1 and 2) never appear. Likewise `ATPLUSID\FMI`,
`FMM`, `FMR` are ignored. Verified: deleting all four lines produced a
byte-identical file.

This is harmless because those codes have **compiled-in defaults**:
`NVMMgr_RestoreAllConfig` registers `cfg 0x13D ← szMsgATI1`,
`0x13E ← szMsgATI2`, `0x141 ← szMsgATI5`, `0x142 ← szMsgATI6`. The NVM file is an
override layer (§5), so an absent code simply leaves the compiled-in value —
see §4.4.

### 3.2 Emission order

Records are emitted in **table order, not INF order**: all 12 `DirectTable`
entries first (ATI000, ATI003, ATI004, ATI007, GMI, GMM, GMR, GSN, GOI, GCAP,
VENDOR, DEVICE), then the 6 `InDirectTable` entries (AT+MSSTR, AT+MS, SREGS,
FLAGS, HwData, DAAType). `main` rewinds the file with `fseek(f,0,0)` after each
key and rescans. Codes are therefore **not sorted**; `Offset` values *are*
monotonically increasing.

Verified experimentally: reversing the order of every `HKR,` line in the INF
produced a byte-identical file.

Confidence: **certain**.

---

## 4. Payload area

Starts at `payload_base`. Records are **packed back-to-back with no padding, no
alignment, no type tags and no length prefixes** — all of that lives in the index.
Byte order within a record is exactly the byte order written in the INF
(the INF's hex pairs are little-endian dwords as authored).

- **Strings**: the bytes between the two `"` characters, no NUL. Extracted by
  `GetData` (`0x8048d70`) using `strchr(s,'"')` twice and `memcpy` of the
  difference. Empty strings produce a **zero-length record** (GSN/GOI above), and
  a zero-length record legitimately shares its offset with the next record.
- **Binary**: pairs of hex digits separated by commas. Each handler skips every
  third character (the `imul $0x55555556` / `cmp $02,%edi` idiom is a divide-by-3
  position counter), prefixes `"00"`, and calls `Osatoi`, storing one byte per pair.
- `TotalBuffer` (`0x804aa80`) lives in `.bss`, so any payload byte not explicitly
  written reads as **zero**.

Confidence: **certain**.

### 4.1 Fixed record sizes — a hard authoring constraint

The six binary handlers write a **hard-coded** `Size` into the index, independent
of how many bytes the INF actually supplied:

| Handler | Hard-coded size | Instruction |
|---|---|---|
| `ProcessMSSTR` | 4 | `movl $0x4,0x8(%ebx)` @ `0x8048e25` |
| `ProcessMS` | 24 (`0x18`) | `movl $0x18,0x8(%ebx)` @ `0x8048ea3` |
| `ProcessSregs` | 40 (`0x28`) | `movl $0x28,0x8(%ebx)` @ `0x8048fcf` |
| `ProcessOemFlags` | 4 | `movl $0x4,0x8(%ebx)` @ `0x80490ef` |
| `ProcessOemHwData` | 4 | `movl $0x4,0x8(%ebx)` @ `0x804920f` |
| `ProcessOemDaaType` | 1 | `movl $0x1,0x8(%ebx)` @ `0x804932f` |

But `TotalOffset` advances by the number of bytes **actually parsed**. Supplying
the wrong count silently produces **overlapping records**.

Verified: cutting `AT+MS` from 6 dwords to 5 (24→20 bytes) yielded
`TotalOffset` 204 and a 428-byte file, with the `AT+MS` index entry still
declaring `Size=24` while `SREGS` began only 20 bytes later. A decoder reading
code 1 would get the last 4 bytes of `SREGS` appended to `AT+MS`.

**Rule: supply exactly the fixed byte count for every binary key.**

`ProcessMSSTR` is the exception — it ignores byte counts entirely and emits a
4-byte little-endian word chosen by string compare: `"V90"` → `0x0000000A`,
`"V34"` → `0x00000008`, default `0x0000000A` (`0x8048dd0`–`0x8048e19`).

Confidence: **certain** (disassembly + experiment).

### 4.2 Bug: a missing *direct* key corrupts the file

`main`'s direct loop advances its entry-array cursor by 12 on **every** iteration
(`addl $0xc,-0x8d4(%ebp)` @ `0x80487d6`) but only increments `NumOfCodes` when
the key was found. The indirect loop then writes at
`entryBase + NumOfCodes*12` (`0x80487f5`–`0x8048803`), i.e. it packs.

Consequence: omitting a direct (string) key leaves a **zeroed hole** in the index
and causes the **last direct entry to be overwritten** by the first indirect one.

Verified by deleting `HKR,OEM\ATI,000`: the resulting index began with a
`{code=0, offset=0, size=0}` hole, and **`ID\DEVICE` (code 380) vanished from the
table entirely**, its `"2014"` payload left orphaned at payload offset 122.

By contrast, omitting an *indirect* key is clean: deleting `HKR,OEM,HwData` gave
`NumOfCodes=17`, `TotalOffset=204`, a 416-byte file, and correctly repacked
offsets.

**Rule (for `inf2bin` only): always supply all 12 direct keys** (empty strings
are fine — GOI/GSN already are). Indirect keys may be omitted. This is an
*encoder* quirk, not a property of the format — a hand-authored blob may contain
any subset (§4.4, §7).

Confidence: **certain** (disassembly + experiment).

### 4.3 String records: 128-byte destination buffers, unchecked

`NvmRead` does a bare `OsMemCpy(dest, TotalBuffer+off, entry.size)`
(`0x5dc0`–`0x5dd4`) with **no bounds check**, then writes a NUL at `dest[size]`
for string reads. The destinations are fixed-size buffers in `mod_octopus.o`
`.data`, and `nm -n` gives their extents directly:

```
0x2a0 szMsgATI0   0x340 szMsgATI3   0x3c0 szMsgATI4   0x460 szMsgATI7
0x4e0 szMsgGMI    0x560 szMsgGMM    0x5e0 szMsgGMR
0x660 szMsgGSN    0x6e0 szMsgGOI    0x760 szMsgGCAP    0x7e0 bS46
```

Every one of the ten NVM-writable string buffers is **exactly 128 bytes**
(`0x4e0`→`0x560`→`0x5e0`→`0x660`→`0x6e0`→`0x760`→`0x7e0`, and
`0x2a0`→`0x320`, `0x340`→`0x3c0`→`0x440`, `0x460`→`0x4e0`).

**Maximum safe string length is therefore 127 bytes** (128 less the terminator
that `NvmRead` appends). `inf2bin` never enforces this — it writes whatever fits
between the quotes — so an over-long value silently overruns the next global.
The longest string in the stock INF is `ATI,004` at 38 bytes, well clear.

Incidentally this confirms §3.1 from a third angle: `szMsgATI1` (`0x320`) and
`szMsgATI2` (`0x324`) are only 4 bytes apart, as are `szMsgATI5`/`szMsgATI6` —
they are *pointers to literals*, not buffers, because those codes are
compiled-in-only and never NVM-writable.

`ID\VENDOR` / `ID\DEVICE` are the exception: they are read into a 1 KB stack
buffer in `NVMMgr_RestoreAllConfig` and then passed through `Osatoi`, so their
limit is far larger — but they should still be the short hex strings they are.

Confidence: **certain** for the buffer extents; **high** that no bounds check
exists anywhere on the path.

### 4.4 Absent codes are safe: the decoder never checks

`NVMMgr_RestoreAllConfig` calls `NvmRead(code, &dest, flag)` 18 times and
**ignores every return value** — none of the calls is followed by a status test.
(Contrast the config-*set* calls immediately after, every one of which is
followed by `test %eax,%eax; jne 2f40`.) `NvmRead` linear-searches the index and,
finding no match, simply writes nothing.

So a code missing from the blob leaves its destination at the **compiled-in
default**. This is what makes partial, hand-authored blobs viable.

Confidence: **high**.

### 4.5 Other encoder limits

- `fopen(argv[2], "w+")` — `.rodata+0x1604`.
- Input lines are read with `fgets` into a **140-byte** buffer in
  `ConvertInfDirect` (`0x8048b14`) and a **500-byte** buffer in
  `ConvertInfInDirect` (`0x8048c31`). After `mknvm.pl` joins continuations, the
  longest key here (`SREGS`, 40 bytes → ~136 chars) fits, but only just.
- `BuildKeyBuf` (`0x8048cf0`) rebuilds `SECTION\KEY` from the first two
  comma-separated fields, stripping spaces and tabs — which is why
  `HKR,OEM, FLAGS,1,...` (with a space) still matches `OEM\FLAGS`.
- `inf2bin` prints `CFGMGR_TX_LEVEL = 349` at startup — a leftover debug line
  revealing that the codes come from a global `CFGMGR_*` enum
  (`CFGMGR_TX_LEVEL == 0x15D`, immediately after `OEM_Flags` at `0x15C`).

---

## 5. Is the `[Country]` section stored separately?

**It is not stored at all.** Answer: **no country data of any kind reaches the blob.**

`TXLEVEL`, `RELAYS`, `PULSE`, `RING`, `TONEPARAMS`, `SREG`, `DTMF`, `THRESHOLD`,
`RLSD`, `TONE`, `TIMING`, `CADENCE`, `BLACKLISTING`, `CALLERID`, `SPEEDADJUST`,
`T35CODE`, `NAME`, `INTCODE`, country `FLAGS`, and `Country,Current` are all
silently ignored. So are the OEM keys `TONEPARAMS`, `CONSTTONEPARAMS`, `V25TER`,
`SPKR_MUTE_DELAY`, `AT_MISC_DEF`, `CADENCE`, `PROPERTIES`, `MOD_THRESHOLD`,
`CSA_FLAGS`, `DTMF_COMP_LEVEL`.

**Verified two ways:**
1. Deleting the **entire `[Country]` section** (171 lines) → byte-identical output.
2. Reducing the INF to just the 16 handled `HKR,OEM*` lines → byte-identical output.

Confidence: **certain**.

Where does that data come from instead? It is **compiled into `mod_octopus.o`'s
`.data`** as named defaults, and pushed into the config manager by
`NVMMgr_RestoreAllConfig` — e.g. `CallProgressTimingConfig` (`.data+0x114`)
holds `D0 07 D0 07 D0 07 D0 07`, matching the INF's
`Country\0006,TIMING = D0,07,D0,07,D0,07,D0,07` exactly. The NVM file is an
**override layer over compiled-in defaults**, and it can only override 18 things.

Confidence: **high** (the shape and values line up; I did not exhaustively map
every country key to its `.data` symbol).

---

## 6. Worked examples

Annotated for `test.dat` (432 bytes, `payload_base = 0xE0`).

### 6.1 `HwData` — `HKR,OEM,HwData,1,40,10,00,00`

Index entry 16, at file offset `0xC8`:

```
0000c8:  7e 01 00 00   code  = 0x17E = 382   (HwData)
0000cc:  cb 00 00 00   off   = 0xCB  = 203
0000d0:  04 00 00 00   size  = 4
```

Payload at `0xE0 + 0xCB = 0x1AB`:

```
0001ab:  40 10 00 00
```

**Proof:** changing the INF to `41,10,00,00` produced a file differing from the
baseline in **exactly one byte, at `0x1AB`**, `0x40 → 0x41`. Prediction and result
matched precisely.

### 6.2 `DAAType` — `HKR,OEM,DAAType,1,00`

Index entry 17, at file offset `0xD4`:

```
0000d4:  7f 01 00 00   code = 0x17F = 383   (DAAType)
0000d8:  cf 00 00 00   off  = 0xCF  = 207
0000dc:  01 00 00 00   size = 1
```

Payload at `0xE0 + 0xCF = 0x1AF`: the single byte `00`. It is the **last byte of
the file** (offset 431 of 432).

**Proof:** changing the INF to `07` produced exactly one differing byte, at
`0x1AF`, `0x00 → 0x07`.

### 6.3 `AT+MSSTR` — `HKR,OEM,AT+MSSTR,,"V90"`

Index entry 12, at file offset `0x98`:

```
000098:  00 00 00 00   code = 0    (MsModulation)
00009c:  83 00 00 00   off  = 0x83 = 131
0000a0:  04 00 00 00   size = 4
```

Payload at `0xE0 + 0x83 = 0x163`: `0a 00 00 00`.

Note the string `"V90"` never appears in the file — it is translated to the
integer 10.

**Proof:** changing the INF to `"V34"` produced exactly one differing byte, at
`0x163`, `0x0A → 0x08` — matching `ProcessMSSTR`'s `movl $0x8` path.

### 6.4 `SREGS` — the S-register defaults

Index entry 14, at file offset `0xB0`: code 12, off `0x9F` (=159), size 40.
Payload at `0xE0 + 0x9F = 0x17F`, 40 bytes:

```
00 00 2B 0D 0A 08 04 32 02 06 0E 5F 32 FF 8A 00 ...
```

This is a plain **`bSRegs[0..39]` array — byte *n* is S-register *n*** — with the
canonical Hayes defaults: S2=`0x2B` `'+'`, S3=`0x0D` CR, S4=`0x0A` LF, S5=`0x08` BS,
S6=4 (wait-for-dial-tone), S7=`0x32`=50 (wait-for-carrier), S8=2, S11=`0x5F`=95.

**Proof beyond the value pattern:** `NVMMgr_RestoreAllConfig` reads NVM code `0xC`
into `bSRegs`, then registers each S-register as its own config code —
`cfg 0x0C ← bSRegs+0`, `cfg 0x0D ← bSRegs+1`, … `cfg 0x12 ← bSRegs+6`,
`cfg 0x13 ← bSRegs+7`, … i.e. **config code = 0x0C + register number**, each 1 byte.

So the file offset of S-register *n* is:

```
0x17F + n          (for this file; generally payload_base + SREGS.off + n)
```

e.g. **S6 is at file offset `0x185`**, **S7 at `0x186`**.

Confidence: **certain** for the layout.

---

## 7. Authoring a blob from scratch

The format is simple enough to generate directly:

1. Choose your records — **any subset is valid**; omitted codes fall back to the
   driver's compiled-in defaults (§4.4). The "all 12 direct keys" rule in §4.2 is
   a bug in `inf2bin`, not a constraint of the format, and does not apply when you
   emit the file yourself. Sizes are yours to choose too — the fixed sizes in
   §4.1 are what the *driver* expects each destination to be, so match them.
   For strings, keep every value **≤ 127 bytes**: the destinations are 128-byte
   buffers and nothing on either side range-checks them (§4.3).
2. Concatenate payload bytes, recording each `(code, offset, size)`.
3. Write `NumOfCodes`, `TotalOffset`, the 12-byte entries, then the payload.

The decoder does not validate: `NvmRead` simply linear-searches the index for a
matching code and `memcpy`s. Codes may be in any order and offsets need not be
monotonic — that is just what `inf2bin` happens to produce. Unreferenced payload
bytes are harmless (the orphaned `"2014"` in §4.2 proves this).

Confidence: **high** — the decoder path is fully disassembled, but this has not
been tested against real hardware.

---

## 8. Dial-tone detection, call progress, and blind dial

### 8.1 Short answer

**No byte in `test.dat` disables dial-tone detection.** The timeout, the
detector and the abort are all driven by values compiled into `mod_octopus.o`'s
`.data`, none of which the NVM can override.

Basis: the NVM carries only the 18 codes in §3. Each was followed to its
consumer:

- `SREGS` (12) → `bSRegs`; S6 is not read by the dial path (§8.4).
- `OEM_Flags` (348) → **is** consumed, by `DevMgr_Open`, as a bitfield (§8.6) —
  but it feeds device/DAA bring-up, not the call-progress path.
- `DaaType` (383) → consumed by `DevMgr_Open` alongside it (§8.6).
- The remaining 15 are identification strings, modulation settings and PCI IDs.

Confidence: **high** for the negative. The positive chain (`0x10F` → ×100 →
`DialerNoDialtone` → `DialerEndDial`) is fully traced and is unconditional; the
residual uncertainty is only whether some `OEM_Flags` bit indirectly changes
detector behaviour (§8.6), which I could not rule out by inspection.

### 8.2 Where the dial-tone behaviour actually lives

All in `mod_octopus.o` `.data`, registered by `NVMMgr_RestoreAllConfig` as
compiled-in defaults:

| Config code | Symbol | `.data` offset | Size | Default |
|---|---|---|---|---|
| `0x10F` | `DialtoneWaitTime` | `0x1F0` | 1 | `0x2E` = 46 |
| `0x113` | `ToneDebounce` | `0x1E8` | 8 | `EE 02 EE 02 64 00 05 00` |
| `0x115` | `CallProgressTimingConfig` | `0x114` | 8 | `D0 07 D0 07 D0 07 D0 07` |
| `0x116` | `CallProgressFlags` | `0x110` | 4 | `00 00 2C 00` |
| `0x110` | `DialMode` | `0x1F4` | 4 | `00` (set by `ATT`/`ATP` — tone/pulse, **not** dial-tone related) |

(This table was built by scanning `NVMMgr_RestoreAllConfig` for config-set calls.
The scan initially missed the `mov <addr>,%eax; push %eax; push $code` form used
by the string block; re-running with that pattern added codes `0x11E`–`0x13B`
(the result-code / modulation / error-correction message strings, §8.3) and
`0x13D`/`0x13E`/`0x141`/`0x142` (ATI 1/2/5/6). Neither addition changes the
dial-tone knobs above.)

`DialerDialString` (`mod_session_ctrl.o` `0x7b40`) reads config `0x10F` at
`0x7b88` and, at `0x7c90`, computes the timeout:

```
mov  -0x2d(%ebp),%al      ; DialtoneWaitTime
lea  (%eax,%eax,4),%eax   ; *5
lea  (%eax,%eax,4),%eax   ; *5   => *25
shl  $0x2,%eax            ; *4   => *100
```

**timeout_ms = DialtoneWaitTime × 100** → default 46 × 100 = **4600 ms**. The
expiry callback is installed two instructions later as `movl $0x88d8` =
`DialerNoDialtone`, which calls `DialerEndDial(ctx, 4)`.

Confidence: **certain** (disassembly).

### 8.3 Why `ATX3` does not give you blind dial

This is the direct cause of the reported symptom.

`CmdATX` (`mod_session_ctrl.o` `0xe30`) does **not** touch any detector. It reads
config `0x14B` (`DTEConfig`, 4 bytes), stores the X value into **byte 2**, and
writes it back. The four bytes are `{Q, V, X, W}` — confirmed by `CmdATQ` (byte 0,
max 1), `CmdATV` (byte 1, max 1), `CmdATX` (byte 2, max 4), `CmdATW` (byte 3,
max 3). Default in `.data+0x1FA` is `00 01 04 00` → Q0 V1 **X4** W0.

X is consumed in exactly one place: `DteResultMessage` (`0x3f68`), which gates
*result-code reporting* against a table at `mod_session_ctrl.o` `.rodata+0xc68`.
The index is bounds-checked with `cmp $0xd,%edi; ja skip`, so it holds 14 entries
of 8 bytes, laid out `{u32 msgConfigCode, u8 resultCode, u8 minX, pad[2]}`.
Entries 0–12 parse cleanly under that layout; **entry 13 (`0xcd0`:
`0d 00 00 00 | 2b 01 00 00`) does not, and I did not resolve it** — the
conclusion below rests only on entry 5, which is confirmed.

```
mov  0x2(%ebx),%al             ; X setting
cmp  %al,0x5(%edx,%ecx,1)      ; table[i].minX
ja   suppress                  ; suppress iff minX > X
```

Table entry 5 is `{0x123, resultCode 6, minX 3}`. Config code `0x123` is
**confirmed** to be `szMsgNODIALTONE`: `NVMMgr_RestoreAllConfig` at `0x23b8`–`0x23be`
does `mov 0x228,%eax` (reloc → `.data`, and `nm` gives `00000228 d szMsgNODIALTONE`)
then `push $0x123`. The whole block registers `szMsgOK`=`0x11E` (`.data+0x214`),
`CONNECT`=`0x11F`, `RING`=`0x120`, `NOCARRIER`=`0x121`, `ERROR`=`0x122`,
**`NODIALTONE`=`0x123`**, `BUSY`=`0x124` (`.data+0x22C`), … through `0x12A`.
Result code 6 is NO DIALTONE, 7 is BUSY.

Two consequences:

1. **The test is a monotonic threshold, not the Hayes X-level semantics.** On a
   standard Hayes modem X3 means "blind dial + busy detect" and specifically
   *disables* dial-tone detection. Here `minX(NO DIALTONE) = 3`, and the test is
   `suppress iff minX > X`, so **X3 and X4 both report NO DIALTONE**. Only X0,
   X1 or X2 suppress the message. `ATX3` is precisely the wrong choice — it is
   the lowest level at which the message is enabled.
2. **Suppressing the message would not fix the call anyway.**
   `DialerDialString` starts the dial-tone cadence detector and arms the
   `DialerNoDialtone` timeout **unconditionally** — there is no branch on X or on
   any other setting anywhere in that path. On timeout `DialerEndDial(ctx, 4)`
   aborts the dial regardless of whether the result code gets printed.

Confidence: **high** for both. The disassembly is unambiguous; not verified
against hardware.

### 8.4 S6 is a red herring

`SREGS` byte 6 (S6, "wait for dial tone", default 4) is carried in the NVM and is
patchable at file offset `0x185` — but the dial path never reads it. Searching
`mod_session_ctrl.o` for reads of config code `0x12` (= S6) finds only `CmdAmperV`
(the `AT&V` settings display). The dial-tone wait uses `DialtoneWaitTime`
(config `0x10F`) instead, and `CPReadConfiguration`/`DialerGotDialtone` read
config `0x13` (S7) for the carrier wait.

**So patching S6 in `test.dat` will change what `AT&V` prints and nothing else.**

The search for config code `0x12` was repeated across **all 16 objects**, not just
`mod_session_ctrl.o`. The only additional hits are in `v34module.o`, `v90_mod.o`
and `fbks_mod.o`, and all are false positives — `push $0x12` as the plain integer
18 inside DSP/state-machine code (`CalcCRCVector`, `SetBitByBit`,
`SM_ANS_JTAGDET`, …), not config-manager calls.

Confidence: **high** (negative results from symbol/immediate search are slightly
weaker than positive ones, but the positive path — `0x10F` → ×100 → timeout — is
fully traced).

### 8.5 What to actually patch

Since the values are compiled in, patch `mod_octopus.o`'s `.data` (or set them at
runtime through the config manager, code `0x10F`):

| Goal | Patch | Location |
|---|---|---|
| Lengthen the dial-tone wait | `DialtoneWaitTime` `0x2E` → up to `0xFF` (25.5 s) | `mod_octopus.o` `.data+0x1F0` (1 byte) |
| Silence the NO DIALTONE message | `DTEConfig` byte 2 → `0`–`2`, i.e. use `ATX1`, not `ATX3` | `.data+0x1FC`, or just issue `ATX1` |
| Truly disable the abort | patch `DialerDialString` so the `DialerNoDialtone` callback is not armed, or make `DialerNoDialtone` (`mod_session_ctrl.o` `0x88d8`) return without calling `DialerEndDial` | `mod_session_ctrl.o` `.text+0x88d8` |

**`ATX1` is a diagnostic, not a fix.** It suppresses NO DIALTONE *and* BUSY (both
have `minX = 3`), but per §8.3 the abort in `DialerEndDial(ctx,4)` is unconditional
— the call will still fail, just with a different (or no) result code. That is
precisely what makes it useful first: if under `ATX1` you get NO CARRIER or
silence where you previously got NO DIALTONE, the failure really is the
dial-tone timeout and the `DialerNoDialtone` patch is the fix. If you still get
NO DIALTONE, something other than this path is producing it.

The only lever that exists **inside the NVM blob** is `OEM_Flags` at file offset
`0x1A7`–`0x1AA` (§8.6). Its live bits feed device/DAA bring-up with undetermined
semantics, so it is a blind experiment rather than a targeted fix — try the
`DialtoneWaitTime` and `DialerNoDialtone` patches above first.

The role of `CallProgressFlags` (config `0x116`, default `00 00 2C 00`) is
**not determined** — it is read in `CallProgressOpen` at `0x58cc` and stored at
context `+0x7c`, but that offset is heavily aliased across unrelated structs in
the same object and I could not isolate its consumers with confidence.

### 8.6 `OEM_Flags` and `DaaType` — the two NVM codes that *do* reach the hardware

These are the only NVM-sourced codes with behavioural (rather than cosmetic)
effect, so they deserve to be recorded even though neither lands in the
call-progress path.

`DevMgr_Open` (`mod_dev_mgr.o`) reads four codes in sequence — `0x15C`
(`OEM_Flags`, 4 bytes, `@0x8cf`), `0x17E` (`HwData`, 4 bytes, `@0x8f5`), `0x17F`
(`DaaType`, 1 byte, `@0x912`) and `0x17C` (device ID, **2** bytes, `@0x97f`) —
then unpacks individual bits of `OEM_Flags`:

```
mov  -0xd4(%ebp),%dl     ; OEM_Flags[0]   (= 0x04 in our blob)
mov  %dl,%al
shl  $0x2,%al            ; bit5 -> sign
sar  $0x7,%al            ; broadcast
and  $0x1,%ecx           ; => OEM_Flags[0] bit 5
sar  $0x7,%dl            ; => OEM_Flags[0] bit 7
mov  0x1(%ebx),%al       ; OEM_Flags[1]   (= 0x06)
shl  $0x2,%al ; sar $0x7 ; => OEM_Flags[1] bit 5
```

So `OEM_Flags` is a **bitfield**, and at least bits 5 and 7 of byte 0 and bit 5
of byte 1 are live, feeding a parameter block passed into device bring-up
alongside `DaaType` (sign-extended to a word). In our blob `OEM_Flags` =
`04 06 04 08`, so all three of those bits are 0.

What those bits *do* is **not determined** — they are consumed inside
`DevMgr_Open`'s device/DAA initialisation, not by the call-progress or dialer
code. If you want to experiment, they are the only behavioural bits in the file:
`OEM_Flags` byte 0 is at **file offset `0x1A7`** and byte 1 at `0x1A8` (index
entry 15 @ `0xBC`, code 348, payload offset `0xC7`, size 4).

Confidence: **high** that these are the consumers and that the bitfield is real;
**not determined** as to semantics.

### 8.7 The discarded tone parameters have compiled-in counterparts — which appear unused

`mod_octopus.o` `.data` contains `OemToneParams` (`0x8E0`), `CntryToneParams`
(`0x8A0`), `ConstToneParams` (`0x980`) and `ConstToneGenParams` (`0xA60`) — the
in-memory counterparts of the INF keys discarded per §5.

`OemToneParams` **matches the INF's `HKR,OEM,TONEPARAMS` exactly**, in 20-byte
records that are the INF's 24-byte rows with the 4-byte tone-ID field removed:

```
INF  row 0:  4c,04, 14,00, 0a,00,00,00, cc,ff,cc,ff, [04,00,00,00,] 2c,01,00,00, 2c,01,00,00
.data+0x8E0: 4c 04  14 00  0a 00 00 00  cc ff cc ff              2c 01 00 00  2c 01 00 00
```

`CntryToneParams` holds 3 records (the same count as the INF's France block) but
with **different values** — `f1=0x01C2, f2=0x0190, thresh=-52` repeated three
times, versus the INF's France row 0 `f1=0x01C2, f2=0x012C, thresh=-46`. So the
driver is carrying generic tone parameters where the INF carried France-specific
ones, and (per §5) the INF's cannot reach it.

**However:** all four blocks are global (`D`) symbols with **zero references** —
no code in `mod_octopus.o` mentions them, no config-set registers them, and no
other object in `PCI_56K_V2/` carries an undefined reference to them. Verified by
scanning every `.data` relocation addend in `mod_octopus.o` and by `nm` across all
16 objects.

So although these are plainly the compiled-in equivalents of the discarded INF
tone data, **where the tone detector actually obtains its parameters is not
determined** — possibly hard-coded inside `tones_mod.o`. Worth noting as a
candidate root cause for a mistuned dial-tone detector, but it is *not* evidenced
that patching these blocks would change anything.

Confidence: **certain** that the blocks are unreferenced in this build and that
`OemToneParams` mirrors the INF; **not determined** for the detector's real
parameter source.

---

## 9. Experiments run

All against a scratch copy in
`/tmp/claude-1000/.../scratchpad/nvm/`, driving `mknvm.pl` → `inf2bin`.

| # | Change | Prediction | Result |
|---|---|---|---|
| 1 | none (regenerate) | identical to on-disk `test.dat` | ✅ byte-identical |
| 2 | `HwData` `40`→`41` | 1 byte differs @ `0x1AB` | ✅ exactly that |
| 3 | `DAAType` `00`→`07` | 1 byte differs @ `0x1AF` | ✅ exactly that |
| 4 | `AT+MSSTR` `"V90"`→`"V34"` | `0x0A`→`0x08` @ `0x163` | ✅ exactly that |
| 5 | delete `OEM,HwData` | `NumOfCodes`17, `TotalOffset`204, 416 B, repacked | ✅ exactly that |
| 6 | delete whole `[Country]` | no change | ✅ 0 bytes differ |
| 7 | delete all unhandled OEM keys + `ATI,001` + `FM*` | no change | ✅ 0 bytes differ |
| 8 | reverse order of all `HKR,` lines | no change | ✅ 0 bytes differ |
| 9 | `AT+MS` 24→20 bytes | `Size` still 24, records overlap | ✅ overlap confirmed |
| 10 | delete direct key `ATI,000` | index hole + lost entry | ✅ hole @0, `ID\DEVICE` lost |

Static checks backing §8 (no experiment possible without hardware):

- Consumers of config `0x15C`/`0x17F`/`0x12` searched across **all 16 `.o` files**,
  not just `mod_session_ctrl.o` — found `DevMgr_Open` for the first two (§8.6) and
  only `CmdAmperV` for S6 (§8.4).
- The config-registration scan of `NVMMgr_RestoreAllConfig` was re-run with the
  second instruction pattern (`mov <addr>,%eax; push %eax; push $code`), which the
  first pass missed; this recovered codes `0x11E`–`0x13B` and the ATI defaults.
- `CntryToneParams` / `OemToneParams` / `ConstToneParams` / `ConstToneGenParams`
  confirmed unreferenced by scanning every `.data` relocation addend in
  `mod_octopus.o` and `nm` across all objects (§8.7).
