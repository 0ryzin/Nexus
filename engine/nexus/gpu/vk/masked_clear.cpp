// SPDX-License-Identifier: GPL-3.0-or-later
// See masked_clear.h. Original NEXUS code.
#include "gpu/vk/masked_clear.h"

#include <vector>

#include "gpu/vk/spv_asm.h"

namespace nexus::gpu::vk {

namespace {
// Colour output 0 = the push constant (four words of the output's type); nothing when there is none.
std::vector<u32> FragmentShader(bool color, SampleKind kind) {
    Spv s;
    const u32 main = s.Id(), res = s.Id(), pc = s.Id();
    Spv::Put(s.head, 17, {1});    // Capability Shader
    Spv::Put(s.head, 14, {0, 1}); // Logical, GLSL450
    if (color) Spv::Put(s.head, 15, {4, main, kMainName[0], kMainName[1], res});
    else Spv::Put(s.head, 15, {4, main, kMainName[0], kMainName[1]});
    Spv::Put(s.head, 16, {main, 7}); // OriginUpperLeft
    if (color) Spv::Put(s.deco, 71, {res, 30, 0}); // Location 0
    const u32 v = s.T(19, {}), fn = s.T(33, {v});
    u32 v4 = 0, ptr = 0, zero = 0;
    if (color) {
        const u32 i = s.T(21, {32, 1});
        const u32 t = kind == SampleKind::Sint ? i : kind == SampleKind::Uint ? s.T(21, {32, 0}) : s.T(22, {32});
        v4 = s.T(23, {t, 4});
        const u32 block = s.T(30, {v4});
        Spv::Put(s.deco, 71, {block, 2});        // Block
        Spv::Put(s.deco, 72, {block, 0, 35, 0}); // offset 0
        Spv::Put(s.types, 59, {s.T(32, {3, v4}), res, 3});
        Spv::Put(s.types, 59, {s.T(32, {9, block}), pc, 9});
        ptr = s.T(32, {9, v4});
        zero = s.Const(i, 0);
    }
    Spv::Put(s.body, 54, {v, main, 0, fn});
    Spv::Put(s.body, 248, {s.Id()});
    if (color) Spv::Put(s.body, 62, {res, s.Op(61, v4, {s.Op(65, ptr, {pc, zero})})});
    Spv::Put(s.body, 253, {});
    Spv::Put(s.body, 56, {});
    return s.Done();
}
} // namespace

MaskedClear::~MaskedClear() {
    std::string why;
    dev_.Flush(why);
    for (auto& [k, p] : pipelines_) if (p) dev_.fn().vkDestroyPipeline(dev_.device(), p, nullptr);
    if (layout_) dev_.fn().vkDestroyPipelineLayout(dev_.device(), layout_, nullptr);
}

std::string MaskedClear::Prepare(const Request& q) {
    const Key key = KeyOf(q);
    if (pipelines_.count(key)) return {};
    const Functions& f = dev_.fn();
    const VkDevice d = dev_.device();
    if (!layout_) {
        const VkPushConstantRange pr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.pushConstantRangeCount = 1;
        pl.pPushConstantRanges = &pr;
        if (VkResult r = f.vkCreatePipelineLayout(d, &pl, nullptr, &layout_); r) return std::string("vkCreatePipelineLayout failed: ") + ResultName(r);
    }
    const std::vector<u32> code[2] = {FullTargetVertexShader(), FragmentShader(q.colors != 0, q.kind)};
    VkShaderModule mod[2] = {};
    VkPipelineShaderStageCreateInfo st[2] = {};
    VkResult r = VK_SUCCESS;
    for (int i = 0; i < 2 && !r; ++i) {
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = code[i].size() * 4;
        mi.pCode = code[i].data();
        r = f.vkCreateShaderModule(d, &mi, nullptr, &mod[i]);
        st[i] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        st[i].stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
        st[i].module = mod[i];
        st[i].pName = "main";
    }
    VkPipeline out = VK_NULL_HANDLE;
    if (!r) {
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vs{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vs.viewportCount = vs.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.lineWidth = 1;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = static_cast<VkSampleCountFlagBits>(q.samples);
        VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        ds.stencilTestEnable = q.stencil_mask != 0;
        ds.front = {VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_COMPARE_OP_ALWAYS, 0xFF, 0xFF, 0};
        ds.back = ds.front;
        VkPipelineColorBlendAttachmentState ba{};
        ba.colorWriteMask = q.color_mask;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = q.colors;
        cb.pAttachments = &ba;
        const VkDynamicState dyn[4] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE};
        VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dy.dynamicStateCount = 4;
        dy.pDynamicStates = dyn;
        VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gi.stageCount = 2;
        gi.pStages = st;
        gi.pVertexInputState = &vi;
        gi.pInputAssemblyState = &ia;
        gi.pViewportState = &vs;
        gi.pRasterizationState = &rs;
        gi.pMultisampleState = &ms;
        gi.pDepthStencilState = &ds;
        gi.pColorBlendState = &cb;
        gi.pDynamicState = &dy;
        gi.layout = layout_;
        gi.renderPass = q.pass;
        r = f.vkCreateGraphicsPipelines(d, dev_.pipeline_cache(), 1, &gi, nullptr, &out);
    }
    for (VkShaderModule m : mod) if (m) f.vkDestroyShaderModule(d, m, nullptr);
    if (r) return std::string("the masked clear's pipeline failed: ") + ResultName(r);
    pipelines_[key] = out;
    return {};
}

void MaskedClear::Record(VkCommandBuffer cmd, const Request& q) {
    const Functions& f = dev_.fn();
    f.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines_.at(KeyOf(q)));
    const VkViewport vp{static_cast<float>(q.area.offset.x), static_cast<float>(q.area.offset.y), static_cast<float>(q.area.extent.width),
                        static_cast<float>(q.area.extent.height), 0, 1};
    f.vkCmdSetViewport(cmd, 0, 1, &vp);
    f.vkCmdSetScissor(cmd, 0, 1, &q.area);
    f.vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, q.stencil_mask);
    f.vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, q.stencil);
    f.vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof q.color, q.color);
    f.vkCmdDraw(cmd, 3, 1, 0, 0);
}

} // namespace nexus::gpu::vk
