// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS: the device-limit checks (gpu/vk/limits.h) with made-up limits, no Vulkan device needed.
// The minimum limits are the Vulkan specification's required values ("Required Limits" table),
// the smallest a conformant device may report.
#include <cstdio>
#include <cstring>
#include <map>
#include <random>
#include <vector>

#include "gpu/shader/spirv.h"
#include "gpu/vk/global_pages.h"
#include "gpu/vk/limits.h"

using namespace nexus;
using namespace nexus::gpu::vk;

static int checks = 0, failures = 0;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } while (0)

static DeviceLimits Minimum() {
    VkPhysicalDeviceLimits v{};
    v.maxComputeWorkGroupSize[0] = 128; v.maxComputeWorkGroupSize[1] = 128; v.maxComputeWorkGroupSize[2] = 64;
    v.maxComputeWorkGroupInvocations = 128;
    v.maxComputeWorkGroupCount[0] = v.maxComputeWorkGroupCount[1] = v.maxComputeWorkGroupCount[2] = 65535;
    v.maxComputeSharedMemorySize = 16384;
    v.maxPerStageDescriptorUniformBuffers = 12;
    v.maxPerStageDescriptorStorageBuffers = 4;
    v.maxPerStageDescriptorSamplers = 16;
    v.maxPerStageDescriptorSampledImages = 16;
    v.maxPerStageResources = 128;
    v.maxDescriptorSetUniformBuffers = 72;
    v.maxDescriptorSetStorageBuffers = 24;
    v.maxDescriptorSetSamplers = 96;
    v.maxDescriptorSetSampledImages = 96;
    return DeviceLimits::From(v);
}

static bool Has(const std::string& s, const char* what) { return s.find(what) != std::string::npos; }

