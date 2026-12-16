// SPDX-License-Identifier: GPL-3.0-or-later
// Texture differential, second half: runs the modules written by shader_tex_fuzz on a Vulkan
// device (lavapipe in CI) with the fixture textures (tools/tex_fixture.h) bound, and compares the
// registers with the IR interpreter's (which used the fixture model). Original NEXUS code; only
// the Vulkan API is used.
//
//   vk_texture_run <dir> <cases>
#include <vulkan/vulkan.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "tools/tex_fixture.h"

using namespace tex_fixture;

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

VkDevice g_dev;
VkPhysicalDevice g_phys;

uint32_t MemoryType(uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(g_phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    std::fprintf(stderr, "no suitable memory type\n");
    std::exit(2);
}

struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* map = nullptr;
};
Buffer MakeBuffer(VkDeviceSize size, VkBufferUsageFlags usage) {
    Buffer b;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = usage;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VK(vkCreateBuffer(g_dev, &bi, nullptr, &b.buffer));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(g_dev, b.buffer, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VK(vkAllocateMemory(g_dev, &ai, nullptr, &b.memory));
    VK(vkBindBufferMemory(g_dev, b.buffer, b.memory, 0));
    VK(vkMapMemory(g_dev, b.memory, 0, VK_WHOLE_SIZE, 0, &b.map));
    std::memset(b.map, 0, static_cast<size_t>(size));
    return b;
}

struct Texture {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
};

// One-time command buffer helper
struct Submitter {
    VkQueue queue;
    VkCommandBuffer cmd;
    VkFence fence;
    void Begin() {
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK(vkBeginCommandBuffer(cmd, &begin));
    }
    void End() {
        VK(vkEndCommandBuffer(cmd));
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        VK(vkQueueSubmit(queue, 1, &si, fence));
        VK(vkWaitForFences(g_dev, 1, &fence, VK_TRUE, UINT64_MAX));
        VK(vkResetFences(g_dev, 1, &fence));
        VK(vkResetCommandBuffer(cmd, 0));
    }
};

Texture MakeTexture(u32 handle, Submitter& sub) {
    const Fixture& f = kFixtures[handle];
    Texture t;
    const bool cube = f.dim == ir::TexDim::Cube, d3 = f.dim == ir::TexDim::D3, d1 = f.dim == ir::TexDim::D1;
    const u32 layers = (f.array || cube) ? f.d : 1;
    const VkFormat format = f.depth ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_R32G32B32A32_SFLOAT;
    const VkImageAspectFlags aspect = f.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    ii.imageType = d1 ? VK_IMAGE_TYPE_1D : d3 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    ii.format = format;
    ii.extent = {f.w, d1 ? 1u : f.h, d3 ? f.d : 1u};
    ii.mipLevels = f.levels;
    ii.arrayLayers = layers;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VK(vkCreateImage(g_dev, &ii, nullptr, &t.image));
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(g_dev, t.image, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = MemoryType(req.memoryTypeBits, 0);
    VK(vkAllocateMemory(g_dev, &ai, nullptr, &t.memory));
    VK(vkBindImageMemory(g_dev, t.image, t.memory, 0));

    // contents: per level, per layer (3D: per slice within the level)
    std::vector<float> data;
    std::vector<VkBufferImageCopy> regions;
    const u32 comps = f.depth ? 1 : 4;
    for (u32 l = 0; l < f.levels; ++l) {
        const u32 w = LevelSize(f.w, l), h = d1 ? 1 : LevelSize(f.h, l), dd = d3 ? LevelSize(f.d, l) : 1;
        for (u32 layer = 0; layer < layers; ++layer) {
            VkBufferImageCopy r{};
            r.bufferOffset = data.size() * sizeof(float);
            r.imageSubresource = {aspect, l, layer, 1};
            r.imageExtent = {w, h, dd};
            for (u32 z = 0; z < dd; ++z)
                for (u32 y = 0; y < h; ++y)
                    for (u32 x = 0; x < w; ++x)
                        for (u32 c = 0; c < comps; ++c) data.push_back(Texel(handle, l, x, y, d3 ? z : layer, c));
            regions.push_back(r);
        }
    }
    Buffer staging = MakeBuffer(data.size() * sizeof(float), VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    std::memcpy(staging.map, data.data(), data.size() * sizeof(float));
    sub.Begin();
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = t.image;
    b.subresourceRange = {aspect, 0, f.levels, 0, layers};
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(sub.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    vkCmdCopyBufferToImage(sub.cmd, staging.buffer, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, static_cast<uint32_t>(regions.size()), regions.data());
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(sub.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    sub.End();
    vkUnmapMemory(g_dev, staging.memory);
    vkDestroyBuffer(g_dev, staging.buffer, nullptr);
    vkFreeMemory(g_dev, staging.memory, nullptr);

    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = t.image;
    vi.viewType = cube ? VK_IMAGE_VIEW_TYPE_CUBE : d3 ? VK_IMAGE_VIEW_TYPE_3D : d1 ? VK_IMAGE_VIEW_TYPE_1D
                                                                       : f.array ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange = {aspect, 0, f.levels, 0, layers};
    VK(vkCreateImageView(g_dev, &vi, nullptr, &t.view));
    return t;
}

bool Same(uint32_t a, uint32_t b) {
    if (a == b) return true;
    float fa, fb;
    std::memcpy(&fa, &a, 4);
    std::memcpy(&fb, &b, 4);
    return fa != fa && fb != fb; // both NaN
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) { std::fprintf(stderr, "usage: vk_texture_run <dir> <cases>\n"); return 2; }
    const std::string dir = argv[1];
    const int cases = std::atoi(argv[2]);

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "nexus-vk-texture-run";
    app.apiVersion = VK_API_VERSION_1_2;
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
    std::printf("device: %s (Vulkan %u.%u)\n", props.deviceName, VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion));
    VkPhysicalDeviceFeatures have{};
    vkGetPhysicalDeviceFeatures(g_phys, &have);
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
    VkPhysicalDeviceFeatures want{};
    want.imageCubeArray = have.imageCubeArray;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.pEnabledFeatures = &want;
    VK(vkCreateDevice(g_phys, &dci, nullptr, &g_dev));
    Submitter sub;
    vkGetDeviceQueue(g_dev, family, 0, &sub.queue);
    VkCommandPoolCreateInfo cp{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cp.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cp.queueFamilyIndex = family;
    VkCommandPool cmd_pool;
    VK(vkCreateCommandPool(g_dev, &cp, nullptr, &cmd_pool));
    VkCommandBufferAllocateInfo cba{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cba.commandPool = cmd_pool;
    cba.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cba.commandBufferCount = 1;
    VK(vkAllocateCommandBuffers(g_dev, &cba, &sub.cmd));
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VK(vkCreateFence(g_dev, &fci, nullptr, &sub.fence));

    std::vector<Texture> tex;
    for (u32 h = 0; h < kFixtures.size(); ++h) tex.push_back(MakeTexture(h, sub));
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_NEAREST;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = 16.0f;
    VkSampler plain, compare;
    VK(vkCreateSampler(g_dev, &si, nullptr, &plain));
    si.compareEnable = VK_TRUE;
    si.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    VK(vkCreateSampler(g_dev, &si, nullptr, &compare));

    // bindings: 0 state (storage), 19..24 combined image samplers (TestCompute: the k-th handle used at 19 + k)
    constexpr uint32_t kTex = 6;
    VkDescriptorSetLayoutBinding binds[1 + kTex] = {};
    binds[0] = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    for (uint32_t k = 0; k < kTex; ++k) binds[1 + k] = {19 + k, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dl.bindingCount = 1 + kTex;
    dl.pBindings = binds;
    VkDescriptorSetLayout set_layout;
    VK(vkCreateDescriptorSetLayout(g_dev, &dl, nullptr, &set_layout));
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &set_layout;
    VkPipelineLayout layout;
    VK(vkCreatePipelineLayout(g_dev, &pl, nullptr, &layout));
    VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kTex}};
    VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dp.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    dp.maxSets = 1;
    dp.poolSizeCount = 2;
    dp.pPoolSizes = sizes;
    VkDescriptorPool pool;
    VK(vkCreateDescriptorPool(g_dev, &dp, nullptr, &pool));
    Buffer state = MakeBuffer(265 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);

    int run = 0, mismatched = 0, reported = 0, absent = 0;
    for (int c = 0; c < cases; ++c) {
        const std::string base = dir + "/case_" + std::to_string(c);
        const std::vector<char> spv = ReadFile(base + ".spv"), bin = ReadFile(base + ".bin"), handles_raw = ReadFile(base + ".tex");
        if (spv.empty()) { ++absent; continue; }
        if (bin.size() != 530 * 4) { std::fprintf(stderr, "case %d: bad .bin\n", c); return 2; }
        const uint32_t* data = reinterpret_cast<const uint32_t*>(bin.data());
        std::vector<uint32_t> handles(handles_raw.size() / 4);
        std::memcpy(handles.data(), handles_raw.data(), handles.size() * 4);
        std::memcpy(state.map, data, 265 * 4);
        const uint32_t* expect = data + 265;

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
        VkDescriptorBufferInfo buf_info{state.buffer, 0, VK_WHOLE_SIZE};
        VkDescriptorImageInfo img_info[kTex];
        VkWriteDescriptorSet writes[1 + kTex] = {};
        writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &buf_info, nullptr};
        for (uint32_t k = 0; k < kTex; ++k) {
            const uint32_t h = k < handles.size() ? handles[k] : 0; // bindings past the program's handles are not used
            img_info[k] = {kFixtures[h].depth ? compare : plain, tex[h].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            writes[1 + k] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 19 + k, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &img_info[k], nullptr, nullptr};
        }
        vkUpdateDescriptorSets(g_dev, 1 + kTex, writes, 0, nullptr);

        sub.Begin();
        vkCmdBindPipeline(sub.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        vkCmdBindDescriptorSets(sub.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
        vkCmdDispatch(sub.cmd, 1, 1, 1);
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(sub.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        sub.End();

        const uint32_t* got = static_cast<const uint32_t*>(state.map);
        bool bad = false;
        for (int k = 0; k < 256; ++k) {
            if (Same(got[k], expect[k])) continue;
            bad = true;
            if (reported < 40) { ++reported; std::printf("case %d: r%d got 0x%08x expected 0x%08x\n", c, k, got[k], expect[k]); }
        }
        if (got[264] != 1) { bad = true; if (reported < 40) { ++reported; std::printf("case %d: result %u\n", c, got[264]); } }
        mismatched += bad;
        ++run;
        VK(vkFreeDescriptorSets(g_dev, pool, 1, &set));
        vkDestroyPipeline(g_dev, pipe, nullptr);
        vkDestroyShaderModule(g_dev, module, nullptr);
    }
    std::printf("vk_texture_run: %d programs run, %d differ from the IR interpreter with the fixture model\n", run, mismatched);
    return (mismatched != 0 || run + absent != cases || run == 0) ? 1 : 0;
}
