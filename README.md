# hsfuser

Running the Conexant HSF softmodem datapump in userspace, with the goal of two
instances training against each other over a synthetic audio link — and
eventually over G.711A SIP/RTP.

## Status

**Two instances train against each other and report `CONNECT 115200`.**

```
modem 0: CONNECT 115200
modem 1: RING / CONNECT 115200
```

Full call flow, in userspace, with no Conexant hardware present: ATD ->
dial tone -> DTMF -> ring -> auto-answer -> handshake -> trained carrier.
Data has not yet been verified over the link; `CONNECT` proves the handshake
completed, not that bytes flow.

See [docs/README.md](docs/README.md) for the reverse-engineering notes.

### How it got there

All eleven kernel objects from the year-2000 `PCI_56K_V2` driver (an Olitec-OEM
Conexant HSF build for Linux 2.2.14) link into a 32-bit userspace binary and
their module-init entry points run to completion:

```
dbgscr_mod  fsks_mod  tones_mod  v34module  v90_mod  fbks_mod
mod_octopus  mod_basic2  mod_dev_mgr  mod_session_ctrl
```

All the inter-module interface factories return valid vtables, including
`ComCtrlGetInterface()` — the DTE (AT command / data) entry point.

`mod_basic2` (the PCI hardware module) is replaced by `src/hwloop.c`, which
provides the same 24-entry `HW_*` vtable backed by memory and a software tick.
`myserial` (the 2.2 TTY driver) is replaced by driving ComCtrl directly.

## How it works

The 2.2 kernel gave each module a private symbol namespace, exporting only what
its `__ksymtab` listed. `v34module` and `v90_mod` share hundreds of identical
C++ symbols, so linking them together naively collides. `build.sh` reproduces
the original privacy with `objcopy --localize-symbols`, keeping global only:

- each module's `__ksymtab_*` exports
- `init_module`/`cleanup_module`, renamed per-module

with one important exception: symbols in `.gnu.linkonce.*` sections stay global.
GCC 2.x emits C++ template instantiations and vtables there for cross-object
deduplication; localising them makes the linker discard the section while
references to it remain.

`src/kstubs.c` supplies userspace stand-ins for the ~58 Linux 2.2 symbols the
objects import.

## Build and run

```sh
./build.sh
./build/hsfuser 10      # 10 = number of modules to init (omit myserial)
```

Requires a 32-bit toolchain (`gcc-multilib` on Debian/Ubuntu).

## Layout

```
build.sh            module privatisation + link
src/kstubs.c        Linux 2.2 kernel symbol stubs
src/main.c          harness: module init + interface probe
docs/               reverse-engineering notes
```

## Provenance and licence

The driver objects themselves are **not** in this repository. They come from
`HSF_V1.01.02_K2.2.14-5.0.tar` (Conexant/Olitec, 2000). Point `DRV` at your own
copy.

This is interoperability work on long-obsolete hardware: recreating a hardware
backend so an orphaned driver can run without its original silicon.
