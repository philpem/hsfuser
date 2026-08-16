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
`build.sh`'s `--localize-symbols`. Nine of the eleven objects have a `CDbgScr`;
`mod_octopus` and `mod_session_ctrl` do not.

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

## 9. Summary of the recipe

| goal | action | `build.sh` change |
|---|---|---|
| get trace at all | already works — set `HSF_SCR=<abs path with XXXX>` and read the file under `build/root/` | none |
| capture start-up and the node inventory | call the exported `LinuxScrWakeup()` after `hsf_init_dbgscr_mod()`, then let `hsf_run_task_queues()` run | none |
| trace to stderr instead of a file | harness supplies `LinuxScrSetEntryPointCallback` + no-op `LinuxScrWakeup`/`LinuxScrSleep` | drop `dbgscr_mod` from `MODULES`, or localise its `LinuxScrSetEntryPointCallback` |
| filter by category | not possible in the driver; filter the text afterwards on the `ALL/...` node path | n/a |
