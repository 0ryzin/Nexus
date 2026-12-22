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
    // The keyboard as a Switch controller, from the keys held in this window (KeyboardInput):
    // HidNpadButton bits and the sticks (left x, y, right x, y; -32767..32767; up is positive).
    void Input(u64& buttons, i32 sticks[4]) const;
    // The window's native handle (HWND on Windows, the X window id elsewhere); 0 if none.
    virtual uintptr_t Native() const { return 0; }

protected:
    // Keys as the window systems report them, translated to these (window_*.cpp).
    enum Key : u32 { KUp, KDown, KLeft, KRight, KA, KB, KX, KY, KL, KR, KZL, KZR, KPlus, KMinus,
                     KStickUp, KStickDown, KStickLeft, KStickRight, KCount };
    void SetKey(Key k, bool down) { if (k < KCount) keys_[k] = down; }

private:
    bool keys_[KCount] = {};
};

// The default keyboard layout (docs/stage2/RENDERER.md, "Presenting frames"): arrows D-pad;
// X A, Z B, S X, A Y; Q L, W R, 1 ZL, 2 ZR; Enter Plus, Backspace Minus; I/J/K/L the left stick.

} // namespace nexus::host
