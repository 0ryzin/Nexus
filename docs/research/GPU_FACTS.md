# Facts about the console's graphics driver, read from Lichii (23 Dec 2026)

NVIDIA's class headers name the registers of the console's 3D engine but not what a new channel
holds, nor how games use the parts that homebrew never touches. deko3d answers some of it. For the
rest, the Lichii source (https://github.com/zortos293/Lichii, GPL-3.0, commit `ce9a6ca748bb841702f7b91dbaad85fc187c6cb6`)
was read as a description of what games were found to need.

**Taken: facts only.** No code was copied. The independent engine's code for each item was written
from the statement in this table and checked with tests of its own.

| Fact | Read in | Used in |
|---|---|---|
| Register values that games count on without writing them: colour masks, blend and stencil state, front face and culling, fill mode, point and line size, separate colour outputs, inactive attributes, the layer from the program | `video_core/engines/maxwell_3d.cpp` | `gpu/engines.cpp`, "Start values" in RENDERER.md |
| `SET_WINDOW_ORIGIN` lower left: viewports and scissors follow it, within the surface clip's height; front faces do not change; the program's Y direction is -1 | `renderer_vulkan/vk_rasterizer.cpp`, `vk_pipeline_cache.cpp` | `gpu/renderer.h` `WindowRows` |
| Viewport transform off: positions are pixels of the surface clip, scissors do not apply | the same, `shader_recompiler/ir_opt/position_pass.cpp` | `StageInterface::window_width` |
| DRAW_TEXTURE: registers 0x1080 to 0x10AC, their fixed point formats, the last one draws | `engines/maxwell_3d.h`, `draw_manager.cpp` | `Maxwell3D::DrawTexture` |
| The numbers of `SET_PRIMITIVE_TOPOLOGY` (also in clb197.h) come into force with `SET_PRIMITIVE_TOPOLOGY_CONTROL` | `draw_manager.cpp` | `SeparateTopology` |
| Hardware registers written through the graphics firmware can be left alone | `maxwell_3d.cpp` | `WriteHardwareRegister` |
| Macro SBB subtracts the borrow of the SUB before it | `macro.cpp` | `Mme` |
| Pixel outputs take four registers for a target with any component | `exit_program.cpp` | `shader/translate.cpp` |
| LOD modes 6 and 7 read as bias and level; special registers without a use read 0; FSWZADD's four operations; what F2I gives for a NaN with 64-bit sizes; which VOTE and rounding modes can be left out | `frontend/maxwell/translate/impl` | `shader/translate.cpp` |
| A copy of one line between memory of a block-linear kind and pitch memory shows each GOB row by row (16-byte pieces change places) | `engines/maxwell_dma.cpp` | copy engine in `gpu/engines.cpp` |
| Macro carry after a subtraction means "nothing borrowed" | `macro.cpp` | `Mme` |
| Vertex attribute formats G8R8 and X8B8G8R8 are the byte formats; a disabled vertex stream reads as nothing; lines that are not smooth use the aliased width | `engines/maxwell_3d.h`, `maxwell_to_vk.cpp`, `buffer_cache.h`, `vk_rasterizer.cpp` | `gpu/vk/formats.cpp`, `gpu/vk/renderer.cpp` |
| Texture formats G24R8, G8R24, R32_B24G8 are the depth-stencil formats by their colour names; G4R4 | `texture_cache/format_lookup_table.cpp` | `gpu/texture.cpp`, `gpu/vk/formats.cpp` |
| Drivers: gathers on AMD, Intel and Qualcomm need 1/512 of a texel; AMD's subgroups are wider than a guest warp, each 32 threads stand for one; AMD's own Windows driver should not be asked for 24-bit depth | `vk_pipeline_cache.cpp`, `backend/spirv/emit_spirv_image.cpp`, `emit_spirv_warp.cpp`, `vulkan_device.cpp` | `gpu/shader/spirv.cpp`, `gpu/vk/device.cpp` |

Two places where NEXUS differs on purpose:
- With the lower-left origin, NEXUS mirrors a viewport about the window's height. Lichii's formula gives
  the same rows for viewports that start at row 0 and others for the rest; NEXUS follows the scissor's rule for both.
- DRAW_TEXTURE goes through blending and the write mask, as OpenGL's extension describes. Lichii copies the texels.

None of this has been checked against a console by NEXUS.
