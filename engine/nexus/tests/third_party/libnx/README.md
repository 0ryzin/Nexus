# libnx IPC headers (test reference only)

`switch/sf/hipc.h`, `cmif.h`, `tipc.h`, `service.h`, `switch/services/hid.h`, `btdrv_types.h`,
`btdrv_ids.h`, `nv.h`, `switch/nvidia/ioctl.h`, `graphic_buffer.h`, `types.h`, `fence.h` and
`switch/display/binder.h`, `parcel.h`, `buffer_producer.h`, `types.h` are unmodified copies from libnx
(https://github.com/switchbrew/libnx, commit 846b36ed45ee65afaafc683edc77cb115b58c689,
`nx/include/switch/`), and `nvidia_ioctl/*.c` are unmodified copies of
`nx/source/nvidia/ioctl/*.c`, and `display/binder.c`, `parcel.c`, `buffer_producer.c` of
`nx/source/display/`, from the same commit, all under the ISC licence in `LICENSE.md`.
`audio/*.c`, `audio/driver_internal.h`, `switch/audio/*.h`, `switch/services/audren.h` and `runtime/alloc.h` are
unmodified copies of libnx's audio driver (`nx/source/audio/`) and what it includes, from the same commit;
`tests/test_audren_ipc.c` supplies the update call and the allocator it is linked with.
The ioctl files are libnx's argument layouts for the GPU driver's devices; `tests/test_nv.c`
supplies the `nvIoctl` family they call. `nvchannel.c` declares variable-length arrays inside
structures (a GNU C extension Clang does not support), so it is built only with GCC; so is
`buffer_producer.c`, for the same reason. `tests/test_vi.c` supplies `binderTransactParcel` (the
parcels have to travel through guest memory); libnx's own definition in `binder.c` is renamed out
of the way by a compile definition, so the file itself stays unchanged.

They are used only by the tests (`tests/test_ipc.c` and the files next to it). `hid.h` provides the
HID shared memory structures that `tests/test_hid.c` compares NEXUS's layout with. For IPC, libnx's own client code builds the HIPC/CMIF/TIPC
messages and parses the replies, so NEXUS's kernel IPC layer is checked against an independent
implementation of the wire format instead of against messages NEXUS wrote itself. Nothing here
is linked into the NEXUS engine.

`switch/types.h`, `switch/result.h`, `switch/arm/tls.h`, `switch/kernel/svc.h`, `switch/kernel/event.h` and `switch/runtime/hosversion.h` are small NEXUS
shims (GPL-3.0-or-later) that provide what the headers include; `svcSendSyncRequest` and
`svcCloseHandle` are routed to NEXUS's kernel by `tests/test_ipc_harness.cpp`.
