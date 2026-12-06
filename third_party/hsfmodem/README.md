# Linuxant HSF engine object

The Makefile links the 32-bit x86 object `hsfengine-i386-oem.O`, with
symbol prefix `cnxthsf_7800206oem_`. Its SHA-256 matches
`modules/imported/hsfengine-i386.O` in Linuxant's
`hsfmodem-7.80.02.06oem.tar.gz`. Linuxant published OEM for use without a
licence key.
[Linuxant's driver introduction](https://linuxant.com/drivers/).

```text
6d570356f37e62153374f2f50b5d3a3e4b1246285199cbba2aa7d631a5f894fc  hsfengine-i386-oem.O
```

The unchanged GPL-visible `include/comtypes.h` and `include/comctrl_ex.h`
headers supply the ComCtrl types, result codes, event handler layout, and
port configuration layout.
