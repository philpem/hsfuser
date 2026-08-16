# The ComCtrl (DTE) interface in the 2000 driver

`ComCtrlGetInterface()` (exported by `mod_session_ctrl.o`) returns a pointer to a
static table at `.data+0x540`. Resolving the section-relative relocations against
the module's symbol table gives fully named entries:

| slot | function | modern equivalent (`comctrl_ex.h`) |
|---|---|---|
| 0 | `ComCtrlGetInterfaceVersion` | `ComCtrl_GetInterfaceVersion` |
| 1 | `ComCtrlCreate` | `ComCtrl_Create` |
| 2 | `ComCtrlDestroy` | `ComCtrl_Destroy` |
| 3 | `ComCtrlInit` | `ComCtrl_Open` |
| 4 | `ComCtrlClose` | `ComCtrl_Close` |
| 5 | `ComCtrlConfigure` | `ComCtrl_Configure` |
| 6 | `ComCtrlMonitor` | `ComCtrl_Monitor` |
| 7 | `ComCtrlControl` | `ComCtrl_Control` |
| 8 | `ComCtrlRead` | `ComCtrl_Read` |
| 9 | `ComCtrlWrite` | `ComCtrl_Write` |

A second table follows at slots 16–23 for the session manager:

`SessionMgrGetInterfaceVersion`, `SessionMgrCreate`, `SessionMgrDestroy`,
`SessionMgrOpen`, `SessionMgrClose`, `SessionMgrConfigure`, `SessionMgrMonitor`,
`SessionMgrControl`.

## Why this matters

The 2010 driver ships `modules/imported/include/comctrl_ex.h`, which documents
this same API in full — prototypes, `COMCTRL_CONFIG_CODE` / `COMCTRL_CONTROL_CODE`
/ `COMCTRL_MONITOR_CODE` enums, and the callback struct. The API is stable across
the ten years (only `Open` was renamed from `Init`), so **that header is effectively
the documentation for the 2000 interface as well**.

`GPL/serial_cnxt.c` in the 2010 tree is a complete worked example of driving it:
`Create` → `Open` → `Write`/`Read`, with `ComCtrl_Monitor(COMCTRL_MONITOR_TXFREE)`
for flow control. Our PTY-based DTE layer can follow it closely.

## Consequence for the plan

Task 6 (the DTE layer) is largely de-risked: we know the entry points, their order,
and have both a documented header and a reference implementation. The remaining
unknown in the project is concentrated almost entirely in the sample-pump contract.
