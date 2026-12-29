// SPDX-License-Identifier: GPL-3.0-or-later
// SET_FILL_VIA_TRIANGLE_MODE_FILL_BBOX (OpenGL's and Vulkan's NV_fill_rectangle): each triangle covers the whole
// rectangle around it, its attributes continued over the plane they lie in. NEXUS puts a geometry program between the
// guest's programs, which any device with geometry shaders runs. Original NEXUS code.
#pragma once

#include <array>
#include <vector>

#include "common/types.h"
#include "gpu/shader/shader_header.h"

namespace nexus::gpu::shader {

// The geometry program, header and code, in the guest's own machine language, so that it is compiled and kept as any
// other. components: the generic outputs of the program before (CompiledShader::generic_outputs); flat: those that the
// pixel program does not interpolate, which come from the first vertex or the last.
std::vector<u8> FillRectangleProgram(const std::array<u32, kVaryingWords>& components, const std::array<u32, kVaryingWords>& flat, bool provoking_last);

// Tessellation without a control program (OpenGL and the console allow it, Vulkan does not): the patch's vertices go on as
// they are, with the levels of the 3D engine's registers (four at the sides, two inside).
std::vector<u8> PassControlProgram(const std::array<u32, kVaryingWords>& components, u32 vertices, const std::array<u32, 6>& levels);

} // namespace nexus::gpu::shader
