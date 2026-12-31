// SPDX-License-Identifier: GPL-3.0-or-later
// Runs the SPIR-V test modules written by shader_fuzz on a Vulkan device (lavapipe in CI) and
// compares the registers, predicates and exit kind with the IR interpreter's results. Original
// NEXUS code; only the Vulkan API is used.
//
//   vk_shader_run <dir> <cases> [preserve|flush|lavapipe]
// lavapipe: the modules request nothing, so denormal handling is the device's (lavapipe flushes
// at run time but its compiler folds constants without flushing); the generator marks values
// that depend on it as not compared.
// A NaN matches any NaN (payloads are not specified across implementations); everything else
// must match bit for bit, except that in flush mode +0 and -0 match (the sign of a minimum or
// maximum of two flushed zeros is not specified).
#include <vulkan/vulkan.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "gpu/vk/global_pages.h"

namespace {

#define VK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { std::fprintf(stderr, "%s failed: %d (line %d)\n", #x, r_, __LINE__); std::exit(2); } } while (0)

std::vector<char> ReadFile(const std::string& path) {
    std::vector<char> d;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return d;
    std::fseek(f, 0, SEEK_END);
    d.resize(static_cast<size_t>(std::ftell(f)));
    std::fseek(f, 0, SEEK_SET);
    if (std::fread(d.data(), 1, d.size(), f) != d.size()) d.clear();
    std::fclose(f);
    return d;
}

struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* map = nullptr;
};

VkDevice g_dev;
VkPhysicalDevice g_phys;

