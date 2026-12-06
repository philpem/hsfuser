# hsfuser

Running the Conexant HSF softmodem datapump in userspace, without its silicon —
two instances training against each other over a modelled telephone channel, and
over SIP/RTP.

## Status

**Two instances train at V.34 33600 and pass verified data**, one modem per
process, over an 8 kHz G.711 channel:

```
+MCR: V34
+MRR: 33600, 33600
+ER: LAPM
+DR: V.42B
CONNECT 33600
```

The full call flow runs with no Conexant hardware present: `ATD` → dial tone →
DTMF → ring → auto-answer → V.34 training → data, byte-verified both directions.

The SIP/RTP endpoint (`hsfsip`, on pjproject) has transferred verified V.34
data over G.711 A-law calls to a physical USRobotics Courier.

See [docs/README.md](docs/README.md) for the reverse-engineering notes and
[docs/channel-results.md](docs/channel-results.md) for what the modem does when
the channel is made bad.

## Build

```sh
git clone --recursive git@github.com:philpem/hsfuser.git
cd hsfuser
make                    # build both legacy and newer wrappers
make check              # build both, then run the portable self-tests
make test-newer         # build and run the newer two-process call test
make test-newer NEWER_RUNNER=gdb  # run it under GDB
python3 tools/exchangetest.py
```

Needs a 32-bit toolchain (`gcc-multilib` on Debian/Ubuntu) — the vendor objects
are x86-32. `make legacy` unpacks the vendor driver from `third_party/olitec/`
on first use; `DRV=/path/to/PCI_56K_V2 make legacy` overrides it.

The Makefile writes `build/hsfuser-legacy` and `build/hsfuser-newer`, so the
two blob generations can be built together. `LEGACY_BIN=...` and
`NEWER_BIN=...` override the output paths. `build-newer.sh` and `test-newer.sh`
remain compatibility wrappers around the corresponding Makefile targets.

### Newer `hsfmodem` engine

The newer wrapper uses Linuxant's 7.80.02.06 OEM i386 engine. It
requires no licence key. The object and its checksum are documented in
[`third_party/hsfmodem/`](third_party/hsfmodem/README.md).

```sh
make newer
build/hsfuser-newer newer-exchange
```

The 7.80.02.05 Full edition is available in Git history for reproducing older
measurements. In a separate checkout at `5090c9b`, build it with
`make newer NEWER_ENGINE=7.80.02.05`. The adapter has no licence-key loader,
so that revision can exercise the Full engine only in its unregistered mode.

`src/newer_services.c` follows the GPL-visible OS/NVM contracts in the
`hsfmodem` tree, and `src/hwloop.c` supplies the newer PCI hardware-table
shape. The adapter vendors the unchanged GPL `comtypes.h` and `comctrl_ex.h`
headers used for the API constants and structures. Because the newer blob has
process-global state, `newer-exchange` forks one `newer-modem` child per
endpoint and relays raw PCM plus line control over the same IPC shape as the
original exchange. The integration test places a call, reaches CONNECT at
both ends, and sends a payload through it.

The `newer-standalone AUDIO_FD CONTROL_FD ROLE DTE_FD` entry point runs one
engine for an external bench. It inherits three stream sockets. The audio
socket carries the 324-byte D-modem frames documented in `src/dmframe.h`.
Line control uses newline-terminated commands and events from `src/link.h`.
The data terminal equipment (DTE) socket carries AT commands, results, and
payload bytes. The bench sends the AT commands and controls call setup.
The wrapper clocks the audio at 8 ms per engine block. Set
`HSF_UNPACED=1 HSF_TIMER_CLOCK=sample` for a local peer that replies to each
audio frame. Use paced audio for real-time endpoints such as `hsfsip`.

For the SIP endpoint (64-bit, needs the submodule):

```sh
git submodule update --init      # if you did not clone --recursive
./build-sip.sh
./build/hsfsip --selfcheck       # asserts the media config is modem-safe
```

### Receive echo on a buffered V.34 test line

