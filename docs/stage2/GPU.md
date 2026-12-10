# NEXUS GPU (step 5)

Status: the driver interface (nvdrv) is implemented and tested through libnx's client code. The
command processor, shader compiler and Vulkan renderer are not written yet: submitted GPU work
stops the program with a NEXUS gap, it is never dropped.

## Layers

| Layer | Where | Status |
|---|---|---|
| nvdrv service and devices | `horizon/nvdrv.cpp` | implemented, 76 checks |
| GPU state: syncpoints, GPU address spaces, channels | `gpu/gpu.{h,cpp}` | implemented, 23 checks |
| vi, IHOSBinderDriver buffer queue, vsync | | next (5b) |
| Command processor: GPFIFO, pushbuffer methods, Maxwell 3D/2D/DMA/inline-to-memory, semaphores | | 5c |
| Maxwell shader decoder, IR, SPIR-V | | 5d |
| Vulkan renderer and presentation | | 5e |

## nvdrv

Sources: switchbrew's "NV services" page (commands, ioctl numbers, structure layouts, NvError,
documented values) and libnx's client (`nv.c`, `nvidia/ioctl/*.c`, ISC).

- Session: Open (path in an A buffer), Ioctl/Ioctl2/Ioctl3 (HipcAutoSelect buffers), Close,
  Initialize (transfer memory, size checked), QueryEvent, SetAruid, SetGraphicsFirmwareMemoryMarginEnabled.
  CloneCurrentObjectEx sessions share the file descriptors (libnx sends some ioctls through the clone).
- `/dev/nvmap`: CREATE, FROM_ID, ALLOC (CPU address and alignment), FREE (reference counted; the
  address comes back on the last free), PARAM (size, alignment, heap 0x40000000, kind), GET_ID.
- `/dev/nvhost-as-gpu`: INITIALIZE_EX/ALLOC_AS_EX, ALLOC_SPACE (fixed or first fit, sparse flag
  accepted), FREE_SPACE (its mappings go with it), MAP_BUFFER_EX (fixed inside a reservation, or
  at a free address), UNMAP_BUFFER, GET_VA_REGIONS, BIND_CHANNEL.
- `/dev/nvhost-ctrl`: SYNCPT_READ/INCR/WAIT, EVENT_REGISTER/UNREGISTER (64 slots), QueryEvent for a
  slot, EVENT_WAIT and EVENT_WAIT_ASYNC (Timeout with switchbrew's value encoding when not reached;
  the asynchronous form signals the slot's event when the syncpoint gets there), EVENT_SIGNAL.
- `/dev/nvhost-ctrl-gpu`: GET_CHARACTERISTICS (GM20B values as documented), ZCULL_GET_INFO,
  ZBC_SET_TABLE (kept for the renderer), GET_TPC_MASKS (one GPC, two TPCs), GET_GPU_TIME
  (PTIMER, 1.625 ns per tick).
- `/dev/nvhost-gpu`: SET_NVMAP_FD, SET_TIMEOUT, ALLOC_GPFIFO_EX2 (allocates the channel's
  syncpoint), ALLOC_OBJ_CTX (the six Maxwell classes, once each), ZCULL_BIND, SET_ERROR_NOTIFIER,
  SET_PRIORITY, GET_ERROR_NOTIFICATION, SET/GET_USER_DATA, SUBMIT_GPFIFO and KICKOFF_PB (fence_wait,
  fence_get), QueryEvent 1-3.

### NEXUS choices (no documented value)

- File descriptors start at 1; nvmap handles start at 1 and an object's id is its handle.
- Misuse with no documented result (unknown fd or handle, bad range, overlapping mapping) returns
  BadValue (11).
- Default GPU address-space layout: small pages from 64 MiB to 16 GiB, 128 KiB big pages from
  16 GiB to 2^40. The client reads it back with GET_VA_REGIONS.
- INITIALIZE_EX: switchbrew puts the big page size in the first word, libnx sends flags (1) there
  and the page size in the third; both forms are accepted.
- A non-fixed MAP_BUFFER_EX with page size 0 uses big pages when the size is a multiple of the big
  page size.
- `fence_get` reserves one increment of the channel's syncpoint after the submitted work, as the
  driver appends one; NEXUS executes work synchronously, so the fence is reached on return.

### Reported as gaps (the program stops with the reason)

- Devices other than the five above (nvdec, nvjpg, vic, nvdisp, dbg, prof, ...), and any ioctl not
  listed.
- nvmap ALLOC without a CPU address; PARAM 3 (BASE) and 6.
- MAP_BUFFER_EX with the modify flag, or with an unaligned size (the console panics).
- A blocking syncpoint wait nothing pending can satisfy; a GPFIFO submission waiting on such a fence.
- ZCULL_GET_CTX_SIZE, ZBC_GET_ACTIVE_SLOT_MASK, ZBC_QUERY_TABLE, GET_CONFIG: values not documented.
- Any GPFIFO entry (until the command processor exists).

## Verification

- `tests/test_nv.c` runs libnx's unmodified `nvidia/ioctl/*.c` against NEXUS through the kernel's
  IPC path (`ipc_vs_libnx`); GCC builds also run libnx's `nvchannel.c` (Clang cannot compile its
  variable-length arrays in structures, so Clang builds use the same layouts in the test).
- `tests/test_gpu.cpp`: syncpoint fences across the 32-bit wrap, reservations, mappings, copies
  spanning mappings.
- Mutations caught: the transfer-memory permission restore (guest test), the overlap check of fixed
  mappings, a swapped field in the characteristics.
