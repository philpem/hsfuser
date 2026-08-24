# Generated reference tables

Derived data, regenerable from the GPL reference source and the blobs.

- `cfgmgr-codes.txt` — every `CFGMGR_CODE` enum value with its numeric code.
  Regenerate by compiling a probe against
  `../hsfmodem/modules/imported/include/configcodes.h`; do **not** hand-parse
  the header, several hundred entries sit inside `#ifdef` blocks and a regex
  pass silently under-counts (it gave 232 of 249 and shifted every value).
- `cfgmgr-codes-requested-newer.txt` — the codes the newer engine actually
  requests through `NVM_Read`, with the buffer size it asks for, captured with
  `HSF_TRACE=1 ./build/hsfuser-newer newer-exchange`.

TODO: fold these into a full ABI document covering the 24- and 41-slot hardware
vtables, the `osuniqredef.h` symbol prefixes, the DiagMgr interface and the
NVM/CFGMGR configuration surface.
