# The driver's own diagnostic trace (SCR)

How the year-2000 driver narrates itself, how it is switched on, and what the
harness has to do to capture it.

**Headline: it already works.** The premise this investigation started from —
"the SCR file gets a header but no per-module entries ever follow" — is stale.
A full `./build/hsfuser pair` run today produces **~1,730 lines of trace**
covering ring detection, tone detection, V.8, V.32 and both ends of V.34
training. The reason it looked empty is a *path* problem, not a *trace* problem:
see §1.

Everything below is grounded in disassembly of `PCI_56K_V2/*.o` and in runs of
the existing binary. Nothing under `PCI_56K_V2/`, `src/` or `build.sh` was
modified.

---

## 1. Where the trace file actually lands (read this first)

`kstubs.c`'s `filp_open` sandboxes every path the driver opens under
`$HSFUSER_ROOT` (default `build/root`). The SCR file is opened through
`filp_open` like any other, so:

```
HSF_SCR=/home/philpem/.../hsfuser/build/scr/dbgXXXX.scr
      ->  build/root/home/philpem/.../hsfuser/build/scr/dbg0001.scr
```

The directory named in `HSF_SCR` stays empty forever. The harness even prints
the redirection at the time:

```
[kstub] filp_open("/home/.../build/scr/dbg0001.scr"
        -> "build/root/home/.../build/scr/dbg0001.scr", 0x242) = 0x8959f20 (fd 3)
```

Confidence: **certain** (observed directly).

Two follow-on notes:

* `XXXX` in the name is a template. `ScrInitGetFileName` (`dbgscr_mod.o:0xdc`)
  scans `scr_file_name` for a run of `'X'` (`cmp $0x58,%al` at `0x103`); three or
  more become a `%0Nd` counter and set `incrementable_file_name`
  (`movl $0x1,0x10` at `0x176`). With a literal name (no `X` run) the file is
  used verbatim — and the open flags are `0x242` = `O_RDWR|O_CREAT|O_TRUNC`, so
  a literal name is **truncated on every open**.
