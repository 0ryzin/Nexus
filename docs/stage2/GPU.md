# NEXUS GPU (step 5)

Status: the driver interface (nvdrv), the display (vi, buffer queue, 60 Hz refresh) and the
command processor (GPFIFO, pushbuffers, host methods, copies, inline-to-memory, semaphores,
syncpoints, constant-buffer loads, macros, 3D state) are implemented and tested. The shader
compiler (`SHADERS.md`) and the Vulkan renderer (`RENDERER.md`, in progress since 16 Dec 2026) now
carry out draws, clears and compute launches within their documented scope. 2D copies are
carried out point-sampled, scaled with the corner origin, and with the exact format conversions
listed below. Everything outside that scope stops the channel with a NEXUS gap that names the
method or the missing piece; nothing is dropped.

## Layers

| Layer | Where | Status |
|---|---|---|
| nvdrv service and devices | `horizon/nvdrv.cpp` | implemented, 76 checks |
| GPU state: syncpoints, GPU address spaces, channels | `gpu/gpu.{h,cpp}` | implemented, 23 checks |
| vi, IHOSBinderDriver buffer queue, vsync | `horizon/vi.cpp` | implemented, 51 checks (GCC; 17 with Clang) |
| Command processor: GPFIFO, pushbuffers, host methods, copy, inline-to-memory, semaphores, syncpoints, macros, 3D state | `gpu/command_processor.cpp`, `gpu/engines.cpp`, `gpu/block_linear.h` | implemented, 37 + 5 checks |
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
- `/dev/nvhost-as-gpu`: INITIALIZE_EX/ALLOC_AS_EX, ALLOC_SPACE (fixed or first fit; sparse),
  FREE_SPACE (its mappings go with it), MAP_BUFFER_EX (fixed inside a reservation, at a free address, or another kind
  for a part of a mapping), REMAP (memory or nothing for a part of a sparse reservation), UNMAP_BUFFER,
  GET_VA_REGIONS, BIND_CHANNEL.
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

- Devices other than those above and the video ones (VIDEO.md): nvjpg, nvdisp, dbg, prof, ...; and any ioctl not
  listed.
- nvmap ALLOC without a CPU address; PARAM 3 (BASE) and 6.
- MAP_BUFFER_EX with an unaligned size (the console panics).
- A blocking syncpoint wait nothing pending can satisfy; a GPFIFO submission waiting on such a fence.
- ZCULL_GET_CTX_SIZE, ZBC_GET_ACTIVE_SLOT_MASK, ZBC_QUERY_TABLE, GET_CONFIG: values not documented.
- GPU work itself is covered in "Command processor" above.

## Command processor

Sources: NVIDIA's open-gpu-doc class headers (MIT, vendored unmodified in
`gpu/third_party/open-gpu-doc`): clb06f.h (GPFIFO entries, pushbuffer words, host methods),
cla26f.h (the Tegra SYNCPOINTA/B host methods), clb197.h, clb0b5.h, cla140.h, cl902d.h,
clb1c0.h (engine methods and fields). envytools (MIT): `envydis/macro.c` for the macro
processor's instruction set, `docs/hw/memory/g80-surface.rst` for the block-linear arrangement.
The byte order inside a GOB is the Tegra X1 TRM's formula; the test checks it against ChromiumOS
minigbm's independent pixel-index form. `tools/gen_gpu_methods.py` turns the headers' method
names into `gpu/method_tables.inc`.

- **Queues.** Each channel queues GPFIFO entries (and the driver's syncpoint increment after a
  submission with `fence_get`). Submission runs every channel in turn until each is empty or
  waiting on a semaphore or syncpoint; waits are retried on the next submission, on a host
  syncpoint wait and at each display refresh. Work runs on the submitting thread.
- **Pushbuffers.** Incrementing, non-incrementing, increment-once and immediate headers, NOP words,
  END_PB_SEGMENT, control GPFIFO entries (NOP). Subdevice masks, the old method formats,
  conditional fetches and a method's data running past the end of its segment are gaps.
- **Host methods.** SET_OBJECT (the class must have been allocated on the channel), semaphores
  (acquire ==, >=, AND; release with one or four words and the GPU timestamp; reductions),
  SYNCPOINTA/B (increment, wait), SET_REFERENCE, NOP; FB_FLUSH, MEM_OP_C/D (membar, cache and TLB
  maintenance), WFI, YIELD and NON_STALL_INTERRUPT have no effect in NEXUS's model (coherent
  memory, in-order execution, no interrupt listener).
- **3D (MAXWELL_B).** Every method is recorded in the class's register file. Carried out: macro
  upload and calls (the macro processor: ALU, immediates, bitfield operations, method reads,
  sends with method-address increments, parameters, branches with delay slots and annulment,
  exit), LOAD_CONSTANT_BUFFER, inline-to-memory, SET_REPORT_SEMAPHORE_D (release, acquire;
  REPORT_NONE), INCREMENT_SYNC_POINT, cache invalidations and barriers (no effect). Drawing,
  clears and the other operations that need the renderer are gaps.
