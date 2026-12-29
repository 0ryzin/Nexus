// SPDX-License-Identifier: GPL-3.0-or-later
// Tables of colours (volumes that a game draws once and looks every pixel up in) worked out on the processor. Original NEXUS code.
//
// The game's own vertex and pixel programs run in the interpreter (gpu/shader/ir_interp.h) for every texel. NEXUS does so
// only when what the graphics card drew cannot be a table: every texel the same. A wrong one of those colours the whole
// picture for as long as the game runs. That it happened is always told.
#pragma once

#include <string>
#include <vector>

#include "gpu/renderer.h"
#include "gpu/vk/surfaces.h"

namespace nexus::gpu::vk {

// How many texels of two 10-bit tables are not about the same.
u32 TexelsApart(const ColorSurface& c, const std::vector<u8>& a, const std::vector<u8>& b);

// Whether a draw is of the kind that can be run here: triangles over a small volume, programs without textures and memory.
bool CanRunTable(const DrawCall& d, const ColorSurface& c);
// Whether every texel of the volume (as it lies in memory) is the same.
bool Uniform(const ColorSurface& c, const std::vector<u8>& volume);
// Whether a volume of 10-bit colours can be a table that a game grades its picture with: black to white from one corner to the other,
// and more red, green and blue along its three sides.
bool GradesColours(const ColorSurface& c, const std::vector<u8>& volume);
// Runs the draw into `volume` (as it lies in memory, with what was there before). `told`: what the vertices came to, and a
// texel, for the report. False: it could not be run (`told` says why).
bool RunTable(const DrawCall& d, const ColorSurface& c, AddressSpace& as, std::vector<u8>& volume, std::string& told);
// A table for 10-bit colours of 32 x 32 x 32 that changes no colours, as Unreal Engine looks it up: by the logarithm of the light
// (14 stops, middle grey 0.18 at 444 of 1023), giving display colours divided by 1.05.
bool NeutralTable(const ColorSurface& c, std::vector<u8>& volume);

// For the report: where the first triangle's corners come to by the vertex program (run on the processor), what the pixel program
// makes of its middle if every texture were white, and the registers that can keep a triangle from the picture.
// `box`: where its vertices (at most 256 of them are looked at) lie on the target: left, top, right, bottom.
std::string DescribeDraw(const DrawCall& d, AddressSpace& as, float box[4], bool& inside); // (inside: every depth is between the planes, or on one)

} // namespace nexus::gpu::vk
