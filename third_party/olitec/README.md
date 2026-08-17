# The Olitec HSF driver

`HSF_V1.01.02_K2.2.14-5.0.tar` is the vendor driver this entire project is
built on: an **Olitec-OEM build of the Conexant HSF (SoftK56) softmodem for
Linux 2.2.14**, dated to around 2000. It unpacks to `PCI_56K_V2/`, which
`build.sh` does automatically on the first build.

`oliv92.exe` is Olitec's Windows V.92 driver for the same family, kept
alongside as a cross-reference. It is a WinZip self-extracting archive and is
not used by the build.

## Why these are checked in rather than downloaded

The build previously read the objects from a `PCI_56K_V2` directory sitting
*beside* the repository, so a fresh clone could not build at all — the single
dependency the whole project rests on lived outside it, undeclared.

At 792 KB this is small enough to carry, and a twenty-five-year-old driver for
a discontinued chipset from a manufacturer that no longer exists is not
something to assume stays downloadable. The archive is the tracked artefact;
the unpacked `PCI_56K_V2/` is generated and `.gitignore`d.

Verified byte-identical to the tree the project was developed against before
the switch (`diff -r`), so nothing about the build changed with it.

## What is in it

| file | what it is |
|---|---|
| `*.o` | the driver modules — linked by `build.sh` after `tools/depriv.py` patches them |
| `lin_hsf.inf` | country and OEM parameter file, input to the NVM blob |
| `inf2bin` | vendor tool that compiles the `.inf` into the NVM container |
| `hsf_linstall.pl`, `ins_all` | the original installer scripts, unused |

`mod_basic2.o` (PCI hardware) and `myserial.o` (2.2 TTY) are present but **not
linked** — `src/hwloop.c` and the ComCtrl/PTY layer replace them.

## Overriding

`DRV=/path/to/PCI_56K_V2 ./build.sh` still works and skips the unpack, so a
tree with the objects already extracted elsewhere is unaffected.

## Licensing

Proprietary vendor code, redistributed by Olitec with their modems. Retained
here for interoperability research and reverse-engineering documentation. It is
not ours to relicense, and nothing in this repository claims otherwise.
