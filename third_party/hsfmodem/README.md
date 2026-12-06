# Linuxant HSF engine objects

Both objects are 32-bit x86. The Makefile selects an object and its matching
symbol prefix together.

| Driver | Object | ABI symbol prefix |
| --- | --- | --- |
| 7.80.02.06 OEM (default) | `hsfengine-i386-oem.O` | `cnxthsf_7800206oem_` |
| 7.80.02.05 Full (historical) | `hsfengine-i386.O` | `cnxthsf_7800205full_` |

The OEM object's SHA-256 matches `modules/imported/hsfengine-i386.O` in
Linuxant's `hsfmodem-7.80.02.06oem.tar.gz`. Linuxant published OEM for use
without a licence key. Select the older Full build by version to reproduce
historical results within its unregistered 14.4 kbit/s limit.
[Linuxant's driver introduction](https://linuxant.com/drivers/).

```text
6d570356f37e62153374f2f50b5d3a3e4b1246285199cbba2aa7d631a5f894fc  hsfengine-i386-oem.O
bfc77118f2fcd8349b83ad2174d1fc3be660a87526d7e3c744e436cc1404e9b8  hsfengine-i386.O
```

The unchanged GPL-visible `include/comtypes.h` and `include/comctrl_ex.h`
headers supply the ComCtrl types, result codes, event handler layout, and
port configuration layout.
