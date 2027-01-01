// SPDX-License-Identifier: GPL-3.0-or-later
// ASTC made into BC7, BC5 and BC4 by the graphics card (gpu/vk/recoder.h): the texels in between against the processor's decoder, to
// the last bit, for every size of block; and what the device reads from the new blocks against those texels. Exits 77 (skipped)
// where there is no Vulkan device, or one without BC or device addresses. Original NEXUS code.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "gpu/astc.h"
#include "gpu/vk/recoder.h"

using namespace nexus;
using namespace nexus::gpu;

namespace {
int g_checks = 0, g_failures = 0;
#define CHECK(c, ...) do { ++g_checks; if (!(c)) { ++g_failures; std::printf("FAIL %s:%d: ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)

u32 seed = 7;
u32 Rnd() { seed = seed * 1664525 + 1013904223; return seed >> 8; }
// `kind` 0: anything; 1: a mode that is likely to be a good one; 2: the same, and its colours lie near each other
void Block(u8* out, u32 bw, u32 bh, int kind) {
    for (int attempt = 0; attempt < 400; ++attempt) {
        for (u32 k = 0; k < 16; ++k) out[k] = static_cast<u8>(Rnd());
        const u32 r = Rnd();
        if (kind && r % 24 == 0) { out[0] = 0xFC; out[1] = 0xFD; std::memset(out + 2, 0xFF, 6); return; } // one colour
        if (kind) {
            static const u8 kAny[10] = {0, 1, 4, 5, 6, 8, 9, 10, 12, 13}, kNear[5] = {1, 5, 9, 13, 10};
            const u32 parts = kind == 2 ? (r >> 5 & 7 ? 0 : 1) : r >> 5 & 3, mode = (r >> 20 & 1 ? 0x53 : 0x42) | (r >> 9 & 1 && parts < 3 ? 0x400 : 0);
            u32 w = 0;
            std::memcpy(&w, out, 4);
            w = (w & ~0x1FFFu) | mode | parts << 11;
            const u32 cem = kind == 2 ? kNear[(r >> 12) % 5] : kAny[(r >> 12) % 10];
            w = parts ? (w & ~(63u << 23)) | cem << 25 : (w & ~(15u << 13)) | cem << 13;
            std::memcpy(out, &w, 4);
        }
        if (kind != 2) return;
        u8 px[12 * 12 * 4];
        DecodeAstcBlock(out, bw, bh, false, px, bw * 4, bw, bh);
        int most = 0;
        for (u32 c = 0; c < 4; ++c) {
            int lo = 255, hi = 0;
            for (u32 i = 0; i < bw * bh; ++i) { lo = std::min<int>(lo, px[i * 4 + c]); hi = std::max<int>(hi, px[i * 4 + c]); }
            most = std::max(most, hi - lo);
        }
        if (most <= 48 && !(px[0] == 255 && px[1] == 0 && px[2] == 255)) return;
    }
}
struct Size { u32 w, h; };
constexpr Size kSizes[14] = {{4, 4}, {5, 4}, {5, 5}, {6, 5}, {6, 6}, {8, 5}, {8, 6}, {8, 8}, {10, 5}, {10, 6}, {10, 8}, {10, 10}, {12, 10}, {12, 12}};
} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::string why;
    vk::DeviceOptions opt;
    opt.validation = true;
    auto dev = vk::Device::Create(opt, why);
    if (!dev) { std::printf("skipped: %s\n", why.c_str()); return 77; }
    vk::Recoder recoder(*dev);
    if (!recoder.Ready()) { std::printf("skipped: the device cannot recode\n"); return 77; }
    const vk::Functions& f = dev->fn();
    // Recodes blocks, and gives what is in the buffer; `image`: what the device reads from it as that format
    const auto run = [&](const std::vector<u8>& blocks, std::vector<vk::Recoder::Part> parts, VkDeviceSize bytes, VkFormat image, std::vector<u8>& out) {
        vk::Device::Buffer in, back;
        const u32 w = parts[0].width, h = parts[0].height;
        const VkDeviceSize want = image ? VkDeviceSize{w} * h * 4 : bytes;
        if (!dev->CreateBuffer(blocks.size(), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, true, in, why) || !dev->CreateBuffer(want, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, back, why, true)) return why;
        std::memcpy(in.map, blocks.data(), blocks.size());
        for (auto& p : parts) p.from += in.address;
        VkImage img[2] = {};
        vk::ImageMemory mem[2];
        for (int k = 0; image && k < 2; ++k) {
            VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ii.imageType = VK_IMAGE_TYPE_2D;
            ii.format = k ? VK_FORMAT_R8G8B8A8_UNORM : image;
            ii.extent = {w, h, 1};
            ii.mipLevels = ii.arrayLayers = 1;
            ii.samples = VK_SAMPLE_COUNT_1_BIT;
            ii.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            if (f.vkCreateImage(dev->device(), &ii, nullptr, &img[k]) || dev->BindImage(img[k], mem[k])) return std::string("no image");
        }
        std::string bad;
        const bool ok = dev->Submit([&](VkCommandBuffer cmd) {
            VkBuffer from;
            if (!(bad = recoder.Record(cmd, parts, bytes, from)).empty()) return;
            if (!image) { const VkBufferCopy c{0, 0, want}; f.vkCmdCopyBuffer(cmd, from, back.buffer, 1, &c); return; }
            const auto to = [&](int k, VkImageLayout a, VkImageLayout b) {
                VkImageMemoryBarrier m{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                m.srcAccessMask = m.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
                m.oldLayout = a; m.newLayout = b;
                m.srcQueueFamilyIndex = m.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                m.image = img[k];
                m.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &m);
            };
            for (int k = 0; k < 2; ++k) to(k, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkBufferImageCopy c{};
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageExtent = {w, h, 1};
            f.vkCmdCopyBufferToImage(cmd, from, img[0], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
            to(0, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkImageBlit b{};
            b.srcSubresource = b.dstSubresource = c.imageSubresource;
            b.srcOffsets[1] = b.dstOffsets[1] = {static_cast<i32>(w), static_cast<i32>(h), 1};
            f.vkCmdBlitImage(cmd, img[0], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, img[1], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_NEAREST);
            to(1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            f.vkCmdCopyImageToBuffer(cmd, img[1], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, back.buffer, 1, &c);
        }, why);
        out.assign(static_cast<u8*>(back.map), static_cast<u8*>(back.map) + want);
        for (int k = 0; image && k < 2; ++k) { f.vkDestroyImage(dev->device(), img[k], nullptr); dev->FreeImage(mem[k]); }
        dev->DestroyBuffer(in);
        dev->DestroyBuffer(back);
        return ok ? bad : why;
    };

    for (const Size s : kSizes)
        for (const bool srgb : {false, true}) { // 1: the texels in between, two levels at once
            const u32 w = 203, h = 91, w2 = 101, h2 = 45;
            const u32 n = (w + s.w - 1) / s.w * ((h + s.h - 1) / s.h), n2 = (w2 + s.w - 1) / s.w * ((h2 + s.h - 1) / s.h);
            std::vector<u8> blocks((n + n2) * 16), got;
            for (u32 i = 0; i < n + n2; ++i) Block(&blocks[i * 16], s.w, s.h, i % 4 ? 1 : 0);
            std::vector<vk::Recoder::Part> parts(2);
            parts[0] = {0, 0, w, h, s.w, s.h, srgb, 0, true};
            parts[1] = {n * 16, u64{w} * h * 4, w2, h2, s.w, s.h, srgb, 0, true};
            const std::string e = run(blocks, parts, (u64{w} * h + u64{w2} * h2) * 4, VK_FORMAT_UNDEFINED, got);
            CHECK(e.empty(), "%ux%u: %s", s.w, s.h, e.c_str());
            std::vector<u8> want((u64{w} * h + u64{w2} * h2) * 4);
            DecodeAstc(blocks.data(), w, h, s.w, s.h, srgb, want.data());
            DecodeAstc(blocks.data() + n * 16, w2, h2, s.w, s.h, srgb, want.data() + u64{w} * h * 4);
            int bad = 0, plain = 0;
            for (size_t i = 0; i < want.size(); i += 4) { bad += std::memcmp(&want[i], &got[i], 4) != 0; plain += !(want[i] == 255 && want[i + 1] == 0 && want[i + 2] == 255 && want[i + 3] == 255); }
            CHECK(!bad, "ASTC %ux%u%s on the graphics card: %d of %zu texels differ", s.w, s.h, srgb ? " sRGB" : "", bad, want.size() / 4);
            CHECK(plain > int(want.size() / 16), "ASTC %ux%u: only %d texels that are not the error colour", s.w, s.h, plain);
        }
    for (const int kind : {2, 1}) // 2: what the device reads from the new blocks
        for (const Size s : {Size{4, 4}, Size{6, 6}, Size{8, 8}, Size{12, 12}})
            for (const u32 what : {0u, 1u, 3u, 1u | 2u << 8, 4u | 2u << 8}) {
                const u32 w = 203, h = 91, n = (w + s.w - 1) / s.w * ((h + s.h - 1) / s.h);
                std::vector<u8> blocks(n * 16), got, want(u64{w} * h * 4);
                for (u32 i = 0; i < n; ++i) Block(&blocks[i * 16], s.w, s.h, kind);
                DecodeAstc(blocks.data(), w, h, s.w, s.h, false, want.data());
                vk::Recoder::Part p{0, 0, w, h, s.w, s.h, false, what, false};
                const std::string e = run(blocks, {p}, vk::Recoder::Bytes(p), !what ? VK_FORMAT_BC7_UNORM_BLOCK : what >> 8 ? VK_FORMAT_BC5_UNORM_BLOCK : VK_FORMAT_BC4_UNORM_BLOCK, got);
                CHECK(e.empty(), "%s", e.c_str());
                double sum = 0;
                u64 count = 0;
                int worst = 0;
                for (size_t i = 0; i < want.size(); i += 4)
                    for (u32 c = 0; c < (!what ? 4u : what >> 8 ? 2u : 1u); ++c) {
                        const int d = got[i + c] - want[i + (what ? (c ? what >> 8 : what & 0xFF) - 1 : c)];
                        sum += d * d; ++count; worst = std::max(worst, std::abs(d));
                    }
                int lost = 0; // what is not there at all, or opaque, stays so
                for (size_t i = 3; !what && i < want.size(); i += 4) lost += (want[i] == 0 || want[i] == 255) && got[i] != want[i];
                CHECK(!lost, "%ux%u: %d texels are not quite clear or opaque any more", s.w, s.h, lost);
                const double psnr = sum ? 10 * std::log10(255.0 * 255.0 * double(count) / sum) : 99;
                std::printf("%s, blocks of %ux%u, %s %x: %.1f dB, worst %d\n", kind == 2 ? "near colours" : "any colours", s.w, s.h, what ? "components" : "BC7", what, psnr, worst);
                CHECK(psnr > (kind == 2 && s.w % 4 == 0 ? (what ? 45 : 36) : (what ? 32 : 17)), "%ux%u, %x: %.1f dB", s.w, s.h, what, psnr);
            }
    for (u32 v = 0; v < 256; v += 5) { // 3: one colour stays that colour, as near as it goes
        std::vector<u8> blocks(16 * 16, 0), got;
        for (u32 i = 0; i < 16; ++i) { u8* b = &blocks[i * 16]; b[0] = 0xFC; b[1] = 0xFD; std::memset(b + 2, 0xFF, 6); b[9] = u8(v); b[11] = u8(255 - v); b[13] = u8(v * 7); b[15] = v & 1 ? 255 : u8(v); }
        vk::Recoder::Part p{0, 0, 16, 16, 4, 4, false, 0, false};
        const std::string e = run(blocks, {p}, vk::Recoder::Bytes(p), VK_FORMAT_BC7_UNORM_BLOCK, got);
        CHECK(e.empty(), "%s", e.c_str());
        int worst = 0;
        const int w[4] = {int(v), int(255 - v), int(u8(v * 7)), v & 1 ? 255 : int(v)};
        for (size_t i = 0; i < got.size(); ++i) worst = std::max(worst, std::abs(got[i] - w[i % 4]));
        CHECK(worst <= 1, "one colour (%d %d %d %d): off by %d", w[0], w[1], w[2], w[3], worst);
        CHECK(!(v & 1) || got[3] == 255, "opaque stays opaque: %d", got[3]);
    }
    std::printf("test_vk_recoder: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
