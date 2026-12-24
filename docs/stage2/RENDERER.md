# NEXUS Vulkan renderer (GPU step E)

Status: **E1 done; E2, E3 and E4 in progress** (16 Dec 2026). E3 covers textures; E4 covers
clears, depth and blending. The renderer lives in `engine/nexus/gpu/vk/`.
It is not part of any NEXUS release build, and no game has been drawn with it.

Every result on this page comes from **lavapipe** (Mesa's software Vulkan driver, llvmpipe).
That covers both CI and this development workspace, which has a lavapipe ICD at
`/opt/lavapipe/lvp_icd.json`. **Nothing here has run on GPU hardware.** The plan for the first
hardware runs, and the tables for their results, are in `HARDWARE_VALIDATION.md`.

## What the renderer does (E2)

`VulkanRenderer` implements `gpu::Renderer`. The 3D engine (`gpu/engines.cpp`) compiles each
draw's shaders and passes the draw on in a `DrawCall`, together with the engine's method
registers (`DrawCall::regs`). The renderer then carries out these steps for each draw:

1. **Refuses anything it cannot do yet.** The draw stops with a gap that names the missing piece
   (see the list below). Nothing is skipped silently.
2. **Colour targets.**
   - It reads `SET_CT_SELECT` (count and target list) and, for each target, `SET_COLOR_TARGET_*`
     (address, width, height, format, memory layout).
   - Each target is a Vulkan image kept by the surface cache (since 16 Dec 2026; see "Surface
     cache" below). The guest bytes, in pitch or block-linear layout (`gpu/block_linear.h`), are
     uploaded when the cache does not already hold them. The render pass loads the image, so
     pixels the draw does not touch keep their values.
   - The results are written into guest memory in the target's layout at the next
     synchronisation point, or before anything else reads or writes that memory. The guest
     finds the pixels where the GPU would have put them whenever it is allowed to look.
3. **Vertex streams.**
   - For every vertex attribute the vertex program reads (recorded by the compiler as
     `CompiledShader::input_slots`), it reads `SET_VERTEX_ATTRIBUTE_A` and that attribute's
     stream (`SET_VERTEX_STREAM_A_FORMAT`, `_LOCATION`, `SET_VERTEX_STREAM_LIMIT`).
   - It copies the bytes the draw needs, but never past the stream limit. Bytes past the limit
     stay zero.
4. **Constant buffers.**
   - Every constant buffer a stage reads (`CompiledShader::cbufs_used`) is bound as a 64 KiB
     uniform buffer at binding `slot × 18 + buffer`, which matches the compiler's
     `cbuf_binding_base`.
   - The data comes from the stage's binding group. A buffer that is not bound reads as zero.
5. **Viewport 0** from `SET_VIEWPORT_SCALE_*` and `SET_VIEWPORT_OFFSET_*`.
   - Mapping: window = scale × ndc + offset, which in Vulkan terms is x = offset − scale and
     width = 2 × scale. A negative Y scale becomes a negative viewport height.
   - Depth: minDepth = offset Z and maxDepth = offset Z + scale Z. This needs the 0..1 clip
     range (`SET_VIEWPORT_CLIP_CONTROL`).
6. **Scissor.** The surface clip (`SET_SURFACE_CLIP_*`) is intersected with scissor 0 when that
   is enabled.
7. **Pipeline.** A pipeline is built from the compiled SPIR-V of all enabled stages (vertex,
   both tessellation stages, geometry, pixel) and cached. The cache key covers everything the
   pipeline is built from:
   - the shaders;
   - the topology and the patch size;
   - the target formats and colour write masks (`SET_CT_WRITE`);
   - the vertex bindings and attributes.
8. **Draw.**
   - Vertex arrays: one `vkCmdDraw` with the draw's first vertex and vertex count.
   - Indexed draws (`DRAW_INDEX_BUFFER` inside BEGIN/END, and the packed
     `DRAW_INDEX_BUFFER{32,16,8}_BEGIN_END_INSTANCE_*` forms): the indices are read from
     `SET_INDEX_BUFFER_A/B` from the first index on, never past the limit in `_C/_D`. The vertex
     streams are read up to the largest index plus the base vertex
     (`SET_GLOBAL_BASE_VERTEX_INDEX`), and the draw is one `vkCmdDrawIndexed` with that base
     vertex. Vulkan has no 8-bit indices without an extension, so these are widened to 16 bits.
   - Inline indices (`DRAW_INLINE_INDEX`, `_2X16`, `_4X8` between BEGIN and END) are collected
     by the 3D engine in order and drawn at END as 32-bit indices, with the base vertex.
   - Primitive restart (`SET_DA_PRIMITIVE_RESTART`) is carried out for strips and fans with the
     all-ones index.
   - Instances of one draw are joined where they can be (see "Batching"); the instance number is the
     draw's first instance, so the shader's instance id equals it.
   - The renderer then waits for the GPU.

9. **Textures and samplers (E3).** For every texture the stage's compiled shader uses (rank r,
   bound at `texture_binding_base + r` as a combined image sampler):
   - The handle is a word index into the constant buffer that `SET_BINDLESS_TEXTURE` selects.
     The word holds the TIC index in bits 19:0 and the TSC index in bits 31:20.
     `SET_SAMPLER_BINDING` VIA_HEADER_BINDING makes the sampler index the header index.
   - The 32-byte header and sampler are read from `SET_TEX_HEADER_POOL` and
     `SET_TEX_SAMPLER_POOL`, within each pool's maximum index (`gpu/texture.h`).
   - 1D, 2D, 2D-array, 3D and cube textures are supported (cube maps since 16 Dec 2026).
   - Every level and layer is read from guest memory (pitch or block-linear, with each level's
     auto-sized block height and depth) and uploaded. The view shows
     `RES_VIEW_MIN_MIP_LEVEL`..`RES_VIEW_MAX_MIP_LEVEL`, with the header's component swizzle.
   - Samplers are created from the TSC and cached by its words:
     - filters, mip filter (none = level 0 only);
     - wrap, mirror, clamp-to-edge, border and mirror-once-clamp-to-edge;
     - anisotropy;
     - LOD clamps and bias;
     - Vulkan's three fixed border colours.

10. **Depth target (E4).** `SET_ZT_SELECT`, `SET_ZT_A/B/FORMAT/BLOCK_SIZE` and `SET_ZT_SIZE_*`
    describe a block-linear depth target.
    - Supported formats:
      - Z16 → D16;
      - ZF32 → D32F;
      - S8Z24 and Z24S8 → D24S8, or D32F+S8 where the device has no D24;
      - X8Z24 → X8D24 or D32F.
    - Depth and stencil are split into Vulkan's two aspects on upload and packed back into the
      guest word on write-back. Bits the format does not use are kept.
    - Depth test, depth write and the depth function (`SET_DEPTH_TEST`, `SET_DEPTH_WRITE`,
      `SET_DEPTH_FUNC`, in the OpenGL or D3D numbering) are carried out.
    - The one-sided stencil test is carried out (`SET_STENCIL_TEST`, `_OP_FAIL/ZFAIL/ZPASS`,
      `_FUNC`, `_FUNC_REF`, `_FUNC_MASK`, `_MASK`). The same state applies to both faces.
      Two-sided stencil is accepted only when the back-face state is identical.
11. **Blending (E4).** `SET_BLEND(i)` per target, with the common state or, with
    `SET_BLEND_STATE_PER_TARGET`, the per-target state. This covers operations, factors and
    separate alpha (without it, alpha blends like colour). Blend constants come from
    `SET_BLEND_CONST_*`.
12. **Logic operations (E4).** `SET_LOGIC_OP` and `SET_LOGIC_OP_FUNC` (0x1500..0x150F, in
    OpenGL's order, which is also Vulkan's) are carried out on integer and normalised targets.
13. **Alpha test (E4).**
    - `SET_ALPHA_TEST`, `SET_ALPHA_REF` and `SET_ALPHA_FUNC` (OpenGL or D3D numbering) are
      compiled into the pixel program (`StageInterface::alpha_func/alpha_ref`, cache format 9).
    - Colour output 0's alpha is compared with the reference before the outputs are written, and
      a failing pixel is killed.
    - The comparisons are ordered (a NaN alpha fails), except "not equal", which a NaN passes.
    - A program that writes no alpha fails the test.
    - These NaN and no-alpha rules are NEXUS's choices; they are not confirmed.
14. **Global memory (E3).**
    - Shaders translate each guest GPU address through a table, `gpu/vk/global_memory.h`. The
      table lists guest base, size and host device address per range, sorted by base, and is
      searched by binary search, with no fixed number of ranges. An address in no range goes to
      a scratch area: loads and atomics there give 0, and stores there are dropped.
    - **In place (since 16 Dec 2026), when the device has `VK_EXT_external_memory_host`:**
      `GuestMemoryView` uses guest memory where it is, with no copies and no window.
      - Every GPU mapping is resolved to the host allocations behind it
        (`GuestMemory::HostRuns`; the memory manager's blocks are 64 KiB-aligned for this).
      - Each allocation is imported once, in pieces of up to 256 MiB within
        `maxMemoryAllocationSize`.
      - The table lists every host-backed run of every mapping. Any address in any mapping
        works, including one the compiler did not trace to a base pointer, one before the
        pointer, and accesses that cross from one mapping into the next.
      - Unmapped pages inside a GPU mapping are holes.
      - What shaders write is in guest memory when the work ends. The guest memories' write
        observers (such as the code cache) are told about the mappings of the traced bases, or
        about every mapping when a store was not traced.
      - The table is rebuilt only when the GPU address space or a guest memory's mappings
        change. Generations come from one process-wide counter, so a new object at a freed
        object's address cannot be taken for the old one.
      - Lifetimes: an import holds a reference to its allocation, so the memory cannot be freed
        while the device can use it. Imports that no mapping uses are released when the table is
        next rebuilt, the device memory first and then the reference.
      - Measured cost: see `docs/PERFORMANCE.md` ("Global memory in place").
    - **Copies (devices without the extension):** every LDG/STG/ATOM/RED address must be traced
      when the program is compiled, through registers and across blocks
      (`gpu/shader/global_bases.cpp`), to a 64-bit base pointer read from a constant buffer (low
      word at offset o, high word at o + 4), plus offsets.
      - The whole GPU mapping that contains each base pointer is copied to a device buffer
        before the work, and back after work that stores or uses atomics. Accesses before the
        pointer and anywhere else in the mapping are therefore correct.
      - There is no fixed size cap. A mapping larger than `maxMemoryAllocationSize` is refused
        with both sizes named.
      - **Limitations of this path:** an access outside the base pointers' mappings (for example
        across into the next mapping) goes to the scratch area; untraced addresses are refused;
        the copies cost time proportional to the mapping size.
    - Before 16 Dec 2026 there was only a copy of at most 64 MiB from the pointer. Accesses
      further on went to the scratch area, which was wrong for them, and there was a limit of 64
      buffers.
15. **Compute launches (E5).** `SEND_SIGNALING_PCAS_B` on MAXWELL_COMPUTE_B starts the QMD
    at `SEND_PCAS_A << 8`. Version 01_07 is supported; field positions are from NVIDIA open-gpu-doc
    `clb1c0qmd.h` (MIT, vendored unmodified in `gpu/third_party/open-gpu-doc`).
    - The program is at `SET_PROGRAM_REGION` + `PROGRAM_OFFSET`, with no header.
    - It is compiled as a GLCompute shader. The workgroup size comes from
      `CTA_THREAD_DIMENSION*`, local memory from `SHADER_LOCAL_MEMORY_LOW_SIZE`, and shared
      memory from `SHARED_MEMORY_SIZE` (all part of the cache key; cache format 11).
    - Textures (since 16 Dec 2026) go through the same code as draws (`gpu/vk/textures.cpp`,
      the TextureSet class shared by Draw and Dispatch). Handles are read from the QMD's constant
      buffers; the TSC index comes from the handle, or from the TIC index when the QMD's
      `SAMPLER_INDEX` bit (382) is set, the compute counterpart of the 3D engine's
      `SET_SAMPLER_BINDING`. Integer textures are recompiled as in draws. Outside pixel programs
      there is no implicit level: implicit sampling uses level 0, and a bias becomes the explicit
      level (cache format 12).
    - The QMD's eight constant buffers are bound at bindings 0..7, and global memory goes
      through the same windows as draws (`gpu/vk/global_memory.cpp`).
    - The grid (`CTA_RASTER_*`) is one `vkCmdDispatch`. The global windows are then written
      back, and the QMD's semaphore releases 0 and 1 are written (one word, or four words as
      for the 3D report semaphore).
    - Device limits (since 16 Dec 2026; `gpu/vk/limits.{h,cpp}`, limits from
      `VkPhysicalDeviceLimits` in `Capabilities::limits`), checked before anything is created or
      submitted:
      - the block size in each dimension (`maxComputeWorkGroupSize`), its thread count
        (`maxComputeWorkGroupInvocations`, counted in 64 bits) and the declared shared memory
        (`maxComputeSharedMemorySize`) are refused with the limit's name, the value asked for and
        the device's value. A block with no threads is refused as a guest error (the compiler
        no longer caps blocks at 1024 threads: that is the device's limit, not a fixed number);
      - the constant buffers, the global-memory table and the textures, per stage
        (`maxPerStageDescriptor*`, `maxPerStageResources`);
      - a grid larger than `maxComputeWorkGroupCount` in any dimension is not refused: it runs as
        several `vkCmdDispatchBase` calls in one submission (the pipeline is created with
        `VK_PIPELINE_CREATE_DISPATCH_BASE_BIT`). The program's block index is `WorkgroupId`,
        which includes the base, so every block keeps its index.
    - Draws check the same descriptor limits per stage and for the pipeline's one set
      (`maxDescriptorSet*`). A draw with 18 constant buffers in a stage is refused on a device
      that allows only the required minimum of 12.
    - Refused:
      - other QMD versions;
      - `SHADER_LOCAL_MEMORY_HIGH_SIZE`;
      - constant buffer slots above 7;
      - releases with reductions;
      - `SEND_PCAS_B` without signalling.
