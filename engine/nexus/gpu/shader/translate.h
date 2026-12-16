// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Maxwell to IR translation. Original NEXUS code.
//
// Each instruction is translated exactly or reported in Program::unsupported with the offset,
// the word and what is missing (an instruction, a form, or a modifier such as a condition-code
// write or a rounding mode). Nothing is dropped or approximated silently; bounded differences
// (flush-to-zero not applied) are listed in Program::notes.
#pragma once

#include "gpu/shader/cfg.h"
#include "gpu/shader/ir.h"
#include "gpu/shader/shader_header.h"

namespace nexus::gpu::shader {

// Compute and test programs: no shader program header.
ir::Program Translate(const Cfg& cfg, const CodeReader& read, u32 local_memory_bytes = 0, u32 shared_memory_bytes = 0);
// Graphics programs: the header decides the stage, the attribute interface and (pixel shaders)
// where the outputs are. An inconsistent header, or an interface NEXUS does not handle yet,
// makes the program unsupported with the reason.
ir::Program Translate(const Cfg& cfg, const CodeReader& read, const ShaderHeader& header);

} // namespace nexus::gpu::shader
