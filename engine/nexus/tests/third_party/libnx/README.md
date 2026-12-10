# libnx IPC headers (test reference only)

`switch/sf/hipc.h`, `cmif.h`, `tipc.h`, `service.h` and `switch/services/hid.h`, `btdrv_types.h`,
`btdrv_ids.h` are unmodified copies from libnx
(https://github.com/switchbrew/libnx, commit 846b36ed45ee65afaafc683edc77cb115b58c689,
`nx/include/switch/`), under the ISC licence in `LICENSE.md`.

They are used only by the tests (`tests/test_ipc.c` and the files next to it). `hid.h` provides the
HID shared memory structures that `tests/test_hid.c` compares NEXUS's layout with. For IPC, libnx's own client code builds the HIPC/CMIF/TIPC
messages and parses the replies, so NEXUS's kernel IPC layer is checked against an independent
implementation of the wire format instead of against messages NEXUS wrote itself. Nothing here
is linked into the NEXUS engine.

`switch/types.h`, `switch/result.h`, `switch/arm/tls.h`, `switch/kernel/svc.h` and `switch/kernel/event.h` are small NEXUS
shims (GPL-3.0-or-later) that provide what the headers include; `svcSendSyncRequest` and
`svcCloseHandle` are routed to NEXUS's kernel by `tests/test_ipc_harness.cpp`.
