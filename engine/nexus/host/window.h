// SPDX-License-Identifier: GPL-3.0-or-later
// A window on the host to present frames in (gpu/vk/presenter.h). XCB on Linux (X11, and XWayland
// on Wayland desktops and the Steam Deck), Win32 on Windows. Original NEXUS code.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include <vulkan/vulkan_core.h>

#include "common/types.h"

namespace nexus::host {

class Window {
public:
    // Creates and shows a window with a client area of `width` x `height`; null with `why` when the
    // window system is not available (no display, or NEXUS built without window support).
    static std::unique_ptr<Window> Create(const std::string& title, u32 width, u32 height, std::string& why);
    // The Vulkan instance extensions a surface on this window system needs (VK_KHR_surface first).
    static std::vector<const char*> VulkanExtensions();
    virtual ~Window() = default;

    // Handles the window system's pending events; false once the user has closed the window.
    virtual bool Poll() = 0;
    // The client area's current size in pixels.
    virtual void Size(u32& width, u32& height) const = 0;
    virtual VkResult CreateSurface(VkInstance instance, PFN_vkGetInstanceProcAddr gipa, VkSurfaceKHR* out) = 0;
    // What the window system shows in the client area, as 0xAARRGGBB words (alpha undefined),
    // row by row; for tests. False where not supported.
    virtual bool ReadPixels(std::vector<u32>& out, u32& width, u32& height) { (void)out; (void)width; (void)height; return false; }
};

} // namespace nexus::host