int main() {
    const DeviceLimits m = Minimum();
    CHECK(m.workgroup_size[2] == 64 && m.workgroup_invocations == 128 && m.shared_bytes == 16384 && m.set_sampled_images == 96, "From copies the limits");

    // block shapes and shared memory
    auto shape = [](u32 x, u32 y, u32 z, u32 shared) { ComputeShape s; s.block[0] = x; s.block[1] = y; s.block[2] = z; s.shared_bytes = shared; return s; };
    CHECK(CheckComputeShape(shape(128, 1, 1, 16384), m).empty(), "the largest block and shared memory the minimum allows");
    CHECK(CheckComputeShape(shape(1, 1, 64, 0), m).empty(), "64 threads in z");
    CHECK(Has(CheckComputeShape(shape(129, 1, 1, 0), m), "maxComputeWorkGroupSize"), "129 threads in x refused");
    CHECK(Has(CheckComputeShape(shape(1, 1, 65, 0), m), "maxComputeWorkGroupSize"), "65 threads in z refused");
    CHECK(CheckComputeShape(shape(64, 2, 1, 0), m).empty(), "64 x 2 threads");
    CHECK(Has(CheckComputeShape(shape(64, 3, 1, 0), m), "maxComputeWorkGroupInvocations"), "64 x 3 threads refused (192 > 128)");
    CHECK(Has(CheckComputeShape(shape(128, 1, 1, 16388), m), "maxComputeSharedMemorySize"), "one word over the shared memory refused");
    CHECK(Has(CheckComputeShape(shape(0, 1, 1, 0), m), "no threads"), "a block with no threads refused");
    CHECK(Has(CheckComputeShape(shape(65536, 65536, 1, 0), m), "maxComputeWorkGroupSize"), "a huge block refused (no overflow)");
    {
        DeviceLimits big = m;
        big.workgroup_size[0] = big.workgroup_size[1] = big.workgroup_size[2] = 0xFFFFFFFFu;
        big.workgroup_invocations = 0xFFFFFFFFu;
        CHECK(Has(CheckComputeShape(shape(65536, 65536, 2, 0), big), "maxComputeWorkGroupInvocations"), "threads counted in 64 bits");
    }

    // descriptors
    auto res = [](u32 u, u32 s, u32 t) { StageResources r; r.uniform_buffers = u; r.storage_buffers = s; r.textures = t; return r; };
    CHECK(CheckStageResources("pixel program", res(12, 1, 16), m).empty(), "12 constant buffers, a storage buffer and 16 textures");
    CHECK(Has(CheckStageResources("pixel program", res(13, 0, 0), m), "maxPerStageDescriptorUniformBuffers"), "13 constant buffers refused");
    CHECK(Has(CheckStageResources("pixel program", res(13, 0, 0), m), "pixel program"), "the stage is named");
    CHECK(Has(CheckStageResources("x", res(0, 5, 0), m), "maxPerStageDescriptorStorageBuffers"), "5 storage buffers refused");
    CHECK(Has(CheckStageResources("x", res(0, 0, 17), m), "maxPerStageDescriptorSamplers"), "17 textures refused");
    {
        DeviceLimits l = m;
        l.stage_samplers = 64;
        CHECK(Has(CheckStageResources("x", res(0, 0, 17), l), "maxPerStageDescriptorSampledImages"), "sampled images checked separately");
        l.stage_sampled_images = 64;
        l.stage_resources = 20;
        CHECK(Has(CheckStageResources("x", res(4, 0, 17), l), "maxPerStageResources"), "the stage's total refused");
    }
    CHECK(CheckSetResources(res(72, 24, 96), m).empty(), "the set's minimum limits");
    CHECK(Has(CheckSetResources(res(90, 0, 0), m), "maxDescriptorSetUniformBuffers"), "five stages of 18 constant buffers refused");
    CHECK(Has(CheckSetResources(res(0, 0, 97), m), "maxDescriptorSetSamplers"), "97 textures in the set refused");

    // grid splitting: every block exactly once, in parts no larger than the maximum
    auto covered = [](const u32 g[3], const u32 mx[3], size_t& parts_out) {
        const auto parts = SplitGrid(g, mx);
        parts_out = parts.size();
        std::vector<int> seen(size_t{g[0]} * g[1] * g[2], 0);
        for (const DispatchPart& p : parts) {
            for (int k = 0; k < 3; ++k)
                if (!p.count[k] || p.count[k] > mx[k] || p.base[k] + p.count[k] > g[k]) return false;
            for (u32 z = 0; z < p.count[2]; ++z)
                for (u32 y = 0; y < p.count[1]; ++y)
                    for (u32 x = 0; x < p.count[0]; ++x)
                        ++seen[(size_t{p.base[2] + z} * g[1] + p.base[1] + y) * g[0] + p.base[0] + x];
        }
        for (int v : seen) if (v != 1) return false;
        return true;
    };
    size_t n = 0;
    {
        const u32 g[3] = {7, 5, 3}, mx[3] = {3, 2, 3};
        CHECK(covered(g, mx, n) && n == 3 * 3 * 1, "7x5x3 in parts of 3x2x3: every block once (%zu parts)", n);
    }
    {
        const u32 g[3] = {4, 4, 4}, mx[3] = {4, 4, 4};
        CHECK(covered(g, mx, n) && n == 1, "a grid within the maximum is one part");
    }
    {
        const u32 g[3] = {65537, 1, 1}, mx[3] = {65535, 65535, 65535};
        const auto parts = SplitGrid(g, mx);
        CHECK(parts.size() == 2 && parts[1].base[0] == 65535 && parts[1].count[0] == 2 && parts[0].count[0] == 65535, "65537 blocks: 65535 and 2 from 65535");
    }
    {
        const u32 g[3] = {0xFFFFFFFFu, 1, 1}, mx[3] = {0x80000000u, 1, 1};
        const auto parts = SplitGrid(g, mx);
        CHECK(parts.size() == 2 && parts[1].base[0] == 0x80000000u && parts[1].count[0] == 0x7FFFFFFFu, "the largest QMD width without overflow");
    }
    {
        const u32 g[3] = {0, 5, 5}, mx[3] = {4, 4, 4};
        CHECK(SplitGrid(g, mx).empty(), "an empty grid has no parts");
        const u32 g2[3] = {5, 5, 5}, mx2[3] = {4, 0, 4};
        CHECK(SplitGrid(g2, mx2).empty(), "a zero maximum gives no parts (no endless loop)");
    }

    { // kinds of memory, as drivers list them (1 device local, 2 mappable, 4 coherent, 8 cached)
        const auto pick = [](std::vector<u32> flags, bool read, u32 bits = ~0u) {
            VkPhysicalDeviceMemoryProperties m{};
            for (u32 f : flags) m.memoryTypes[m.memoryTypeCount++].propertyFlags = f;
            return PickHostMemory(m, bits, read);
        };
        const std::vector<u32> card = {0, 1, 6, 14, 7}, amd = {1, 6, 7, 14, 0xC1, 0xC6, 0xC7, 0xCE}, shared = {1, 7, 15}, one = {15}, odd = {1, 6}; // a card with its own memory, two orders; memory shared with the processor
        CHECK(pick(card, false) == 2 && pick(card, true) == 3, "a card: written to uncached, read from cached memory");
        CHECK(pick(amd, false) == 1 && pick(amd, true) == 3, "a card with AMD's extra kinds");
        CHECK(pick(shared, false) == 1 && pick(shared, true) == 2, "shared memory");
        CHECK(pick(one, false) == 0 && pick(one, true) == 0, "one kind for all (software)");
        CHECK(pick(odd, true) == 1 && pick(card, true, 1 << 2 | 1 << 1) == 2, "no cached kind, or not for this buffer: the other");
        CHECK(pick({1}, true) == ~0u && pick({0xC6}, false) == ~0u, "none");
    }

    { // the page table of the programs: made in steps, uploaded in parts, against a map of the pages
        std::mt19937_64 rng(33);
        PageTable t;
        std::vector<u8> there; // what the device has
        const u64 kScratch = 0x5000;
        u64 uploaded = 0;
        for (u32 round = 0; round < 200; ++round) {
            std::vector<PageTable::Run> runs;
            std::map<u64, u64> pages;
            u64 at = rng() % 64 * 0x1000 + (round % 2 ? 0x1100000000ull : 0x4000000ull);
            for (u32 k = 0; round % 17 && k < 12; ++k) {
                at += (rng() % 3) * (rng() % 5000) * 0x1000;
                const u64 size = (1 + rng() % (k % 4 ? 40 : 9000)) * 0x1000, host = 0x700000000000ull + rng() % 4096 * 0x1000;
                runs.push_back({at, size, host});
                if (round % 3 == 2) runs.back().host = 0x700000000000ull + at; // (often as it was)
                for (u64 p = 0; p < size; p += 0x1000) pages[(at + p) >> 12] = runs.back().host + p;
                at += size;
            }
            t.Set(kScratch, runs);
            there.resize(t.bytes());
            for (const PageTable::Part& p : t.Changed()) { std::memcpy(there.data() + p.at, t.data() + p.at, p.size); uploaded += p.size; }
            const u64* const e = reinterpret_cast<const u64*>(there.data() + 16);
            const auto look = [&](u64 a) { return e[u32(e[1 + std::min<u64>(a >> 24, gpu::shader::kPageParts)]) + (a >> 12) % gpu::shader::kPagesInPart]; };
            bool good = e[0] == kScratch && look(~u64{0}) == kScratch && look(u64{1} << 40) == kScratch;
            for (const auto& [p, host] : pages) good = good && look(p << 12) == host;
            for (u32 k = 0; k < 20000; ++k) {
                const u64 p = (round % 2 ? 0x1100000000ull >> 12 : 0) + rng() % 200000;
                const auto it = pages.find(p);
                good = good && look(p << 12) == (it == pages.end() ? kScratch : it->second);
            }
            CHECK(good, "page table, round %u", round);
            CHECK(t.Changed().empty(), "nothing changed since");
        }
        CHECK(there.size() < 4 << 20, "parts are used again: %zu bytes", there.size());
        PageTable a; // one page more costs its part, not the table
        a.Set(kScratch, {{0x10000000, 0x40000000, 0x100000}});
        a.Changed();
        a.Set(kScratch, {{0x10000000, 0x40001000, 0x100000}});
        u64 bytes = 0;
        for (const PageTable::Part& p : a.Changed()) bytes += p.size;
        CHECK(bytes <= gpu::shader::kPageParts * 8 + 64 + 2 * gpu::shader::kPagesInPart * 8, "a page more: %llu bytes", static_cast<unsigned long long>(bytes));
    }

    std::printf("limits: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
