// SPDX-License-Identifier: GPL-3.0-or-later
// Values that are the same for every thread of a draw, although the program computes them: made of constant buffer
// words, constants and words of memory whose addresses are such values themselves (a texture's handle out of a table,
// say). The processor works them out before the draw, as Vulkan needs to know the texture by then. Original NEXUS code.
#pragma once

#include <functional>
#include <vector>

#include "gpu/shader/ir.h"

namespace nexus::gpu::shader {

// The steps that make `value` (the last one's result), or none when it depends on anything else.
std::vector<ir::ValueStep> TraceDrawValue(const ir::Program& p, u32 value);

using ReadCbufWord = std::function<bool(u32 slot, u32 offset, u32& word)>;
using ReadMemoryWord = std::function<bool(u64 address, u32& word)>;
// Does the steps. False when a word that is needed cannot be read, or a value is needed that is not known.
bool DrawValue(const std::vector<ir::ValueStep>& steps, const ReadCbufWord& cbuf, const ReadMemoryWord& memory, u32& out);
bool ValidSteps(const std::vector<ir::ValueStep>& steps); // (read from a file)

} // namespace nexus::gpu::shader
