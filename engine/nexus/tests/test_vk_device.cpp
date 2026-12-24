// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Vulkan device: creation, what was enabled, a buffer round trip through a copy on the
// queue. Exits 77 (skipped) where there is no Vulkan 1.2. On lavapipe in CI this is software
// rendering, not GPU hardware. Original NEXUS code.
#include <cstdio>
#include <algorithm>
#include <cstring>
#include <vector>

#include "gpu/vk/device.h"

using namespace nexus;
using namespace nexus::gpu::vk;

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } while (0)

int main() {
    std::string why;
    auto dev = Device::Create(DeviceOptions{}, why);
    if (!dev) { std::printf("vk device: skipped (%s)\n", why.c_str()); return 77; }
    const Capabilities& c = dev->caps();
    std::printf("device: %s (%s), Vulkan %u.%u%s\n", c.device_name.c_str(), c.driver_name.c_str(), VK_API_VERSION_MAJOR(c.api_version),
                VK_API_VERSION_MINOR(c.api_version), c.cpu ? ", software rasteriser" : "");
    std::printf("features: geometry %d tessellation %d bda %d int64 %d gather-ext %d; denormals preserve %d flush %d\n", c.geometry, c.tessellation,
                c.buffer_device_address, c.int64, c.image_gather_extended, c.denorm_preserve32, c.denorm_flush32);
    Device::Buffer a, b;
    CHECK(dev->CreateBuffer(4096, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true, a, why), "buffer a: %s", why.c_str());
    CHECK(dev->CreateBuffer(4096, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, b, why), "buffer b: %s", why.c_str());
    if (a.map && b.map) {
        for (int k = 0; k < 1024; ++k) static_cast<unsigned*>(a.map)[k] = 0x1000u + static_cast<unsigned>(k);
        PFN_vkCmdCopyBuffer copy = reinterpret_cast<PFN_vkCmdCopyBuffer>(dev->fn().vkGetDeviceProcAddr(dev->device(), "vkCmdCopyBuffer"));
        CHECK(copy != nullptr, "vkCmdCopyBuffer");
        CHECK(dev->Submit([&](VkCommandBuffer cmd) { VkBufferCopy r{0, 0, 4096}; copy(cmd, a.buffer, b.buffer, 1, &r); }, why), "submit: %s", why.c_str());
        CHECK(std::memcmp(a.map, b.map, 4096) == 0, "copied");
    }
    dev->DestroyBuffer(a);
    dev->DestroyBuffer(b);
    { // memory for images: thousands of small ones in few allocations, none over another, and all of it given back
        ImageAllocator pool;
        pool.Init(&dev->fn(), dev->device());
        const u32 type = dev->MemoryType(~0u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        std::vector<ImageMemory> live;
        u32 rnd = 12345;
        const auto next = [&] { rnd ^= rnd << 13; rnd ^= rnd >> 17; rnd ^= rnd << 5; return rnd; };
        bool ok = true;
        size_t most = 0;
        for (int k = 0; k < 20000 && ok; ++k) {
            if (live.size() < 3000 && next() % 3) {
                ImageMemory m;
                const VkDeviceSize align = VkDeviceSize{256} << next() % 9, size = (next() % 60000 + 1) * (next() % 50 ? 1 : 100);
                ok = pool.Allocate(size, align, type, m) == VK_SUCCESS && m.offset % align == 0 && m.offset + size <= (m.shared ? ImageAllocator::kBlock : size);
                live.push_back(m);
            } else if (!live.empty()) {
                const size_t at = next() % live.size();
                pool.Free(live[at]);
                live[at] = live.back();
                live.pop_back();
            }
            most = std::max(most, pool.allocations());
            if (k % 1000 == 0) { // no two share a byte
                auto all = live;
                std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) { return a.memory != b.memory ? a.memory < b.memory : a.offset < b.offset; });
                for (size_t n = 1; n < all.size(); ++n) ok = ok && (all[n - 1].memory != all[n].memory || all[n - 1].offset + all[n - 1].size <= all[n].offset);
            }
        }
        CHECK(ok && most < 20, "3000 images in at most %zu allocations", most);
        for (auto& m : live) pool.Free(m);
        CHECK(pool.allocations() <= 1 && pool.reserved() <= ImageAllocator::kBlock, "%zu allocations left at the end", pool.allocations());
        std::printf("%zu allocations at most for 3000 images; image budget here %llu MiB\n", most, static_cast<unsigned long long>(dev->ImageBudget() >> 20));
    }
    { // vertices and indices that are kept: the same
        std::vector<Device::Buffer> live;
        u32 rnd = 777;
        const auto next = [&] { rnd ^= rnd << 13; rnd ^= rnd >> 17; rnd ^= rnd << 5; return rnd; };
        bool ok = true;
        size_t most = 0;
        for (int k = 0; k < 20000 && ok; ++k) {
            if (live.size() < 5000 && next() % 3) {
                Device::Buffer b;
                const VkDeviceSize size = next() % 9000 + 1;
                ok = dev->Kept(size, b, why) && b.map && b.offset % 256 == 0 && b.size >= size;
                if (ok) std::memset(b.map, static_cast<int>(b.offset >> 8), b.size);
                live.push_back(b);
            } else if (!live.empty()) {
                const size_t at = next() % live.size();
                const Device::Buffer& b = live[at]; // nobody else wrote there
                for (VkDeviceSize n = 0; n < b.size; n += 97) ok = ok && static_cast<const u8*>(b.map)[n] == static_cast<u8>(b.offset >> 8);
                dev->DestroyBuffer(live[at]);
                live[at] = live.back();
                live.pop_back();
            }
            most = std::max(most, dev->kept_blocks());
        }
        CHECK(ok && most < 10, "5000 kept buffers in at most %zu blocks (%s)", most, why.c_str());
        for (auto& b : live) dev->DestroyBuffer(b);
        CHECK(dev->kept_blocks() <= 1, "%zu blocks left", dev->kept_blocks());
    }
    std::printf("vk device: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