Buffer MakeBuffer(VkDeviceSize size, VkBufferUsageFlags usage, bool device_address = false) {
    Buffer b;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = usage;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VK(vkCreateBuffer(g_dev, &bi, nullptr, &b.buffer));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(g_dev, b.buffer, &req);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(g_phys, &mp);
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if ((req.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) { type = i; break; }
    if (type == UINT32_MAX) { std::fprintf(stderr, "no host-visible coherent memory\n"); std::exit(2); }
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    VkMemoryAllocateFlagsInfo flags{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    if (device_address) ai.pNext = &flags;
    VK(vkAllocateMemory(g_dev, &ai, nullptr, &b.memory));
    VK(vkBindBufferMemory(g_dev, b.buffer, b.memory, 0));
    VK(vkMapMemory(g_dev, b.memory, 0, VK_WHOLE_SIZE, 0, &b.map));
    std::memset(b.map, 0, static_cast<size_t>(size));
    return b;
}

void FreeBuffer(Buffer& b) {
    vkUnmapMemory(g_dev, b.memory);
    vkDestroyBuffer(g_dev, b.buffer, nullptr);
    vkFreeMemory(g_dev, b.memory, nullptr);
}

bool g_flush = false;

bool Same(uint32_t a, uint32_t b) {
    if (a == b) return true;
    if (g_flush && (a & 0x7FFFFFFFu) == 0 && (b & 0x7FFFFFFFu) == 0) return true;
    float fa, fb;
    std::memcpy(&fa, &a, 4);
    std::memcpy(&fb, &b, 4);
    return std::isnan(fa) && std::isnan(fb);
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) { std::fprintf(stderr, "usage: vk_shader_run <dir> <cases>\n"); return 2; }
    const std::string dir = argv[1];
    const int cases = std::atoi(argv[2]);
    const std::string mode = argc > 3 ? argv[3] : "preserve";
    g_flush = mode == "flush";

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "nexus-vk-shader-run";
    app.apiVersion = VK_API_VERSION_1_2; // float controls are core in 1.2
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VkInstance inst;
    VK(vkCreateInstance(&ici, nullptr, &inst));
    uint32_t n = 0;
    VK(vkEnumeratePhysicalDevices(inst, &n, nullptr));
    if (n == 0) { std::fprintf(stderr, "no Vulkan device\n"); return 2; }
    std::vector<VkPhysicalDevice> devs(n);
    VK(vkEnumeratePhysicalDevices(inst, &n, devs.data()));
    g_phys = devs[0];
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(g_phys, &props);
    std::printf("device: %s (Vulkan %u.%u, driver 0x%x)\n", props.deviceName, VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion), props.driverVersion);
    { // the modules ask for denormals and signed zeros, infinities, NaNs to be preserved
        VkPhysicalDeviceFloatControlsProperties fc{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FLOAT_CONTROLS_PROPERTIES};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        p2.pNext = &fc;
        vkGetPhysicalDeviceProperties2(g_phys, &p2);
        std::printf("float controls: denorm preserve f32 %u, denorm flush f32 %u, signed zero/inf/nan preserve f32 %u; mode %s\n",
                    fc.shaderDenormPreserveFloat32, fc.shaderDenormFlushToZeroFloat32, fc.shaderSignedZeroInfNanPreserveFloat32,
                    mode.c_str());
        const bool denorm_ok = mode == "lavapipe" || (mode == "flush" ? fc.shaderDenormFlushToZeroFloat32 : fc.shaderDenormPreserveFloat32);
        if (!denorm_ok || !fc.shaderSignedZeroInfNanPreserveFloat32) {
            std::fprintf(stderr, "this device cannot run NEXUS's modules exactly (float controls missing)\n");
            return 3;
        }
    }
    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_phys, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qf(qn);
    vkGetPhysicalDeviceQueueFamilyProperties(g_phys, &qn, qf.data());
    uint32_t family = UINT32_MAX;
    for (uint32_t i = 0; i < qn; ++i) if (qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { family = i; break; }
    if (family == UINT32_MAX) { std::fprintf(stderr, "no compute queue\n"); return 2; }
    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    // global memory: buffer device addresses (Vulkan 1.2) and 64-bit integers
    VkPhysicalDeviceVulkan12Features have12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceFeatures2 have2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    have2.pNext = &have12;
    vkGetPhysicalDeviceFeatures2(g_phys, &have2);
    if (!have12.bufferDeviceAddress || !have2.features.shaderInt64) { std::fprintf(stderr, "device lacks bufferDeviceAddress or shaderInt64\n"); return 3; }
    VkPhysicalDeviceVulkan12Features want12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    want12.bufferDeviceAddress = VK_TRUE;
    VkPhysicalDeviceFeatures want{};
    want.shaderInt64 = VK_TRUE;
    want.shaderFloat64 = have2.features.shaderFloat64; // (doubles)
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = &want12;
    dci.pEnabledFeatures = &want;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    VK(vkCreateDevice(g_phys, &dci, nullptr, &g_dev));
    VkQueue queue;
    vkGetDeviceQueue(g_dev, family, 0, &queue);

    // bindings: 0 state (storage), 1 and 2 constant buffers 0 and 1 (uniform), 64 the global
    // memory table (storage; TestCompute's binding)
    VkDescriptorSetLayoutBinding binds[4] = {};
    for (uint32_t i = 0; i < 4; ++i) {
        binds[i].binding = i == 3 ? 64 : i;
        binds[i].descriptorType = i == 0 || i == 3 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        binds[i].descriptorCount = 1;
        binds[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dl.bindingCount = 4;
    dl.pBindings = binds;
    VkDescriptorSetLayout set_layout;
    VK(vkCreateDescriptorSetLayout(g_dev, &dl, nullptr, &set_layout));
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &set_layout;
    VkPipelineLayout layout;
    VK(vkCreatePipelineLayout(g_dev, &pl, nullptr, &layout));
    VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2}};
    VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dp.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    dp.maxSets = 1;
    dp.poolSizeCount = 2;
    dp.pPoolSizes = sizes;
    VkDescriptorPool pool;
    VK(vkCreateDescriptorPool(g_dev, &dp, nullptr, &pool));
    VkCommandPoolCreateInfo cp{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cp.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cp.queueFamilyIndex = family;
    VkCommandPool cmd_pool;
    VK(vkCreateCommandPool(g_dev, &cp, nullptr, &cmd_pool));
    VkCommandBufferAllocateInfo cba{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cba.commandPool = cmd_pool;
    cba.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cba.commandBufferCount = 1;
    VkCommandBuffer cmd;
    VK(vkAllocateCommandBuffers(g_dev, &cba, &cmd));
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    VK(vkCreateFence(g_dev, &fci, nullptr, &fence));

    Buffer state = MakeBuffer(265 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    Buffer cbuf[2] = {MakeBuffer(65536, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT), MakeBuffer(65536, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT)};
    // guest global memory: 64 words at kGlobalBase, then 64 scratch words for unmapped accesses
    constexpr uint64_t kGlobalBase = 0x0000000123400000ull;
    constexpr uint32_t kGlobalWords = 64;
    constexpr uint32_t kPage = 4096, kScratch = 16384; // (programs find memory by pages; the scratch area also takes the addresses that had none)
    Buffer gmem = MakeBuffer(kPage + kScratch, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, true);
    std::memset(gmem.map, 0, kPage + kScratch);
    VkBufferDeviceAddressInfo bda{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    bda.buffer = gmem.buffer;
    const VkDeviceAddress gaddr = vkGetBufferDeviceAddress(g_dev, &bda);
    nexus::gpu::vk::PageTable pages; // the renderer's
    pages.Set(gaddr + kPage, {{kGlobalBase, kPage, gaddr}});
    Buffer table = MakeBuffer(static_cast<uint32_t>(pages.bytes()), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    std::memcpy(table.map, pages.data(), pages.bytes());

    int run = 0, mismatched = 0, reported = 0;
    long not_compared = 0;
    int absent = 0;
    for (int c = 0; c < cases; ++c) {
        const std::string base = dir + "/case_" + std::to_string(c);
        const std::vector<char> spv = ReadFile(base + ".spv"), bin = ReadFile(base + ".bin");
        if (spv.empty()) { ++absent; continue; } // skipped by the generator
        const size_t base_words = 265 + 128 + 265 + 265;
        if (bin.size() != base_words * 4 && bin.size() != (base_words + 3 * kGlobalWords) * 4) continue;
        const bool has_global = bin.size() != base_words * 4;
        const uint32_t* data = reinterpret_cast<const uint32_t*>(bin.data());
        std::memcpy(state.map, data, 265 * 4);
        std::memcpy(cbuf[0].map, data + 265, 64 * 4);
        std::memcpy(cbuf[1].map, data + 265 + 64, 64 * 4);
        const uint32_t* expect = data + 265 + 128;
        const uint32_t* defined = expect + 265; // 0 exact, 1 any NaN, 2 not defined (not compared)
        const uint32_t* gm = defined + 265;      // global memory: initial, expected, defined
        std::memset(gmem.map, 0, kPage);
        if (has_global) std::memcpy(gmem.map, gm, kGlobalWords * 4);

        VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smi.codeSize = spv.size();
        smi.pCode = reinterpret_cast<const uint32_t*>(spv.data());
        VkShaderModule module;
        VK(vkCreateShaderModule(g_dev, &smi, nullptr, &module));
        VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cpi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cpi.stage.module = module;
        cpi.stage.pName = "main";
        cpi.layout = layout;
        VkPipeline pipe;
        VK(vkCreateComputePipelines(g_dev, VK_NULL_HANDLE, 1, &cpi, nullptr, &pipe));

        VkDescriptorSetAllocateInfo dsa{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dsa.descriptorPool = pool;
        dsa.descriptorSetCount = 1;
        dsa.pSetLayouts = &set_layout;
        VkDescriptorSet set;
        VK(vkAllocateDescriptorSets(g_dev, &dsa, &set));
        VkDescriptorBufferInfo infos[4] = {{state.buffer, 0, VK_WHOLE_SIZE}, {cbuf[0].buffer, 0, VK_WHOLE_SIZE}, {cbuf[1].buffer, 0, VK_WHOLE_SIZE}, {table.buffer, 0, VK_WHOLE_SIZE}};
        VkWriteDescriptorSet writes[4] = {};
        for (uint32_t i = 0; i < 4; ++i) {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = set;
            writes[i].dstBinding = binds[i].binding;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = binds[i].descriptorType;
            writes[i].pBufferInfo = &infos[i];
        }
        vkUpdateDescriptorSets(g_dev, 4, writes, 0, nullptr);

        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK(vkBeginCommandBuffer(cmd, &begin));
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
        vkCmdDispatch(cmd, 1, 1, 1);
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        VK(vkEndCommandBuffer(cmd));
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        VK(vkQueueSubmit(queue, 1, &si, fence));
        VK(vkWaitForFences(g_dev, 1, &fence, VK_TRUE, UINT64_MAX));
        VK(vkResetFences(g_dev, 1, &fence));
        VK(vkResetCommandBuffer(cmd, 0));

        const uint32_t* got = static_cast<const uint32_t*>(state.map);
        bool bad = false;
        for (int k = 0; k < 265; ++k) {
            if (defined[k] == 2) { ++not_compared; continue; }
            if (Same(got[k], expect[k])) continue;
            bad = true;
            if (reported < 40) {
                ++reported;
                const char* what = k < 256 ? "r" : k < 264 ? "p" : "result";
                std::printf("case %d: %s%d got 0x%08x expected 0x%08x\n", c, what, k < 256 ? k : k < 264 ? k - 256 : 0, got[k], expect[k]);
            }
        }
        if (has_global) {
            const uint32_t* gg = static_cast<const uint32_t*>(gmem.map);
            for (uint32_t k = 0; k < kGlobalWords; ++k) {
                if (gm[2 * kGlobalWords + k] == 2) { ++not_compared; continue; }
                if (gg[k] == gm[kGlobalWords + k]) continue;
                bad = true;
                if (reported < 40) { ++reported; std::printf("case %d: global word %u got 0x%08x expected 0x%08x\n", c, k, gg[k], gm[kGlobalWords + k]); }
            }
        }
        mismatched += bad;
        ++run;
        VK(vkFreeDescriptorSets(g_dev, pool, 1, &set));
        vkDestroyPipeline(g_dev, pipe, nullptr);
        vkDestroyShaderModule(g_dev, module, nullptr);
    }
    FreeBuffer(state);
    FreeBuffer(cbuf[0]);
    FreeBuffer(cbuf[1]);
    FreeBuffer(gmem);
    FreeBuffer(table);
    vkDestroyFence(g_dev, fence, nullptr);
    vkDestroyCommandPool(g_dev, cmd_pool, nullptr);
    vkDestroyDescriptorPool(g_dev, pool, nullptr);
    vkDestroyPipelineLayout(g_dev, layout, nullptr);
    vkDestroyDescriptorSetLayout(g_dev, set_layout, nullptr);
    vkDestroyDevice(g_dev, nullptr);
    vkDestroyInstance(inst, nullptr);
    std::printf("vk_shader_run: %d cases run, %d differ from the IR interpreter (%ld registers/predicates not compared: undefined bits)\n",
                run, mismatched, not_compared);
    return (mismatched != 0 || run + absent != cases || run < cases * 9 / 10) ? 1 : 0;
}
