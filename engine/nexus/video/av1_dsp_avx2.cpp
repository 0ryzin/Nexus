// SPDX-License-Identifier: GPL-3.0-or-later
// av1_dsp.inc for processors with AVX2 (this file alone is compiled for them: CMakeLists.txt).
#include "video/av1_dsp.h"

#if defined(__x86_64__)
#include <algorithm>
#include <cstring>
#include <immintrin.h>
#include <type_traits>
#include <utility>

namespace nexus::video::av1 {
namespace {
#include "video/av1_tables.inc"
#include "video/av1_dsp.inc"
} // namespace
extern const Dsp* const kAvx2Tables;
const Dsp* const kAvx2Tables = kTables;
} // namespace nexus::video::av1
#endif
