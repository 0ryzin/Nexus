// SPDX-License-Identifier: GPL-3.0-or-later
// gpu/vk/disk_cache.h: a game's shaders and the driver's pipeline cache written and read again, by the
// same device, by another one, and damaged. Skipped (77) without a Vulkan device.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "gpu/vk/disk_cache.h"
#include "shader_programs.h"

using namespace nexus;
using namespace nexus::gpu;

static int g_checks = 0, g_failed = 0;
#define CHECK(c, ...) do { ++g_checks; if (!(c)) { ++g_failed; std::printf("FAIL line %d: %s ", __LINE__, #c); std::printf(" " __VA_ARGS__); std::printf("\n"); } } while (0)

// A compute pipeline that does nothing, made with the device's pipeline cache; `value` makes it another one.
static bool MakePipeline(vk::Device& dev, u32 value) {
    // void main() {} with a specialised workgroup size, written by hand (SPIR-V 1.0)
    const u32 spv[] = {0x07230203, 0x00010000, 0, 6, 0,
                       0x00020011, 1, 0x0003000E, 0, 1, 0x0005000F, 5, 1, 0x6E69616D, 0, 0x00060010, 1, 17, value, 1, 1,
                       0x00020013, 2, 0x00030021, 3, 2, 0x00050036, 2, 1, 0, 3, 0x000200F8, 4, 0x000100FD, 0x00010038};
    const auto& f = dev.fn();
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = sizeof spv;
    mi.pCode = spv;
    VkShaderModule m = VK_NULL_HANDLE;
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    VkPipelineLayout layout = VK_NULL_HANDLE;
    if (f.vkCreateShaderModule(dev.device(), &mi, nullptr, &m) || f.vkCreatePipelineLayout(dev.device(), &pl, nullptr, &layout)) return false;
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = m;
    ci.stage.pName = "main";
    ci.layout = layout;
    VkPipeline p = VK_NULL_HANDLE;
    const VkResult r = f.vkCreateComputePipelines(dev.device(), dev.pipeline_cache(), 1, &ci, nullptr, &p);
    if (p) f.vkDestroyPipeline(dev.device(), p, nullptr);
    f.vkDestroyPipelineLayout(dev.device(), layout, nullptr);
    f.vkDestroyShaderModule(dev.device(), m, nullptr);
    return r == VK_SUCCESS;
}
static std::vector<char> Bytes(const std::filesystem::path& p) { std::ifstream f(p, std::ios::binary); return {std::istreambuf_iterator<char>(f), {}}; }

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::string why;
    auto dev = vk::Device::Create({}, why);
    if (!dev) { std::printf("skipped: %s\n", why.c_str()); return 77; }
    // a folder name outside every 8-bit code page
    const auto dir = std::filesystem::temp_directory_path() / std::filesystem::path(u8"nexus-cache-\u30BC\u30EB\u30C0");
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    const auto u8dir = dir.u8string();
    const std::string at(u8dir.begin(), u8dir.end()), name = "0100000000001000";
    const auto shaders = dir / (name + ".shaders"), pipelines = dir / (name + ".pipelines");

    {
        vk::DiskCache c(*dev);
        CHECK(c.shaders()->config().denorm == dev->caps().denorm_mode, "compiled the way this device wants it");
        CHECK(c.Save().empty() && !std::filesystem::exists(shaders), "nothing is written before a game is known");
        CHECK(c.Load(at, name).find("no cache file") != std::string::npos);
        CHECK(c.shaders()->Get(shader::SpirvStage::Vertex, shader_programs::Vertex(), {})->Ok());
        CHECK(MakePipeline(*dev, 3) && MakePipeline(*dev, 5));
        CHECK(c.Save().empty() && std::filesystem::file_size(shaders, ec) > 100 && std::filesystem::file_size(pipelines, ec) >= 72, "%s", c.Save().c_str());
        const auto t = std::filesystem::last_write_time(shaders, ec);
        CHECK(c.Save().empty() && std::filesystem::last_write_time(shaders, ec) == t, "not written again without news");
        CHECK(c.shaders()->Get(shader::SpirvStage::Vertex, shader_programs::Vertex(0x1234), {})->Ok() && c.Save().empty(), "written over itself");
    }
    dev = vk::Device::Create({}, why); // the next start
    {
        vk::DiskCache c(*dev);
        u32 last = 0, total = 0;
        const std::string found = c.Load(at, name, [&](u32 d, u32 t) { last = d; total = t; });
        CHECK(found.find("2 entries loaded") != std::string::npos && found.find("KiB from the driver") != std::string::npos && last == 2 && total == 2, "%s (%u of %u)", found.c_str(), last, total);
        CHECK(c.shaders()->Get(shader::SpirvStage::Vertex, shader_programs::Vertex(), {})->Ok() && c.shaders()->stats().misses == 0, "nothing is compiled again");
        CHECK(MakePipeline(*dev, 3));
    }
    // damage in the driver's data never reaches the driver
    const std::vector<char> good = Bytes(pipelines);
    for (size_t k : {good.size() - 1, size_t{45}, size_t{10}}) {
        std::vector<char> bad = good;
        bad[k] = static_cast<char>(bad[k] ^ 1);
        std::ofstream(pipelines, std::ios::binary).write(bad.data(), static_cast<std::streamsize>(bad.size()));
        vk::DiskCache c(*dev);
        CHECK(c.Load(at, name).find("damaged") != std::string::npos, "byte %zu", k);
    }
    std::ofstream(pipelines, std::ios::binary).write(good.data(), 20);
    { vk::DiskCache c(*dev); CHECK(c.Load(at, name).find("not a NEXUS pipeline file") != std::string::npos); }
    { // the list of pipelines: kept, refused when damaged, and words that are no description are not taken for one
        std::ofstream(pipelines, std::ios::binary).write(good.data(), static_cast<std::streamsize>(good.size()));
        const auto draws = dir / (name + ".draws");
        vk::GraphicsState g;
        g.targets = {VK_FORMAT_R8G8B8A8_UNORM, 0, 1};
        g.blend.resize(1);
        g.attributes.push_back({3, 1, VK_FORMAT_R32_SFLOAT, 8});
        vk::PipelineRecord r{{1, 2}, {}}, c1{{3}, {}};
        g.Write(r.state);
        { vk::DiskCache c(*dev); c.Load(at, name); c.pipelines()->Add(r); c.pipelines()->Add(c1); c.pipelines()->Add(r); CHECK(c.Save().empty()); }
        { vk::DiskCache c(*dev); CHECK(c.Load(at, name).find("2 pipelines used before") != std::string::npos && c.pipelines()->All() == (std::vector<vk::PipelineRecord>{r, c1}), "the list comes back");
          vk::Pipelines p(*dev); CHECK(p.Prebuild(c.pipelines()->All(), *c.shaders()) == 0 && p.size() == 0, "programs that are not there"); }
        std::vector<char> list = Bytes(draws);
        list[60] = static_cast<char>(list[60] ^ 4);
        std::ofstream(draws, std::ios::binary).write(list.data(), static_cast<std::streamsize>(list.size()));
        { vk::DiskCache c(*dev); CHECK(c.Load(at, name).find("list of pipelines is damaged") != std::string::npos && c.pipelines()->size() == 0); }
        vk::GraphicsState back;
        CHECK(back.Read(r.state) && back.attributes.size() == 1 && back.attributes[0].offset == 8 && back.targets == g.targets, "a description read back");
        u32 seed = 5, taken = 0;
        for (int k = 0; k < 20000; ++k) {
            std::vector<u32> w = r.state;
            for (int n = 0; n < 2; ++n) { seed = seed * 1664525 + 1013904223; w[(seed >> 8) % w.size()] = seed % 3 ? seed >> 24 : seed; }
            if (seed % 5 == 0) w.resize((seed >> 4) % (w.size() + 1));
            taken += back.Read(w);
        }
        CHECK(taken < 20000, "%u damaged descriptions", taken);
    }
    // another device's or driver version's data
    std::vector<u8> data(good.begin() + 40, good.end());
    data[16] ^= 0xFF; // its id
    CHECK(!dev->UsePipelineCache(data, why) && why.find("another device") != std::string::npos, "%s", why.c_str());
    data.resize(20);
    CHECK(!dev->UsePipelineCache(data, why));
    CHECK(MakePipeline(*dev, 7), "the device goes on with the cache it has");
    std::filesystem::remove_all(dir, ec);
    std::printf("disk cache: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed != 0;
}
