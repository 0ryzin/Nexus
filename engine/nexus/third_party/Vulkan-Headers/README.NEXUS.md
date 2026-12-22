# Vulkan-Headers (vendored)

- Source: https://github.com/KhronosGroup/Vulkan-Headers
- Commit: 27673755cc88467e5d201001df7152475275a97f (10 Dec 2026)
- Files: `include/vulkan/vulkan.h`, `vulkan_core.h`, `vk_platform.h`, `vulkan_xcb.h` and `vulkan_win32.h` (window
  surfaces for presentation, added 22 Dec 2026 from the same commit), `include/vk_video/*`, unmodified.
- Licence: Apache-2.0 OR MIT (SPDX identifier in each header; `LICENSE.md`, `LICENSES/`).
  NEXUS uses them under the MIT terms; both are compatible with NEXUS's GPL-3.0.
- Use: type and constant definitions for NEXUS's Vulkan renderer, compiled with
  `VK_NO_PROTOTYPES`; Vulkan itself is loaded at run time (`gpu/vk/loader.cpp`).
