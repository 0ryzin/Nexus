# NEXUS GPU (step 5)

Status: the driver interface (nvdrv) and the display (vi, buffer queue, 60 Hz refresh) are
implemented and tested through libnx's client code. The command processor, shader compiler and Vulkan renderer are not written yet: submitted GPU work
stops the program with a NEXUS gap, it is never dropped.

## Layers

| Layer | Where | Status |
|---|---|---|
| nvdrv service and devices | `horizon/nvdrv.cpp` | implemented, 76 checks |
| GPU state: syncpoints, GPU address spaces, channels | `gpu/gpu.{h,cpp}` | implemented, 23 checks |
| vi, IHOSBinderDriver buffer queue, vsync | `horizon/vi.cpp` | implemented, 51 checks (GCC; 17 with Clang) |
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

## vi and the buffer queue

Sources: switchbrew's "VI services" and "Nvnflinger services" pages, and libnx's client
(`services/vi.c`, `display/binder.c`, `parcel.c`, `buffer_producer.c`, `native_window.c`).

- `vi:u` GetDisplayService(0) -> IApplicationDisplayService; privilege 1 on vi:u, and
  GetSystemDisplayService / GetManagerDisplayService from it, return 0xA72 (switchbrew). `vi:s`
  and `vi:m` are not offered yet (asking sm: for them is a gap; libnx's default vi start-up asks
  for vi:m first, commercial titles use vi:u).
- IApplicationDisplayService: GetRelayService, OpenDisplay("Default") / OpenDefaultDisplay,
  CloseDisplay, GetDisplayResolution (1920x1080: switchbrew says "Default" reports 1080p even in
  handheld mode), OpenLayer (a layer am's CreateManagedDisplayLayer made) and CloseLayer,
  CreateStrayLayer / DestroyStrayLayer, SetLayerScalingMode, GetDisplayVsyncEvent. The native
  window parcel is switchbrew's: data {2, PID, binder id, zeros, "dispdrv", zeros}, objects {0}.
- IHOSBinderDriver: TransactParcel and TransactParcelAuto, AdjustRefcount, GetNativeHandle(0x0F)
  (the buffer-release event libnx waits on).
- IGraphicBufferProducer: REQUEST_BUFFER, SET_BUFFER_COUNT, DEQUEUE_BUFFER (least recently released
  free slot; asynchronous with none free: WOULD_BLOCK), QUEUE_BUFFER (crop, transform, swap interval
  0 or 1, up to four fences), CANCEL_BUFFER, QUERY (width, height, format), CONNECT, DISCONNECT,
  SET_PREALLOCATED_BUFFER (GBFR GraphicBuffer holding an NvGraphicBuffer; the field offsets are
  checked against libnx's structure by the test).
- Refresh (NEXUS model): a 60 Hz kernel host timer starts when a display is opened. Each refresh
  shows the oldest queued buffer of each layer, releases the one shown before (signalling the
  release event) and signals vsync. The shown buffer goes to `HostConfig::present` with plane 0's
  bytes as they are in guest memory (pitch-linear or block-linear; turning block-linear into
  pixels is the renderer's job).

### vi: reported as gaps

- Displays other than "Default"; vi:s / vi:m and their sub-services; ListDisplays; indirect layers.
- A synchronous DEQUEUE_BUFFER that would block; a DEQUEUE_BUFFER of a different size than the
  preallocated buffer (reallocation); CONNECT with a producer listener; QUERY of anything but
  width, height and format; swap intervals above 1; DETACH/ATTACH and the other Android calls.
- A queued buffer whose fence nothing will reach (reported at the refresh, before it is shown).

## Verification

- `tests/test_nv.c` runs libnx's unmodified `nvidia/ioctl/*.c` against NEXUS through the kernel's
  IPC path (`ipc_vs_libnx`); GCC builds also run libnx's `nvchannel.c` (Clang cannot compile its
  variable-length arrays in structures, so Clang builds use the same layouts in the test).
- `tests/test_vi.c` runs the vi session as libnx's vi.c does and the buffer queue with libnx's
  binder.c, parcel.c and (GCC) buffer_producer.c: two pitch-linear buffers are queued, shown at
  successive refreshes with their pixels, released in order; mutation-checked (release of the
  previous buffer, queue order, the native window's binder id, the blocking-dequeue gap).
- `tests/test_gpu.cpp`: syncpoint fences across the 32-bit wrap, reservations, mappings, copies
  spanning mappings.
- Mutations caught: the transfer-memory permission restore (guest test), the overlap check of fixed
  mappings, a swapped field in the characteristics.
