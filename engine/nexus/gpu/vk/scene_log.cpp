// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/vk/scene_log.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <utility>

namespace nexus::gpu::vk {

void SceneLog::Add(std::string s) {
    std::lock_guard<std::mutex> g(lock_);
    if (lines_.size() < kMost) lines_.push_back(std::move(s));
}

void SceneLog::Keep(std::string s) {
    std::lock_guard<std::mutex> g(lock_);
    if (kept_count_++ < 100) kept_.push_back(std::move(s));
}

std::vector<std::string> SceneLog::Finish() {
    on_ = false;
    std::lock_guard<std::mutex> g(lock_);
    std::vector<std::string> out;
    out.swap(kept_);
    out.insert(out.end(), std::make_move_iterator(lines_.begin()), std::make_move_iterator(lines_.end()));
    lines_.clear();
    return out;
}

void SceneLog::Draw(const std::string& what, const std::vector<CachedSurface*>& targets, const std::string& textures) {
    Fresh();
    const double ms = Took();
    std::vector<u64> ids;
    for (const CachedSurface* s : targets) ids.push_back(s->id);
    if (ids != ids_) EndPass();
    ms_ += ms;
    if (!count_++) first_ = what;
    last_ = what;
    textures_ = textures;
    targets_ = targets;
    ids_ = std::move(ids);
}

void SceneLog::Other(const std::string& what) {
    Fresh();
    const double ms = Took();
    EndPass();
    char b[24];
    std::snprintf(b, sizeof b, " %.2f ms", ms);
    const size_t line = what.find_first_of(";\n"); // (behind what it is, before its textures)
    Add(ms ? what.substr(0, line) + b + (line == std::string::npos ? "" : what.substr(line)) : what);
}

void SceneLog::EndPass() {
    if (!count_) return;
    char b[24];
    std::snprintf(b, sizeof b, " %.2f ms", ms_);
    std::string line = std::to_string(count_) + "x " + first_ + (count_ > 1 ? " .. " + last_ : "") + (ms_ ? b : "") + textures_;
    ms_ = 0;
    for (const CachedSurface* s : targets_) line += "\n    -> " + Look(*s);
    count_ = 0;
    targets_.clear();
    ids_.clear();
    Add(std::move(line));
    seen_ns_ = dev_.busy_ns(); // (without the looking)
}

double SceneLog::Took() {
    std::string why;
    dev_.Flush(why);
    const u64 now = dev_.busy_ns(), before = std::exchange(seen_ns_, now);
    return before && now > before ? static_cast<double>(now - before) / 1e6 : 0;
}

std::string SceneLog::Look(const CachedSurface& s, const VkRect2D* part) {
    char b[320];
    std::snprintf(b, sizeof b, "%s %x at 0x%llx, %u x %u%s, %u layers: ", s.is_depth ? "depth" : "colour", s.is_depth ? s.depth.nv_format : s.color.nv_format,
                  static_cast<unsigned long long>(s.address), s.width, s.height, s.cell.samples() > 1 ? " (samples)" : "", s.layers.count);
    std::string out = b;
    if (s.cell.samples() > 1) return out + "not looked at";
    const Functions& f = dev_.fn();
    std::string why;
    constexpr u32 kSide = 16;
    const VkFormat to = VK_FORMAT_R32G32B32A32_SFLOAT;
    const VkFormatProperties have = dev_.FormatProperties(s.format), want = dev_.FormatProperties(to);
    if (!s.is_depth && (s.color.integer || !(have.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) || !(want.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT))) return out + "not looked at";
    const VkDeviceSize bytes = s.is_depth ? u64{s.width} * s.height * 4 : u64{kSide} * kSide * 16;
    Device::Buffer back;
    if (!dev_.CreateBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, back, why, true)) { dev_.DestroyBuffer(back); return out + why; }
    VkImage small = VK_NULL_HANDLE;
    ImageMemory memory{};
    if (!s.is_depth) {
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = to;
        ii.extent = {kSide, kSide, 1};
        ii.mipLevels = ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (f.vkCreateImage(dev_.device(), &ii, nullptr, &small) || dev_.BindImage(small, memory)) { dev_.DestroyBuffer(back); return out + "no memory"; }
    }
    auto barrier = [&](VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout now, u32 layers) {
        VkImageMemoryBarrier mb{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        mb.oldLayout = from;
        mb.newLayout = now;
        mb.srcQueueFamilyIndex = mb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        mb.image = image;
        mb.subresourceRange = {aspect, 0, 1, 0, layers};
        f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &mb);
    };
    const bool ok = dev_.Submit([&](VkCommandBuffer cmd) {
        barrier(cmd, s.image, s.aspect, SurfaceLayout(s), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.layers.count);
        VkBufferImageCopy c{};
        if (s.is_depth) {
            c.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
            c.imageExtent = {s.width, s.height, 1};
            f.vkCmdCopyImageToBuffer(cmd, s.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, back.buffer, 1, &c);
        } else {
            barrier(cmd, small, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1);
            VkImageBlit r{};
            r.srcSubresource = r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            r.srcOffsets[1] = {static_cast<i32>(s.width), static_cast<i32>(s.height), 1};
            if (part) { r.srcOffsets[0] = {part->offset.x, part->offset.y, 0}; r.srcOffsets[1] = {part->offset.x + static_cast<i32>(part->extent.width), part->offset.y + static_cast<i32>(part->extent.height), 1}; }
            r.dstOffsets[1] = {kSide, kSide, 1};
            f.vkCmdBlitImage(cmd, s.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, small, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r, VK_FILTER_NEAREST);
            barrier(cmd, small, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 1);
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageExtent = {kSide, kSide, 1};
            f.vkCmdCopyImageToBuffer(cmd, small, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, back.buffer, 1, &c);
        }
        barrier(cmd, s.image, s.aspect, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, SurfaceLayout(s), s.layers.count);
    }, why);
    if (!ok) out += why;
    else {
        const u32 n = s.is_depth ? 1 : 4;
        double sum[4] = {};
        float lo[4], hi[4];
        std::fill(lo, lo + 4, INFINITY);
        std::fill(hi, hi + 4, -INFINITY);
        u64 count = 0, odd = 0;
        const auto take = [&](const float* v) {
            for (u32 c = 0; c < n; ++c) if (!std::isfinite(v[c])) { ++odd; return; }
            ++count;
            for (u32 c = 0; c < n; ++c) { sum[c] += v[c]; lo[c] = std::min(lo[c], v[c]); hi[c] = std::max(hi[c], v[c]); }
        };
        const u8* const p = static_cast<const u8*>(back.map);
        if (s.is_depth) {
            const u64 texels = u64{s.width} * s.height;
            for (u64 k = 0; k < texels; k += std::max<u64>(texels / 4096, 1)) {
                float v = 0;
                if (s.format == VK_FORMAT_D16_UNORM) { u16 w; std::memcpy(&w, p + k * 2, 2); v = w / 65535.0f; }
                else if (s.format == VK_FORMAT_D32_SFLOAT || s.format == VK_FORMAT_D32_SFLOAT_S8_UINT) std::memcpy(&v, p + k * 4, 4);
                else { u32 w; std::memcpy(&w, p + k * 4, 4); v = static_cast<float>(w & 0xFFFFFF) / 16777215.0f; }
                take(&v);
            }
        } else for (u32 k = 0; k < kSide * kSide; ++k) { float v[4]; std::memcpy(v, p + k * 16, 16); take(v); }
        for (u32 c = 0; c < n && count; ++c) {
            std::snprintf(b, sizeof b, "%s%.4g (%.4g..%.4g)", c ? ", " : "", sum[c] / static_cast<double>(count), lo[c], hi[c]);
            out += b;
        }
        if (odd) out += "; " + std::to_string(odd) + " of " + std::to_string(odd + count) + " are no numbers";
    }
    dev_.DestroyBuffer(back);
    if (small) f.vkDestroyImage(dev_.device(), small, nullptr); // (the work is done)
    if (small) dev_.FreeImage(memory);
    return out;
}

} // namespace nexus::gpu::vk
