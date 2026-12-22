// SPDX-License-Identifier: GPL-3.0-or-later
// From a frame the display service shows to one the Vulkan presenter takes. Original NEXUS code.
#pragma once
#include "gpu/vk/presenter.h"
#include "gpu/vk/renderer.h"
#include "horizon/services.h"

namespace nexus::horizon {

// The frame with its pixels in guest memory (screenshots, frames the renderer does not have).
inline gpu::vk::GuestFrame WithPixels(const PresentedFrame& f) {
    gpu::vk::GuestFrame g;
    g.width = f.width; g.height = f.height; g.pitch = f.pitch; g.format = f.format; g.layout = f.layout;
    g.block_height_log2 = f.block_height_log2; g.transform = f.transform;
    for (int i = 0; i < 4; ++i) g.crop[i] = f.crop[i];
    g.data = f.Data().data(); g.size = f.Data().size();
    return g;
}

// The frame as the renderer's own image if it is newer than guest memory, otherwise as above.
inline gpu::vk::GuestFrame ForDisplay(const PresentedFrame& f, const gpu::vk::VulkanRenderer* renderer) {
    gpu::vk::GuestFrame g;
    g.width = f.width; g.height = f.height; g.pitch = f.pitch; g.format = f.format; g.layout = f.layout;
    g.block_height_log2 = f.block_height_log2; g.transform = f.transform;
    for (int i = 0; i < 4; ++i) g.crop[i] = f.crop[i];
    if (renderer && f.memory && renderer->FindFrame(*f.memory, f.address, g)) return g;
    return WithPixels(f);
}

} // namespace nexus::horizon
