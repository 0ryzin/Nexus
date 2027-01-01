// SPDX-License-Identifier: GPL-3.0-or-later
// Shows presented guest frames in a host window through a Vulkan swapchain. Original NEXUS code.
//
// A guest frame (the display's buffer, as nvnflinger hands it over) in Android pixel format 1 (RGBA_8888),
// 2 (RGBX_8888, alpha 1), 4 (RGB_565), 5 (BGRA_8888), 6 (RGBA_5551) or 7 (RGBA_4444), NvLayout 1 (pitch) or 3 (block-linear with the buffer's block
// height), cropped to the buffer's crop rectangle and turned as its transform says (flips, then a quarter
// turn clockwise). When the renderer has it as an image (VulkanRenderer::FindFrame), it is copied from there on
// the device; otherwise it is converted on the CPU to RGBA8 rows and uploaded. Then it is blitted to the
// swapchain image, scaled to fit the window with its aspect ratio kept (black around it), with linear
// filtering where the device supports it, or by PictureFilter when the user chose a better filter or smooth edges. The swapchain uses FIFO presentation (always available: the
// display's refresh) and a UNORM format, so the guest's bytes reach the window unchanged. Other formats and
// layouts are refused by name.
#pragma once

#include <string>
#include <vector>

#include "gpu/renderer.h"
#include "gpu/vk/device.h"
#include "gpu/vk/picture_filter.h"
#include "host/window.h"

namespace nexus::gpu::vk {

struct GuestFrame {
    u32 width = 0, height = 0, pitch = 0;
    u32 format = 0;            // Android pixel format
    u32 layout = 0;            // NvLayout: 1 pitch, 3 block-linear
    u32 block_height_log2 = 0;
    i32 crop[4] = {};          // left, top, right, bottom (0s: whole buffer)
    u32 transform = 0;         // NATIVE_WINDOW_TRANSFORM_* (0: none)
    const u8* data = nullptr; // not needed with `image`
    size_t size = 0;
    // the frame on the device, instead: layer `layer` of an image in `image_layout`, whose texels have the
    // guest's four bytes (any format), whole buffer; and what uses it between operations
    VkImage image = VK_NULL_HANDLE;
    u32 layer = 0;
    VkImageLayout image_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkAccessFlags image_access = 0;
};

// The frame as RGBA8 rows (out_w x out_h); false with `why` when it cannot be shown.
bool ConvertFrame(const GuestFrame& f, std::vector<u8>& rgba, u32& out_w, u32& out_h, std::string& why);

class Presenter {
public:
    // How frames are shown (horizon::ConsoleSettings has the numbers). Before the first Present, or at any time from its thread.
    struct Options { u32 vsync = 2, aspect = 0, filter = 1; bool smooth_edges = false; };
    void Set(const Options& o) { stale_ |= o.vsync != options_.vsync; options_ = o; }
    VkPresentModeKHR mode() const { return mode_; }
    // The device must have been created with host::Window::VulkanExtensions() and swapchain = true.
    static std::unique_ptr<Presenter> Create(Device& dev, host::Window& window, std::string& why);
    ~Presenter();
    Presenter(const Presenter&) = delete;
    Presenter& operator=(const Presenter&) = delete;

    // `lock`: what the calling thread holds of the GPU's state (gpu/renderer.h). It is given back while this waits
    // for the window system, so that the guest's cores do not wait for that too.
    std::string Present(const GuestFrame& f, WorkLock* lock = nullptr);
    u64 presented() const { return presented_; }
    u64 from_device() const { return from_device_; } // of those, without the CPU
    // How bright the pictures are that are shown, as far as it is known (of every eighth one, a moment later): the brightest colour of
    // any of 144 pixels spread over it, 0 to 255; -1 before the first. A game that turns black is noticed by it.
    int brightest() const { return brightest_; }
    int strange() const { return strange_; } // of those 144, the ones that are bright without any green: a picture gone wrong
    u64 looked_at() const { return looked_at_; } // which one that was (counted from 1)
    const std::string& filter_problem() const { return filter_problem_; } // why frames are scaled plainly after all

private:
    Presenter(Device& dev, host::Window& w) : dev_(dev), window_(w) {}
    std::string Init();
    std::string CreateSwapchain();
    void DestroySwapchain();
    std::string EnsureSource(u32 w, u32 h, VkFormat format);

    Device& dev_;
    host::Window& window_;
    std::unique_ptr<PictureFilter> filter_;
    std::string filter_problem_;
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
    VkFormat format_ = VK_FORMAT_UNDEFINED;
    VkExtent2D extent_{};
    std::vector<VkImage> images_;
    VkImage src_ = VK_NULL_HANDLE;
    VkDeviceMemory src_memory_ = VK_NULL_HANDLE;
    u32 src_w_ = 0, src_h_ = 0;
    VkFormat src_format_ = VK_FORMAT_UNDEFINED;
    u64 from_device_ = 0;
    bool linear_ = false;
    // The device draws a frame into the window while the next one is made; two at most, so that what is played stays close to what is seen.
    static constexpr u32 kFrames = 2;
    VkSemaphore acquired_[kFrames + 1] = {};     // the window's picture is free
    std::vector<VkSemaphore> drawn_;             // it has the frame (one for each of its pictures)
    u64 frame_ = 0, shown_[kFrames] = {};        // the batches of the last frames
    static constexpr u32 kAcross = 16, kDown = 9;
    void LookBack();
    Device::Buffer pixels_{};
    u64 pixels_batch_ = 0, pixels_frame_ = 0, looked_at_ = 0; // pixels_batch_: 0 while nothing is on its way
    int brightest_ = -1, strange_ = 0;
    bool stale_ = false;
    Options options_;
    VkPresentModeKHR mode_ = VK_PRESENT_MODE_FIFO_KHR;
    u64 presented_ = 0;
    PFN_vkDestroySurfaceKHR destroy_surface_ = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR support_ = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR caps_ = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR formats_ = nullptr;
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR modes_ = nullptr;
    PFN_vkCreateSwapchainKHR create_swapchain_ = nullptr;
    PFN_vkDestroySwapchainKHR destroy_swapchain_ = nullptr;
    PFN_vkGetSwapchainImagesKHR swapchain_images_ = nullptr;
    PFN_vkAcquireNextImageKHR acquire_ = nullptr;
    PFN_vkQueuePresentKHR present_ = nullptr;
};

} // namespace nexus::gpu::vk
