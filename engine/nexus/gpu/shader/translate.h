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

namespace nexus::gpu::shader {

ir::Program Translate(const Cfg& cfg, const CodeReader& read);

} // namespace nexus::gpu::shader
