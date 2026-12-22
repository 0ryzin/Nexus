// SPDX-License-Identifier: GPL-3.0-or-later
// The libnx nvidia driver calls deko3d makes, carried out on NEXUS's GPU model in this process (see
// host_nv.cpp). A channel that stops (a NEXUS gap or a channel error) ends the process with the reason. Original NEXUS code.
#pragma once
#include "gpu/gpu.h"

namespace host_nv {
// The GPU every device made from here on uses, and memory for it: `bytes` of zeroed memory whose
// guest addresses are its host addresses. Call before dkDeviceCreate.
void Start(nexus::gpu::Gpu& gpu, size_t bytes);
void* Allocate(size_t size, size_t align); // from that memory (freed all together by Stop)
void Stop();
} // namespace host_nv
