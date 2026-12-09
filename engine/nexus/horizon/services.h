// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Horizon services (Stage 2): NEXUS's own implementations of Horizon service interfaces,
// written from public documentation (switchbrew). Original NEXUS code. Each service implements the
// commands listed in its file; anything else is reported as a NEXUS gap, never answered with an
// invented result.
#pragma once
#include "kernel/kernel.h"

namespace nexus::horizon {

// Registers the services implemented so far: the "sm:" named port and the services sm: hands out.
void RegisterServices(kernel::Kernel& k);

} // namespace nexus::horizon
