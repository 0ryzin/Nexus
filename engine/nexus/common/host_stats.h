// SPDX-License-Identifier: GPL-3.0-or-later
// What this process uses of the computer, for the performance log. Original NEXUS code.
#pragma once
#include "common/types.h"

namespace nexus {
struct HostStats {
    u64 memory = 0;      // bytes of RAM in use by the process (0: not known)
    double cpu = 0;      // seconds of processor time so far, all threads together
    static HostStats Now();
    static u64 Installed(); // bytes of RAM the computer has (0: not known)
};
} // namespace nexus
