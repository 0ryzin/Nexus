// SPDX-License-Identifier: GPL-3.0-or-later
// The presenter: see presenter.h. Original NEXUS code, written against the Vulkan specification
// (VK_KHR_surface, VK_KHR_swapchain).
#include "gpu/vk/presenter.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "gpu/block_linear.h"

namespace nexus::gpu::vk {

namespace {
// What can be shown of a frame: its format, layout and transform are ones NEXUS has, and the crop rectangle
// within the buffer (all zeros: the whole buffer).
bool Visible(const GuestFrame& f, i32& l, i32& t, u32& w, u32& h, std::string& why) {
    if (!f.format || f.format == 3 || f.format > 7) { why = "presenting pixel format " + std::to_string(f.format) + " is not supported yet"; return false; }
    if (f.layout != 1 && f.layout != 3) { why = "presenting buffer layout " + std::to_string(f.layout) + " is not supported yet"; return false; }
    if (f.transform & ~7u) { why = "presenting with transform " + std::to_string(f.transform) + " is not supported yet"; return false; }
    if (!f.width || !f.height || (!f.data && !f.image)) { why = "an empty frame"; return false; }
    i32 r = static_cast<i32>(f.width), b = static_cast<i32>(f.height);
    l = t = 0;
    if (f.crop[0] || f.crop[1] || f.crop[2] || f.crop[3]) {
        l = std::clamp(f.crop[0], 0, static_cast<i32>(f.width));
        t = std::clamp(f.crop[1], 0, static_cast<i32>(f.height));
        r = std::clamp(f.crop[2], l, static_cast<i32>(f.width));
        b = std::clamp(f.crop[3], t, static_cast<i32>(f.height));
        if (r == l || b == t) { why = "an empty crop rectangle"; return false; }
    }
    w = static_cast<u32>(r - l);
    h = static_cast<u32>(b - t);
    return true;
}
} // namespace

bool ConvertFrame(const GuestFrame& f, std::vector<u8>& rgba, u32& out_w, u32& out_h, std::string& why) {
    i32 l = 0, t = 0;
    u32 w = 0, h = 0;
    if (!Visible(f, l, t, w, h, why)) return false;
    if (!f.data) { why = "an empty frame"; return false; }
    const u32 bytes = f.format == 4 || f.format >= 6 ? 2 : 4; // of a pixel
    const u32 pitch = f.pitch ? f.pitch : f.width * bytes;
    if (pitch < f.width * bytes) { why = "a frame pitch smaller than a row"; return false; }
    const BlockLinear bl{pitch, f.height, 1, f.block_height_log2, 0};
    const u64 need = f.layout == 3 ? bl.size() : u64{pitch} * f.height;
    if (f.size < need) { why = "a frame buffer smaller than its size"; return false; }
    // android's native_window transforms: 1 mirrors left and right, 2 top and bottom, then 4 turns by 90 degrees clockwise
    const bool turn = f.transform & 4;
    out_w = turn ? h : w;
    out_h = turn ? w : h;
    rgba.resize(u64{out_w} * out_h * 4);
    for (u32 y = 0; y < out_h; ++y)
        for (u32 x = 0; x < out_w; ++x) {
            u32 sx = turn ? y : x, sy = turn ? h - 1 - x : y;
            if (f.transform & 1) sx = w - 1 - sx;
            if (f.transform & 2) sy = h - 1 - sy;
            sx += static_cast<u32>(l);
            sy += static_cast<u32>(t);
            const u8* p = f.data + (f.layout == 3 ? bl.Offset(sx * bytes, sy) : u64{sy} * pitch + u64{sx} * bytes);
            u8* o = &rgba[(u64{y} * out_w + x) * 4];
            if (bytes == 2) { // RGB_565, RGBA_5551, RGBA_4444: red in the highest bits, each component widened by its own top bits
                const u32 v = p[0] | p[1] << 8;
                const auto wide = [v](u32 at, u32 bits) { const u32 c = v >> at & ((1u << bits) - 1); return static_cast<u8>(c * 255 / ((1u << bits) - 1)); };
                if (f.format == 4) { o[0] = wide(11, 5); o[1] = wide(5, 6); o[2] = wide(0, 5); o[3] = 0xFF; }
                else if (f.format == 6) { o[0] = wide(11, 5); o[1] = wide(6, 5); o[2] = wide(1, 5); o[3] = wide(0, 1); }
                else { o[0] = wide(12, 4); o[1] = wide(8, 4); o[2] = wide(4, 4); o[3] = wide(0, 4); }
                continue;
            }
            if (f.format == 5) { o[0] = p[2]; o[1] = p[1]; o[2] = p[0]; o[3] = p[3]; }
            else { std::memcpy(o, p, 4); }
            if (f.format == 2) o[3] = 0xFF;
        }
    return true;
}

std::unique_ptr<Presenter> Presenter::Create(Device& dev, host::Window& window, std::string& why) {
    std::unique_ptr<Presenter> p(new Presenter(dev, window));
    why = p->Init();
    if (!why.empty()) return nullptr;
    return p;
}

std::string Presenter::Init() {
    const Functions& f = dev_.fn();
    const VkInstance inst = dev_.instance();
    const VkDevice d = dev_.device();
#define NEXUS_GET_I(var, name) var = reinterpret_cast<PFN_##name>(f.vkGetInstanceProcAddr(inst, #name)); if (!var) return "the Vulkan instance has no " #name
#define NEXUS_GET_D(var, name) var = reinterpret_cast<PFN_##name>(f.vkGetDeviceProcAddr(d, #name)); if (!var) return "the Vulkan device has no " #name
    NEXUS_GET_I(destroy_surface_, vkDestroySurfaceKHR);
    NEXUS_GET_I(support_, vkGetPhysicalDeviceSurfaceSupportKHR);
    NEXUS_GET_I(caps_, vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
    NEXUS_GET_I(formats_, vkGetPhysicalDeviceSurfaceFormatsKHR);
    NEXUS_GET_I(modes_, vkGetPhysicalDeviceSurfacePresentModesKHR);
    NEXUS_GET_D(create_swapchain_, vkCreateSwapchainKHR);
    NEXUS_GET_D(destroy_swapchain_, vkDestroySwapchainKHR);
    NEXUS_GET_D(swapchain_images_, vkGetSwapchainImagesKHR);
    NEXUS_GET_D(acquire_, vkAcquireNextImageKHR);
    NEXUS_GET_D(present_, vkQueuePresentKHR);
#undef NEXUS_GET_I
#undef NEXUS_GET_D
    if (VkResult r = window_.CreateSurface(inst, f.vkGetInstanceProcAddr, &surface_); r) return std::string("creating the window's Vulkan surface: ") + ResultName(r);
    VkBool32 ok = VK_FALSE;
    support_(dev_.physical(), dev_.queue_family(), surface_, &ok);
    if (!ok) return "the Vulkan device's queue cannot present to this window";
    VkFormatProperties fp{};
    fp = dev_.FormatProperties(VK_FORMAT_R8G8B8A8_UNORM);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT)) return "the Vulkan device cannot blit from RGBA8 images";
    linear_ = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
    const VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (VkSemaphore& s : acquired_) if (VkResult r = f.vkCreateSemaphore(d, &si, nullptr, &s); r) return std::string("vkCreateSemaphore: ") + ResultName(r);
    return CreateSwapchain();
}

