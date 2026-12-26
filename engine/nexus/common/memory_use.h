// SPDX-License-Identifier: GPL-3.0-or-later
// Where the computer's memory goes, for the performance log: what the larger users of it have at this moment, in bytes.
// Original NEXUS code.
#pragma once
#include <atomic>

#include "common/types.h"

namespace nexus {
struct MemoryUse {
    std::atomic<u64> device_buffers{0}; // the renderer's own buffers that the processor can reach
    std::atomic<u64> taken_in{0};       // guest memory that the graphics driver keeps in place (gpu/vk/global_memory.h)
    std::atomic<u64> code{0};           // the recompiler's code
    static MemoryUse& Of() { static MemoryUse u; return u; }
};
} // namespace nexus