16. **Clears (E4).** `CLEAR_SURFACE` clears all four components of one colour target (the
    MRT_SELECT position) and/or depth and stencil.
    - The values come from `SET_COLOR_CLEAR_VALUE`, `SET_Z_CLEAR_VALUE` and
      `SET_STENCIL_CLEAR_VALUE`.
    - The area is the surface clip, narrowed as `SET_CLEAR_SURFACE_CONTROL` asks by the clear
      rectangle, scissor 0 and viewport clip 0.
    - The renderer clears with `vkCmdClearAttachments` in a render pass, so values are converted
      to the target's format by the Vulkan driver.

### Surface cache (render targets, since 16 Dec 2026)

`SurfaceCache` (`gpu/vk/surfaces.{h,cpp}`) keeps one Vulkan image per guest surface, identified
by address space, address, colour or depth, format, size and layout (pitch, or block-linear
block sizes).
- **Shadow copy.** It keeps a copy of the guest bytes as NEXUS last uploaded or wrote back.
- **Clean surfaces** are compared byte for byte with guest memory when used, and uploaded only
  when they differ. A write by anyone (the CPU, DMA, the 2D engine, shaders writing global
  memory) is therefore noticed without tracking it.
- **Dirty surfaces.** After a draw or clear the targets are dirty: the image is newer than guest
  memory, and nothing is read back. They are written back:
  - at the GPU's synchronisation points: host and engine semaphore releases, syncpoint
    increments (host methods, `INCREMENT_SYNC_POINT`, the submission's own increment) and the
    end of `Gpu::Run`. On the console, too, the CPU sees GPU results only after synchronising
    with the GPU;
  - before any engine reads or writes guest memory over them. `gpu::AddressSpace` tells its
    `AccessObserver` (the renderer) before every `Read`/`Write`, and that covers DMA, 2D,
    inline-to-memory, semaphores and the renderer's own texture, vertex, index and constant
    reads;
  - before work whose shaders use global memory in place (that path does not go through
    `Read`/`Write`).
- **Aliasing.** Surfaces at overlapping addresses (another format or size) stay correct: using
  one reads guest memory, which first writes back the other, and the comparison sees the
  change.
- **Kept images** get a barrier between one operation's attachment writes and the next
  operation's reads and writes.
- **Framebuffers** are cached by render pass, views and size.
- **Lifetimes.**
  - When an address space is destroyed, its surfaces are dropped (dirty ones are lost with it,
    as the memory is gone).
  - Clean surfaces not used by the current operation are evicted, least recently used first,
    while the images exceed 1 GiB.
  - The renderer detaches from the address spaces when it is destroyed.
- **Copies.** Block-linear copies move 16-byte runs (contiguous inside a GOB) instead of single
  pixels.
- **Kept on the device (since 22 Dec 2026).** Where guest memory can hold pages (`GuestMemory::Hold`: process
  memory; not `FlatMemory` in tests), a dirty surface is no longer written back at synchronisation points. Its
  pages are held instead, and the first access by anyone (the CPU's slow path, a service, a GPU engine; through
  any mapping) has it written back first. The recompiler's host pointers are asked for again when pages become
  held or watched (`GuestAccessEpoch`), so generated code cannot pass by.
- **Watched instead of compared.** A clean surface or a cached texture is only read and compared again when a
  page of it was written since (`GuestMemory::Watch`), it was mapped anew, or a program may have stored there
  in place (`InPlaceWrites`).
- **In-place programs** write back only the surfaces they can reach. A pointer in a 16-byte slot of constant
  buffer 0 is taken as a storage buffer's descriptor { address, size } (deko3d and NVN keep them there); any
  other traced pointer reaches its whole mapping, an untraced one everything. **Assumption:** a program that
  goes past such a descriptor's size could see old bytes of a render target.
- **Textures** are cached separately: see "Texture cache" below.

### Texture cache (since 22 Dec 2026)

`TextureCache` (`gpu/vk/textures.h`), owned by the renderer, keeps sampled textures as device
images between draws and compute launches.
- **Key.** One entry per piece of guest memory and its storage: the address space, address,
  Vulkan format, image type, cube and depth flags, the header's components and tiling, and each
  level's offset, size, pitch or block shape. Views (swizzle, view type, levels) are kept per
  entry, so two headers over the same memory share one image.
- **Validity by content, not by write tracking.** Every operation still reads each texture's
  guest bytes, exactly as before the cache. That read goes through the address space, so dirty
  render targets over it are written back first (the surface cache), and work that uses guest
  memory in place has been submitted. The bytes are compared with the copy the entry was made
  from. If they are the same, the image is reused with no conversion, staging or upload. If not,
  they are uploaded again into the same image, after a barrier that waits for earlier recorded
  reads of it. A CPU write, a DMA or 2D copy, a compute store or a render target over the
  texture is therefore always seen.
- **Eviction.** The least recently used entries go once the images pass 512 MiB, never one in
  use by the current operation. Destruction is deferred past the batches that sample them.
- **Failure.** An operation that fails before its upload is recorded makes the entry forget the
  bytes it claimed.
- **Switch.** `NEXUS_VK_TEXTURE_CACHE=0` turns it off (every operation uploads).
- **Tests.** Test 27 in `test_vk_renderer`: made and uploaded, reused, a CPU write uploaded
  again into the same image, a render target cleared over the texture then sampled, and eviction
  with a one-image budget. Mutation check: reusing the image without comparing the bytes fails
  three checks.
- **Over render targets (since 22 Dec 2026).** When the dirty surfaces over a texture are exactly some of its
  levels and layers (place, tiling, element size, samples), they are copied from image to image, once for
  each time they were drawn to, and the other parts come from guest memory. Depth textures then use the target's own
  format. Everything else goes through guest memory as before.
- **Measured:** `docs/PERFORMANCE.md` ("Texture cache").
- **Still costs.** The compare reads the whole texture from guest memory every operation.
  Skipping that read needs write tracking on guest pages, which is not done.

### Batching (since 17 Dec 2026)

- **Recording.** Draws, clears and compute launches are recorded into one command buffer
  (`Device::Record`) and submitted with one wait (`Device::Flush`). Up to 256 operations go in a
  batch.
- **Ordering.** Each operation after the first waits for all earlier ones (a full memory
  barrier), as separate submissions did.
- **Lifetimes.** Per-operation resources (buffers, descriptor pools, texture images, evicted
  surfaces and framebuffers) are destroyed only after the batch completes (`Device::Defer`;
  `DestroyBuffer` defers itself while a batch is open).
- **A batch is submitted:**
  - at the renderer's synchronisation points (`Flush`);
  - before render targets are written back;
  - before the copy path's global memory is read back;
  - before the global memory table is rebuilt (the old table and its imports may still be in
    use);
  - before any engine reads or writes guest memory while the batch holds work that uses guest
    memory in place. Otherwise a later engine write could be overwritten, or read by work
    recorded before it.
- **Notifications.** Write observers are told of in-place global stores after the batch has
  run.
- **Measured:** see `docs/PERFORMANCE.md` ("Batching"). On lavapipe the difference is within
  noise. The expected gain on GPU hardware is not measured.
- Measured: see `docs/PERFORMANCE.md` ("Surface cache").

The 3D engine now also passes the shader compiler the real types:

- integer vertex attributes (`NUMERICAL_TYPE` SINT/UINT) as integer inputs;
- integer colour targets as integer outputs;
- texture bindings from 6 × 18 = 108 upwards, 32 per stage;
- global memory tables at 108 + 6 × 32 + stage.
- **Render passes stay open (22 Dec 2026).** A draw or clear to the targets of the operation before it goes
  on in the same render pass (`Device::RecordPass`), without a barrier. A new pass begins when the targets
  change, when a texture or a target has to be uploaded first, for transform feedback, and around a program
  that stores to guest memory (its stores are not ordered inside a pass).
- **Instances (22 Dec 2026).** The guest sends each instance as a draw of its own (BEGIN_INSTANCE_ID). The 3D
  engine holds a draw of instance 0 back; the same draw with the next number and no change of state between
  joins it, and the renderer gets one draw with `instance_count`. Anything else (another method, another
  engine, the end of the segment) sends it first. Per-instance streams with a divisor are expanded on the CPU.
- **Meshes (22 Dec 2026).** Vertex ranges from 2 KiB and index ranges from 512 bytes that are used twice
  without a write keep a buffer of their own (`gpu/vk/stream_cache.h`), with the indices' smallest and largest
  value; ranges that keep changing are copied for each draw as before.
- **Shared buffers (22 Dec 2026).** Vertices, indices, constants and uploads are cut from 8 MiB buffers
  (`Device::Transient`) and descriptor sets from pools of 512, both used again once their batch has run,
  instead of one Vulkan allocation and one pool for each use. A constant buffer takes the bytes its program
  can reach (`CompiledShader::cbuf_bytes`), not 64 KiB. A batch is now up to 2048 operations.

## Formats

The colour targets and vertex attribute formats are in `gpu/vk/formats.cpp`:

- **Colour targets:** the 32-, 64- and 128-bit RGBA formats, two-, one- and packed-component
  formats, and sRGB A8B8G8R8/A8R8G8B8.
- **Vertex attributes:** 32/16/8-bit 1–4 components (norm, int, scaled, float where Vulkan has
  it), A2B10G10R10 and B10G11R11.

Formats whose memory layout NEXUS has not confirmed are **not mapped**, and a draw that uses one
stops with a gap that names the format:

- the RF32_GF32_BF32_X32 group;
- vertex A8B8G8R8, G8R8, X8B8G8R8 and A8;
- vertex attributes with SWAP_R_AND_B set.

Texture formats (`TextureFormat` in `gpu/vk/formats.cpp`), each where the Vulkan device can
sample it:

- **Uncompressed:**
  - R32G32B32A32, R32G32B32, R16G16B16A16, R32G32, A8B8G8R8 (and sRGB), A2B10G10R10,
    R16G16, R32, B5G6R5, G8R8 (and sRGB), R16, R8 (and sRGB);
  - E5B9G9R9 and BF10GF11RF11.
- **Block-compressed:**
  - DXT1/23/45 (BC1–3, and sRGB), DXN1/2 (BC4/5), BC6H and BC7;
  - ETC2/EAC;
  - all fourteen 2D ASTC block sizes.

**ASTC on devices without it** (most desktop graphics cards; 23 Dec 2026): the blocks are unpacked on the CPU to RGBA8 when
the texture is uploaded (`gpu/astc.cpp`, written from the Khronos Data Format Specification; threads for large images).
`NEXUS_VK_ASTC=0` forces it. Checked against SwiftShader's own decoder: 14 block sizes, plain and sRGB, 12 images of random
blocks each, every texel within one step; void extents, partitions, both weight planes and the error colour among them.

Integer (SINT/UINT) textures are supported since 16 Dec 2026. The 3D engine reads each texture
handle's header before the draw, and compiles the program again with those handles sampled as
signed or unsigned integers (`StageInterface::texture_kind`, part of the cache key; cache format
8). The texels' bits reach the registers unchanged. Linear filtering of an integer texture is
refused, because Vulkan cannot filter integer formats.

**What programs leave unwritten.** Vulkan leaves outputs that a program does not write, and inputs that the program before
does not write, undefined. NEXUS starts outputs at (0, 0, 0, 1), clip distances at 0 and point size at 1, and compiles
inputs without a writer as (0, 0, 0, 1) (`StageInterface::missing_inputs`).

**A second driver.** `test_vk_renderer` also runs on SwiftShader (the browser test package has it); it has no buffer device
addresses or logic operations, so 56 of 1,809 checks fail for that reason and no other. It found that unwritten clip
distances clipped everything, which llvmpipe did not show.

## Refused for now (gaps)

What is listed as refused stops the channel with its reason. "Device" means that the Vulkan device decides: the feature or
extension is named in the message. Checked against the code on 23 Dec 2026.

**Textures and samplers** (since 23 Dec 2026 none of these stops the game)

A texture that cannot be sampled as the program asks reads as zeros, and the reason is told once
(`Renderer::TextureProblem`, `StageInterface::texture_absent`): 16 samples and the coverage modes; multisampled textures
with levels or without `.MS`; block width, sparse tile width, GOB3D and GOB depth offset in a header; stencil read as a
float; the coverage depth formats; cube faces that are not square; an image type that does not match the header's.

| Case | What NEXUS does |
|---|---|
| A comparing sample of a colour texture (games put a white one where no shadow map is), or with a sampler whose `DEPTH_COMPARE` is off | the program compares what it reads, after filtering instead of before; without `DEPTH_COMPARE` it gets the value (`StageInterface::texture_compare`; that the hardware does so is assumed) |
| A header that selects both depth and stencil | the one that comes first; the other reads as zero, told |
| `MIRROR_ONCE_BORDER`, and `MIRROR_ONCE_CLAMP_OGL` with linear filtering | the edge instead of the border, told |
| A border colour of its own in an sRGB texture with the sampler's `SRGB_CONVERSION` | taken as written, told |
| The device lacks filtering of a format, min/max filters, own border colours, edges of cube maps that are not seamless, mirror-once addressing, depths outside 0..1 | nearest texels, an average, the nearest of black, white and clear, seamless edges, mirroring, limited depths; told |
| VCAA magnification filters; texel buffers over the device's size | still refused |

**Draws**

| Refused | Note |
|---|---|
| Depth format V8Z24 and the coverage formats as targets; (A8 is kept as red since 23 Dec 2026; Z8, O8, Z1 and O1 leave the unused bits as they are, as X8 and X1 do) | |
| Viewports of one draw with different coordinate swizzles | |
| (Smooth points are drawn as squares, told.) | |
| Line loops, quads and polygons with tessellation or geometry programs. (Transform feedback of them, into a full buffer or without the device's extension captures nothing, told) | |
| Vertex arrays and inline indices in one BEGIN/END | |
| 16 samples and the coverage modes as targets. (Coverage to colour, rasterising with more samples than the targets, and masks or positions that differ between neighbouring pixels are left out and told.) | |
| Write masks or blend state that differ between list position and target number in a reordered `CT_SELECT`; two-source blending with several targets | |
| Tessellation, geometry programs, several viewports, layers chosen by a vertex program, lines or points as polygon mode, window clip rectangles, a second blend source, transform feedback, stores in vertex or pixel programs | Device |

**Rectangles from triangles** (SET_FILL_VIA_TRIANGLE, mode FILL_BBOX; since 23 Dec 2026): a geometry program made by
`gpu/shader/fill_rectangle.cpp`, in the guest's machine language, so that the compiler, the cache and the state of the last program
before rasterisation treat it as any other. Left out and told when the draw has a geometry program of its own, writes a layer, a viewport
or clip distances, uses transform feedback or lines and points as polygon mode, when the device has no geometry shaders, and for mode
FILL_ALL. That the attributes are continued over the triangle's plane follows NV_fill_rectangle; it was not compared with a console.

**Memory that is not mapped** (since 23 Dec 2026): textures, vertices, indices and constant buffers there read as zeros, a
global memory or image pointer into it leads to scratch memory, and each is told once. A *sparse* reservation
(`ALLOC_SPACE` with bit 1, filled by `REMAP`) has holes by design: they read as zeros without a word, and writes to them
are lost. A texture in several pieces is kept in the texture cache as any other (`SurfaceCache::Quiet`), but is not matched
with render targets. What the command processor itself needs (pushbuffers, semaphores, reports) must be mapped.

## What a Vulkan device may lack (23 Dec 2026)

The software driver that the tests run on has nearly everything, so a device without something is imitated there
(`DeviceOptions`, or the environment variable). None of this was run on such a device.

| The device lacks | NEXUS then | Imitated with | Test |
|---|---|---|---|
| a vertex format (AMD: often three components of 8 or 16 bits; others: scaled integers), an attribute offset above 2047, a stride above 2048 | widens the stream to 32-bit components on the CPU and keeps the result (`DecodeVertex`, `StreamCache`) | `NEXUS_VK_VERTEX_FORMATS=0` | every format, same picture |
| small packed, 96-bit or 8-bit sRGB textures | unpacks them on upload | `NEXUS_VK_ODD_FORMATS=0` | 10e |
| clip depths from -w to w | the last program before rasterisation makes them 0 to w (`StageInterface::kHalveDepth`) | `NEXUS_VK_BARE=1` | the bare device |
| ASTC, ETC2 | decodes them | `NEXUS_VK_ASTC=0`, `NEXUS_VK_ETC2=0` | 10c, 10d |
| smooth or wide lines, large points, conservative rasterisation, the depth bounds test, a depth bias clamp, alpha to one, programmed sample positions, the last vertex as the provoking one, depth ranges outside 0..1 | draws without it and tells the user once (`Renderer::notices`) | `NEXUS_VK_BARE=1` | the bare device |
| geometry or tessellation shaders, buffer device addresses, 64-bit integers, transform feedback, layers from a vertex program, dual-source blending, BC textures | refuses the draw and names it: the picture would be wrong | | |

## State that the engine only stores

The 3D engine keeps every register that a program writes. Until 23 Dec 2026 state that no code looked at was ignored in
silence, among it the depth bias. Each such method of the class was then gone through (`gpu/method_tables.inc` against
the code):

- **Carried out now:** depth bias (`SET_DEPTH_BIAS` in half steps, as deko3d and nouveau write it), polygon mode, the
  provoking vertex (`VK_EXT_provoking_vertex`), depth bounds, read-only depth and stencil, clip plane enables, window clip
  rectangles (`VK_EXT_discard_rectangles`; not tested: lavapipe does not have it), conservative rasterisation, the vertex
  id's base and start.
- **Left out, and told once** (`UnsupportedState`, gpu/vk/renderer.cpp; refused until 23 Dec 2026, but games run on the Lichii
  engine, which ignores most of these): polygon smoothing, line and polygon stipple,
  two-sided lighting, iterated blending, window offsets, constant colour rendering, `SET_SINGLE_CT_WRITE_CONTROL`, filling
  through a triangle, target layers offset by the viewport, colour keys, sRGB targets written without encoding, inner
  polygon edges, `SET_VERTEX_GLOBAL_BASE_OFFSET`, a vertex id from an attribute, pixel centres at integers,
  the clip id test, primitive id offsets.
- **Ignored, with an effect that is not known or not visible:** `SET_COLOR_CLAMP`, `SET_SHADER_CONTROL`'s NaN rules, `SET_BLEND_PER_FORMAT_ENABLE`,
  `SET_ATTRIBUTE_DEFAULT`, pixel shader interlock. (`SET_PS_SATURATE`, the viewport coordinate swizzle and a negative
  viewport X scale are compiled into the programs.)
- **No effect on results:** Z-cull, compression, cache control, buffer sizes and throttles, performance counters, the shadow
  scratch registers, spare methods.

**Vertex ids and base vertices.** From deko3d's draw macros (tested on the console): an indexed draw with a vertex offset
writes the offset to both `SET_GLOBAL_BASE_VERTEX_INDEX` and `SET_VERTEX_ID_BASE`, so the id is the index plus
`SET_VERTEX_ID_BASE`. Without indices the id counts from 0, or from the first vertex with `SET_DA_OUTPUT
VERTEX_ID_USES_ARRAY_START` (rnndb describes it). Vulkan's index includes the base or first vertex, so a vertex program
that reads its id gets the difference in a push constant.

**Cuts.** `SET_DA_PRIMITIVE_RESTART` cuts at any index value and in any topology; what Vulkan does not do (lists, other
values than all ones, converted topologies) is done to the index list, which is then uploaded for each draw.

**Provoking vertices.** Quads, quad strips, line loops and polygons become lists whose primitives have OpenGL's provoking
vertex in the place the mode names; a polygon's is always its first vertex.

## Depth-only draws, instancing, constant attributes (since 22 Dec 2026)

- **Depth-only draws.** `CT_SELECT` with no colour targets draws into the depth (and stencil)
  target alone, with or without a pixel program (`SET_PIPELINE_SHADER(5)` disabled). Colour
  targets with no pixel program keep what they hold (what they would receive is undefined).
- **Per-instance vertex streams.** `SET_VERTEX_STREAM_INSTANCE(s)` (rnndb
  `VERTEX_ARRAY_PER_INSTANCE`) with the divisor in the stream's fourth word, 0x1C0C + 16s (rnndb
  `VERTEX_ARRAY_DIVISOR`). The element read is `base_instance + instance / divisor`, with
  `SET_GLOBAL_BASE_INSTANCE_INDEX` (rnndb `VB_INSTANCE_BASE`) as the base. This is the OpenGL rule
  that nouveau programs these registers with; it is not checked on a Switch. The shader's
  instance id does not include the base. Draws of consecutive instances are joined into one. A divisor of 0 reads the first element for every instance (assumed).
- **Constant attributes.** An attribute with `SOURCE` INACTIVE reads (0, 0, 0, 1): float, or
  integer for SINT/UINT attributes. It comes from a stride-0 binding in the first unused stream
  slot. **Assumed:** the class headers have no method that sets this value (the Fermi-era
  `VTX_ATTR_DEFINE` is not in `clb197.h`), and (0, 0, 0, 1) is OpenGL's default. deko3d marks
  every unused attribute this way.
- Tests: 7b (per-instance streams with divisors 1 and 2, a base instance, a constant attribute)
  and 15b (depth-only, with and without a pixel program; the undefined case refused). Mutation:
  ignoring the divisor and base fails three checks.

## Multisampling (since 22 Dec 2026)

**Storage** (`gpu/vk/ms_copy.h`). A multisampled surface is stored as an ordinary surface with one
texel per sample; each pixel is a cell of 2×1 (2x), 2×2 (4x) or 4×2 (8x) texels. Sources:
- deko3d's `dk_image.cpp` for the cell sizes, and that the target registers hold the size in
  texels while viewports, scissors and the surface clip are in pixels;
- UAM's `adjustCoordinatesMS` table (0x5050EE44) for the order: sample s is at
  x = (s & 1) + 2·(s >> 2 & 1), y = s >> 1 & 1.

**Targets.** `SET_ANTI_ALIAS` gives the mode of all targets. The surface cache keeps a
multisampled image and a flat single-sample companion. Buffer copies use the companion, and
full-screen draws move the samples between the two: colour as it is, depth through the depth
output, stencil one bit at a time through the write mask. sRGB is copied as UNORM. 24-bit depth is
kept as 32-bit float (its way through a D24 image in a shader is not exact), so depth tests on
multisampled Z24 targets can differ from the console in the last bit.

**State:**
- `SET_ANTI_ALIAS_ENABLE` off with multisampled targets: every sample follows the pixel's centre
  (OpenGL's rule), using `VK_EXT_sample_locations`.
- Sample positions: byte i of `SET_ANTI_ALIAS_SAMPLE_POSITIONS` is sample i's (x 3:0, y 7:4,
  sixteenths). deko3d's default 2x, 4x and 8x patterns are exactly Vulkan's standard ones, which
  need no extension; others use `VK_EXT_sample_locations`. Positions that were never written count
  as standard.
- `SET_SAMPLE_MASK_X*_Y*` (registers start at 0xFFFF: assumed), alpha to coverage and alpha to
  one, per-sample shading (`SET_HYBRID_ANTI_ALIAS_CONTROL` PASSES, rnndb `SAMPLE_SHADING`).
- Assumed: the sample mask and alpha to one apply only while multisampling is enabled; the
  alpha-to-coverage dither control is ignored.

**Shaders.** `PIXLD` MY_INDEX (sample index) and COVMASK; `TLD.MS` and `TLDS` 2D.MS with the sample
index first in the second source register (nouveau's order). Other `PIXLD` queries are refused.

**Resolves** go through the 2D engine as on the console. deko3d's `dkCmdBufResolveImage` uses the
centre origin with bilinear filtering, SRC_X0 = (samples_x − 1) / 2 and a step of samples_x, which
averages the samples only if texel j's centre is at position j. That settles the centre origin,
which NEXUS refused before. (A resolve of an 8x surface averages four of the eight samples this
way; deko3d does the same.)

**Tests:** 28 a–g in `test_vk_renderer`: coverage against positions written out in the test, masks,
multisampling disabled, S8Z24 and ZF32 round trips of random contents with depth and stencil
writes, a per-sample program, `TLD.MS`, deko3d's resolve, refusals. Mutations of the sample order,
a stencil bit, the disabled rule and the fetched sample each fail.

**Not tested:** 2x and 8x. lavapipe has only 4 samples, so they need a GPU. The code is the same;
only the cell and the position table differ.

## Texture buffers (since 22 Dec 2026)

- **Header.** TIC type `ONE_D_BUFFER` with header version `ONE_D_BUFFER` (`clb197tex.h`
  `TEXHEAD_1D`): a byte address in 79:32 and a 32-bit element count minus one in 111:96 and
  143:128. deko3d fills it the same way.
- **Compilation.** The program's instruction is an ordinary 1D fetch; only the header says it is
  a buffer. So the engine reads each handle's header at draw time and compiles the program again
  with `StageInterface::texture_buffer` (cache format 16), as for integer textures. The fetch
  becomes a uniform texel buffer read. Vulkan buffer views have no swizzle, so the header's
  component sources are compiled in.
- **Data.** The guest's bytes are copied into a buffer for each operation (not cached).
- **Assumed:** an index past the end reads zeros before the sources are applied. Vulkan leaves it
  undefined, so the program checks explicitly; what the GPU returns is not confirmed.
- Test 22c: RGBA8 with swapped sources at a 4-byte-aligned address, reads past the end, R32 UINT
  bits, a mismatched texture refused. Mutations: ignoring the swizzle, and dropping the bounds
  check, each fail.

## Cube arrays and 1D arrays (since 22 Dec 2026)

The layouts follow deko3d's `tic_generate.cpp`:
- **Cube array:** `DEPTH_MINUS_ONE` + 1 is the number of cubes; six faces (layers) each, so
  6 × that many layers. The view is `CUBE_ARRAY`, which needs `imageCubeArray`.
- **1D array:** height 1, with the layer count in `DEPTH_MINUS_ONE` + 1.

The shader compiler already sampled arrayed cubes (TEX/TLD array bit, the layer first).

Test 12e: a 12-layer cube array where cube 1's six faces are each sampled and shown, plus the
1D array layout. Mutation: ignoring the cube count fails.

## Stencil texturing, smooth lines, filtered 2D copies (since 22 Dec 2026)

- **Stencil texturing.** A depth-stencil format whose header sources select the stencil
  component. That is deko3d's `DkDsSource_Stencil` swizzle in `tic_generate.cpp`: depth in R and
  stencil in G, except Z24S8, which is the other way round.
  - The texture is an `R8_UINT` image filled with the stencil bytes: S8Z24 31:24, Z24S8 7:0,
    ZF32_X24S8 byte 4, as in "Depth format bit order".
  - The shader must sample it as an unsigned integer; anything else is refused. A header that
    selects both depth and stencil is refused, and so is linear filtering (integer).
  - Test 12d: stencil in, no depth bits out; the float-typed header refused. Mutation: the wrong
    byte fails.
- **Smooth lines.** `SET_ANTI_ALIASED_LINE` uses `VK_EXT_line_rasterization` `RECTANGULAR_SMOOTH`
  (refused without `smoothLines`). The coverage at the edges is the driver's; the Switch's is not
  documented. Test 17c draws one and checks it along its length.
- **Smooth points** stay refused. Vulkan has no smooth points, and emulating them needs coverage
  in the pixel program. They are rare in games, so they are a documented limitation, not
  essential for the first integrated build.
- **2D copies on the device** (23 Dec 2026, `VulkanRenderer::Blit`). A copy whose source is a render target that is newer
  than guest memory, with whole texels at its edges, becomes a `vkCmdCopyImage` (same size and format), `vkCmdBlitImage`
  (scaled, mirrored, another format) or `vkCmdResolveImage` (deko3d's resolve). The destination becomes a surface like a
  render target. Everything else goes through guest memory (`TwoD::Copy`): any pair of formats that are not integers,
  through floats (`gpu/pixel.h`); positions outside the source take its nearest texel. How the hardware rounds, and what
  it does at the edges, is not confirmed. `test_vk_renderer` 13b compares the two ways, and `test_vk_residency` mixes copies
  into its random work. Point samples close to a texel's edge are left to the CPU (a device may take either side).
- **Formats with unused bits** (X8R8G8B8, RF16_GF16_BF16_X16, ...; 23 Dec 2026): draws leave the unused bits as they are and
  blending reads the target's alpha as 1. What the hardware writes there is not confirmed.
- **Depth clear values outside 0..1** are limited to that range, as OpenGL does.
- **Filtered 2D copies.** `SAMPLE_MODE` FILTER BILINEAR with the corner origin (`gpu/engines.cpp`).
  - The weights are the usual bilinear ones around position − 0.5, with edges clamped, computed
    in float and rounded to the destination format.
  - Formats: A8B8G8R8 / A8R8G8B8 UNORM, RGBA/RG/R 16- and 32-bit float, the same number of
    components on both sides.
  - **Not confirmed:** the hardware's weight precision. Results may differ from a Switch by one
    step of the format.
  - Bilinear with sRGB or integer formats is refused. The centre origin works since multisampling
    (see "Multisampling"): texel j's centre is at position j.
  - Tests in `test_gpu_cp`: 2× down (a 2×2 average), 2× up with clamped edges, half floats, the
    centre origin. Mutation: dropping the half-texel offset fails three checks.

## Depth clip range and depth clamping (since 22 Dec 2026)

Three sources agree on the clip range: open-gpu-doc `SET_VIEWPORT_Z_CLIP` (0xD7C, RANGE
`NEGATIVE_W_TO_POSITIVE_W` / `ZERO_TO_POSITIVE_W`), rnndb `DEPTH_CLIP_NEGATIVE_Z`, and deko3d's
`SetDepthMode` ("this controls pre-transform clipping").
- **−1..1** uses `VK_EXT_depth_clip_control` (refused without it). The Vulkan viewport's depth is
  offset ± scale, so window z = scale · ndc + offset as on the guest.
- **`SET_VIEWPORT_CLIP_CONTROL`** (0x193C):
  - `GEOMETRY_CLIP` 13:11 says whether primitives are clipped in z (FRUSTUM_XYZ_CLIP 3,
    FRUSTUM_Z_CLIP 5).
  - `PIXEL_MIN_Z` / `PIXEL_MAX_Z` (3, 4) clamp or clip each pixel's depth.
  - Clamping without z clipping is Vulkan's `depthClampEnable`. Pixel clipping, or clamping
    together with z clipping, is Vulkan's ordinary behaviour.
  - deko3d sets 0x181D (XYZ clip, both clamps) or 0x101A (XY clip, both clamps) for depth
    clamp; both are handled.
- **Assumed:** bit 0 (`MIN_Z_ZERO_MAX_Z_ONE`, deko3d `ForceDepthRangeZeroToOne`) is taken to
  limit the viewport's depth range to 0..1. That is inferred from the two names; no source
  describes it.
- Tests: 15c (−1..1 with an OpenGL viewport; clamped and clipped depth beyond the far plane, with
  deko3d's two values). Mutations: dropping the clamp, and the 0..1 mapping for −1..1, each fail.

## Front face (since 16 Dec 2026)

**The rule NEXUS applies.**
- A triangle's facing is decided from its winding in framebuffer coordinates (+Y down) after
  the viewport transform, including a negative Y scale. This is how Vulkan defines it.
- `OGL_SET_FRONT_FACE` (0x191C) CCW (0x901) is Vulkan's `VK_FRONT_FACE_COUNTER_CLOCKWISE`, and
  CW (0x900) is `VK_FRONT_FACE_CLOCKWISE`.
- `SET_WINDOW_ORIGIN` FLIP_Y (bit 4) reverses this.
- `OGL_SET_CULL` (0x1918) and `OGL_SET_CULL_FACE` (0x1920: FRONT 0x404, BACK 0x405,
  FRONT_AND_BACK 0x408) become Vulkan's cull mode.
- The same facing decides two-sided stencil (`SET_TWO_SIDED_STENCIL_TEST` 0x1594 with
  `SET_BACK_STENCIL_*` 0x1598–0x15A4 and 0x0F54–0x0F5C) and the pixel front-face input
  (`a[0x3FC]`: Vulkan's FrontFacing). On Vulkan, both follow the pipeline's front face.

**Sources** (read for facts; no code copied):
- **deko3d** (devkitPro, fincs; zlib licence; commit `373bfd43d8b2d805fa2eb7d406dbb823032df958`).
  - It is a graphics API written for, and run on, the Switch's GPU.
  - Its device code says the rasterizer calculates winding in framebuffer coordinates with
    +Y down.
  - It writes its API's front face straight to `SET_FRONT_FACE`, with an upper-left window
    origin.
  - It sets `SET_WINDOW_ORIGIN.FLIP_Y` to reverse the winding when images are stored upside
    down (its lower-left mode). That mode keeps the image upside down through the viewport
    scale, so FLIP_Y flips the winding, not the pixels' positions.
  - Files: `source/dk_device.h` (`windingFlip`, `viewportFlipY`),
    `source/maxwell/gpu_3d_base.cpp`, `source/maxwell/gpu_3d_state.cpp`.
- **nouveau's nvc0 Gallium driver** (Mesa, MIT; read through a Fuchsia mirror at commit
  `a9db8ac93508701d5681a7273460084939386ed7`).
  - `nvc0_rasterizer_state_create` writes Gallium's `front_ccw` straight to `FRONT_FACE`, after
    `CULL_FACE_ENABLE`, and maps `cull_face` to FRONT/BACK/FRONT_AND_BACK.
  - Gallium's winding is in window coordinates with the origin at the top-left. Mesa's GL state
    tracker reverses `front_ccw` for upside-down framebuffers, which places the definition in
    framebuffer coordinates, as Vulkan does.
  - Neither the screen setup nor the state validation that could be read writes
    `WINDOW_ORIGIN`. The fetched pages were cut off before the end, so that is not complete.

**Not confirmed:**
- what `SET_WINDOW_ORIGIN` MODE (bit 0, LOWER_LEFT) does to positions and winding (refused);
- that FLIP_Y does not move pixels (deduced from deko3d's use, as above);
- whether the hardware facing of degenerate (zero-area) triangles matches Vulkan's.

None of this has been checked on a Switch by NEXUS. The lavapipe tests below show that NEXUS
applies the rule; they cannot show that the rule is the hardware's.

## Start values (since 23 Dec 2026)

The console's driver does not write every register before a game draws; it counts on what a new channel holds. `Maxwell3D`'s
constructor sets that from three sources, the later ones first where they differ:
1. `gpu/start_values.inc`: the list with which the Linux driver nouveau starts Maxwell chips (`ctxgm107.c`, MIT). Mesa's OpenGL
   for the Switch counts on it: it never writes, for example, that each stage reads a constant buffer group of its own.
2. What deko3d draws right without ever writing.
3. What games were found to count on (docs/research/GPU_FACTS.md): the rasteriser on, all colour components written, blending
   add/one/zero, stencil keep and always, depth always, filled polygons, points and lines one pixel wide, the layer chosen by the
   program, sRGB targets encoded.
Left out of the first: surfaces, and `SET_CLEAR_SURFACE_CONTROL` (0x1010 there: clears stay inside the first viewport's clip).

A register that no source names is kept and told once (`Gpu::on_unknown`): it appears in the game's report.

## Window origin, positions in pixels, DRAW_TEXTURE (since 23 Dec 2026)

- `SET_WINDOW_ORIGIN` LOWER_LEFT: row y of the window is the picture's row H - y, H the end of the surface clip. Viewports,
  scissors, window clips and clear rectangles follow it (`WindowRows`), and a program's Y direction reads -1.
- `SET_VIEWPORT_SCALE_OFFSET` off: the last program before the rasteriser turns pixels of the surface clip into clip
  coordinates; depth is taken as 0..1 and scissors are left out.
- Depth clamped at one plane: Vulkan clamps at both, and the program clips at the other with a clip distance of its own.
- `DRAW_TEXTURE`: a rectangle drawn with two small programs of NEXUS's (`gpu/draw_texture.inc`) in the guest's state,
  without its programs, depth, stencil and culling. Blending, write masks and scissor apply.
- A colour target of format 0 is off: the position in the list stays, nothing is written. Without any target the draw runs
  for the size of the surface clip, so that stores and sample counts are right.

Tests 15d and 17c to 17g in `test_vk_renderer`; sources in docs/research/GPU_FACTS.md.

## Points, lines and the other primitive types (since 16 Dec 2026)

- **Points.**
  - When the vertex program is the last stage before rasterisation, the 3D engine compiles the
    point size into it (`StageInterface::point_size`, cache format 15). Vulkan needs `PointSize`
    to be written.
  - `SET_ATTRIBUTE_POINT_SIZE` (0x1910) off: `SET_POINT_SIZE` (0x1518) is written at the end,
    in place of anything the program wrote. On: the program's own output a[0x6C], and a program
    that does not write it is refused.
  - Register names are from open-gpu-doc. deko3d leaves the attribute off and sets the size
    register.
  - Sizes above one pixel need the device's `largePoints`.
  - Refused: smooth points (0x1658) and generated sprite coordinates (0x1604 bits 3..12).
- **Lines.**
  - The width is `SET_LINE_WIDTH_FLOAT` (0x13B0) and is part of the pipeline key. Widths above
    one pixel need `wideLines`.
  - With `SET_ALIASED_LINE_WIDTH_ENABLE` (0x20C; rnndb calls it `LINE_WIDTH_SEPARATE`) on and a
    different `SET_ALIASED_LINE_WIDTH_FLOAT`, which width applies is not confirmed, so the draw
    is refused. Smooth lines are refused.
  - Vulkan's line rasterisation (without `strictLines`) may differ from the hardware's in which
    end pixels are drawn (not checked).
- **Line loops, quads, quad strips, polygons.**
  - Line loops become a line strip closed by the first vertex.
  - Quads (a, b, c, d) become triangles (a, b, c) and (a, c, d).
  - Quad strip quad k has the outline 2k, 2k+1, 2k+3, 2k+2, split the same way.
  - Polygons become a triangle fan.
  - All use a 32-bit index list made from the draw's indices or vertex range (base vertex still
    applied).
  - The winding is kept. Vulkan's provoking vertex differs from OpenGL's for these, so pixel
    programs with flat inputs are refused with them.
  - The hardware's own split of a quad into triangles is not known. It only matters for
    non-planar interpolation.
- **Tests (lavapipe):**
  - points of size 1 (exactly three pixels) and 3 (two 3x3 squares);
  - a line strip without the closing edge and a loop with it;
  - two quads (256 pixels), a quad strip and a polygon (128 each), and an incomplete quad
    (nothing drawn);
  - a 3-pixel-wide line;
  - refusals: smooth points. (A separate aliased width is used for lines that are not smooth, since 23 Dec 2026.)
  - Mutation checks (a wrong second quad triangle, the size not compiled in, the loop not
    closed) each fail one check.

## Depth textures (since 16 Dec 2026)

- **Formats.** TIC Z16 (0x3A), X8Z24 (0x2A), S8Z24 (0x2B), Z24S8 (0x29), ZF32 (0x2F) and
  ZF32_X24S8 (0x30) are sampled as `VK_FORMAT_D32_SFLOAT` images through the depth aspect.
- **Upload.** The depth is converted on upload: unorm values are divided by 65535 or 16777215,
  which is the same rounding as a unorm-to-float conversion. ZF32 is copied, but a value outside
  0..1 (or NaN) is refused, because `D32_SFLOAT` cannot hold it without an extension. The bit
  order is the sourced one (below).
- **Which component holds depth.** It is R, except G for Z24S8 (nouveau's `nv50_formats.c`).
  The header's component sources may select that component, ZERO or ONE. A source selecting the
  stencil or an unused component is refused.
- **Depth comparison.** A comparing sample (the TEXS/TEX/TLD4 depth-compare forms) needs the
  TSC's `DEPTH_COMPARE`, and the reverse: when only one of the two is set, the operation is
  refused, because what the hardware does then is not known.
  - `DEPTH_COMPARE_FUNC` 0..7 (never, less, equal, lequal, greater, notequal, gequal, always,
    from open-gpu-doc) has the same order as Vulkan's `VkCompareOp`.
  - Vulkan compares reference against texel (`Dref op D`), as OpenGL does. NEXUS assumes the
    hardware does the same, as nouveau's direct mapping of OpenGL's compare function implies.
- **Precision.** Unorm depth becomes a 32-bit float before the comparison, so a reference
  exactly at a unorm step can compare differently from hardware that compares in the unorm
  format (not checked).
- **Tests (lavapipe):**
  - 64 texels of each of S8Z24 (stencil bits set above), Z24S8 (stencil below), Z16 and ZF32,
    fetched by a compute program; every value is exact;
  - LEQUAL comparisons with eight references against a 0x800000 texture;
  - refusals: a stencil source, a compare mismatch, and ZF32 = 2.0;
  - mutation checks: Z24S8 read from the low bits, and the compare function shifted by one,
    each fail one check.

## Depth format bit order (since 16 Dec 2026)

NVIDIA's names in open-gpu-doc list components from the highest bits. S8Z24 has stencil in bits
31:24 and depth in 23:0; Z24S8 has depth in 31:8 and stencil in 7:0. NEXUS assumed this until
16 Dec 2026. Three sources, read for facts with no code copied, now agree on it:

| Value | open-gpu-doc `clb197.h` (`SET_ZT_FORMAT`) | envytools rnndb `g80_defs.xml` (lowest bits first) | Mesa nouveau `nv50_formats.c` uses it for Gallium's |
|---|---|---|---|
| 0x16 | S8Z24 | Z24_S8_UNORM | `Z24_UNORM_S8_UINT` (depth in bits 0–23, stencil in 24–31) |
| 0x14 | Z24S8 | S8_Z24_UNORM | (texture Z24S8 for `S8_UINT_Z24_UNORM`, depth in G) |
| 0x15 | X8Z24 | Z24_X8_UNORM | `Z24X8_UNORM` |

- Gallium names packed formats from the lowest bits, which is why the two names are mirror
  images of each other.
- nouveau's texture side agrees. TIC S8Z24 (0x2B) is used for `Z24_UNORM_S8_UINT` with depth
  read from component R (the low 24 bits), and TIC Z24S8 (0x29) for `S8_UINT_Z24_UNORM` with
  depth read from component G.
- The nouveau file was read through a Fuchsia mirror at commit
  `a9db8ac93508701d5681a7273460084939386ed7`.

## Unconfirmed semantics (assumed, to be checked against hardware or documentation)

- Pitch-layout colour targets: NEXUS takes `SET_COLOR_TARGET_WIDTH` to be the pitch in bytes.
  Neither open-gpu-doc nor envytools' rnndb says so.
- `SET_CT_WRITE(i)` is read by position in the `CT_SELECT` list (see the last gap above).
- Vertex attributes with fewer than four components are filled with (0, 0, 0, 1), as in
  Vulkan.
- Bytes past `SET_VERTEX_STREAM_LIMIT` read as zero.
- A constant buffer that is not bound reads as zero.
- **Front face** (since 16 Dec 2026): sourced from two independent implementations, not
  verified on hardware by NEXUS. See "Front face" below.
- **Depth format bit order** (since 16 Dec 2026): sourced, not verified on hardware by NEXUS. See
  "Depth format bit order" below. With the depth test enabled but no depth target, the test is
  taken as having nothing to test (Vulkan's behaviour).
- `SET_VIEWPORT_CLIP_CONTROL`: the geometry clip modes without z clipping are taken to give
  Vulkan's pixels when the pixel Z mode is CLIP. Bit 0 is taken to limit the depth range to 0..1.
  See "Depth clip range and depth clamping".
- An inactive vertex attribute reads (0, 0, 0, 1). See "Depth-only draws, instancing, constant
  attributes".
- Per-instance streams use OpenGL's rule (base + instance / divisor), as nouveau programs them.
- 2D bilinear copies: the weight precision is not documented.
- `CLEAR_SURFACE`'s MRT_SELECT is read as a position in the `CT_SELECT` list, and a colour clear
  ignores `SET_CT_WRITE` (the clear has its own component enables).
- Where the Vulkan device has no D24 depth formats, a 24-bit depth is kept as a 32-bit float
  and rounded back on write-back. That keeps the stored values, but depth tests can differ from
  24-bit hardware in the last bit. lavapipe has D24, so this path is **not exercised** by the
  tests.
- `SET_SINGLE_ROP_CONTROL` and `SET_BLEND_PER_FORMAT_ENABLE` are taken as having no effect on
  results.
- `DRAW_INLINE_INDEX2X16` and `_4X8` are taken to add all of their indices (2 and 4) each time.
- The base vertex is added to each index, as in Vulkan's vertex offset. The shader's vertex id is
  then index + base vertex.
- **Texture level and layer layout** (sourced since 16 Dec 2026; not verified on hardware by
  NEXUS):
  - envytools' g80-surface.rst describes G80 to GF100.
  - deko3d (the Switch's own homebrew graphics API, hardware-tested; `dk_image.cpp`:
    `calcLevelOffset`, `adjustTileSize`, `alignLayerSize`) lays textures out the same way.
  - Both say: levels follow one another; each level's block height and depth shrink while half
    a block still covers the level (the same condition as NEXUS's `AutoBlockHeight` and
    `AutoBlockDepth`); a layer is the level chain, rounded up to level 0's adjusted block.
- The 2D array layer count is in `DEPTH_MINUS_ONE`.
- Cube maps:
  - The faces are six 2D layers: deko3d stores a cube map exactly so. Their order (+X, −X, +Y,
    −Y, +Z, −Z, Vulkan's and Gallium's) is inferred from Gallium's face numbering, which nouveau
    uses as the layer index. It is not quoted from a source for the hardware's face selection.
  - The TSC's `CUBEMAP_INTERFACE_FILTERING` modes AUTO_SPAN_SEAM and AUTO_CROSS_SEAM are taken as
    seamless filtering, which is what Vulkan does.
- The TSC level clamps (12 bits) and level bias (13 bits, signed) are fixed point with 8
  fractional bits. This is sourced since 16 Dec 2026: deko3d's `tsc_generate.cpp` encodes them
  with `floatToFixed(…, 8)`; not verified on hardware by NEXUS.
- The TSC's own `S_R_G_B_CONVERSION` bit is taken to concern the border colour only. With a
  border it is refused; otherwise it is ignored.
- DXT1 is sampled as BC1 with alpha (punch-through texels have alpha 0).
- `TRILIN_OPT` and the anisotropy quality fields are taken as quality hints and ignored.
  - **Open question.** deko3d writes a "LOD snap" value to `TRILIN_OPT`, and adds a matching
    table value to `MIP_LOD_BIAS` when it does. That suggests `TRILIN_OPT` may shift the level of
    detail. NEXUS does not handle that yet; to be checked (deko3d's default snap is 0).
- The shader's instance id is the instance counter of BEGIN and the packed draws, with no base
  instance.

## Pipelines made before the start (23 Dec 2026)

`gpu/vk/pipelines.h` makes every pipeline from the programs and a `GraphicsState`, a plain description. Each new one is
noted by its programs' keys in the shader cache and the description's words, in `<title>.draws` beside the shaders. At the
next start `Pipelines::Prebuild` makes them all with several threads, while NEXUS shows "Building shaders from earlier
sessions" with the numbers. A changed compiler, device or driver version changes the keys: such entries are skipped.
Stencil masks and reference and the line width are set per draw now, so they no longer multiply the pipelines.
Test: `vk_renderer_prebuilt` runs the renderer's whole test twice; the second run makes no pipeline at a draw.

## Real graphics cards and wrong input (23 Dec 2026)

What the software driver never showed, taken care of before a graphics card is tried. None of it has run on one.

- **ETC2 and EAC textures** are unpacked on the CPU (`gpu/etc2.cpp`) where the device cannot sample them, which is almost
  every desktop card, as ASTC is. Checked against SwiftShader's own decoding with random blocks of all five formats, plain,
  signed and sRGB (`test_vk_renderer` 10d). `NEXUS_VK_ETC2=0` turns the device's support off.
- **Subgroups of 64 threads** (AMD, so the Steam Deck too): lane numbers, masks, ballots, shuffles and votes take each 32
  threads as one guest warp. The renderer refused such programs there before. Test: the lane test runs both ways;
  `NEXUS_VK_WIDE_LANES=1` forces the wide form.
- **Gathers** get 1/512 of a texel on AMD, Intel and Qualcomm (`NEXUS_VK_GATHER_NUDGE`).
- **Robust buffer access** is switched on. An index far outside, indices past the buffer's limit and attributes of a stream
  that is off no longer stop the game: they read zeros, or something that is in the buffer.
- **Two sides filled in different ways** are drawn once for each side.

## Review for the first integrated build (22 Dec 2026)

Every remaining gap and assumption above was reviewed. The question for each was whether it is
essential for 0.9.14, the first build that runs games through the independent engine, or can
stay a documented limitation. Each refusal stops the guest with a message naming it, so a game
that needs one shows exactly which.

**Done for 0.9.14:**
- texture cache;
- filtered 2D copies;
- stencil texturing;
- smooth lines;
- depth-only draws;
- instancing and the base instance;
- constant attributes;
- the −1..1 depth range;
- depth clamping;
- presentation in a window;
- multisampling and resolves, texture buffers, cube and 1D arrays;
- layered and multi-viewport rendering, partial, integer, masked and layered clears;
- storage images;
- point coordinates, point sizes from state.

**Done since (23 Dec 2026):** depth bounds, unnormalised coordinates, min/max reduction, border colours, header level
clamp and bias, second blend source, blending with integer targets (not blended), the lower-left window origin, the
viewport transform switched off, depth clamped at one plane, targets that are off, one output for all targets, draws
without a target, `DRAW_TEXTURE`, a separate topology.

**Still open:** the two tables under "Refused for now". Each is refused with its name, or listed in the game's report
and left out when the user asks for that (Settings, "Go on past what the engine does not have").

**Assumptions kept, with their evidence:** the cube face order (Vulkan, Gallium and deko3d's
layer storage agree; the hardware's selection is not quoted from a source), and those listed in
"Unconfirmed semantics". None of these is claimed as confirmed. Passing these tests does not
mean NEXUS is compatible with the Switch GPU; it means the cases tested behave as the sources
describe, on a software driver.

## Layers, clears and the deko3d test (since 22 Dec 2026)

- A render target is a range of layers of one image (`SurfaceLayers` in `gpu/vk/surfaces.h`):
  array layers, cube faces or the slices of a volume. Programs choose the layer and one of 16
  viewports (`VK_EXT_shader_viewport_index_layer` for vertex programs).
- Clears of some components, of integer targets, with a stencil mask, of one layer or of an area
  are drawn (`gpu/vk/masked_clear.h`) when `vkCmdClearAttachments` cannot do them.
- `tests/deko3d` builds the real deko3d library for the host and runs its command streams on
  NEXUS's GPU (CI job `deko3d-host`): 30 checks of clears, layered and volume targets, draws with
  a layer and a viewport from the vertex program, and points. deko3d and libnx are fetched by CI
  and are not part of NEXUS.

## Storage images (since 22 Dec 2026)

Described in SHADERS.md. For the renderer an image is global memory plus a uniform buffer of
records (`ImageBlock` in `gpu/vk/renderer.cpp`), at `StageInterface::image_binding`. Render
targets are written back before a program that uses images, as for global memory. Test 22d in
`test_vk_renderer`: two launches in one submission with formatted loads and stores, bytes side by
side, atomics through a handle in a register, and a size query.

## Counters, reports and conditional rendering (since 22 Dec 2026)

- `gpu/vk/counters.h`: samples passed (precise occlusion queries) and the invocation and primitive
  counters (pipeline statistics). Each draw has its own queries; results are added when the batch
  has run. A report takes its place among the recorded work and is written then, so a guest that
  asks for many occlusion queries does not wait for each. Reading a report's memory first submits
  the batch.
- A kind of counter starts when the guest first clears or reports it, because deko3d leaves the
  hardware's counters on. `SET_STATISTICS_COUNTER` is not consulted (deko3d never writes it and
  still reports the counters; the register's start value is not documented).
- Primitives out of the clipper and pixel invocations depend on the Vulkan driver, as they do on
  the GPU. Zcull statistics are 0: NEXUS culls nothing that way.
- `SET_RENDER_ENABLE`: modes never, always, value not zero, two reports equal or not (64-bit values
  16 bytes apart; nouveau's use), and the override. It applies to draws, clears, launches and
  copies of the engine it is set on.
- Refused: clocks, clean-target reports, vertex streams above 0.

## Transform feedback (since 22 Dec 2026)

With `VK_EXT_transform_feedback`. The guest's layout (which attribute goes to which word of each
of the four buffers) is compiled into the last program before rasterisation; attributes that
Vulkan cannot capture where they are (the position, one captured twice) are written to an output
of their own. A draw captures into buffers of its own, filled with the guest's bytes first, and is
waited for, because the next draw continues where it ended. `DRAW_AUTO`, the counters (written,
needed, their difference, bytes) and draws with the rasteriser off work. Refused: vertex streams
above 0, line loops, quads and polygons, buffers above 64 MiB. Test 25c in `test_vk_renderer`.

## Running guest programs with the renderer

`nexus_run --vulkan` attaches the Vulkan renderer to the GPU (`NEXUS_VK_DEVICE` picks a device by
name). `--frames DIR` writes each frame the display shows (vi) to `DIR/frame_N.ppm`, on the local
computer only. It handles RGBA/RGBX/BGRA 8-bit buffers, pitch or block-linear. Without
`--vulkan`, the first draw still stops the run with a gap.

## Presenting frames in a host window (since 22 Dec 2026)

`gpu/vk/presenter.h` shows the frames the display (vi) hands out in a host window, through a
Vulkan swapchain. `host/window.h` is the window: XCB on Linux (`host/window_xcb.cpp`, built when
CMake finds `xcb/xcb.h` and libxcb), Win32 on Windows (`host/window_win32.cpp`), and otherwise a
stub that refuses with a reason (`host/window_none.cpp`). The device is created with the window's
instance extensions and `VK_KHR_swapchain` (`DeviceOptions::instance_extensions`, `swapchain`).

Each frame:
1. `ConvertFrame` turns the guest buffer into RGBA8: RGBA, RGBX (alpha set to 255) and BGRA
   (swapped) and the three 16-bit formats, pitch or block-linear, after the buffer's crop, with its transform (flips and
   turns). Other formats are refused with a message.
2. The pixels go through a staging buffer into a source image. The swapchain image is cleared to
   black, and the frame is blitted into it, scaled to fit with its aspect ratio kept and centred
   (linear filtering when scaled and the format allows it, nearest otherwise).
3. The image is presented (FIFO). A resized window, `VK_ERROR_OUT_OF_DATE_KHR` or
   `VK_SUBOPTIMAL_KHR` makes the next frame rebuild the swapchain.

Work is serialised with the renderer's own submissions on the same device (`Device::Submit`), and
presentation waits on no semaphores: the copy has finished before the present is queued.

`nexus_run --window` (with or without `--vulkan`) creates a 1280x720 window and shows every frame
in it. Closing the window ends the run immediately (`_Exit`): the runtime has no way to stop a
running guest from outside yet.

Not done: the guest's frame timing (each frame is presented when vi shows it, FIFO paces the
host), HDR and colour spaces.

Tests:
- `test_vk_present`: conversion checks (block-linear, crop, BGRA, RGBX, refusals), then a real
  64x32 window. A block-linear frame is presented and read back from the X server pixel for pixel,
  and a 64x16 BGRA frame is checked for its letterbox bars. Without a display it skips (exit 77);
  `NEXUS_REQUIRE_DISPLAY=1` makes a missing display a failure (CI runs it under Xvfb).
- `NEXUS_IPC_WINDOW=1 test_ipc`: the frames a libnx client queues through vi's buffer queue are
  shown in a 64x16 window and read back; each must match exactly (`ok: window: 2 of 2 frames ...`).
  This needs the GCC build, where libnx's `buffer_producer.c` compiles.
- Mutation checks (22 Dec 2026): removing the vertical centring and removing the BGRA swap failed
  `test_vk_present`; moving the blit one pixel right failed the `test_ipc` window check.

## Validation

**Khronos' validation layer** (since 23 Dec 2026, workflow `nexus-vulkan-check`, `.github/scripts/validation.sh`): the renderer's own
tests, the random work of `test_vk_residency`, the presenter, and in `nexus-homebrew` the whole programs run with every Vulkan
call checked, synchronisation validation included. The first run found one error: programs compiled for a cache that is not
kept on disk declared `DenormPreserve` on devices without it (`Renderer::NewShaderCache` now gives them the device's own
configuration). A software driver forgives such errors, a graphics card's driver need not.

`tests/test_draw.c` runs inside `test_ipc` (8 checks), with libnx's own nvdrv client code
(host-compiled, unmodified). The steps:

1. Create nvmap buffers for the colour target, the programs, the vertex stream, a constant
   buffer and the pushbuffer.
2. Set up an nvhost-as-gpu address space with GPU mappings, and an nvhost-gpu channel with a
   GPFIFO and the 3D class.
3. Submit, with `SUBMIT_GPFIFO`, a pushbuffer that sets up the 3D engine and draws a triangle.

NEXUS's command processor runs the pushbuffer, the shader compiler compiles the programs, and
the renderer draws into the colour target in guest memory. Every pixel is compared. This is the
whole path a game's draw takes, from the nvdrv ioctls to pixels in guest memory. It runs on
lavapipe in CI (`shader-vulkan` job) and locally, and it is skipped where no Vulkan device
exists. It is host-compiled libnx driving NEXUS's services, not guest code on NEXUS's CPU.

`tests/test_texture.cpp` (26 checks, host only) decodes TIC and TSC fields at open-gpu-doc's
positions and checks texture layouts against examples worked by hand from envytools' rules:

- three levels and three layers of a 64×64 A8B8G8R8 texture;
- a DXT1 texture that is not a multiple of the block size;
- auto-sizing;
- the refusals.

`tests/test_vk_renderer.cpp`: 81 checks on lavapipe, locally (`VK_ICD_FILENAMES=/opt/lavapipe/lvp_icd.json`)
and in CI (`shader-vulkan` job). Draws go through pushbuffers into the 3D engine, are compiled by
NEXUS's compiler and are drawn by the renderer into guest memory. The test then reads guest
memory back:

- **Pitch A8B8G8R8 target:** every pixel of a 64×32 target matches the interpolated colour
  within 1/255. Alpha comes from a constant buffer. Drawing again reuses the pipeline.
- **Block-linear target** (two-GOB blocks) with a scissor rectangle: pixels inside match, and
  every pixel outside keeps its old bytes.
- **Colour write mask** with alpha off: the colour is written and alpha keeps its old bytes.
- **RF32_GF32_BF32_AF32 target:** interpolation within 1e-4.
- Dual-source blending and an unmapped format (Z8R8G8B8) are refused with gaps that name them.
- **Clears and blending:**
  - A colour clear limited to the clear rectangle: inside, the clear colour; outside, the old
    bytes.
  - Then a draw blended with SRC_ALPHA / ONE_MINUS_SRC_ALPHA, checked per component against the
    expected mix.
- **Depth, S8Z24 and ZF32:**
  - A clear of colour, depth (0.625) and stencil (0x5A).
  - A draw at z 0.5 with LESS: every pixel is drawn, depth 0.5 is written to within one 24-bit
    step, and the stencil is kept.
  - A draw at z 0.75 changes no pixel.
- **Compute:** a QMD launch of 64 threads (pushbuffer on the compute subchannel). Each thread:
  1. loads `in[i]` through a base pointer in constant buffer 0;
  2. stores it to shared memory;
  3. waits at BAR.SYNC;
  4. writes its neighbour's word to `out[i]`. The last thread reads past the declared 256
     bytes and writes 0.

  Every output word is checked, and so is the QMD's semaphore release.
- **Compute device limits** (lavapipe reports blocks of 1024 threads, grids of 65535 per
  dimension and 32768 bytes of shared memory):
  - Shared memory of exactly the device's limit: 64 threads store, add atomically and load at
    the last words, and also outside the declared size. Every in-range result is right, the
    out-of-range load and atomic give 0, and the out-of-range store changes nothing. One word
    more than the limit is refused, naming `maxComputeSharedMemorySize`.
  - A block of one thread more than `maxComputeWorkGroupInvocations` is refused, and so is a
    block with no threads.
  - A grid of 65537 blocks (two more than the device allows): each block adds its `ctaid.x` and
    1 atomically. The sum (2147516416) and the count are exact, so the second dispatch kept the
    block indices.
  - `test_vk_limits` (no device) checks the same functions with the Vulkan specification's
    required minimum limits: block and shared-memory edges, descriptors per stage and per set,
    and grid splitting (every block exactly once, the 32-bit QMD width without overflow, a zero
    maximum without an endless loop).
  - Mutation checks: splitting without the base fails both tests; removing the thread-count
    check fails both (lavapipe then ran the oversized block without complaint, which is the
    invalid submission this prevents).
- **Global memory beyond the old 64 MiB window** (in place on lavapipe, and copies on a second
  device created without host import):
  - GPU mapping A is 80 MiB of the real memory manager, in two blocks (48 + 32 MiB). Mapping B
    (1 MiB of another memory) follows it directly; after B nothing is mapped.
  - One launch:
    - loads at 70 MiB and stores the value at 72 MiB;
    - adds 5 atomically at 75 MiB (old value checked);
    - loads the first byte of the second block's run (48 MiB, exactly a range's base);
    - stores into B across the end of A;
    - reads and writes the unmapped range (the read gives 0; the store is dropped).
  - In place, also: a store through a pointer loaded from memory (untraced) lands. A guest
    write between two launches is seen without copies or a new table. After the 32 MiB block is
    unmapped, the atomic at 75 MiB hits a hole, and the block's memory is released after the
    new table (weak pointer checked).
  - Copies: the same in-mapping results; the untraced pointer is refused.
  - `test_memory` checks the host runs (block changes, holes, non-contiguous offsets, clipping),
    64 KiB alignment, the generations (unique across address spaces; Protect keeps them) and
    that a run's owner keeps a block alive.
  - Mutation checks:
    - `<` for `<=` in the binary search fails the range-base load;
    - ignoring guest memory generations fails the unmap checks;
    - loads without the miss check fail the unmapped read (copies).
  - The compute and graphics shader fuzzers (about 3,000 and 500 random programs) still match
    the IR interpreter with the new table layout.
- **Surface cache:** in one submission, a red clear of a pitch target; an inline-to-memory
  write of one pixel into it (the dirty target must first be written back); a green scissored
  clear (the changed guest bytes must be uploaded). Then, in a second submission, a CPU write of
  one pixel and a blue scissored clear. Checked:
  - every pixel region;
  - one image created and reused;
  - the write-back and upload counts;
  - the surfaces dropped with their address space.

  Mutation checks:
  - an access hook that does not flush fails three checks;
  - skipping the comparison with guest memory fails four checks, two of them in older tests
    that rewrite guest memory between draws;
  - no synchronisation at the end of a run fails most of the suite.
- **Facing:** the full-screen triangle winds clockwise in framebuffer coordinates.
  - CW front with cull back draws it, and CCW front with cull back culls it.
  - Cull front draws it, and cull front-and-back draws nothing.
  - A negative viewport Y scale, or FLIP_Y, reverses the result.
  - The lower-left origin and an unknown front-face value are refused.
  - Two-sided stencil writes the front reference (0x11) under CW and the back reference (0x22)
    under CCW.
  - The front-face input, written to an R32_UINT target, is all ones for front, 0 for back, and
    all ones again with the viewport flipped.
  - Mutation checks: ignoring FLIP_Y fails two checks; giving the back face the front's stencil
    state fails one.
- **Batching:**
  - a clear and then a compute launch that reads the cleared target through global memory in
    the same submission (the target must be written back first);
  - a compute launch's store followed by an inline-to-memory write to the same word (the batch
    must run before the engine writes);
  - ten clears in one submission are at most two batches.
  - Mutation checks: no write-back before in-place global work fails the first; an access hook
    that does not submit the batch fails the second.
  - The barrier between operations is not tested: lavapipe runs work in order regardless.
- **Compute textures:** an 8x4 grid of 8x8 blocks; each thread fetches its texel of a 64x32
  block-linear RGBA8 texture with TLDS.LZ (handle through constant buffer 2 with the bindless
  slot) and stores the four floats with STG.128. Every component is checked. A cube map for
  the program's 2D fetch is refused with the texture named. Mutation checks: dropping the
  texture upload in Dispatch, and ignoring the QMD's `SAMPLER_INDEX` bit, both fail the test.
- **Global memory:** a pixel program reads its colour through a base pointer in constant buffer
  3 and adds 1 atomically per pixel at base + 16. Every pixel has the colour, and the count that
  comes back to guest memory is exactly the pixel count (2048). `test_shader_ops` checks the
  tracing: across a branch it is traced; two different bases meeting in one register, and an
  address from S2R, are not.
- **Logic operation:** XOR of a red pixel with old bytes 0x0F, checked on every pixel.
- **Alpha test:** alpha 0.25 against GREATER 0.2 (every pixel drawn), GREATER 0.3 (every pixel
  killed) and the D3D-numbered LESS 0.3 (every pixel drawn). The SPIR-V is also checked by
  spirv-val in CI (`fragment_alpha_test`).
- **Stencil:**
  - A stencil-only clear inside a rectangle, then a draw with EQUAL 0x5A and
    increment-on-pass: pixels and stencil (0x5B) change inside the rectangle only, and depth is
    kept.
  - Two-sided stencil with a different back face is refused, and so is a pixel program that
    reads the front face.
- **Indexed draws:**
  - 16-bit indices with a first index of 1 and a base vertex of 2;
  - the 8-bit packed form as a triangle strip with a primitive restart, drawn as instance 0 and
    then instance 1;
  - inline 2x16 indices with the base vertex.

  Every pixel is checked. A restart with a list topology, and indices past the limit, are
  refused.
- **Textures:** a pixel program samples handle 3 through the bindless constant buffer.
  - A two-level 64×32 block-linear A8B8G8R8 texture, written into guest memory by hand (not
    through NEXUS's layout code): every pixel equals its texel at level 0. With the view starting
    at level 1, every pixel equals level 1's texel (x/2, y/2), which checks the level offset and
    the auto-sized block height.
  - A pitch texture with red and blue swapped by the header's sources.
  - An R32 UINT texture read into an RU32x4 target: the texel bits come through unchanged, as
    (texel, 0, 0, 1). Linear filtering of it is refused.
  - A 16×16 cube map with one colour per face. A pixel program (TEX.LZ cube) samples it in six
    directions, one per face, and every pixel shows the right face. Because the face order is
    assumed, this checks NEXUS against Vulkan's convention, not against the hardware.
  - A cube map bound to a 2D sampler is refused, and so is an OpenGL-clamp sampler.

Mutation checks:

- Flipping the viewport's Y direction fails 4 checks.
- Reading block-linear targets as if they had one-GOB blocks fails 3.
- Dropping the base vertex fails 2.
- Decoding S8Z24 as Z24S8 fails the depth check.
- Not auto-sizing texture level blocks fails the level-1 texture check and 4 layout checks.
- Turning primitive restart off is **not** caught. Without a restart the strip reads vertex
  0xFFFF, which lies outside the stream, and that is undefined in Vulkan. The restart test
  therefore only shows that the strip is drawn correctly with a restart. The test also passes under ASan and UBSan (GCC).
LeakSanitizer is off for it, because the leaks it reports come from lavapipe's LLVM.

## Showing a frame (since 22 Dec 2026)

The display service hands over where the frame is, not its bytes (`horizon::PresentedFrame`). When a render
target with exactly that layout is newer than guest memory (`VulkanRenderer::FindFrame`), the presenter copies
the target's image on the device; otherwise it reads and converts guest memory. Screenshots read guest memory,
which brings the picture back first. Buffer transforms: mirroring (1, 2) and the quarter turn (4), checked with
`test_vk_present`; the quarter turn always goes through the CPU.

## Pipelines made in the background (24 Dec 2026)

With NEXUS's setting "Compile shaders in the background while playing" (`use_asynchronous_shaders`), a pipeline that is not there is made by helper
threads (a third of the processor's threads, 1 to 6) and the draw is left out until it is ready. Only draws that a game repeats with every picture may be
left out: a depth test, a colour target, more than six vertices, no writes to memory, no transform feedback. That a draw with a depth test belongs to the
scene, and a small one may be the only one, is the rule of thumb that yuzu and its descendants use; the code is NEXUS's own. The renderer waits a millisecond
for what the driver's cache has. Known limit: a scene that is drawn once into a texture and kept (a portrait, a reflection) can lack a piece;
turning the setting off avoids it. The translation of the shader itself still happens at the draw.

Test: `test_vk_renderer` ("a pipeline made in the background"). `independent_performance.txt` counts the draws left out.
