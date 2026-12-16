// SPDX-License-Identifier: GPL-3.0-or-later
// Guest formats as Vulkan formats: colour targets (SET_COLOR_TARGET_FORMAT) and vertex attributes
// (SET_VERTEX_ATTRIBUTE_A COMPONENT_BIT_WIDTHS and NUMERICAL_TYPE). Values from NVIDIA's
// open-gpu-doc class header clb197.h (MIT); the bit order of each format follows its name there
// (highest component first). Formats whose memory layout NEXUS has not confirmed are not mapped,
// so a draw that uses one stops with a gap instead of guessing. Original NEXUS code.
#pragma once

#include "common/types.h"
#include "gpu/vk/vk.h"

namespace nexus::gpu::vk {

// VK_FORMAT_UNDEFINED when NEXUS does not map the format.
VkFormat ColorTargetFormat(u32 nv_format);
// The attribute register's format (COMPONENT_BIT_WIDTHS 26:21, NUMERICAL_TYPE 29:27, SWAP_R_AND_B 31).
VkFormat VertexAttributeFormat(u32 attribute);
// Size in bytes of a vertex attribute of `format` (0 for an unmapped one).
u32 VertexFormatBytes(VkFormat format);

} // namespace nexus::gpu::vk
