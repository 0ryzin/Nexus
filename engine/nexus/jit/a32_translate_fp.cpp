// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler: AArch32 floating-point and Advanced SIMD instructions (see a32_translate.h). Original NEXUS code;
// the semantics mirror cpu/a32_vfp.cpp and cpu/a32_neon*.cpp.
#include "jit/a32_tr.h"

namespace nexus::jit::a32 {

Result TranslateVfp(Tr&, u32) { return Result::Fallback; }
Result TranslateNeon(Tr&, u32) { return Result::Fallback; }
Result TranslateNeonLdSt(Tr&, u32) { return Result::Fallback; }

} // namespace nexus::jit::a32