std::string Presenter::CreateSwapchain() {
    const Functions& f = dev_.fn();
    VkSurfaceCapabilitiesKHR sc{};
    if (VkResult r = caps_(dev_.physical(), surface_, &sc); r) return std::string("vkGetPhysicalDeviceSurfaceCapabilitiesKHR: ") + ResultName(r);
    if (!(sc.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) return "the window's swapchain images cannot be copied to";
    u32 n = 0;
    formats_(dev_.physical(), surface_, &n, nullptr);
    std::vector<VkSurfaceFormatKHR> fmts(n);
    formats_(dev_.physical(), surface_, &n, fmts.data());
    format_ = VK_FORMAT_UNDEFINED;
    VkColorSpaceKHR space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    for (const VkSurfaceFormatKHR& s : fmts)
        if (s.format == VK_FORMAT_B8G8R8A8_UNORM || s.format == VK_FORMAT_R8G8B8A8_UNORM) { format_ = s.format; space = s.colorSpace; break; }
    if (format_ == VK_FORMAT_UNDEFINED) return "the window offers no 8-bit UNORM swapchain format";
    VkFormatProperties fp{};
    fp = dev_.FormatProperties(format_);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) return "the Vulkan device cannot blit to the swapchain format";
    u32 ww = 0, wh = 0;
    window_.Size(ww, wh);
    extent_ = sc.currentExtent.width != 0xFFFFFFFFu ? sc.currentExtent : VkExtent2D{ww, wh};
    extent_.width = std::clamp(extent_.width, sc.minImageExtent.width, sc.maxImageExtent.width);
    extent_.height = std::clamp(extent_.height, sc.minImageExtent.height, sc.maxImageExtent.height);
    if (!extent_.width || !extent_.height) return {}; // minimised: nothing to present to
    VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    ci.surface = surface_;
    ci.minImageCount = sc.maxImageCount ? std::min(sc.minImageCount + 1, sc.maxImageCount) : sc.minImageCount + 1;
    ci.imageFormat = format_;
    ci.imageColorSpace = space;
    ci.imageExtent = extent_;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = (sc.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : sc.currentTransform;
    ci.compositeAlpha = (sc.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                                                                                          : static_cast<VkCompositeAlphaFlagBitsKHR>(sc.supportedCompositeAlpha & -sc.supportedCompositeAlpha);
    // FIFO is the one that every device has
    static constexpr VkPresentModeKHR kModes[4] = {VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_FIFO_RELAXED_KHR};
    modes_(dev_.physical(), surface_, &n, nullptr);
    std::vector<VkPresentModeKHR> modes(n);
    modes_(dev_.physical(), surface_, &n, modes.data());
    mode_ = kModes[options_.vsync & 3];
    if (std::find(modes.begin(), modes.end(), mode_) == modes.end()) mode_ = VK_PRESENT_MODE_FIFO_KHR;
    ci.presentMode = mode_;
    ci.clipped = VK_TRUE;
    ci.oldSwapchain = swapchain_;
    VkSwapchainKHR next = VK_NULL_HANDLE;
    if (VkResult r = create_swapchain_(dev_.device(), &ci, nullptr, &next); r) return std::string("vkCreateSwapchainKHR: ") + ResultName(r);
    DestroySwapchain();
    swapchain_ = next;
    swapchain_images_(dev_.device(), swapchain_, &n, nullptr);
    images_.resize(n);
    swapchain_images_(dev_.device(), swapchain_, &n, images_.data());
    drawn_.assign(n, VK_NULL_HANDLE);
    const VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (VkSemaphore& s : drawn_) if (VkResult r = f.vkCreateSemaphore(dev_.device(), &si, nullptr, &s); r) return std::string("vkCreateSemaphore: ") + ResultName(r);
    stale_ = false;
    return {};
}

void Presenter::DestroySwapchain() {
    if (swapchain_) {
        dev_.HandedOver();
        std::lock_guard<std::mutex> g(dev_.queue_lock());
        dev_.fn().vkDeviceWaitIdle(dev_.device());
        destroy_swapchain_(dev_.device(), swapchain_, nullptr);
    }
    for (VkSemaphore s : drawn_) if (s) dev_.fn().vkDestroySemaphore(dev_.device(), s, nullptr);
    drawn_.clear();
    swapchain_ = VK_NULL_HANDLE;
    images_.clear();
}

Presenter::~Presenter() {
    const Functions& f = dev_.fn();
    std::string why;
    dev_.Flush(why);
    DestroySwapchain();
    filter_.reset();
    if (pixels_.buffer) dev_.DestroyBuffer(pixels_);
    if (src_) f.vkDestroyImage(dev_.device(), src_, nullptr);
    if (src_memory_) f.vkFreeMemory(dev_.device(), src_memory_, nullptr);
    for (VkSemaphore s : acquired_) if (s) f.vkDestroySemaphore(dev_.device(), s, nullptr);
    if (surface_ && destroy_surface_) destroy_surface_(dev_.instance(), surface_, nullptr);
}

std::string Presenter::EnsureSource(u32 w, u32 h, VkFormat format) {
    if (src_ && src_w_ == w && src_h_ == h && src_format_ == format) return {};
    const Functions& f = dev_.fn();
    std::string why;
    dev_.Flush(why);
    filter_.reset(); // (it has a view of the image)
    if (src_) f.vkDestroyImage(dev_.device(), src_, nullptr);
    if (src_memory_) f.vkFreeMemory(dev_.device(), src_memory_, nullptr);
    src_ = VK_NULL_HANDLE;
    src_memory_ = VK_NULL_HANDLE;
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = format;
    ii.extent = {w, h, 1};
    ii.mipLevels = ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (VkResult r = f.vkCreateImage(dev_.device(), &ii, nullptr, &src_); r) return std::string("vkCreateImage (frame): ") + ResultName(r);
    VkMemoryRequirements req;
    f.vkGetImageMemoryRequirements(dev_.device(), src_, &req);
    u32 type = dev_.MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == ~0u) type = dev_.MemoryType(req.memoryTypeBits, 0);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    if (VkResult r = f.vkAllocateMemory(dev_.device(), &ai, nullptr, &src_memory_); r) return std::string("vkAllocateMemory (frame): ") + ResultName(r);
    if (VkResult r = f.vkBindImageMemory(dev_.device(), src_, src_memory_, 0); r) return std::string("vkBindImageMemory (frame): ") + ResultName(r);
    src_w_ = w;
    src_h_ = h;
    src_format_ = format;
    return {};
}

namespace {
void ImageBarrier(const Functions& f, VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst,
                  VkPipelineStageFlags s0, VkPipelineStageFlags s1, u32 layer = 0) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src;
    b.dstAccessMask = dst;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1};
    f.vkCmdPipelineBarrier(cmd, s0, s1, 0, 0, nullptr, 0, nullptr, 1, &b);
}
} // namespace

