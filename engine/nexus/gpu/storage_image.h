// SPDX-License-Identifier: GPL-3.0-or-later
// Storage images (SULD, SUST, SUATOM, SURED): what the shader compiler is told of an image, and the
// record the compiled program computes its texels' addresses from (gpu/shader/ir.h, ImageWord). Both
// come from the texture header. Original NEXUS code.
#pragma once

#include <string>
#include <vector>

#include "gpu/shader/cache.h"
#include "gpu/texture.h"

namespace nexus::gpu {

// A texture handle's header alone (no sampler: storage images have none). False, with the reason,
// when it cannot be read.
bool ReadTextureHeader(const u32* regs, const ConstantBufferBinding* stage_cbufs, const HandleExprs& exprs, AddressSpace& as, u32 handle, u32 tic[8], std::string& why);

// One image: its shape, and the record of one use of it (what NEXUS cannot do, or an empty string). note: what is not
// confirmed or left out about an image that is used all the same.
u32 ImageShape(const TextureHeader& h);
std::string ImageRecord(const shader::ir::ImageUse& u, const TextureHeader& h, u32 words[shader::ir::kImageWords], std::string* note = nullptr);

// StageInterface::image_shape for every image use of a program (entries of images that cannot be read
// stay unknown: ImageRecords names the reason).
std::vector<u32> ImageShapes(const shader::CompiledShader& sh, const u32* regs, const ConstantBufferBinding* cbufs, AddressSpace& as);

// The records of a program's image uses, shader::ir::kImageWords words each. What NEXUS cannot use gets a record of no
// size, whose loads give 0 and whose stores go nowhere, and a notice. The result is empty, or an error of NEXUS's own: the
// program must have been compiled with the images' shapes.
std::string ImageRecords(const shader::CompiledShader& sh, const u32* regs, const ConstantBufferBinding* cbufs, AddressSpace& as, std::vector<u32>& words, std::vector<std::string>& notices);

} // namespace nexus::gpu