* The stale 71-byte `build/root/build/scr/dbg0000.scr` in the tree is from a run
  with a literal, relative `HSF_SCR`. Header-only means the file *did* open —
  i.e. the run reached off-hook — but ended before any node emitted. (This last
  part is inferred, not proven; that run's log is gone.)

---

## 2. The delivery chain, end to end

```
  driver code
      |  CDbgScr::Format(...)  /  operator<<(...)         per-module C++ class
      v
  CDbgScr::SendPrintMessage()
      |  calls the class-static  _7CDbgScr.m_pPrintFunc
      v
  KernelPrintFunc            (dbgscr_mod.o:0x510)         the SCR "server"
      |  appends '\n', writes via scr_file->f_op->write
      v
  filp_open()'d file         (kstubs.c -> pwrite to a real fd)
```

The connection is made once per trace node, at registration time:

| step | code | evidence |
|---|---|---|
| node registers | `CDbgScr::Register` (`mod_basic2.o:0x2d1c`) | calls `ConnectToDbgServer` at `0x2df9` |
| thunk | `CDbgScr::ConnectToDbgServer` (`0x2ff4`) | `call LinuxScrSetEntryPointCallback` at `0x2ffb` |
| the gate | `LinuxScrSetEntryPointCallback` (`dbgscr_mod.o:0xac`) | `cmpl $0x0,scr_active` at `0xb2`; if set, `push $KernelPrintFunc` / `call *%eax` at `0xbb`–`0xc0`, return 1; else `push $0x0` / `call *%eax`, return 0 |
| callback stores it | `CDbgScr::GetDbgServerEntryPoint` (`0x3004`) | `mov %eax,_7CDbgScr.m_pPrintFunc` at `0x300a` |

Verified live:

```
#0  LinuxScrSetEntryPointCallback ()
#1  ConnectToDbgServer__7CDbgScrUl ()
#2  Register__7CDbgScrPcT1 ()
```

Confidence: **certain**.

### The print-function contract

`KernelPrintFunc(const char *line)` — one argument, plain cdecl (it ends in a
bare `ret` at `0x5cc`, not `ret $4`). The string arrives fully formatted and
*without* a newline; `KernelPrintFunc` appends `'\n'` itself
(`movb $0xa,(%ebx,%ecx,1)` at `0x571`). It drops the line silently unless both
`scr_active` **and** `scr_file` are non-zero (`0x51c`, `0x529`).

This matters for §7: anything with that signature can be substituted for it.

### `CDbgScr` object layout

Read out of the accessors, not guessed:

| offset | field | evidence |
|---|---|---|
| `+0x00` | `m_bConnected` | every emit does `cmpl $0x1,(%ebx)` and returns if not equal |
| `+0x04` | `m_bRegistered` | `Unregister` clears it at `0x2ea3` |
| `+0x08` | last-error text | `GetLastError` returns `this+8` (`0x2fec`) |
| `+0x4e` | node path string | `GetName` returns `this+0x4e` (`0x2d14`) |

Each module carries its own copy of the class *and its own static
`m_pPrintFunc`*, because Linux 2.2 module privacy is reproduced by
`build.sh`'s `--localize-symbols`. Seven of the eleven objects define
`CDbgScr::Register` and with it their own `Format`/`FormatFloat`/`Float2Str`:
`fbks_mod`, `fsks_mod`, `mod_basic2`, `mod_dev_mgr`, `tones_mod`, `v34module`,
`v90_mod`. Six of those are linked — `mod_basic2` is replaced by `src/hwloop.c`
— which is why a breakpoint on any of those names has six locations, not
eleven. `dbgscr_mod` (it *is* the server), `mod_octopus`, `mod_session_ctrl` and
`myserial` have no `CDbgScr` at all.

Each module also has a single shared format buffer at its `.bss+0x840`, and
lines are clamped to 399 characters (`cmp $0x18f,%eax` at `0x353c`). Trace is
therefore **not reentrant** — fine while the harness is single-threaded, worth
remembering if it ever isn't.

---

## 3. The trace category / level model: there isn't one in the driver

The "ALL" prefix is not a level. It is the root of a **hierarchical node path**,
and the driver emits every node unconditionally once connected. Filtering was
the job of the external Windows viewer ("BLAM"), which the driver talks to
through in-band control messages.

Evidence:

* Line format is `"%s %s"` = `<node path> <text>`
  (`mod_basic2.o` `.rodata:0x707`; the `<<` overloads use `"%s %c"`,
  `"%s %d"`, `"%s %ld"` at `0x6f4`/`0x6fa`/`0x700`).
* Control messages use the escape prefix `"!@#$"` (`.rodata:0x52d`) in place of
  a node path: `"%s Add %s"` (`0x532`), `"%s Delete %s"` (`0x568`),
  `"%s Dump %s"` (`0x575`), `"%s Collapse"` (`0x580`), `"%s Clear"` (`0x58c`).
  These are what `Register`/`Unregister`/`DumpServer`/`Collapse`/`Clear` send —
  they tell the viewer which nodes exist so it can build its filter tree.
* `Register` prepends `"ALL/"` (`.rodata:0x526`) unless the caller's path
  already starts with `"ALL"` (`OsStrnCmp(..., "ALL", 3)` at `0x2d66`/`0x2d80`).
* The 2010 `hsfmodem` tree documents the same taxonomy in
  `modules/imported/include/testdebug.h`: `enum RTRACE_GROUP` with comments
  `/*ALL/Controller/Callprogress*/`, `/*ALL/V22/Answer/Rx/Mse*/`, and — under
  `NO_BLAM_SUPPORT` — the *string* forms `#define T__FSK_CONFIGURE
  "ALL/FSK/Configure"`. The 2000 objects are the string build.
* The masked variant from that header (`TRACE(mask,...)` gated on `ulTraceMask`,
  and `RPT_Write`/`RTRACE*`) is **not compiled into these objects**:

  ```
  $ nm PCI_56K_V2/*.o | grep -icE 'ulTraceMask|OsDebugPrintf|ulLogThread|RPT_Write|DbgScrWrap'
  0
  ```

So there is no mask to set and no level to raise. Confidence: **high**.

The node names observed in a real run give the effective category list, e.g.
`ALL/RingDet`, `ALL/Amos/BufferScheme`, `ALL/Rksample/Fifo/DMA Rx Line fifo`,
`ALL/ToneDetector<n>`, `ALL/ANSWER_DETECTOR`, `ALL/V21/Configurations`,
`ALL/V8/Answer/RX/V8Rx`, `ALL/V32ANS/RX/EQU/States`, `ALL/V34Call/RxSym/Mse`,
`ALL/V34Ans/phase2/probing/results`, `ALL/V34Ans/Fred/Summary`.

---

## 4. What actually gates emission

Two conditions, in this order:

1. **`scr_active` must be non-zero when a node registers.**
   `dbgscr_mod`'s `init_module` sets it (`movl $0x1,scr_active` at `0x41`) only
   if `ScrInitGetFileName()` returned 1, which it only does if `scr_file_name`
   is non-NULL (`mov scr_file_name,%edx; test %edx,%edx; jne` at `0xe1`).
   With `HSF_SCR` unset you get `DbgScr: not active` and **permanent** silence:
   a node that registers while `scr_active == 0` sets `m_bConnected = 0` and
   never retries. This is why `dbgscr_mod` must stay first in the init order —
   nodes are constructed from `mod_dev_mgr` onwards.

2. **`scr_file` must be open when a line is emitted.** Lines produced before the
   file opens are formatted and then dropped by `KernelPrintFunc`. That is why
   the `!@#$ Add` lines for early nodes are normally missing from the file: the
   nodes registered fine, their announcements just had nowhere to go.

There is no third condition. `Format` / `operator<<` test only
`m_bConnected == 1` and then emit.

---

## 5. File lifecycle — why a plain run produces no file at all

The file is not opened at module init. It is opened on demand:

* `LinuxScrWakeup()` (`dbgscr_mod.o:0x480`) queues `ScrTQOpenFile` onto
  `tq_scheduler` (`0x4c0`–`0x4f3`); the harness's `hsf_run_task_queues()` drains
  it. It takes **no arguments** (it never reads `0x8(%ebp)`) and returns 1.
* Its only caller in the linked set is `DevMgr_Control`
  (`mod_dev_mgr.o:0xdb0`), on the off-hook / dial / answer control codes.
* `LinuxScrSleep()` (`0x5d0`) queues `ScrTQCloseFile`, which `filp_close`s and
  clears `scr_file` (`0x423`). Its caller is `DevMgr_Control` at `0xe11`, on the
  on-hook codes.
* `ScrTQOpenFile` bumps `file_index` on every open (`0x220`–`0x229`), so the
  first file of a process is `dbg0001`, the next `dbg0002`, and so on.

Consequences, all observed:

| run | result |
|---|---|
| `./build/hsfuser` (default mode, never dials) | **no SCR file is created at all** |
| `./build/hsfuser pair` | one file, `dbg0001.scr`, ~1,730 lines |

Line counts drift a little between runs (1,732 / 1,733 observed, 1,759 with the
early open of §6.2), and the `ToneDetector<n>` node names are pointer-derived so
they differ every run. Treat a differing count as normal, not a regression.

A wakeup issued while the file is already open is a no-op — the second modem's
off-hook in `pair` mode logs
`DbgScr: LinuxScrWakeup, scr_active=1, scr_file=0x…, ScrTQinUse[0]=0. Not
scheduling.` and a whole pair session yields exactly one file. **Observed.**

A session that hangs up and then redials should yield *several* files
(`ScrTQCloseFile` clears `scr_file`, the next `ScrTQOpenFile` bumps
`file_index`), with trace between hangup and the next off-hook dropped.
Early-opening (§6) does not make the file sticky. **Inferred from the
disassembly — not exercised**, because no run so far hangs up and redials.

---

## 6. Recipe

### 6.1 What already works — nothing to change

```bash
mkdir -p build/scr
HSF_SCR=$PWD/build/scr/dbgXXXX.scr ./build/hsfuser pair
less build/root$PWD/build/scr/dbg0001.scr        # note the build/root prefix
```

`build.sh` already globalises `scr_file_name` and `scr_active`, `main.c` already
sets the former from `$HSF_SCR`, and `dbgscr_mod` is already first in the init
order. Use an absolute path containing `XXXX` so each run gets a fresh,
non-truncated file.

### 6.2 Recommended addition: open the file at start-up

To also capture the `!@#$ Add` node inventory and everything the driver says
before it goes off-hook, call the exported `LinuxScrWakeup()` once, any time
after `hsf_init_dbgscr_mod()` returns and before the interesting work, with at
least one `hsf_run_task_queues()` afterwards.

In `src/main.c`, inside the module loop (**not applied — this document does not
modify `src/`**):

```c
extern int LinuxScrWakeup(void);          /* ksymtab export of dbgscr_mod */
...
        int r = mods[i].init();
        ...
        if (scr_file_name && strcmp(mods[i].name, "dbgscr_mod") == 0)
            LinuxScrWakeup();             /* opens the SCR file right now */
        hsf_time_tick();
        hsf_run_task_queues();            /* ScrTQOpenFile runs here */
```

* **`build.sh` needs no change.** `LinuxScrWakeup` is a `__ksymtab` export of
  `dbgscr_mod`, so `build.sh`'s keep-list already leaves it global. This is the
  driver's own sanctioned entry point, not a private internal.
* Guard on `scr_file_name` so a run without `HSF_SCR` is unaffected.

Verified by driving the unmodified binary under gdb — breakpoint on the *next*
module's init, `call (int)LinuxScrWakeup()`, continue:

```
=== at fsks init ===
$1 = 1                        (scr_active)
$2 = 1                        (LinuxScrWakeup returned 1)
[kstub] filp_open(".../dbg0001.scr" -> "build/root/.../dbg0001.scr", 0x242) = ... (fd 3)
=== at tones init: does the SCR file exist yet? ===
-rwxrwxr-x 1 philpem philpem 71 ... dbg0001.scr
ALL Run start: 16/08/2026 18:25:17
ALL -=-=-=-=-=-=-=-=-=-=-=-=-=-=-=-
```

and a full pair run with the early wakeup gives **1,759 lines instead of
1,732**, the extra 27 being the node inventory and the first buffer-scheme
traffic:

```
!@#$ Add ALL/Amos/BufferScheme
!@#$ Add ALL/Rksample/Fifo/DMA Rx Line fifo
!@#$ Add ALL/Rksample/Fifo/DMA Tx Line fifo
!@#$ Add ALL/Rksample/Fifo/DMA Rx Voice fifo
!@#$ Add ALL/Rksample/Fifo/DMA Tx Voice fifo
!@#$ Add ALL/RingDet
ALL/Amos/BufferScheme CBufferScheme::DoSwitch - Switched to long buffer delay
ALL/Amos/BufferScheme --- added delay of 640 samples
```

Confidence: **certain** (the effect was measured on the shipped binary).

### 6.3 Do not bother with

* **Setting `scr_active` by hand.** `init_module` sets it for you on the success
  path, and forcing it is actively harmful: on the failure path
  (`ScrInitGetFileName() != 1`) control jumps from `0x22` straight to `0x50`
  and `scr_active` is *never written*, so a pre-set 1 survives. Every node then
  connects while `scr_file` stays NULL forever, and every line is formatted and
  silently dropped by `KernelPrintFunc` — a harder failure to diagnose than the
  current one. `scr_active` is only meaningful together with a file that can be
  opened; set `scr_file_name` and let `init_module` decide.
* Looking for a mask, level or category filter (§3).
* `SetDebugMgrGlobals`, `DebugMgrGetInterface` and the `DbgTool` API (§8) —
  they are never reached.

---

## 7. Could trace go to stderr instead? Not today, but easily

`KernelPrintFunc` writes only through `scr_file->f_op->write`; the only `printk`
in it is the short-write error path at `0x5b0`. So no, trace does **not** reach
`kstubs.c`'s printk-to-stderr route as things stand.

It could, because the print function is chosen by exactly one line of code.
A harness-supplied

```c
static void hsf_scr_print(const char *line)     /* cdecl, one arg, no newline */
{
    fprintf(stderr, "[scr] %s\n", line);
}

int LinuxScrSetEntryPointCallback(void (*epcbk)(void *))
{
    epcbk(hsf_scr_print);
    return 1;
}
```

would give a live, unbuffered, always-on trace with no file, no task queue and
no off-hook dependency — and would capture *every* node registration.

The cost is a `build.sh` change, which is why it is the fallback and not the
recommendation:

* `dbgscr_mod` must be dropped from `MODULES`, or its
  `LinuxScrSetEntryPointCallback` localised (`--localize-symbol=...`), otherwise
  the definition collides.
* If `dbgscr_mod` is dropped entirely, the harness must also supply
  `LinuxScrWakeup` and `LinuxScrSleep` (both referenced `U` by `mod_dev_mgr`)
  as no-op stubs returning 1.
* `scr_active` / `scr_file_name` become irrelevant; `HSF_SCR` would need a new
  meaning.

The 2010 `hsfmodem` tree does exactly this shape of thing in
`modules/cdbgscr.c`: `LinuxScrSetEntryPointCallback` there is three lines —
`m_pfnServer = DBGSRV_Print; ((PCALLBACK) epcbk)((PVOID) m_pfnServer);` — which
is independent confirmation that substituting the print function is the intended
seam.

Confidence: **high** for the mechanism; the substitution itself is **untested**
(it needs the `build.sh` edit this document is not allowed to make).

---

## 8. The DebugMgr interface (`mod_octopus`) — mapped, and unused

`DebugMgrGetInterface` (`mod_octopus.o:0x5b0`) is
`mov $0x40,%eax` with an `R_386_32` relocation against `.data`, i.e. it returns
`&DbgMgrInterface` at `.data+0x40` — the symbol is in the table under that name.
Resolving the seventeen relocations there (the same technique as
`comctrl-interface.md`):

| slot | offset | function |
|---|---|---|
| 0 | `.data+0x40` | `DbgMgr_GetInterfaceVersion` (returns 1) |
| 1 | `+0x44` | `DbgMgr_Create` |
| 2 | `+0x48` | `DbgMgr_Destroy` |
| 3 | `+0x4c` | `DbgMgr_Init` |
| 4 | `+0x50` | `DbgMgr_Close` |
| 5 | `+0x54` | `DbgMgr_Configure` |
| 6 | `+0x58` | `DbgMgr_Monitor` |
| 7 | `+0x5c` | `DbgMgr_Control` |
| 8 | `+0x60` | `DbgMgr_CreateDbgTool` |
| 9 | `+0x64` | `DbgMgr_DestroyDbgTool` |
| 10 | `+0x68` | `DbgMgr_InitDbgTool` |
| 11 | `+0x6c` | `DbgMgr_CloseDbgTool` |
| 12 | `+0x70` | `DbgMgr_ConfigureDbgTool` |
| 13 | `+0x74` | `DbgMgr_MonitorDbgToolt` *(sic — trailing `t` is the driver's own typo)* |
| 14 | `+0x78` | `DbgMgr_ControlDbgTool` |
| 15 | `+0x7c` | `DbgMgr_WriteDbgTool` |
| 16 | `+0x80` | `DbgMgr_PrintfDbgTool` |

Slots 0–7 are the standard eight-entry manager shape shared with ComCtrl and
RTMgr; slots 8–16 are the per-tool sub-object API. `.data+0x84` onward is zero
with no relocations, so the table is seventeen entries.

It is a C-language mirror of `CDbgScr`. Manager instance fields, from the code:

| offset | meaning | evidence |
|---|---|---|
| `+0x1c` | service-provider interface | `DbgMgr_Create:0x617` copies `*(params)` here |
| `+0x20` | server handle | `ConnectToServer:0x9a4` |
| `+0x28` | print function | set by `GetScrSrvEntryPoint:0xa03`; called at `0x801`, `0x841`, `0x97e` |
| `+0x24` | initialised flag | `DbgMgr_Init:0x65a` |
| `+0x34` | line buffer | `OsSprintf` target in every emit |

`DbgMgr_Init` calls `ConnectToServer(inst, 0..2)` (`0x693`–`0x6a5`), which asks
service **9** of the provider table for a server and hands it
`GetScrSrvEntryPoint` (`0x9ae`–`0x9b6`). The line format is the same
`"%s %s"` (`.rodata:0xb2`), with the same `"!@#$"` / `"ALL/%s"` vocabulary at
`.rodata:0x88`–`0xb2`.

**But none of it runs.** Two independent checks:

* `gpIDbgMgr` and `ghDbgMgrInstance` have exactly two relocations in every object
  that has them, and both are inside that object's own `SetDebugMgrGlobals`
  (`mod_octopus.o:0x66b4`, `mod_dev_mgr.o:0x2e14`, …), which only *writes*
  them: `mov %eax,gpIDbgMgr` / `mov %edx,ghDbgMgrInstance`. Nothing ever reads
  them. (`SetDebugMgrGlobals` is itself called from `RTMgr_Create:0x2fd6`, part
  of the generic manager-globals bootstrap.)
* Breakpoints on `DebugMgrGetInterface`, `DbgMgr_Create`, `DbgMgr_Init`,
  `DbgMgr_CreateDbgTool` and `DbgMgr_PrintfDbgTool` across a complete
  `pair`-mode session — ring, answer, V.8, V.34 train, data — were **never
  hit**, while a control breakpoint on `LinuxScrSetEntryPointCallback` fired
  normally.

`mod_session_ctrl` does list `DebugMgrGetInterface` in its manager registry
table (`.data+0x2fc`, alongside `StatMgrGetInterface`, `ConfigMgrGetInterface`,
`NVMMgrGetInterface`, `DevMgrGetInterface`, …), so the framework knows about it;
it simply never instantiates it.

Confidence: **high** — treat DebugMgr as documentation of a second, dormant
trace path, and use `CDbgScr` for everything real.

---

## 9. `-2147483648.-2147483648`: why the floats are wrong

About 168 of the ~1,800 lines in a `pair` run carry
`--2147483648.-2147483648` where a number should be. This section closes that
out. **The short version: `CDbgScr::Format`'s `%f` consumes eight bytes — a
`double`, the ANSI C promotion — and a minority of the driver's own call sites
push four, a `float *`. Those `%f`s read two consecutive pointers as one IEEE
double.** Nothing our harness does is involved, `Float2Str` is sound, and the
datapump never computed any of these values. The numbers are unrecoverable.

### 9.1 The formatter is innocent, and its output tells you which failure it hit

`Float2Str__FPcf(char *out, float v)` (`mod_basic2.o:0x3590`) is hand-written
x87. Three parts matter:

| what | code | effect |
|---|---|---|
| sign | `fldz` / `fcom %st(1)` / `and $0x45,%ah` / `cmp $0x1,%ah` at `0x359f`–`0x35bb` | `%ah == 1` is C0 alone, i.e. an **ordered** less-than. It then `OsStrCpy`s `"-"` (`.rodata:0x719`) into a 2-byte sign buffer and `fchs`. A NaN compares *unordered* (C0=C2=C3=1 ⇒ `0x45`) and takes no sign. |
| range clamp | `flds 0x754` (1e36) / `fcom` / `cmp $0x1,%ah` / `jne` at `0x3639`–`0x365c` | the scale-down loop only runs while the value is **below** 1e36. ±∞ and anything ≥ 1e36 skip it entirely and reach the conversion unscaled. |
| conversion | `fnstcw` / `mov $0xc,%dh` (RC=truncate) / `fistl` and `fistpl` at `0x3679`–`0x36b3` | out-of-range or NaN ⇒ x87 stores the **integer indefinite** `0x80000000` = −2147483648, once for the integer part and once for the ×1e6 fraction. |

So the printed text is a two-bit diagnostic, for free:

```
--2147483648.-2147483648     leading '-' present  ->  the value was -infinity
 -2147483648.-2147483648     no leading '-'       ->  the value was a NaN
```

Confidence: **certain** (disassembled, and confirmed against captured argument
bit patterns in §9.5).

### 9.2 `Format` has two float specifiers and the call sites mix them up

`CDbgScr::Format(char *fmt, ...)` (`mod_basic2.o:0x3220`) dispatches on
`add $0xbd,%al` — i.e. index = *c* − `'C'` — through a 54-entry jump table at
`.rodata:0x61c`. Two entries take floats, and they take them **differently**:

| spec | index | target | argument form | cursor |
|---|---|---|---|---|
| `%e` `%f` `%g` | 34, 35, 36 | `0x3301` | `fldl (%eax,%edi,4)` — an 8-byte **`double` by value** | `add $0x2,%edi` |
| `%C` | 0 | `0x3344` | `mov (%eax,%edi,4),%eax` then `flds (%eax)` and `flds 0x4(%eax)` — a **pointer to two floats** (a complex number; the `"("`, `"+i*"`, `")"` strings live at `.rodata:0x710`–`0x716`) | `inc %edi` |

`%f` is therefore correct ANSI C: a `float` argument to a varargs function
promotes to `double`, and the compiler emits an 8-byte push. Most call sites do
exactly that — `v34module.o` `GetPreemphFilter__8CProbingi:0x24729`:

```asm
flds   0x24d4(%esi)          ; a float member
sub    $0x8,%esp
fstpl  (%esp)                ; ... pushed as a DOUBLE
push   $0x7829               ; "Signal Slope %f dB"
push   %edi                  ; this
call   Format__7CDbgScrPce
add    $0x10,%esp            ; this + fmt + 8-byte double
```

and that line prints perfectly (`Signal Slope -10.35837`).

A minority push the `%C` argument form under a `%f` specifier. `tones_mod.o`
`Look_for_tone__13CToneDetectorPsUl:0x321a`:

```asm
fstps  -0xc(%ebp)            ; 10*log10(power)   -- stored as FLOATs
fstps  -0x18(%ebp)           ; 10*log10(threshold)
push   %eax                  ; &threshold        -- POINTERS, 4 bytes each
lea    -0xc(%ebp),%eax
push   %eax                  ; &power
push   $0x700                ; "Received power is %f Dbm0. Threshold is %f Dbm0:"
push   %ebx                  ; this
call   Format__7CDbgScrPce
```

and `v34module.o` `Update__10CV34ConfigUlPvUlT2UlPUl:0x25e0`–`0x2634` does the
same with four pointers (`add $0x18,%esp` afterwards: `this` + fmt + 4×4).

That is the whole bug. It is in the shipped vendor object:
`Format__7CDbgScrPce` disassembles **byte-for-byte identically** in
`PCI_56K_V2/v34module.o` and in our `build/obj/v34module.o`, so `build.sh`'s
localisation and `depriv.py`'s patches are not involved.

Confidence: **certain**.

### 9.3 What two pointers look like as a `double`

Little-endian, the first pointer is the low dword and the second the high dword.
The high dword alone decides the outcome, because it holds the sign and the
11-bit exponent:

| high dword | exponent field | value | `fstps` to float |
|---|---|---|---|
| `0xf7a…`, `0xf7b…`, `0xf9…` (the driver's mmap'd MemMgr arena) | `0x77a`, `0x79…` | ≈ −10^265, finite | overflow ⇒ **−∞** |
| `0xffff…` (the stack, ASLR off under gdb) | `0x7ff` | **NaN** | NaN, payload preserved |
| `0xff8…`–`0xffe…` (the stack, ASLR on) | `0x7f8`–`0x7fe` | ≈ −10^306, finite | overflow ⇒ **−∞** |

Both routes end at `Float2Str`'s `fistpl` and both print INT_MIN — which is why
the same field is `--2147483648…` in one run and `-2147483648…` in the next.
It is stack randomisation, not a race and not a real DSP event.

The NaN case is checkable, and checks out. `double` → `float` keeps the top 23
mantissa bits, and these are already quiet NaNs (stack highs `0xffff…` have
mantissa bit 51 set), so nothing is mangled:

```
float mantissa = ((hi & 0xFFFFF) << 3) | (lo >> 29)
```

Inverting that over all **44** NaN arguments captured in run A recovers high
dwords `0xffffb638`–`0xffffb9b0`, every one of them inside the `$esp` range
`0xffffb874`–`0xffffb97c` measured at `Float2Str` in the same binary. The low
three bits are `7` for every stack-pointer pair — the top three bits of a
`0xffff…` low dword.

### 9.4 The practical rule: on an affected line, *every* number is junk

Because `%f` advances the cursor two slots per conversion while the caller
pushed one slot per value, a line with four pointer arguments over-runs its own
argument list. `Tx Power: Min %f Max %f Default %f Offset %f`, args at
`ebp+0x10`…`ebp+0x1c`, `edi` starting at 1:

| conversion | reads | is |
|---|---|---|
| `%f` #1 | `ebp+0x10` = (&min, &max) | pointer pair ⇒ INT_MIN |
| `%f` #2 | `ebp+0x18` = (&def, &off) | pointer pair ⇒ INT_MIN |
| `%f` #3 | `ebp+0x20` | **past the arguments** — the caller's leftover stack |
| `%f` #4 | `ebp+0x28` | ditto |

which is why that line reads `Min --2147483648.-2147483648 Max
--2147483648.-2147483648 Default 0.0dBm Offset 0.0dB`. **The `0.0`s are not
values.** They are whatever the stack happened to hold, and they happened to
convert to zero. The same applies to `Threshold is 0.0 Dbm0`,
`POWER: … High= 0.0` and `Base MSE is between … and 0.0 dB`.

So the rule for reading the trace is: *if a line contains `-2147483648`,
discard every number on that line*, not just the obvious ones.

The affected messages are enumerable, and were enumerated (§9.5). 37 format
strings take at least one pointer argument:

```
%d    %f                                     MSE: Low= %f, High= %f, Bad= %f
HangTimes: Freeze %f, LowMse %f, HighMse %f  - Freq offset= %f
- Timimg offset= %f                          Tx Power: Min %f Max %f Default %f Offset %f
POWER: Low= %f, High= %f                     Symbol Rate  %f
Tx Power: Min %fdBm Max %fdBm ...            -   RxLevel    =%f
-   NoiseLevel    =%f                        -   HarmonicLevel =%f
Base Mse: %f dB                              Base MSE: %f dB
Received power is %f Dbm0. Threshold is %f   Threshold for SIGNAL is set to %f
Gain Factor: %f                              - power for detection=%f
***  noise slop (for 1 Hz) = %f   ***        ***  signal slop (for 1 Hz) = %f   ***
***  PREMPHASIS ALPHA (for 1 Hz) = %f   ***  - noise change = %f dB
- non harmonic change = %f dB                - Rx LevelL = %f dB
***  POWER DROP = %f   ***                   ^^^ SNR of L2 Is  = %f  dB ^^^
Symbol rate  %f                              Carrier Freq  %f
Tx Power: %f dBm                             PP - Freq Offset %f
PP - Avg power of Eq pipe %f                 Eq Largest Tap sqr %f
Eq gain is corrected by factor %f            Near End Echo Power: %f dBm
Far End Echo Power: %f dBm                   Base MSE is between %f and %f dB
m_Scale %f
```

34 are correct and can be trusted, among them `Signal Slope %f dB`,
`Preemph chosen %d at signaldiff %f dB`, `m_Threshold %f`, `m_EnergyCount %f`,
`m_DetectorEnergy %f`, `MinEnergyAlowed %f`, `Timing Drift %f`,
`Low/High/Bad Mse %f dB`, `Nominal Power %f dB`, `Final Gain = %f`,
`ConstelationEnergy = %f`, `Phase 4 - Final Mse %f dB`.

### 9.5 What was measured

Two separate runs, both `./build/hsfuser pair` with `HSF_SCR` set, both under
gdb (which disables ASLR — hence NaNs rather than only −∞):

**Run A — the formatter's input.** Breakpoints on all six `Float2Str__FPcf`
copies, logging `*(unsigned *)($esp+8)`. 322 calls. 124 arguments were exactly
`0xff800000` (−∞), 44 were NaNs, 154 were ordinary finite floats. Zipping the
168 non-finite arguments, in order, against the 168 `-2147483648.-2147483648`
tokens in that run's SCR file gives **0 sign mismatches** — every −∞ printed
with the leading `-` and every NaN without.

**Run B — the formatter's caller.** Breakpoints on all six copies of `Format`'s
`%f` case (`Format+0xE1`), logging the two dwords at `0xc(%ebp)+4*edi`. 298 `%f`
conversions. Exactly **168** load a pointer pair — 122 × `0xf7…`, 2 × `0xf9…`
(arena), 44 × `0xffffb…` (stack) — and 130 load a real `double`. Recomputing
the `double`→`float` conversion offline from those dwords reproduces 124 −∞ and
44 NaN: the same split, from the other end of the call.

Confidence: **certain**. The two counts are independent measurements and they
agree with each other and with the file.

### 9.6 It is not our FPU stubs. Tested, properly, this time

`depriv.py` replaces `OSFloatPrefix`/`OSFloatSuffix`, so they are the standing
suspect for anything float-shaped. They are not the cause, and the test is now
preserved rather than remembered: `HSF_FPU_STUB` selects the replacement.

Four variants were built and run:

| `HSF_FPU_STUB` | prefix / suffix | result |
|---|---|---|
| `emms` (default) | `emms; xor %eax,%eax; ret` / `emms; ret` | CONNECT 115200 both ends, data verified, 1,821 SCR lines, 168 INT_MIN |
| `ret` | `xor %eax,%eax; ret` / `ret` | identical |
| `fninit` | `emms; fninit; …` / `emms; ret` | identical |
| `save` | `fsave 0x30001000` / `frstor 0x30001000` | identical |

"Identical" is literal: the four SCR files differ in **zero** lines once the
per-run `ToneDetector<pointer>` node names and the `Run start:` timestamp are
normalised away.

`save` is the one that settles it. `fnsave`/`frstor` are **not** privileged —
only the CR0 read and `clts` the original wrapped them in were — so the original
is reproducible exactly in userspace, and reproducing it changes nothing. It
also explains why: `fnsave` saves *and reinitialises*, so after the original
prefix the x87 stack is empty, exactly as `emms` leaves it. No live x87 value
can cross a prefix/suffix boundary in either version. The original could not
have supported one anyway — it kept its saved state in a single shared `.bss`
slot (`mod_dev_mgr.o:0x3977`, a `rep movsl` of 200 bytes to a fixed address), so
nested pairs would already have clobbered each other.

Confidence: **certain** for the measurement.

### 9.7 Why this is not fixed yet

Not fixed **yet** — the decision is deferred, not closed, and §9.8 sets out how
to pick it up.

The reason to leave it for now is that it is cosmetic: the trace is the only
consumer, and with `HSF_SCR` unset `Format` returns at its `m_bConnected` test
without touching the arguments. Nothing about modem operation depends on it.

The reason not to rush it is that any fix patches shipped vendor code and
**changes what the trace says**, which is the same objection this tree already
records for the `COM_STATUS` flip. A reverse-engineering record is better served
by a diagnostic that is honestly broken and completely explained than by one
silently repaired on a guess — and §9.4's enumerated list already gives a reader
everything a patch would have.

### 9.8 If we come back to fix it

**Correction to a natural assumption first: the values ARE recoverable.** It is
tempting to conclude they are lost, because the broken sites never dereference
the pointer. But the pointer is still *pushed*, and `%C` at `0x3347` proves it
points at real floats — `flds (%eax)` then `flds 0x4(%eax)`. So a formatter that
recognised the pointer form could dereference it and print the number the driver
actually computed. **A fix would recover the values, not merely stop printing
`INT_MIN`**, which is a considerably better prize and is the main argument for
bothering.

**Where the code is.** Seven vendor objects carry their own copy of the `%f`
handler (`fbks_mod`, `fsks_mod`, `mod_basic2`, `mod_dev_mgr`, `tones_mod`,
`v34module`, `v90_mod`). `mod_basic2` is **not linked at all** — `hwloop.c`
replaces it — so six are in play.

**How the six coexist, corrected.** An earlier version of this section said
`.gnu.linkonce` dedup handled it. That is wrong, and it matters, because the
whole shim approach depends on it. `Format__7CDbgScrPce` is a plain **`GLOBAL`
`FUNC` in `.text`** — the objects do carry 187 linkonce sections each, but this
is not one of them. What stops the six colliding is `build.sh`, which makes the
symbol **`LOCAL`** in every object with `objcopy --localize-symbols`.

That kills the naive shim: a local definition resolves within its own module, so
a global replacement never gets a look in. What rescues the approach is that
call sites relocate against the **named symbol** rather than a section offset —
`v34module.o` alone has 792 relocations naming `Format`, and they all survive
localisation. So the mechanism is to **weaken** the vendor definitions instead
(`--weaken-symbol`, with `--keep-global-symbol`) and supply one strong
definition. Ordinary ELF resolution then binds every reference in every module
to ours, with no byte-patching anywhere. Multiple weak definitions are legal,
which is what stops the six colliding once localisation is dropped.

**The six copies are the same function**, so unifying them is safe — 169
instructions each, byte-identical once relocation operands are discounted
(identical mnemonic sequences, verified across all six). Had they differed,
collapsing six implementations into one would have changed behaviour in five
modules, which is the risk that makes this check worth doing rather than
assuming.

**How to tell the two forms apart.** Every legitimate `%f` argument reached
`Format` by C's promotion of a `float`, so its exponent is always
float-representable; the boundary is a high dword of `0x47f00000`. A pointer
pair in our address space (`0xf7…`, `0xf9…`, `0xffff…`) never lands below it.
So on *this* memory map the discrimination is **exact, not heuristic** — the
misgiving in §9.7 is about principle rather than about a real risk of
misclassification here. Note that it would *not* have been exact in 2000: kernel
addresses `0xc0…`–`0xc7…` sit inside float range (§9.9), which is precisely why
the bug printed plausible finite numbers there.

**The link-displacement mechanism: checked, and it needs one change.**
Measured before writing any code, because the shim option depends entirely on
it:

- `Format__7CDbgScrPce` is a plain `GLOBAL` symbol in `.text` in the pristine
  vendor objects — *not* `.gnu.linkonce` as assumed above.
- `build.sh` turns it **`LOCAL`** in every linked object (that is what
  `--localize-symbols` is for, and it is why six copies can coexist at all).
  A local definition is resolved inside its own module, so **a global shim
  cannot displace it as things stand.** This kills the naive version.
- But the call sites relocate against the **named symbol**, not against a
  section and offset: `v34module.o` alone has **792** relocations naming
  `Format__7CDbgScrPce`, and all 792 survive localisation unchanged.

Symbolic references are what makes the shim rescuable. Weaken the vendor
definitions instead of localising them (`objcopy --weaken-symbol` plus
`--keep-global-symbol`) and supply one *strong* definition of our own: ELF
resolution then binds all 792 references — and the equivalents in the other
modules — to ours, with no byte-patching anywhere. Multiple weak definitions are
legal, so the six copies stop colliding for the same reason localisation
currently stops them.

(Incidentally `mod_basic2.o` is not linked at all — `hwloop.c` replaces it — so
only six of the seven copies are ever in play.)

**Four ways to do it, roughly in order of preference:**

| approach | recovers values? | cost / risk |
|---|---|---|
| **Shim `Format` in C** — implement our own and let it win at link time, using the exponent test above | yes | Best option. Readable, unit-testable, no byte-patching. `build.sh` already localises symbols per module, so overriding is plausible. Cost is faithfully reimplementing the whole format language (`%f`, `%C`, `%d`, `%s`, …) — get one wrong and other lines silently change |
| **Patch the `%f` case** in all seven objects: test the high dword, and on the pointer form dereference and advance the cursor by 1 instead of 2 | yes | Surgical and needs no knowledge of the format language, but it is hand-written x87 inserted into a fixed-size instruction stream in seven places. `depriv.py` grows a fragile edit |
| **Patch the call sites** to push a `double` | yes, and fixes the real bug | Impractical: pushing 8 bytes where 4 were pushed changes instruction lengths, so it cannot be done in place without trampolines |
| **Post-process the trace** — flag affected lines from §9.4's list rather than touching the driver | no | Zero risk and honestly labelled, but adds only a warning. Worth doing anyway if any tooling ever parses these traces |

**The cursor desync is the part that bites hardest**, whichever route is taken:
the broken sites advance `Format`'s argument cursor by two slots where the
caller pushed one, so *every subsequent* `%f` on the same line reads past the
argument list. That is why §9.4 warns that plausible `0.0`s on an affected line
are stack leftovers rather than values. Any fix must correct the cursor, not
just the one conversion — fixing only the printed number would leave the rest of
the line quietly wrong, which is worse than leaving it obviously wrong.

### 9.9 The complete format language

Derived before writing any shim, because a shim that gets one specifier wrong
silently rewrites unrelated trace lines. Worth having on its own even if no
shim is ever built.

**Dispatch** (`Format__7CDbgScrPce`, `.text+0x3220`, 562 bytes):

```
3279: mov  (%esi,%edx,1),%al   ; the character after '%'
327c: add  $0xbd,%al           ; -= 0x43
327e: movsbl %al,%edx
3281: cmp  $0x35,%edx          ; 53
3284: ja   3421                ; UNSIGNED, so anything below 'C' lands here too
328a: jmp  *0x61c(,%edx,4)     ; table in .rodata, not .text
```

So the table has **54 entries covering `C` (0x43) to `x` (0x78)** — and only
**seven distinct targets**. The language is far smaller than 54 suggests:

| target | specifiers | argument | slots | emits |
|---|---|---|---|---|
| `0x3291` | `%c` | 1 slot, read as **signed byte** (`movsbl`) | 1 | `"%c"` |
| `0x32a0` | `%s` | 1 slot, `char *` | 1 | bounded copy, limit **400** bytes |
| `0x32b8` | `%d` | 1 slot, `int` | 1 | `"%d"` |
| `0x32c6` | `%x` | 1 slot, `unsigned` | 1 | `"%x"` |
| `0x3301` | `%e` `%f` `%g` | **8 bytes, `double`** | **2** | narrowed to `float`, then `FormatFloat(char *, float)` |
| `0x3344` | `%C` | 1 slot, `float *` | **2** (see §9.9.0) | **complex**: `(p)[0]`, `(p)[1]`, joined by `" + j "` or `" - j "` by the sign of the imaginary part |
| `0x3421` | the other 46 | none | **0** | nothing at all — no output, cursor not advanced |

Three things in that table matter more than the rest.

**`%e`, `%f` and `%g` are the same handler.** There is no exponent-vs-general
distinction; all three take a `double` and consume two slots.

**`%C` is a complex number**, printed as `a + j b`. That is what makes the bug in
§9.2 so easy to commit: a complex value *is* a `float *`, so in code full of
constellation points and equaliser taps, handing one to `%f` instead of `%C` is
a one-character slip. The two specifiers differ in argument size *and* in cursor
advance, which is why the damage runs past the conversion itself.

**An unknown specifier is silently dropped** and does *not* advance the cursor.
So a shim must reproduce the swallow, not fall back on printing the character —
otherwise every trace line containing an unhandled `%` changes.

`FormatFloat__FPcf` (`.text+0x3204`, LOCAL, 25 bytes) is the leaf that turns a
`float` into text, and it is the innocent party of §9.1: it is handed ±∞ or NaN
and faithfully reports x87's integer-indefinite result.

### 9.9.0 Correction: `%C` advances **two** slots, and has a latent bug of its own

The table above says `%C` consumes one slot. That is what it *reads*, but not
what it does to the cursor. `Format` modifies `%edi` in exactly four places:

```
324f: mov  $0x1,%edi     ; init -- slot 0 is the format string
32f0: inc  %edi          ; %c %d %s %x  -> +1
3331: add  $0x2,%edi     ; %e %f %g     -> +2
3360: inc  %edi          ; %C, before the call ...
33e4: inc  %edi          ; %C, again at the end -> +2 TOTAL
```

Both `%C` increments are on the same straight-line path — the branch at `0x3376`
(sign of the imaginary part) rejoins at `0x33a7` and falls through to `0x33e4` —
so **`%C` reads one slot and advances two**. Verified against a live call site,
which pushes exactly one:

```
15001: push %eax          ; ONE slot: the float *
15002: push $0x483c       ; "h1 = %C"
15007: push %ebx          ; this
15008: call Format
```

So `%C` is itself mis-specified in the shipped code. It is invisible only
because of how it is used: the three live format strings are `h1 = %C`,
`h2 = %C` and `h3 = %C`, each with a **single** conversion at the end of the
string, so there is nothing after it to misread. The one string that would have
exposed it — `H1= %C, H2= %C, H3= %C` — is in `.rodata` with **zero**
references. Dead data; presumably it broke and was replaced by the three
single-value strings.

**This does not overturn §9.4.** A caller that hands a `float *` to `%f` still
pushes one slot while `Format` consumes two, so everything after it on that line
is still read from the wrong place. The desync is real. What changes is the
explanation: the mismatch is not "`%C` advances one, `%f` advances two", it is
"the *caller* pushed one and `Format` consumed two", which is true of `%C` as
well and simply never observable there.

**Consequence for the fix, and a decision that must not go unrecorded.** When
the pointer form is detected at `%e`/`%f`/`%g`, the shim advances **one** slot,
not two. That is deliberately *not* what `%C` does. Advancing one consumes
exactly what the caller pushed and therefore repairs the rest of the line, which
is the entire point; mimicking `%C` would faithfully reproduce a latent bug that
only escapes notice because no live format string is shaped to reveal it. The
shim is bug-compatible with the vendor everywhere it is observable, and
deliberately not bug-compatible here, where the observable consequence is the
thing being fixed.

Likewise `%C` itself is left advancing two, exactly as shipped. Changing it
would alter no output today and would be a change made on speculation.

### 9.9.1 What a shim must therefore reproduce

Six conversions, one swallow, and two cursor rules — a much smaller surface than
"54 entries" implied, and the reason the shim now looks tractable:

- `%c` `%d` `%x` `%s` — one slot each, exactly as C would.
- `%e` `%f` `%g` — **two** slots, value narrowed to `float` before printing.
- `%C` — reads one slot, dereferences two floats, joins with `" + j "` or
  `" - j "` by the sign of the imaginary part, and advances **two** (§9.9.0).
- anything else in `C`–`x`, and anything outside it — emit nothing, consume
  nothing.

The fix itself is then a single added rule: at `%e`/`%f`/`%g`, if the 8 bytes do
not look like a float-promoted `double` (§9.8's exponent test), treat the slot as
the `%C` argument form — dereference it, print the value, and advance **one**
slot rather than two.

### 9.11 The shim was built, and it does not work. Here is why that is the answer

Implemented on branch `fix/format-floats` as `src/dbgscr_format.c`, opt-in via
`HSF_FORMAT_SHIM=1`. **Default builds do not use it.**

**What worked.** The displacement mechanism is sound and is worth keeping
whatever happens to the rest. `build.sh` weakens `Format` in the six vendor
objects and keeps it global; our strong definition then wins by ordinary ELF
resolution, verified in the linked binary:

```
ours        00000000 T Format__7CDbgScrPce
fbks_mod    00017940 W Format__7CDbgScrPce      (and five more, all W)
```

No byte-patching anywhere. Calling the vendor's own `Float2Str__FPcf` keeps
unaffected numbers byte-identical rather than merely close.

**And the fix genuinely recovers values.** Against the real trace, the repaired
lines carry sensible numbers, including the trailing arguments §9.4 warned were
junk:

```
before: Tx Power: Min --2147483648.-2147483648dBm Max --2147483648.-2147483648dBm Default 0.0dB
after:  Tx Power: Min -15.0dBm Max -10.0dBm Default -10.0dBm Offset 0.0dB
before: MSE: Low= --2147483648.-2147483648, High= ...
after:  MSE: Low= -200.0, High= 0.0, Bad= 0.0
```

`Default 0.0dB` becoming `Default -10.0dBm Offset 0.0dB` is the cursor desync
being repaired — exactly what the fix was for.

**Why it is still wrong: it segfaults.** A traced run dies (`exit 139`, core
dumped) where the same run with the vendor `Format` completes. Confirmed by
removing one line — a build identical except that it does not dereference exits
0 — so the cause is not in doubt.

The reason is §9.4 turned back on itself. On an affected line the cursor
desyncs, so **trailing `%f`s read past the end of the argument list** and get
arbitrary stack contents. Those contents are, correctly, not float-representable
doubles — so the fix classifies them as the pointer form and dereferences them.
The vendor survives precisely *because* it never dereferences: it prints
`INT_MIN` and moves on.

So the discriminator does its job perfectly and is still not enough. It
separates "a float-promoted double" from "not that", when what the fix actually
needs is "a pointer the caller pushed" versus "stack garbage past the end of the
arguments" — and **nothing in a varargs frame can tell those apart**. There is
no argument count to consult. Validating the pointer before dereferencing only
converts a crash into a guess, on the same missing information.

**This corrects §9.8.** That section says the values are recoverable, on the
grounds that the pointer is still pushed and can be dereferenced. True for a
well-formed affected site, and false for the general case, which is the one that
has to be handled: the sites where the argument list has run out are exactly the
sites the fix must touch. Recoverable *in principle*, not *safely in practice*.

**The deferral in §9.7 was right for a better reason than it gave.** The
objection recorded there was taste — a heuristic patched into vendor code,
changing what a diagnostic says. The real objection is stronger: the repair
cannot be made safe with the information available at the call, and the honestly
broken diagnostic we have is better than a dangerous one. A trace that prints
`INT_MIN` costs nothing; a trace that crashes the modem costs a measurement.

**What to keep.** The specifier table (§9.9), the two-slot correction (§9.9.0),
and the weaken-and-replace mechanism are all independently useful and all
verified. Anyone returning to this should start from the conclusion that the
*formatter* is not where this can be fixed — the argument count is missing at
the call site, so only the call sites themselves can supply it.

### 9.10 What this looked like in 2000 — inferred

On the hardware this shipped for, the same call sites read the same pointer
pairs, but the pointers were Linux 2.2 kernel addresses. A high dword of
`0xc1234abc` gives an exponent field of `0x412`, i.e. 2^19 — a *finite* number,
around −6×10^5. The crossover into ±∞ is at a high dword of about `0xc7e80000`,
which the 2.2 direct map (`0xc0…`–`0xc7…`, exponents `0x400`–`0x47f`, 2^1 to
2^128) does not reach.

So the original trace printed the same nonsense, but as plausible-looking finite
numbers rather than INT_MIN. Running the driver in 3 GB of user address space is
what made a twenty-five-year-old formatting bug visible.

Confidence: **inferred** from the address arithmetic, not observed — we have no
2.2 machine to check against.

---

## 10. Summary of the recipe

| goal | action | `build.sh` change |
|---|---|---|
| get trace at all | already works — set `HSF_SCR=<abs path with XXXX>` and read the file under `build/root/` | none |
| capture start-up and the node inventory | call the exported `LinuxScrWakeup()` after `hsf_init_dbgscr_mod()`, then let `hsf_run_task_queues()` run | none |
| trace to stderr instead of a file | harness supplies `LinuxScrSetEntryPointCallback` + no-op `LinuxScrWakeup`/`LinuxScrSleep` | drop `dbgscr_mod` from `MODULES`, or localise its `LinuxScrSetEntryPointCallback` |
| filter by category | not possible in the driver; filter the text afterwards on the `ALL/...` node path | n/a |
| read a float out of the trace | check the line against §9.4 first — if it contains `-2147483648`, **every** number on it is junk, including the `0.0`s | n/a |
| re-test the FPU stubs | `HSF_FPU_STUB=save ./build.sh` (also `ret`, `fninit`; default `emms`), then diff the SCR files — see §9.6 | none |

### 9.12 The narrowed shim: what it recovers, and what it rests on

`HSF_FORMAT_SHIM=1`, still opt-in; default builds use the vendor `Format`.

**The single-conversion restriction alone is NOT sufficient.** The premise was
that restricting the fix to format strings with exactly one `%e`/`%f`/`%g` (and
no `%C`) made the dereference safe *by construction*, because the cursor
over-advance would then land at the end of the argument list with nothing after
it to misread. That reasoning is sound as far as it goes, and it is not enough:
**a traced run still segfaulted inside `Format`.**

The gap is that a single-conversion string does not guarantee the slot holds a
pointer. A caller can legitimately pass a value that is genuinely non-finite, or
push something that is neither a `double` nor a `float *`; the discriminator
correctly says "not a float-promoted double" and the code then dereferences four
bytes that were never an address.

So the shim also carries a **pointer plausibility check** — in range, aligned —
and falls back to the vendor's `INT_MIN` when it fails. That is a heuristic, and
it is the honest weak point of this version. Measured on one traced call, it
fires on **7 lines**, i.e. seven places where the restriction alone would have
dereferenced a non-pointer.

**What it recovers.** INT_MIN lines fall from **75 to 14** on the same
conditions. Of the 14 remaining, 7 are multi-float strings deliberately left
alone (3 with two conversions, 4 with three) and 7 are plausibility rejects.

**The values are real, and this is the strong evidence.** They track ground
truth dialled into the channel model:

| condition | RxLevel reported | SNR reported |
|---|---|---|
| clean | −12.20 dBm | 58.2 dB |
| `CHAN_ATTEN_DB=12` | **−24.21 dBm** (−12.00 exactly) | 58.4 dB |
| `CHAN_SNR=24` | −12.19 dBm | **22.19 dB** |

Attenuation moves the reported receive level by precisely the dB dialled in, and
dialled-in noise moves the reported SNR. Plausible garbage does not do that. The
echo-canceller figures corroborate it from the other side: `Near End Echo Power`
and `Far End Echo Power` both read −200.0 dBm, which is correct — the modelled
channel has no echo at all (§9 of channel-results.md, and task #39).

**The before/after diff cannot give a clean answer, and the reason is
structural.** Both modem processes write to the *same* trace file, interleaved,
so content varies run to run independent of anything we change. A control of
vendor against vendor on identical conditions differs by **13-14 distinct line
shapes**; vendor against shim differs by 34 in one direction and 1 in the other.
The gap is suggestive but it is not a clean "changed and should not have" count,
and it would be dishonest to present it as one. Getting that number properly
needs one trace file per modem process, which is a change to the trace plumbing
rather than to this shim.

**Honest recommendation: do not merge yet.** It is materially better than the
unrestricted version — no crash, 61 of 75 lines recovered, values validated
against ground truth — but it is not the "safe by construction" fix the plan
assumed. It rests on a pointer-range heuristic that fires seven times per call,
and the verification that would settle it is blocked behind per-process trace
files. Both are tractable; neither is done.

### 9.13 Verified properly: 27 templates recovered, none broken

The earlier attempt could not report the counts honestly, and the reason was
real: both modem processes wrote to the same trace file interleaved, and two
runs of identical code differ by ~92 lines in 1013 from varying tone-detector
counts, pointer-derived node names, and measured values. The signal was an order
of magnitude below the noise.

Both are now fixed. `HSF_SCR` names one file per process (the role goes in the
name), and `tools/tracediff.py` compares by **line template** — numbers and
instance ids collapsed — rather than line by line. That is invariant to what
varies and isolates the two questions that matter.

The control comes first, because without it the comparison means nothing:

| comparison | recovered | newly broken | template diffs |
|---|---|---|---|
| **vendor vs vendor**, identical conditions | 0 | 0 | 0 |
| **vendor vs shim** | **27** | **0** | 23 / 4 |

A zero floor on the control is what makes the shim column readable. Of the
residual template differences, the 4 on the shim side are *recoveries* whose
values render in engineering notation (`2.251136e6`, `127.885009e-6`) and so
form a different shape; the 23 on the vendor side are mostly tone-detector
instances, which vary between runs.

Two independent checks that the recovered numbers are real, not plausible
garbage. They track ground truth dialled into the channel model — `CHAN_ATTEN_DB=12`
moves `RxLevel` from −12.204742 to −24.206710, a shift of 12.002 dB. And
`Near/Far End Echo Power` reads −200.0 dBm on a modelled channel with no echo,
which is correct.

### 9.14 Pointer validity is now a test, not a guess

The safety argument for this shim was wrong twice, and it is worth being plain
about both.

First, the unrestricted version: trailing `%f` conversions after a cursor
desync read past the end of the argument list, and dereferencing that is a
crash. Restricting to single-float format strings removes it — with no later
conversion, nothing reads past.

Second, and less obvious: **a single conversion does not mean the slot holds a
pointer.** A caller can pass a genuinely non-finite value; the discriminator
correctly says "not a float-promoted double", and dereferencing four bytes that
were never an address crashes just the same. That is what a range-and-alignment
guess was papering over.

It does not need to be a guess. `msync()` on the containing page returns ENOMEM
for an unmapped address and succeeds otherwise, so the kernel answers the
question directly — no signal handler, no `longjmp`, no faulting to find out.
Results are cached by page, since this runs thousands of times per call.

**Residual risk, stated rather than buried:** a readable page proves the address
is safe to dereference, not that it was a pointer the caller pushed. Garbage
that happens to point at mapped memory yields a wrong number rather than a
crash. For an opt-in diagnostic that is an acceptable trade; for anything
load-bearing it would not be.
