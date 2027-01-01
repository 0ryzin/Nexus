// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/vk/scene_log.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <utility>

#include "gpu/pixel.h"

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
    sheet_ = false;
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
    for (const CachedSurface* s : targets_) {
        if (sheet_ && s->is_depth) continue;
        line += "\n    -> " + Look(*s);
        if (sheet_ && !seen_.empty()) line += Tile(seen_, s->color.nv_format == 0xE0 || PixelLayoutOf(s->color.nv_format).kind == PixelLayout::F16 || PixelLayoutOf(s->color.nv_format).kind == PixelLayout::F32);
    }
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
    seen_.clear();
    const VkFormat to = VK_FORMAT_R32G32B32A32_SFLOAT;
    const VkFormatProperties have = dev_.FormatProperties(s.format), want = dev_.FormatProperties(to);
    if (!s.is_depth && (s.color.integer || !(have.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) || !(want.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT))) return out + "not looked at";
    const VkDeviceSize bytes = s.is_depth ? u64{s.width} * s.height * 4 : u64{kAcross} * kDown * 16;
    Device::Buffer back;
    if (!dev_.CreateBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, back, why, true)) { dev_.DestroyBuffer(back); return out + why; }
    VkImage small = VK_NULL_HANDLE;
    ImageMemory memory{};
    if (!s.is_depth) {
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = to;
        ii.extent = {kAcross, kDown, 1};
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
            r.dstOffsets[1] = {kAcross, kDown, 1};
            f.vkCmdBlitImage(cmd, s.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, small, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r, VK_FILTER_NEAREST);
            barrier(cmd, small, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 1);
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageExtent = {kAcross, kDown, 1};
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
        } else {
            seen_.resize(kAcross * kDown * 4);
            std::memcpy(seen_.data(), p, seen_.size() * 4);
            for (u32 k = 0; k < kAcross * kDown; ++k) take(&seen_[k * 4]);
        }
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

std::string SceneLog::Tile(const std::vector<float>& rgba, bool bright) {
    std::lock_guard<std::mutex> g(lock_);
    if (!sheet_ || tiles_.size() >= kTiles || rgba.size() < kAcross * kDown * 4) return {};
    std::vector<u8> t(kAcross * kDown * 4, 255);
    for (u32 k = 0; k < kAcross * kDown; ++k) {
        const float* v = &rgba[k * 4];
        u8* o = &t[k * 4];
        const bool none = std::isnan(v[0]) || std::isnan(v[1]) || std::isnan(v[2]);
        if (none || std::isinf(v[0]) || std::isinf(v[1]) || std::isinf(v[2])) { o[0] = 0; o[1] = 255; o[2] = none ? 0 : 255; continue; } // no number: green; without an end: cyan
        for (u32 c = 0; c < 3; ++c) { // (what can be brighter than white: half of the range is for that)
            const float x = std::max(v[c], 0.0f);
            o[c] = static_cast<u8>(std::lround(255 * std::min(bright ? std::sqrt(x / (1 + x)) : x, 1.0f)));
        }
    }
    const std::string number = std::to_string(tiles_.size());
    static constexpr u16 kDigits[10] = {075557, 026227, 071747, 071717, 055711, 074717, 074757, 071111, 075757, 075717}; // 3 x 5, from the top
    for (size_t d = 0; d < number.size(); ++d)
        for (u32 y = 0; y < 14; ++y)
            for (u32 x = 0; x < 8; ++x) {
                const u32 col = (x - 1) / 2, row = (y - 2) / 2;
                const bool ink = x >= 1 && x < 7 && y >= 2 && y < 12 && kDigits[number[d] - '0'] >> ((4 - row) * 3 + 2 - col) & 1;
                std::fill_n(&t[(y * kAcross + d * 8 + x) * 4], 3, ink ? u8{255} : u8{0});
            }
    tiles_.push_back(std::move(t));
    return " [" + number + "]";
}

bool SceneLog::Sheet(std::vector<u8>& rgba, u32& width, u32& height) {
    std::lock_guard<std::mutex> g(lock_);
    if (tiles_.empty()) return false;
    width = kAcross * kColumns;
    height = kDown * static_cast<u32>((tiles_.size() + kColumns - 1) / kColumns);
    rgba.assign(u64{width} * height * 4, 255);
    for (size_t n = 0; n < tiles_.size(); ++n)
        for (u32 y = 0; y < kDown; ++y) std::memcpy(&rgba[((n / kColumns * kDown + y) * u64{width} + n % kColumns * kAcross) * 4], &tiles_[n][u64{y} * kAcross * 4], kAcross * 4);
    tiles_.clear();
    return true;
}

bool SceneLog::Worse(const CachedSurface& s, std::string& told) {
    const u32 f = s.is_depth ? 0 : s.color.nv_format;
    if (f != 0xE0 && PixelLayoutOf(f).kind != PixelLayout::F16) return false;
    if (s.width < 64 || s.layers.count != 1) return false;
    Fresh();
    if (worse_ >= 12) return false;
    told = Look(s);
    if (seen_.empty()) return false;
    Odd now;
    for (u32 k = 0; k < kAcross * kDown; ++k) {
        const float* v = &seen_[k * 4];
        if (!std::isfinite(v[0]) || !std::isfinite(v[1]) || !std::isfinite(v[2])) ++now.none;
        else now.magenta += std::min(v[0], v[2]) > 3 && v[1] < std::min(v[0], v[2]) / 4;
    }
    const Odd before = std::exchange(odd_[s.id], now);
    if (now.none <= before.none + 2 && now.magenta <= before.magenta + 2) return false;
    ++worse_;
    told += "; far too bright without green: " + std::to_string(before.magenta) + " -> " + std::to_string(now.magenta) + ", no numbers: " + std::to_string(before.none) + " -> " + std::to_string(now.none);
    return true;
}

} // namespace nexus::gpu::vk