- **Copy (MAXWELL_DMA_COPY_A).** Pitch and block-linear surfaces in either direction, one or many
  lines, component remapping (source components, two constants, no-write), semaphore release or
  reduction afterwards. Physical addresses and quarter-GOB blocks are gaps.
- **Inline-to-memory (KEPLER_INLINE_TO_MEMORY_B, and inside 3D and compute).** Pitch and
  block-linear destinations, semaphore release or reduction on completion.
- **2D (FERMI_TWOD_A).** PIXELS_FROM_MEMORY copies are carried out on the CPU, or on the device when the source was just drawn (RENDERER.md; since 16 Dec
  2026), point-sampled, pitch or block-linear (destination layer), with the clip rectangle.
  - **Position.** Destination pixel (x, y) samples SRC_X0 + (x − DST_X0) · DU_DX in 32.32 fixed
    point, likewise for y.
    - ORIGIN CORNER (`SET_PIXELS_FROM_MEMORY_SAMPLE_MODE` bit 0): source texel j covers
      [j, j + 1), so the texel is floor(position). Scaling in any non-negative step is carried
      out.
    - Source: deko3d's image blits (devkitPro, zlib, hardware-tested; read for facts, no code)
      program the engine exactly so: CORNER, DU_DX = source / destination size, and SRC_X0 =
      source start + DU_DX / 2.
    - ORIGIN CENTER: how fractional positions round is not confirmed, so only whole 1:1
      positions are carried out.
  - **Formats.** The same format, or conversions that are exact:
    - R and B swapped between A8R8G8B8 and A8B8G8R8, and between their sRGB forms;
    - IEEE half floats widened to floats (RF16_GF16_BF16_AF16 → RF32_GF32_BF32_AF32, RF16_GF16 →
      RF32_GF32, RF16 → RF32).
  - **Gaps:**
    - bilinear filtering (the hardware's filter weights and precision are not known);
    - other conversions: narrowing, sRGB and linear mixed, and X8 formats (what the unused byte
      receives is not known);
    - ROP/blend, colour keys, negative steps (mirroring).
  - **Checked by `test_gpu_cp`:**
    - a block-linear source to a clipped pitch destination;
    - 2× down and 2× up with the corner origin;
    - A8R8G8B8 to A8B8G8R8;
    - half floats including a subnormal and infinity;
    - refusals: a narrowing conversion, bilinear filtering, and scaling with the centre origin.
    - Mutation checks: rounding instead of floor, and no R/B swap, each fail a check.
- **Compute.** Launches (`SEND_SIGNALING_PCAS_B` with a 01_07 QMD) are compiled and run by the
  renderer, with constant buffers, global and shared memory; textures in compute programs are
  still a gap. See `RENDERER.md`.
- **Errors.** A GPU address that is not mapped, a method on an unbound subchannel, SET_OBJECT of a
  class the channel did not allocate, a macro with unused parameters: the channel stops with a
  "GPU channel error" report, and later submissions to it are refused with that reason.

NEXUS choices and readings (no documented value):
- A macro call's parameters are the CALL_MME_DATA writes that follow the call in the same
  pushbuffer segment; the macro runs when another method arrives or the segment ends. A macro that
  asks for more is a gap.
- The macro processor's carry after a subtraction (SBB, ADC after SUB) is not documented: gap.
- MME shadow RAM modes other than METHOD_TRACK are gaps (NEXUS's register file is the shadow).
- Copy origins and widths are bytes without remapping and elements with it.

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
- `tests/test_gpu_cp.cpp` (37 checks) builds pushbuffers and checks the memory the GPU wrote:
  host semaphores and reductions, a channel waiting on another channel's release, syncpoint
  waits, inline-to-memory in pitch and block-linear layouts (offsets worked by hand), pitch and
  block-linear copies and their round trip, remapping with constants and no-write, constant
  buffer loads, report semaphores, two macros (one with a loop and delay slots), and the gaps.
  Mutation-checked (GOB byte order, branch delay slot, remap no-write, increment-once headers,
  unused-parameter check).
- `tests/test_nv.c` submits a real pushbuffer through nvdrv (nvmap buffer, MAP_BUFFER_EX,
  SUBMIT_GPFIFO with fence_get) and reads back what the GPU wrote; a draw then stops the channel
  and further submissions are refused with the reason.
- `tests/test_gpu.cpp`: syncpoint fences across the 32-bit wrap, reservations, mappings, copies
  spanning mappings.
- Mutations caught: the transfer-memory permission restore (guest test), the overlap check of fixed
  mappings, a swapped field in the characteristics.
