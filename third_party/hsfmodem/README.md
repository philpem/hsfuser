# Newer HSF engine blob

`hsfengine-i386.O` is copied from the `hsfmodem-7.80.02.06x86_64oem`
distribution shipped beside the source tree.  The SHA-256 of the copied
object is:

```
bfc77118f2fcd8349b83ad2174d1fc3be660a87526d7e3c744e436cc1404e9b8
```

The build must use this local copy.  The GPL-visible files in the original
`hsfmodem` tree are API and behaviour references only; they are not runtime
dependencies of `hsfuser`.

The copied `include/comtypes.h` and `include/comctrl_ex.h` are unchanged GPL
API headers from that tree.  The adapter includes them for the ComCtrl enums,
status values, event-handler layout, and port configuration layout.
