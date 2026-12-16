// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Vulkan device: creation, what was enabled, a buffer round trip through a copy on the
// queue. Exits 77 (skipped) where there is no Vulkan 1.2. On lavapipe in CI this is software
// rendering, not GPU hardware. Original NEXUS code.
#include <cstdio>
#include <cstring>

#include "gpu/vk/device.h"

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
    std::printf("vk device: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
