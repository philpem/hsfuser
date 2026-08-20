# hsfuser — reverse-engineering notes

Findings from getting the year-2000 Conexant HSF softmodem driver
(`PCI_56K_V2`, an Olitec-OEM build for Linux 2.2.14, carried in
`third_party/olitec/` and unpacked by `make legacy` on first use) to run in userspace with a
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
| **[channel-results.md](channel-results.md)** | Measured rates over modelled channels: the 8 kHz path, G.711, noise, and a realistic ATA response. Start here for what the modem actually achieves. |
| **[nvm-format.md](nvm-format.md)** | The `inf2bin` config container: header, index table, all 18 codes, and authoring hazards. |
| **[debug-trace.md](debug-trace.md)** | The driver's own SCR trace: how to switch it on, why there are no categories to enable, and why every float on an affected line is junk (§9). |
| **[pure-virtual.md](pure-virtual.md)** | The V.32 singleton use-after-free that two in-process instances triggered. |
| **[timing-investigation.md](timing-investigation.md)** | The newer-blob timer contract, timing fixes tried, and the remaining diagnosis. |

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
- **The SCR trace produces no entries.** It produces ~1730 lines. The file is
  not where `HSF_SCR` says (`filp_open` sandboxes it) and the name must contain
  `XXXX` or `O_TRUNC` empties it on every open.
- **`pure virtual method called` means a gap in our backend.** No — it is a
  use-after-free in the original `fbks_mod.o`, dormant on one-card hardware.
- **Missing `emms` was turning the datapump's float maths to NaN.** Plausible,
  and wrong — fixing it changed nothing. The fix is retained as more faithful,
  not as a bug fix. Re-tested properly since: `HSF_FPU_STUB` now builds the
  `OSFloatPrefix`/`OSFloatSuffix` replacement four ways, including a faithful
  `fnsave`/`frstor` pair (neither instruction is privileged, so the original is
  reproducible exactly), and all four produce byte-identical SCR traces.
- **The trace's `-2147483648` floats mean the DSP is producing NaN or ±∞.**
  No. The non-finite values are real, but nothing the DSP computed ever reaches
  the formatter: `CDbgScr::Format`'s `%f` consumes an 8-byte `double` and a
  minority of the driver's own call sites push a 4-byte `float *`, so those
  conversions read two consecutive *pointers* as one IEEE double — an arena
  pointer pair overflows to −∞, a stack pointer pair is a NaN. A vendor bug,
  visible here only because 3 GB of user address space puts the pointers where
  the exponent field saturates. `debug-trace.md` §9; the practical consequence
  is that on an affected line **every** number is junk, including the `0.0`s.
- **The vtable entries use `COM_STATUS` where 0 means success.** Flipping all of
  them changed nothing; reverted rather than left as an unevidenced change.
  Only `HW_Init`'s success value (1) is actually proven.

---

## Status and open items

Working: module load, AT command prompt, NVM config, dialling, ring detection,
auto-answer, training to `CONNECT 115200` between two instances.

Also working: data verified byte-for-byte in both directions; ~29 kbps measured
with incompressible payload (a real V.34 rate) and ~84 kbps with compressible,
confirming V.42bis is active; each modem exposed on a PTY so ordinary serial
software can drive it; and the driver's own SCR trace producing ~1730 lines per
call.

Open:

- **One modem per process.** The driver objects carry module-global state and
  were written for one card per address space. We found and patched one
  aliasing hazard (the V.32 singleton, see `pure-virtual.md`) but there is no
  reason to think it is the only one — just the one that produced a visible
  symptom. Two processes over a socket removes the class, and is the topology
  the SIP work needs anyway.
- **Long-run stability unmeasured.** An 8 KB transfer is not minutes of traffic
  with retrain counting.
- Everything so far is on the 2000 driver. The 2010 `hsfmodem` build has the
  same architecture behind an obfuscated 29/30-entry vtable — see the analysis
  in the parent directory for the mapping between them.

---

## Reproducing

```sh
make legacy
perl tools/mknvm.pl ../PCI_56K_V2/lin_hsf.inf ../PCI_56K_V2/inf2bin \
     build/root/root/test.dat
./build/hsfuser        # single modem, AT prompt
./build/hsfuser pair   # two modems, full call
```

Useful environment variables: `HSF_TRACE=1` (backend tracing),
`HSF_SCR=<path>` (driver SCR trace), `HSF_ROUNDS=<n>` (training rounds),
`HSF_RINGQ=<n>` (ring quantum override), `HSFUSER_ROOT=<dir>` (file sandbox).

One build-time variable: `HSF_FPU_STUB=emms|ret|fninit|save` picks what
`depriv.py` puts in place of `OSFloatPrefix`/`OSFloatSuffix` (default `emms`;
`save` is a faithful `fnsave`/`frstor` pair). It exists so that "the FPU stubs
are not the cause of *X*" stays a test rather than a memory — `debug-trace.md`
§9.6. The choice is printed on every build.

Requires a 32-bit toolchain. The driver objects themselves are not in this
repository; point `DRV` at your own copy.
- [pjsip-backend.md](pjsip-backend.md) — using d-modem's PJSUA client as the
  SIP/RTP front end: the socket_frame bridge, the SIP_INFO control protocol,
  and the live bench's dial allow-list.
- [bench-matrix.md](bench-matrix.md) — the live Asterisk bench: what is on it,
  what each call path actually tests, and the safety position now that
  d-modem's dial allow-list is being removed.

Open, deferred: the SCR trace prints floats as `-2147483648` on some lines —
root-caused to a vendor bug in `CDbgScr::Format` and fully documented in
[debug-trace.md](debug-trace.md) §9. Cosmetic, but the values *are* recoverable
if we choose to fix it; §9.8 lays out the four ways and their trade-offs.
- [running-tests.md](running-tests.md) — how to build, run the self-tests,
  take measurements over the modelled channel, place live SIP calls, and drive
  the bench's hardware modems. Start here.
