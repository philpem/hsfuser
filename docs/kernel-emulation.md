# Running Linux 2.2 kernel modules in userspace

Everything needed to link the year-2000 `PCI_56K_V2` driver objects into an
ordinary 32-bit userspace program and have them run. These findings were all
discovered by running and debugging, not by reading headers, and several are
non-obvious enough to be worth recording before they are forgotten.

Implemented by the `legacy` target in `Makefile`, `tools/depriv.py` and
`src/kstubs.c`.

---

## 1. Module symbol privacy

**Problem.** The eleven objects will not link together: `v34module.o` and
`v90_mod.o` share *hundreds* of identical C++ symbols (`CFPllState`,
`CViterbi16State`, `CFrameMapRx`, …), because V.90 embeds a V.34 datapump.

**Why.** Linux 2.2 gave every module a private symbol namespace. A module
exported only what its `__ksymtab_*` entries named; everything else was
invisible to other modules. Linking them into one binary collapses that.

**Fix.** Reproduce the privacy with `objcopy --localize-symbols`, keeping global
only:

- each module's `__ksymtab_*` exports
- `init_module` / `cleanup_module`, renamed per module so they don't collide

Counts: 5,674 symbols localised across the set.

### The `.gnu.linkonce` exception — important

Symbols living in `.gnu.linkonce.*` sections **must stay global**. GCC 2.x emits
C++ template instantiations and vtables there for cross-object deduplication.
Localising them makes the linker discard the section while references to it
remain, producing a wall of

```
`Init__t7CBuffer1Zii' referenced in section `.text' ... defined in discarded
section `.gnu.linkonce.t.Init__t7CBuffer1Zii'
```

`build.sh` therefore filters on the section name (via `nm -f sysv`) rather than
using `--keep-global-symbol`, which would localise everything else indiscriminately.

### The export map

| module | `__ksymtab` exports |
|---|---|
| `dbgscr_mod` | `LinuxScrSetEntryPointCallback`, `LinuxScrSleep`, `LinuxScrWakeup`, `ktime_*` |
| `fbks_mod` | `GetFallBackInterface` |
| `fsks_mod` | `GetFsksInterface` |
| `mod_basic2` | `GetBasic2Funcs` ← **we replace this** |
| `mod_dev_mgr` | `DevMgrGetInterface` |
| `mod_octopus` | `ConfigMgrGetInterface`, `DebugMgrGetInterface`, `MemMgrGetInterface`, `NVMMgrGetInterface`, `RTMgrGetInterface`, `StatMgrGetInterface` |
| `mod_session_ctrl` | `ComCtrlGetInterface` ← the DTE entry point |
| `myserial` | `register_serial`, `unregister_serial` ← **we replace this** |
| `tones_mod` | `GetTonesInterface` |
| `v34module` | `GetV34Interface` |
| `v90_mod` | `GetV90Interface` |

Module init order (from the original `ins_all`) matters and is preserved in
`src/main.c`.

---

## 2. Privileged instructions

### `cli` / `sti` — critical sections

```
OSCriticalSectionAcquire:  pushf ; pop (%eax) ; cli
OSCriticalSectionRelease:  push (%eax) ; popf
```

`cli` is ring-0 only and faults with SIGSEGV in userspace. This was the very
first crash after link, inside `MemMgr_Init`.

**Fix.** `tools/depriv.py` rewrites each single-byte `cli`/`sti` opcode to `nop`
— 14 sites across three objects. It parses objdump output rather than scanning
for `0xfa`/`0xfb` bytes, so those values occurring inside other instructions or
in data are left alone.

**This is only safe because the harness is single-threaded.** The count is
printed on every build so it cannot be forgotten; if this ever becomes genuinely
multi-threaded these call sites need real locks and patching to `nop` becomes
silently wrong.

### CR0 / `clts` / `fnsave` — the FPU pair

`OSFloatPrefix` ran `cli`, read CR0, `clts`, then `fnsave` of 200 bytes of x87
state; `OSFloatSuffix` restored it. All of it is kernel FPU-state management.

Patching the privileged instructions individually would leave the function
restoring garbage, so **both functions are replaced wholesale**:

```
OSFloatPrefix:  emms ; xor %eax,%eax ; ret
OSFloatSuffix:  emms ; ret
```

Not a bare `ret`, because on x86 the MMX registers alias the x87 stack: once the
datapump touches MMX, every later x87 instruction reads a tagged-full register
and yields NaN unless `emms` has run — a datapump whose float maths silently
becomes NaN still runs happily, it just emits silence. `emms` also leaves the
same state the original left, since `fnsave` both saves *and reinitialises*: an
empty register stack either way.

*(Honesty note: this was tried as a fix for a silence symptom and did **not**
resolve it. It is kept because it is strictly more faithful than a bare `ret`,
not because it was the bug.)*

