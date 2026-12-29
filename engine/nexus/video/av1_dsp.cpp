// SPDX-License-Identifier: GPL-3.0-or-later
#include "video/av1_dsp.h"

#include <algorithm>
#include <cstring>
#include <type_traits>
#include <utility>
#if defined(__x86_64__)
#include <immintrin.h> // (a compiler may have AVX2 on for everything)
#endif

#include "common/host_cpu.h"

namespace nexus::video::av1 {
namespace {
#include "video/av1_tables.inc"
#include "video/av1_dsp.inc"
} // namespace

#if defined(__x86_64__)
extern const Dsp* const kAvx2Tables; // av1_dsp_avx2.cpp
#endif
static bool plain;
void UsePlainDsp(bool on) { plain = on; }
const Dsp& DspFor(int bits) {
#if defined(__x86_64__)
    static const bool avx2 = HostHasAvx2Fma();
    if (avx2 && !plain) return kAvx2Tables[bits > 8];
#endif
    return kTables[bits > 8];
}

} // namespace nexus::video::av1
