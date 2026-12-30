// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>

namespace nexus {
std::size_t SmallMemory(); // bytes that small objects have or had (small_memory.cpp); 0: the system's heap has them
} // namespace nexus