void Presenter::LookBack() {
    if (!pixels_batch_ || dev_.completed() < pixels_batch_) return;
    const u8* const p = static_cast<const u8*>(pixels_.map);
    int most = 0;
    for (u32 k = 0; k < kAcross * kDown * 4; ++k) if (k % 4 != 3) most = std::max<int>(most, p[k]);
    brightest_ = most;
    strange_ = 0;
    for (u32 k = 0; k < kAcross * kDown; ++k) strange_ += std::min(p[k * 4], p[k * 4 + 2]) > p[k * 4 + 1] + 90;
    looked_at_ = pixels_frame_;
    pixels_batch_ = 0;
}

std::string Presenter::Present(const GuestFrame& frame, WorkLock* lock) {
    struct Released { WorkLock* l; explicit Released(WorkLock* x) : l(x) { if (l) l->Give(); } ~Released() { if (l) l->Take(); } };
    const Functions& f = dev_.fn();
    const VkDevice d = dev_.device();
    std::vector<u8> rgba;
    u32 w = 0, h = 0;
    std::string why;
    i32 left = 0, top = 0;
    const bool on_device = frame.image && !(frame.transform & ~3u) && (frame.format < 3 || frame.format == 5);
    if (on_device) {
        if (!Visible(frame, left, top, w, h, why)) return "present: " + why;
    } else if (!ConvertFrame(frame, rgba, w, h, why)) {
        return "present: " + why;
    }
    if (std::string e = EnsureSource(w, h, on_device && frame.format == 5 ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM); !e.empty()) return "present: " + e;
    dev_.BeginOperation(); // (a game that never draws has no other operations: buffers of earlier frames would never be used again)
    Device::Buffer staging;
    if (!on_device) {
        if (!dev_.Transient(rgba.size(), 16, staging, why)) return "present: " + why;
        std::memcpy(staging.map, rgba.data(), rgba.size());
    }
    // the picture into an image of the presenter's own, while the target is certain to be there
    if (!dev_.As("a picture for the window").Record([&](VkCommandBuffer cmd) {
        ImageBarrier(f, cmd, src_, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                     VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        if (on_device) { // the texels' bytes as they are, whatever the target's format is called
            ImageBarrier(f, cmd, frame.image, frame.image_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, frame.image_access, VK_ACCESS_TRANSFER_READ_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, frame.layer);
            VkImageCopy c{};
            c.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, frame.layer, 1};
            c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.srcOffset = {left, top, 0};
            c.extent = {w, h, 1};
            f.vkCmdCopyImage(cmd, frame.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, src_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
            ImageBarrier(f, cmd, frame.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, frame.image_layout, VK_ACCESS_TRANSFER_READ_BIT, frame.image_access,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, frame.layer);
        } else {
            VkBufferImageCopy c{};
            c.bufferOffset = staging.offset;
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageExtent = {w, h, 1};
            f.vkCmdCopyBufferToImage(cmd, staging.buffer, src_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        }
        ImageBarrier(f, cmd, src_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                     VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    }, why)) return "present: " + why;
    dev_.DestroyBuffer(staging);

    if (stale_ || !swapchain_) {
        const Released r(lock);
        if (std::string e = CreateSwapchain(); !e.empty()) return "present: " + e;
        if (!swapchain_) return {}; // minimised
    }
    u32 index = 0;
    if (!dev_.WaitFor(shown_[frame_ % kFrames], why)) return "present: " + why;
    const VkSemaphore acquired = acquired_[frame_ % (kFrames + 1)];
    {
    const Released released(lock);
    for (int attempt = 0;; ++attempt) {
        const VkResult r = acquire_(d, swapchain_, UINT64_MAX, acquired, VK_NULL_HANDLE, &index);
        if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) break;
        if (r == VK_ERROR_OUT_OF_DATE_KHR && attempt == 0) {
            if (std::string e = CreateSwapchain(); !e.empty()) return "present: " + e;
            if (!swapchain_) return {};
            continue;
        }
        return std::string("present: vkAcquireNextImageKHR: ") + ResultName(r);
    }
    }
    // fit the window; the picture has its own shape unless the user wants another
    static constexpr double kShapes[5] = {0, 4.0 / 3, 21.0 / 9, 16.0 / 10, 0};
    const u32 aspect = std::min(options_.aspect, 4u);
    const double shape = aspect == 4 ? double(extent_.width) / extent_.height : aspect ? kShapes[aspect] : double(w) / h;
    const double fit = std::min<double>(extent_.width, extent_.height * shape);
    const i32 dw = std::max(1, static_cast<i32>(std::lround(fit))), dh = std::max(1, static_cast<i32>(std::lround(fit / shape)));
    const i32 dx = (static_cast<i32>(extent_.width) - dw) / 2, dy = (static_cast<i32>(extent_.height) - dh) / 2;
    window_.SetPicture(dx, dy, static_cast<u32>(dw), static_cast<u32>(dh));
    const VkImage dst = images_[index];
    const bool same = dw == static_cast<i32>(w) && dh == static_cast<i32>(h);
    const ScaleFilter filter = FilterFor(options_.filter);
    bool filtered = filter_problem_.empty() && (options_.smooth_edges || (!same && filter != ScaleFilter::Nearest && filter != ScaleFilter::Bilinear));
    if (filtered) {
        if (!filter_) filter_ = std::make_unique<PictureFilter>(dev_);
        // (the CPU's conversion has turned the picture already)
        filter_problem_ = filter_->Prepare({src_, src_format_, w, h, static_cast<u32>(dw), static_cast<u32>(dh), same ? ScaleFilter::Nearest : filter, options_.smooth_edges,
                                            on_device && (frame.transform & 1), on_device && (frame.transform & 2)});
        filtered = filter_problem_.empty();
    }
    LookBack();
    const bool look = !pixels_batch_ && presented_ % 8 == 0 && (pixels_.buffer || dev_.CreateBuffer(kAcross * kDown * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, pixels_, why, true));
    const bool ok = dev_.As("a picture for the window").Record([&](VkCommandBuffer cmd) {
        if (look) {
            VkBufferImageCopy at[kAcross * kDown]{};
            for (u32 k = 0; k < kAcross * kDown; ++k) {
                at[k].bufferOffset = VkDeviceSize{4} * k;
                at[k].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                at[k].imageOffset = {static_cast<i32>((k % kAcross * 2 + 1) * u64{w} / (2 * kAcross)), static_cast<i32>((k / kAcross * 2 + 1) * u64{h} / (2 * kDown)), 0};
                at[k].imageExtent = {1, 1, 1};
            }
            f.vkCmdCopyImageToBuffer(cmd, src_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, pixels_.buffer, kAcross * kDown, at);
            VkMemoryBarrier m{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
            f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &m, 0, nullptr, 0, nullptr);
        }
        ImageBarrier(f, cmd, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                     VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT); // (after the stage that waits for `acquired`)
        const VkClearColorValue black{{0.0f, 0.0f, 0.0f, 1.0f}};
        const VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        f.vkCmdClearColorImage(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &all);
        ImageBarrier(f, cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                     VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        if (filtered) filter_->Record(cmd);
        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = filtered ? VkOffset3D{dw, dh, 1} : VkOffset3D{static_cast<i32>(w), static_cast<i32>(h), 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.dstOffsets[0] = {dx, dy, 0};
        blit.dstOffsets[1] = {dx + dw, dy + dh, 1};
        if (!filtered && on_device && (frame.transform & 1)) std::swap(blit.srcOffsets[0].x, blit.srcOffsets[1].x); // (the CPU's conversion has turned the others)
        if (!filtered && on_device && (frame.transform & 2)) std::swap(blit.srcOffsets[0].y, blit.srcOffsets[1].y);
        f.vkCmdBlitImage(cmd, filtered ? filter_->image() : src_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                         (linear_ && !same && !filtered && filter != ScaleFilter::Nearest) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
        ImageBarrier(f, cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_WRITE_BIT, 0,
                     VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    }, why) && dev_.Kick(why, {acquired, VK_PIPELINE_STAGE_TRANSFER_BIT, drawn_[index]});
    if (!ok) return "present: " + why;
    shown_[frame_++ % kFrames] = dev_.submitted();
    if (look) { pixels_batch_ = dev_.submitted(); pixels_frame_ = presented_ + 1; }
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &drawn_[index];
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain_;
    pi.pImageIndices = &index;
    VkResult r;
    {
        const u64 last = dev_.batches();
        const Released released(lock);
        if (dev_.recorder()) dev_.HandedOver(last);
        std::lock_guard<std::mutex> g(dev_.queue_lock());
        r = present_(dev_.queue(), &pi);
    }
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) stale_ = true;
    else if (r) return std::string("present: vkQueuePresentKHR: ") + ResultName(r) + dev_.Fault(r);
    // a changed window size makes a new swapchain next time
    u32 ww = 0, wh = 0;
    window_.Size(ww, wh);
    if (ww != extent_.width || wh != extent_.height) stale_ = true;
    ++presented_;
    from_device_ += on_device;
    return {};
}

} // namespace nexus::gpu::vk
