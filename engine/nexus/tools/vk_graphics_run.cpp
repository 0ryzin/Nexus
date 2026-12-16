// SPDX-License-Identifier: GPL-3.0-or-later
// Runs the vertex + pixel shader pairs written by shader_fuzz_graphics through a Vulkan graphics
// pipeline (lavapipe in CI): one point from one vertex (two uint4 attributes) into two 1x1
// R32G32B32A32_UINT render targets, constant buffers 0 and 1 bound to both stages (bindings 0, 1
// for the vertex shader; 8, 9 for the pixel shader). The pixels are compared with the IR
// interpreter's colours; a killed pixel must keep the clear value. Original NEXUS code; only the
// Vulkan API is used.
//
//   vk_graphics_run <dir> <cases>
#include <vulkan/vulkan.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

#define VK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { std::fprintf(stderr, "%s failed: %d (line %d)\n", #x, r_, __LINE__); std::exit(2); } } while (0)

VkDevice g_dev;
VkPhysicalDevice g_phys;
constexpr uint32_t kClear = 0xC1EA4EDu;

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

struct Target {
    VkImage image;
    VkDeviceMemory memory;
    VkImageView view;
};
Target MakeTarget() {
    Target t;
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_R32G32B32A32_UINT;
    ii.extent = {1, 1, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VK(vkCreateImage(g_dev, &ii, nullptr, &t.image));
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(g_dev, t.image, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = MemoryType(req.memoryTypeBits, 0);
    VK(vkAllocateMemory(g_dev, &ai, nullptr, &t.memory));
    VK(vkBindImageMemory(g_dev, t.image, t.memory, 0));
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = t.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = VK_FORMAT_R32G32B32A32_UINT;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VK(vkCreateImageView(g_dev, &vi, nullptr, &t.view));
    return t;
}

VkShaderModule Module(const std::vector<char>& spv) {
    VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = spv.size();
    smi.pCode = reinterpret_cast<const uint32_t*>(spv.data());
    VkShaderModule m;
    VK(vkCreateShaderModule(g_dev, &smi, nullptr, &m));
    return m;
}

bool Same(uint32_t a, uint32_t b, uint32_t defined) {
    if (defined == 2 || a == b) return true;
    if (defined == 1) { // any NaN
        float fa, fb;
        std::memcpy(&fa, &a, 4);
        std::memcpy(&fb, &b, 4);
        return std::isnan(fa) && std::isnan(fb);
    }
    return false;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) { std::fprintf(stderr, "usage: vk_graphics_run <dir> <cases>\n"); return 2; }
    const std::string dir = argv[1];
    const int cases = std::atoi(argv[2]);

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "nexus-vk-graphics-run";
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
    std::printf("device: %s\n", props.deviceName);
    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_phys, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qf(qn);
    vkGetPhysicalDeviceQueueFamilyProperties(g_phys, &qn, qf.data());
    uint32_t family = UINT32_MAX;
    for (uint32_t i = 0; i < qn; ++i) if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { family = i; break; }
    if (family == UINT32_MAX) { std::fprintf(stderr, "no graphics queue\n"); return 2; }
    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkPhysicalDeviceFeatures have{}, want{};
    vkGetPhysicalDeviceFeatures(g_phys, &have);
    want.geometryShader = have.geometryShader;          // for the geometry cases
    want.tessellationShader = have.tessellationShader;  // for the tessellation cases
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pEnabledFeatures = &want;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    VK(vkCreateDevice(g_phys, &dci, nullptr, &g_dev));
    VkQueue queue;
    vkGetDeviceQueue(g_dev, family, 0, &queue);

    // render pass: two colour targets, cleared, then copied out
    VkAttachmentDescription att[2] = {};
    VkAttachmentReference ref[2] = {};
    for (uint32_t i = 0; i < 2; ++i) {
        att[i].format = VK_FORMAT_R32G32B32A32_UINT;
        att[i].samples = VK_SAMPLE_COUNT_1_BIT;
        att[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        att[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att[i].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att[i].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att[i].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        att[i].finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        ref[i] = {i, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    }
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 2;
    sub.pColorAttachments = ref;
    VkSubpassDependency dep{};
    dep.srcSubpass = 0;
    dep.dstSubpass = VK_SUBPASS_EXTERNAL;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    dep.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpi.attachmentCount = 2;
    rpi.pAttachments = att;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &sub;
    rpi.dependencyCount = 1;
    rpi.pDependencies = &dep;
    VkRenderPass pass;
    VK(vkCreateRenderPass(g_dev, &rpi, nullptr, &pass));
    Target targets[2] = {MakeTarget(), MakeTarget()};
    VkImageView views[2] = {targets[0].view, targets[1].view};
    VkFramebufferCreateInfo fbi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fbi.renderPass = pass;
    fbi.attachmentCount = 2;
    fbi.pAttachments = views;
    fbi.width = fbi.height = fbi.layers = 1;
    VkFramebuffer fb;
    VK(vkCreateFramebuffer(g_dev, &fbi, nullptr, &fb));

    // descriptors: constant buffers 0, 1 at bindings 0, 1 (vertex) and 8, 9 (pixel)
    const uint32_t bindings[4] = {0, 1, 8, 9};
    VkDescriptorSetLayoutBinding binds[4] = {};
    for (uint32_t i = 0; i < 4; ++i) {
        binds[i].binding = bindings[i];
        binds[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        binds[i].descriptorCount = 1;
        binds[i].stageFlags = i < 2 ? VK_SHADER_STAGE_ALL_GRAPHICS & ~VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_FRAGMENT_BIT; // 0, 1: vertex and the middle stages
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
    VkDescriptorPoolSize psize{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4};
    VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dp.maxSets = 1;
    dp.poolSizeCount = 1;
    dp.pPoolSizes = &psize;
    VkDescriptorPool pool;
    VK(vkCreateDescriptorPool(g_dev, &dp, nullptr, &pool));
    VkDescriptorSetAllocateInfo dsa{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsa.descriptorPool = pool;
    dsa.descriptorSetCount = 1;
    dsa.pSetLayouts = &set_layout;
    VkDescriptorSet set;
    VK(vkAllocateDescriptorSets(g_dev, &dsa, &set));
    Buffer cbuf[2] = {MakeBuffer(65536, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT), MakeBuffer(65536, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT)};
    VkDescriptorBufferInfo infos[4] = {{cbuf[0].buffer, 0, VK_WHOLE_SIZE}, {cbuf[1].buffer, 0, VK_WHOLE_SIZE},
                                       {cbuf[0].buffer, 0, VK_WHOLE_SIZE}, {cbuf[1].buffer, 0, VK_WHOLE_SIZE}};
    VkWriteDescriptorSet writes[4] = {};
    for (uint32_t i = 0; i < 4; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = set;
        writes[i].dstBinding = bindings[i];
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        writes[i].pBufferInfo = &infos[i];
    }
    vkUpdateDescriptorSets(g_dev, 4, writes, 0, nullptr);
    Buffer vertices = MakeBuffer(32, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    Buffer readback = MakeBuffer(32, VK_BUFFER_USAGE_TRANSFER_DST_BIT);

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

    // fixed pipeline state
    VkVertexInputBindingDescription vb{0, 32, VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription va[2] = {{0, 0, VK_FORMAT_R32G32B32A32_UINT, 0}, {1, 0, VK_FORMAT_R32G32B32A32_UINT, 16}};
    VkPipelineVertexInputStateCreateInfo vis{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vis.vertexBindingDescriptionCount = 1;
    vis.pVertexBindingDescriptions = &vb;
    vis.vertexAttributeDescriptionCount = 2;
    vis.pVertexAttributeDescriptions = va;
    VkPipelineInputAssemblyStateCreateInfo ias{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ias.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    VkViewport viewport{0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
    VkRect2D scissor{{0, 0}, {1, 1}};
    VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vps.viewportCount = 1;
    vps.pViewports = &viewport;
    vps.scissorCount = 1;
    vps.pScissors = &scissor;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState blend[2] = {};
    for (auto& b : blend) b.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cbs.attachmentCount = 2;
    cbs.pAttachments = blend;

    int run = 0, mismatched = 0, reported = 0, kills = 0;
    long not_compared = 0;
    for (int c = 0; c < cases; ++c) {
        const std::string base = dir + "/case_" + std::to_string(c);
        const std::vector<char> vsv = ReadFile(base + ".vs.spv"), fsv = ReadFile(base + ".fs.spv"), bin = ReadFile(base + ".gbin");
        const std::vector<char> gsv = ReadFile(base + ".gs.spv"), tcsv = ReadFile(base + ".tcs.spv"), tesv = ReadFile(base + ".tes.spv");
        if (vsv.empty()) continue; // skipped by the generator
        if ((!gsv.empty() && !want.geometryShader) || (!tcsv.empty() && !want.tessellationShader)) { std::fprintf(stderr, "the device lacks geometry or tessellation shaders\n"); return 3; }
        if (bin.size() != (8 + 128 + 8 + 8 + 1) * 4) { std::fprintf(stderr, "case %d: bad data file\n", c); return 2; }
        const uint32_t* d = reinterpret_cast<const uint32_t*>(bin.data());
        std::memcpy(vertices.map, d, 32);
        std::memcpy(cbuf[0].map, d + 8, 256);
        std::memcpy(cbuf[1].map, d + 8 + 64, 256);
        const uint32_t* expect = d + 136;
        const uint32_t* defined = d + 144;
        const bool killed = d[152] != 0;

        std::vector<VkShaderModule> mods;
        std::vector<VkPipelineShaderStageCreateInfo> stages;
        auto add = [&](const std::vector<char>& code, VkShaderStageFlagBits bit) {
            if (code.empty()) return;
            mods.push_back(Module(code));
            VkPipelineShaderStageCreateInfo st{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
            st.stage = bit;
            st.module = mods.back();
            st.pName = "main";
            stages.push_back(st);
        };
        add(vsv, VK_SHADER_STAGE_VERTEX_BIT);
        add(tcsv, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT);
        add(tesv, VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT);
        add(gsv, VK_SHADER_STAGE_GEOMETRY_BIT);
        add(fsv, VK_SHADER_STAGE_FRAGMENT_BIT);
        const bool tess = !tcsv.empty();
        VkPipelineInputAssemblyStateCreateInfo ias_case = ias;
        if (tess) ias_case.topology = VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
        VkPipelineTessellationStateCreateInfo tss{VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO};
        tss.patchControlPoints = 1;
        VkGraphicsPipelineCreateInfo gpi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gpi.stageCount = static_cast<uint32_t>(stages.size());
        gpi.pStages = stages.data();
        gpi.pVertexInputState = &vis;
        gpi.pInputAssemblyState = &ias_case;
        if (tess) gpi.pTessellationState = &tss;
        gpi.pViewportState = &vps;
        gpi.pRasterizationState = &rs;
        gpi.pMultisampleState = &ms;
        gpi.pColorBlendState = &cbs;
        gpi.layout = layout;
        gpi.renderPass = pass;
        VkPipeline pipe;
        VK(vkCreateGraphicsPipelines(g_dev, VK_NULL_HANDLE, 1, &gpi, nullptr, &pipe));

        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK(vkBeginCommandBuffer(cmd, &begin));
        VkClearValue clears[2];
        for (auto& cv : clears) for (uint32_t k = 0; k < 4; ++k) cv.color.uint32[k] = kClear;
        VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rbi.renderPass = pass;
        rbi.framebuffer = fb;
        rbi.renderArea = scissor;
        rbi.clearValueCount = 2;
        rbi.pClearValues = clears;
        vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
        const VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &vertices.buffer, &offset);
        vkCmdDraw(cmd, 1, 1, 0, 0);
        vkCmdEndRenderPass(cmd);
        for (uint32_t i = 0; i < 2; ++i) {
            VkBufferImageCopy copy{};
            copy.bufferOffset = 16 * i;
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {1, 1, 1};
            vkCmdCopyImageToBuffer(cmd, targets[i].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer, 1, &copy);
        }
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        VK(vkEndCommandBuffer(cmd));
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        VK(vkQueueSubmit(queue, 1, &si, fence));
        VK(vkWaitForFences(g_dev, 1, &fence, VK_TRUE, UINT64_MAX));
        VK(vkResetFences(g_dev, 1, &fence));
        VK(vkResetCommandBuffer(cmd, 0));

        const uint32_t* got = static_cast<const uint32_t*>(readback.map);
        bool bad = false;
        for (uint32_t k = 0; k < 8; ++k) {
            const bool ok = killed ? got[k] == kClear : Same(got[k], expect[k], defined[k]);
            if (!killed && defined[k] == 2) ++not_compared;
            if (ok) continue;
            bad = true;
            if (reported < 40) {
                ++reported;
                std::printf("case %d: target %u component %u got 0x%08x expected 0x%08x%s\n", c, k / 4, k % 4, got[k],
                            killed ? kClear : expect[k], killed ? " (killed: clear value)" : "");
            }
        }
        mismatched += bad;
        kills += killed;
        ++run;
        vkDestroyPipeline(g_dev, pipe, nullptr);
        for (VkShaderModule m : mods) vkDestroyShaderModule(g_dev, m, nullptr);
    }
    std::printf("vk_graphics_run: %d vertex+pixel cases drawn (%d killed), %d differ from the IR interpreter (%ld components not compared: undefined bits)\n",
                run, kills, mismatched, not_compared);
    return (mismatched != 0 || run < cases * 9 / 10) ? 1 : 0;
}
