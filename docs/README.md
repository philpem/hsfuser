# hsfuser — reverse-engineering notes

Findings from getting the year-2000 Conexant HSF softmodem driver
(`PCI_56K_V2`, an Olitec-OEM build for Linux 2.2.14) to run in userspace with a
synthetic hardware backend, to the point where two instances train against each
other and report `CONNECT 115200`.

Interoperability work on long-obsolete hardware: recreating a hardware backend
so an orphaned driver can run without its original silicon.

---

## Read these in this order

| document | covers |
|---|---|
| **[kernel-emulation.md](kernel-emulation.md)** | Linking 2.2 kernel modules into a userspace binary: symbol privacy, privileged instructions, `current`-from-`esp`, DMA alignment, synthetic `struct file`. Start here — it is what makes everything else possible. |
| **[sample-pump-contract.md](sample-pump-contract.md)** | `HW_Init`'s 13 arguments, `MEM_BUFFER_PAIR`, the four rings, the samples-handler contract, format and rate. The core of the hardware interface. |
| **[daa-interface.md](daa-interface.md)** | `DAA_RELAY_CODE`, hook control, and the `ModemMonitor`/`ModemControl`/`ModemConfigure` code switches. |
| **[ring-detection.md](ring-detection.md)** | How an incoming call is signalled, and the timing window a backend must satisfy. Was the final blocker. |
| **[session-start.md](session-start.md)** | What gates a modem session, the ATD/ATA path, and why `ATX` cannot disable dial-tone detection. |
| **[comctrl-interface.md](comctrl-interface.md)** | The DTE (AT command / data) API and its 2010 equivalent. |
| **[nvm-format.md](nvm-format.md)** | The `inf2bin` config container: header, index table, all 18 codes, and authoring hazards. |

---

## The one-page summary

**Architecture.** Eleven kernel objects. `mod_session_ctrl` exports
`ComCtrlGetInterface` (the DTE side); `mod_dev_mgr` + `mod_octopus` are the
framework; `v34module`/`v90_mod`/`fsks_mod`/`fbks_mod`/`tones_mod` are the
datapump; `mod_basic2` is the hardware backend and `myserial` the TTY driver.
**We replace the last two** — `src/hwloop.c` provides `GetBasic2Funcs`, and the
harness drives ComCtrl directly.

**Hardware interface.** `GetBasic2Funcs()` returns a 24-entry vtable of `HW_*`
functions. Four free-running circular rings of 1024 × int16 (Rx Line, Tx Line,
Rx Voice, Tx Voice), **allocated by the caller**, with the engine interrupted
every 128 samples. 16 kHz, S16_LE, mono ⇒ 8.000 ms per tick.

**Call flow that works today.**

```
ATD -> off-hook (relay 3) -> exchange presents 350+440 Hz dial tone
    -> dial tone cut on first digit -> DTMF dialled
    -> exchange rings the far end at ~42 Hz, quantum 1
    -> far end reports RING, auto-answers (ATS0=1), goes off-hook
    -> both ends cross-connected -> handshake -> CONNECT 115200
```

**The line model is not decoration.** `DialerDialString` arms a dial-tone
timeout unconditionally and `ATX` cannot disable it (X only gates which result
codes are *displayed*), so a modem going off-hook into digital silence always
hangs up with `NO DIALTONE`. Dial tone has to be *provided*.

---

## Things that turned out to be false

Recorded because each cost real time, and because a reader is otherwise likely
to re-derive them.

- **`HW_HookInterrupt` / `HW_EnableInterrupts` are never called.** True, and
  *expected*: they are reached from inside `CBasic2Hardware` via its own C++
  vtable, from `CHardware::Init` and `HWActivate`. Not a symptom of anything.
- **`ATX3` gives blind dialling.** It does not. In this build X is a monotonic
  threshold controlling result-code display only.
- **The engine allocates nothing; `HW_Init` must allocate the rings.** Backwards.
  `OsMemDMAAllocate` fills each pair's `+0`/`+4` through pointer arguments, so
  the caller allocates and the backend must *adopt*. (It only started doing so
  once `kmalloc` alignment was fixed — before that it failed silently and the
  wrong model appeared to work.)
- **The ring quantum is a flag, or a sample count.** Neither: it is one ring
  cycle, and the *notification rate* matters as much as the value. See
  §5 of `ring-detection.md`.
- **Missing `emms` was turning the datapump's float maths to NaN.** Plausible,
  and wrong — fixing it changed nothing. The fix is retained as more faithful,
  not as a bug fix.
- **The vtable entries use `COM_STATUS` where 0 means success.** Flipping all of
  them changed nothing; reverted rather than left as an unevidenced change.
  Only `HW_Init`'s success value (1) is actually proven.

---

## Status and open items

Working: module load, AT command prompt, NVM config, dialling, ring detection,
auto-answer, training to `CONNECT 115200` between two instances.

Open:

- **Data has not been verified over the trained link.** `CONNECT` proves the
  handshake completed, not that bytes flow.
- `pure virtual method called` is logged repeatedly during the answer path. It
  does not prevent training, but something's vtable slot is unimplemented.
- The driver's own SCR trace is switched on and writes a header, but no module
  emits entries; enabling categories probably runs through
  `DebugMgrGetInterface` / `SetDebugMgrGlobals`.
- Everything so far is on the 2000 driver. The 2010 `hsfmodem` build has the
  same architecture behind an obfuscated 29/30-entry vtable — see the analysis
  in the parent directory for the mapping between them.

---

## Reproducing

```sh
./build.sh
perl tools/mknvm.pl ../PCI_56K_V2/lin_hsf.inf ../PCI_56K_V2/inf2bin \
     build/root/root/test.dat
./build/hsfuser        # single modem, AT prompt
./build/hsfuser pair   # two modems, full call
```

Useful environment variables: `HSF_TRACE=1` (backend tracing),
`HSF_SCR=<path>` (driver SCR trace), `HSF_ROUNDS=<n>` (training rounds),
`HSF_RINGQ=<n>` (ring quantum override), `HSFUSER_ROOT=<dir>` (file sandbox).

Requires a 32-bit toolchain. The driver objects themselves are not in this
repository; point `DRV` at your own copy.