On the same-host SIP bench, set `HSF_RX_ECHO_CANCEL=1` in the originating
`newer-standalone` process and `HSFSIP_ASRC=0` in `hsfsip`. Use this
combination for links with a stable echo delay and matched local media
clocks. The asynchronous sample-rate converter (ASRC) is useful with
independent clocks, where disabling it can eventually overrun or underrun
the transmit queue.

The test route runs from HSF over SIP to a Cisco VG204 analogue telephone
adapter and then over a two-wire line to the physical modem. A telephone
hybrid converts between separate transmit and receive paths and the
shared two-wire line. Leakage at that boundary can return part of the
transmit signal as echo. The HSF capture measures the entire return path,
including media buffering and sample rate conversion. The physical
reflection point remains unverified.

The filter learns a delayed copy of the modem's transmit signal during
V.34 Phase 3, while the far end is quiet. It can acquire one echo with an
approximate delay of 20–320 ms. It freezes the filter when the peer starts
transmitting and logs the measured delay once it has a fit. With this
option enabled, the receive channel in `HSF_WAV_DIR` contains the filtered
samples delivered to the datapump. The option is off by default so a
channel-model or interoperability test can measure the datapump's own
echo handling.

## How it works

The 2.2 kernel gave each module a private symbol namespace, exporting only what
its `__ksymtab` listed. `v34module` and `v90_mod` share hundreds of identical
C++ symbols, so linking them naively collides. The `legacy` target in the
Makefile reproduces that privacy with `objcopy --localize-symbols`, keeping
global only each module's `__ksymtab_*` exports and its renamed init entry
points — with one exception:
symbols in `.gnu.linkonce.*` stay global, because GCC 2.x emits C++ template
instantiations and vtables there, and localising them makes the linker discard
the section while references to it remain.

`tools/depriv.py` neutralises privileged instructions the objects execute as
kernel code (`cli`/`sti`, CR0 manipulation, `current`-from-`esp`).
`src/kstubs.c` supplies userspace stand-ins for the Linux 2.2 symbols they
import, with time derived from the sample clock rather than the wall clock so
measurements are reproducible under load. Real time is then only the pace: with
`HSF_UNPACED=1` a `modem ... dmframe` child stops sleeping to its 8 ms deadline
and instead waits each block for the peer's replies to the frames of earlier
blocks, so a peer that answers frame for frame (slmodemd, or `hsf_bench.py
--unpaced` in the libv90modem test bench) runs the call faster than real time
with the same round trip as a paced run. `src/hwloop.c` replaces the PCI
hardware module with the same 24-entry `HW_*` vtable backed by memory, and the
2.2 TTY driver is replaced by driving ComCtrl onto a PTY.

## Layout

```
Makefile              both builds, module privatisation, linking, self-tests
build-sip.sh          64-bit SIP endpoint (pjproject submodule)
src/kstubs.c          Linux 2.2 kernel symbol stubs
src/hwloop.c          synthetic hardware backend
src/exchange.c        two modem processes + the channel between them
src/sipmode.c         drives a SIP front end over socket_frame
src/hsfsip.c          our own SIP/RTP endpoint on pjproject
src/{impair,linemodel,drift,g711,resample}.c    the channel model
src/probe.c           characterise a real line from known signals
tools/                self-tests, sweep harness, helper scripts
third_party/olitec/   the vendor driver archive, unpacked at build time
third_party/hsfmodem/ the newer GPL headers and copied binary blob
docs/                 reverse-engineering notes and measurements
```

## Provenance and licence

The vendor driver is `HSF_V1.01.02_K2.2.14-5.0.tar` — an Olitec-OEM build of the
Conexant HSF (SoftK56) softmodem for Linux 2.2.14, from around 2000. It **is**
included, in `third_party/olitec/`, because a fresh clone could not otherwise
build and a twenty-five-year-old driver for a discontinued chipset is not
something to assume stays downloadable. That code is proprietary, was
redistributed by Olitec with their modems, and is retained here for
interoperability research and reverse-engineering documentation. It is not ours
to relicense and nothing here claims otherwise. See
[third_party/olitec/README.md](third_party/olitec/README.md).

Everything outside `third_party/` is our own work.

This is interoperability work on long-obsolete hardware: recreating a hardware
backend so an orphaned driver can run without its original silicon, and
measuring what it takes to carry V.34 over a packet network.
