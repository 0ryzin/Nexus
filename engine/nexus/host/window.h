// SPDX-License-Identifier: GPL-3.0-or-later
// A window on the host to present frames in (gpu/vk/presenter.h): one of its own, or a part of another
// program's window (the NEXUS window), which it fills and follows. Also the keyboard and mouse as that
// window sees them (input/keyboard.h). XCB on Linux (X11, and XWayland on Wayland desktops and the Steam
// Deck), Win32 on Windows. One thread creates, polls and destroys a window. Original NEXUS code.
#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include <vulkan/vulkan_core.h>

#include "common/types.h"
#include "input/keyboard.h"

namespace nexus::host {

struct WindowOptions {
    std::string title;
    u32 width = 1280, height = 720;
    uintptr_t parent = 0; // the native window to draw inside of (HWND, X window id); 0: a window of its own
    bool hidden = false;  // not shown until Show()
};

class Window {
public:
    // Null with `why` when the window system is not available (no display, no such parent, or NEXUS built
    // without window support).
    static std::unique_ptr<Window> Create(const WindowOptions& options, std::string& why);
    static std::unique_ptr<Window> Create(const std::string& title, u32 width, u32 height, std::string& why) { return Create({title, width, height}, why); }
    // The Vulkan instance extensions a surface on this window system needs (VK_KHR_surface first).
    static std::vector<const char*> VulkanExtensions();
    virtual ~Window() = default;

    // Handles the window system's pending events; false once the user has closed the window, or the
    // window it is part of has gone. Keeps a window inside another one the size of that one.
    virtual bool Poll() = 0;
    // The client area's current size in pixels.
    virtual void Size(u32& width, u32& height) const = 0;
    virtual VkResult CreateSurface(VkInstance instance, PFN_vkGetInstanceProcAddr gipa, VkSurfaceKHR* out) = 0;
    // What the window system shows in the client area, as 0xAARRGGBB words (alpha undefined),
    // row by row; for tests. False where not supported.
    virtual bool ReadPixels(std::vector<u32>& out, u32& width, u32& height) { (void)out; (void)width; (void)height; return false; }
    // The window's native handle (HWND on Windows, the X window id elsewhere); 0 if none.
    virtual uintptr_t Native() const { return 0; }

    virtual void Show(bool on) = 0;             // on: in front, with the keyboard
    virtual void SetFullscreen(bool on) = 0;    // a window of its own only
    bool fullscreen() const { return fullscreen_; }
    bool embedded() const { return embedded_; }
    // The game takes the cursor (hidden, only its movement counts) or gives it back.
    virtual void CaptureMouse(bool on) = 0;

    // Where the picture is in the client area (the presenter keeps its shape), for the cursor's place in it.
    void SetPicture(i32 x, i32 y, u32 w, u32 h) { pic_[0] = x; pic_[1] = y; pic_[2] = static_cast<i32>(w); pic_[3] = static_cast<i32>(h); }
    // Keyboard and mouse since the last call.
    input::HostInput TakeInput();

protected:
    // From the window systems' events (window_*.cpp).
    void Key(u32 usage, bool down);             // a USB usage (0: not a key NEXUS knows)
    void Button(u32 bit, bool down);            // input::HostInput's bits
    void Cursor(i32 x, i32 y) { cursor_[0] = x; cursor_[1] = y; }
    void Moved(i32 dx, i32 dy) { seen_.dx += dx; seen_.dy += dy; }
    void Wheel(i32 steps) { seen_.wheel += steps; }
    void Focus(bool on);
    const std::bitset<256>& held() const { return seen_.keys; }
    void StillHeld(u32 usage) { if (usage && usage < 256) seen_.keys[usage] = true; } // (no new press)
    // The USB usage of a key by its number in Linux's evdev, which PC/AT set 1 scan codes share up to 88.
    static u32 UsageOfEvdev(u32 code);
    bool focused() const { return seen_.focused; }
    bool fullscreen_ = false, embedded_ = false;

private:
    input::HostInput seen_;
    std::bitset<256> looked_; // the keys and buttons that the last look found held
    u32 looked_mouse_ = 0;
    i32 cursor_[2] = {-1, -1};
    std::atomic<i32> pic_[4] = {}; // (set where frames are shown, read where input is)
};

} // namespace nexus::host