**It has since been tested rather than argued.** `HSF_FPU_STUB` selects the
replacement — `emms` (default), `ret`, `fninit`, or `save`. `save` is the
faithful one: `fnsave` and `frstor` are not privileged, only the CR0 read and
`clts` around them were, so the original's semantics are reproducible exactly in
userspace (through a fixed scratch address inside the 8 KiB page `kstubs.c` maps
at `HSF_FAKE_CURRENT`, because a patched instruction cannot carry a relocation).
All four variants train to `CONNECT 115200`, pass data byte-for-byte, and
produce byte-identical SCR traces. Nothing here is load-bearing. See
`debug-trace.md` §9.6.

---

## 3. `current` derived from the stack pointer

Kernel 2.2 found `current` by masking the stack pointer, because the
`task_struct` lived at the base of the 8 KiB kernel stack:

```asm
mov  $0xffffe000,%ebx
and  %esp,%ebx            ; ebx = current
mov  0xc(%ebx),%edi       ; save addr_limit
movl $0xffffffff,0xc(%ebx) ; set_fs(KERNEL_DS)
```

In userspace that lands on an arbitrary point in our own stack and **writes
through it**, corrupting whatever local happens to live there.

**Fix.** `depriv.py` rewrites the pair to load a fixed scratch page:

```asm
mov  $0x30000000,%ebx
nop ; nop
```

Both forms are exactly 7 bytes (5 + 2), so this is an in-place rewrite needing
no relocation. `kstubs.c` maps 8 KiB at `0x30000000` with `MAP_FIXED` at
startup. 4 sites: 1 in `mod_octopus`, 3 in `dbgscr_mod` (9 more in `myserial`,
which we don't link).

---

## 4. `kmalloc` alignment — the DMA buffer trick

`OsMemDMAAllocate` calls `kmalloc(4096)` **repeatedly, up to 256 times**, until
one returns a pointer whose low 16 bits are clear, then gives up with
`OsMemDMAAllocate failed`. That is the classic ISA-DMA trick to guarantee a
buffer does not straddle a 64 KiB boundary. Plain `malloc` never obliges.

**Fix.** `kmalloc` requests of ≥ 4096 bytes get 64 KiB alignment via
`posix_memalign`, so the first attempt succeeds.

**Consequence worth knowing:** once this started working, the *caller* began
successfully allocating the four sample rings, and our `HW_Init` had to stop
allocating its own — see `sample-pump-contract.md`.

---

## 5. A synthetic `struct file`

`mod_octopus`'s `NvmOpen` treats the `filp_open` result as a Linux 2.2
`struct file` and calls through `file->f_op`. Returning a stdio `FILE *` faults.

Field offsets read directly out of `NvmOpen`'s disassembly rather than guessed
from headers:

| offset | field | evidence |
|---|---|---|
| `+0x0c` | `f_op` | `mov 0xc(%eax),%edx` |
| `+0x14` | `f_pos` | `mov 0x14(%eax),%eax`, `lea 0x14(%edx),%eax` |

and the operations table:

| offset | slot | called as |
|---|---|---|
| `+0x00` | `llseek` | `llseek(file, loff_t 0, whence 0)` |
| `+0x04` | `read` | `read(file, buf, count, &file->f_pos)` |
| `+0x08` | `write` | same shape as read |

`kstubs.c` implements these over a real fd with `pread`/`pwrite`.

**Error pointers.** The driver tests the `filp_open` result with
`and $0xf0000000; cmp $0xf0000000` — kernel-style error pointers. Failures must
return something ≥ `0xf0000000`, not NULL.

**Path sandboxing.** The driver opens the hard-coded absolute path
`/root/test.dat`. `filp_open` redirects everything under `$HSFUSER_ROOT`
(default `build/root`), creating parent directories as needed, so no privilege
is required.

---

## 6. Other stubs of note

- **`jiffies`** is derived from `CLOCK_MONOTONIC` at HZ=100. Driver timers only
  fire if real time passes, so a tick loop that spins in microseconds will never
  advance the driver — this cost a debugging round when AT commands appeared to
  produce no response.
- **Task queues** (`tq_immediate`, `tq_scheduler`) are walked and drained by
  `hsf_run_task_queues()`, called once per tick.
- **`boot_cpu_data`** is populated with a plausible `struct cpuinfo_x86`
  including MMX in `x86_capability`; the driver reads CPU capabilities from it.
- **`__down_failed` / `__up_wakeup`** use a `%eax`-passing asm convention and are
  declared `regparm(1)`. They are no-ops, which is fine only while
  single-threaded.
- **Module parameters** that `insmod` used to patch by name (e.g. `dbgscr_mod`'s
  `scr_file_name`) are handled by globalising the symbol in `build.sh` and
  setting it from the harness before calling module init.

---

## 7. Rebuilding the config blob

`hsf_linstall.pl` originally probed `/proc/pci`, preprocessed `lin_hsf.inf` and
ran `inf2bin` to produce `/root/test.dat` — the file the driver opens.
`tools/mknvm.pl` reproduces the preprocessing without the PCI probe (vendor and
device are supplied instead). The 2000-vintage i386 `inf2bin` binary still runs
on modern Linux.

Without it the driver comes up with `NumOfCodes 0` and identifies as device
`0x0`/vendor `0x0`; with it, `NumOfCodes 18` and `Device 0x2014 / Vendor 0x127a`.

See `nvm-format.md` for the container format itself.
