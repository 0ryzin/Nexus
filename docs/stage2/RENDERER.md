# NEXUS Vulkan renderer (GPU step E)

Status: **E1 done, E2 in progress** (16 Dec 2026). The renderer lives in `engine/nexus/gpu/vk/`.
It is not part of any NEXUS release build, and no game has been drawn with it.

Every result on this page comes from **lavapipe** (Mesa's software Vulkan driver, llvmpipe).
That covers both CI and this development workspace, which has a lavapipe ICD at
`/opt/lavapipe/lvp_icd.json`. **Nothing here has run on GPU hardware.**

## What the renderer does (E2)

`VulkanRenderer` implements `gpu::Renderer`. The 3D engine (`gpu/engines.cpp`) compiles each
draw's shaders and passes the draw on in a `DrawCall`, together with the engine's method
registers (`DrawCall::regs`). The renderer then carries out these steps for each draw:

1. **Refuses anything it cannot do yet.** The draw stops with a gap that names the missing piece
   (see the list below). Nothing is skipped silently.
2. **Colour targets.**
   - It reads `SET_CT_SELECT` (count and target list) and, for each target, `SET_COLOR_TARGET_*`
     (address, width, height, format, memory layout).
   - It reads the target's bytes from guest GPU memory, in pitch or block-linear layout
     (`gpu/block_linear.h`), and uploads them to a Vulkan image. The render pass then loads the
     image, so pixels the draw does not touch keep their guest values.
   - After the draw it reads the image back and writes it into guest memory in the target's
     layout, so the guest finds the pixels where the GPU would have put them.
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
8. **Draw.** One `vkCmdDraw` with the draw's first vertex and vertex count. The renderer then
   waits for the GPU.

This first version uploads and reads back every target on every draw and waits each time.
That is correct but slow. Keeping surfaces on the GPU between draws belongs to the texture and
surface cache (E3), and no performance figures are claimed for this version.

The 3D engine now also passes the shader compiler the real types:

- integer vertex attributes (`NUMERICAL_TYPE` SINT/UINT) as integer inputs;
- integer colour targets as integer outputs;
- texture bindings from 6 × 18 = 108 upwards, 32 per stage;
- global memory tables at 108 + 6 × 32 + stage.

## Formats

The colour targets and vertex attribute formats are in `gpu/vk/formats.cpp`:

- **Colour targets:** the 32-, 64- and 128-bit RGBA formats, two-, one- and packed-component
  formats, and sRGB A8B8G8R8/A8R8G8B8.
- **Vertex attributes:** 32/16/8-bit 1–4 components (norm, int, scaled, float where Vulkan has
  it), A2B10G10R10 and B10G11R11.

Formats whose memory layout NEXUS has not confirmed are **not mapped**, and a draw that uses one
stops with a gap that names the format:

- the X formats (X8R8G8B8 and the like);
- the RF32_GF32_BF32_X32 group;
- vertex A8B8G8R8, G8R8, X8B8G8R8 and A8;
- vertex attributes with SWAP_R_AND_B set.

## Refused for now (gaps)

| Refused | When |
|---|---|
| Textures and samplers, global memory | E3 |
| Depth/stencil targets, depth test, stencil test, alpha test | E4 |
| Blending, logic operations | E4 |
| Face culling (the front-face orientation against Vulkan's has to be confirmed first) | E4 |
| Points and lines without a geometry/tessellation stage (point size, line width) | E4 |
| Line loops, quads, quad strips, polygons | needs conversion |
| Instanced draws | E4 |
| Constant vertex attributes (source inactive) | E4 |
| Multisampling, layered rendering (`SET_RT_LAYER`), lower-left window origin / Y flip | E4 |
| The −1..1 clip depth range; depth ranges outside 0..1; non-positive X viewport scale | E4 |
| Rasterizer discard (`SET_RASTER_ENABLE` false) | E4 |
| Draws without a pixel program or without colour targets | E4 |
| Several targets with `SET_CT_MRT_ENABLE` false | E4 |
| `SET_CT_WRITE` that differs between list position and target number in a reordered `CT_SELECT` | E4 |

Indexed draws are not passed to the renderer yet: the 3D engine handles only non-indexed draws.

## Unconfirmed semantics (assumed, to be checked against hardware or documentation)

- Pitch-layout colour targets: NEXUS takes `SET_COLOR_TARGET_WIDTH` to be the pitch in bytes.
  Neither open-gpu-doc nor envytools' rnndb says so.
- `SET_CT_WRITE(i)` is read by position in the `CT_SELECT` list (see the last gap above).
- Vertex attributes with fewer than four components are filled with (0, 0, 0, 1), as in
  Vulkan.
- Bytes past `SET_VERTEX_STREAM_LIMIT` read as zero.
- A constant buffer that is not bound reads as zero.

## Validation

`tests/test_vk_renderer.cpp`: 13 checks on lavapipe, locally (`VK_ICD_FILENAMES=/opt/lavapipe/lvp_icd.json`)
and in CI (`shader-vulkan` job). Draws go through pushbuffers into the 3D engine, are compiled by
NEXUS's compiler and are drawn by the renderer into guest memory. The test then reads guest
memory back:

- **Pitch A8B8G8R8 target:** every pixel of a 64×32 target matches the interpolated colour
  within 1/255. Alpha comes from a constant buffer. Drawing again reuses the pipeline.
- **Block-linear target** (two-GOB blocks) with a scissor rectangle: pixels inside match, and
  every pixel outside keeps its old bytes.
- **Colour write mask** with alpha off: the colour is written and alpha keeps its old bytes.
- **RF32_GF32_BF32_AF32 target:** interpolation within 1e-4.
- Blending and an unmapped format (X8R8G8B8) are refused with gaps that name them.

Mutation checks: flipping the viewport's Y direction fails 4 checks, and reading block-linear
targets as if they had one-GOB blocks fails 3. The test also passes under ASan and UBSan (GCC).
LeakSanitizer is off for it, because the leaks it reports come from lavapipe's LLVM.
