// SPDX-License-Identifier: GPL-3.0-or-later
// Moving samples between flat and multisampled images (see ms_copy.h). The shaders are assembled
// here as SPIR-V words. Original NEXUS code, written against the SPIR-V and Vulkan specifications.
#include "gpu/vk/ms_copy.h"

#include <initializer_list>
#include <vector>

namespace nexus::gpu::vk {

bool SampleCellOf(u32 mode, SampleCell& out) {
    switch (mode) {
    case 0: out = {0, 0}; return true;         // 1X1
    case 1: case 5: out = {1, 0}; return true; // 2X1, 2X1_D3D
    case 2: out = {1, 1}; return true;         // 2X2
    case 3: case 4: out = {2, 1}; return true; // 4X2, 4X2_D3D
    default: return false;
    }
}

VkFormat CopyFormat(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
    case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
    case VK_FORMAT_R8G8_SRGB: return VK_FORMAT_R8G8_UNORM;
    case VK_FORMAT_R8_SRGB: return VK_FORMAT_R8_UNORM;
    default: return f;
    }
}

namespace {
// A small SPIR-V assembler: sections in the order the specification asks for.
class Spv {
public:
    u32 Id() { return next_++; }
    static void Put(std::vector<u32>& s, u32 op, std::initializer_list<u32> w) {
        s.push_back(static_cast<u32>(w.size() + 1) << 16 | op);
        s.insert(s.end(), w);
    }
    u32 T(u32 op, std::initializer_list<u32> w) { const u32 id = Id(); types.push_back(static_cast<u32>(w.size() + 2) << 16 | op); types.push_back(id); types.insert(types.end(), w); return id; }
    u32 Const(u32 type, u32 v) { const u32 id = Id(); Put(types, 43, {type, id, v}); return id; }
    u32 Var(u32 ptr, u32 sc) { const u32 id = Id(); Put(types, 59, {ptr, id, sc}); return id; }
    u32 Op(u32 op, u32 type, std::initializer_list<u32> w) { const u32 id = Id(); body.push_back(static_cast<u32>(w.size() + 3) << 16 | op); body.push_back(type); body.push_back(id); body.insert(body.end(), w); return id; }
    std::vector<u32> head, deco, types, body;
    std::vector<u32> Done() {
        std::vector<u32> out{0x07230203, 0x00010300, 0, next_, 0};
        for (auto* s : {&head, &deco, &types, &body}) out.insert(out.end(), s->begin(), s->end());
        return out;
    }

private:
    u32 next_ = 1;
};
constexpr u32 kMainName[2] = {0x6E69616D, 0}; // "main"

// A triangle over the whole target, from the vertex index.
std::vector<u32> VertexShader() {
    Spv s;
    const u32 main = s.Id(), vidx = s.Id(), pos = s.Id();
    Spv::Put(s.head, 17, {1});                  // Capability Shader
    Spv::Put(s.head, 14, {0, 1});               // Logical, GLSL450
    Spv::Put(s.head, 15, {0, main, kMainName[0], kMainName[1], vidx, pos}); // EntryPoint Vertex
    Spv::Put(s.deco, 71, {vidx, 11, 42});       // BuiltIn VertexIndex
    Spv::Put(s.deco, 71, {pos, 11, 0});         // BuiltIn Position
    const u32 v = s.T(19, {}), fn = s.T(33, {v}), i32t = s.T(21, {32, 1}), f = s.T(22, {32}), v4 = s.T(23, {f, 4});
    const u32 pi = s.T(32, {1, i32t}), po = s.T(32, {3, v4});
    Spv::Put(s.types, 59, {pi, vidx, 1});
    Spv::Put(s.types, 59, {po, pos, 3});
    const u32 c1 = s.Const(i32t, 1), c2 = s.Const(i32t, 2), f0 = s.Const(f, 0), f1 = s.Const(f, 0x3F800000), f2 = s.Const(f, 0x40000000);
    Spv::Put(s.body, 54, {v, main, 0, fn});
    Spv::Put(s.body, 248, {s.Id()});
    const u32 i = s.Op(61, i32t, {vidx});
    const u32 x = s.Op(199, i32t, {s.Op(196, i32t, {i, c1}), c2}), y = s.Op(199, i32t, {i, c2}); // (i << 1) & 2, i & 2
    const u32 fx = s.Op(131, f, {s.Op(133, f, {s.Op(111, f, {x}), f2}), f1}), fy = s.Op(131, f, {s.Op(133, f, {s.Op(111, f, {y}), f2}), f1});
    Spv::Put(s.body, 62, {pos, s.Op(80, v4, {fx, fy, f0, f1})});
    Spv::Put(s.body, 253, {});
    Spv::Put(s.body, 56, {});
    return s.Done();
}

enum class Out { Float, Sint, Uint, Depth, StencilBit };

// Push constants: ivec4 (cell x log2, cell y log2, stencil bit, unused).
std::vector<u32> FragmentShader(Out out, bool to_ms) {
    Spv s;
    const u32 main = s.Id(), coord = s.Id(), sid = s.Id(), res = s.Id(), pc = s.Id(), tex = s.Id();
    const bool stencil = out == Out::StencilBit;
    Spv::Put(s.head, 17, {1});
    if (to_ms) Spv::Put(s.head, 17, {35});      // SampleRateShading
    Spv::Put(s.head, 14, {0, 1});
    {
        std::vector<u32> e{4, main, kMainName[0], kMainName[1], coord};
        if (to_ms) e.push_back(sid);
        if (!stencil) e.push_back(res);
        s.head.push_back(static_cast<u32>(e.size() + 1) << 16 | 15);
        s.head.insert(s.head.end(), e.begin(), e.end());
    }
    Spv::Put(s.head, 16, {main, 7});            // OriginUpperLeft
    if (out == Out::Depth) Spv::Put(s.head, 16, {main, 12}); // DepthReplacing
    Spv::Put(s.deco, 71, {coord, 11, 15});      // FragCoord
    if (to_ms) { Spv::Put(s.deco, 71, {sid, 11, 18}); Spv::Put(s.deco, 71, {sid, 14}); } // SampleId, Flat
    if (out == Out::Depth) Spv::Put(s.deco, 71, {res, 11, 22}); // FragDepth
    else if (!stencil) Spv::Put(s.deco, 71, {res, 30, 0});       // Location 0
    Spv::Put(s.deco, 71, {tex, 34, 0});
    Spv::Put(s.deco, 71, {tex, 33, 0});
    const u32 v = s.T(19, {}), fn = s.T(33, {v}), b = s.T(20, {}), i = s.T(21, {32, 1}), u = s.T(21, {32, 0}), f = s.T(22, {32});
    const u32 i2 = s.T(23, {i, 2}), i4 = s.T(23, {i, 4}), v4 = s.T(23, {f, 4});
    const u32 comp = out == Out::Sint ? i : out == Out::Uint || stencil ? u : f;
    const u32 texel = comp == f ? v4 : comp == i ? i4 : s.T(23, {u, 4});
    const u32 img = s.T(25, {comp, 1, 0, 0, to_ms ? 0u : 1u, 1, 0}); // 2D; multisampled when it is the source
    const u32 block = s.T(30, {i4});
    Spv::Put(s.deco, 71, {block, 2});           // Block
    Spv::Put(s.deco, 72, {block, 0, 35, 0});    // member offset 0
    Spv::Put(s.types, 59, {s.T(32, {1, v4}), coord, 1});
    if (to_ms) Spv::Put(s.types, 59, {s.T(32, {1, i}), sid, 1});
    if (!stencil) Spv::Put(s.types, 59, {s.T(32, {3, out == Out::Depth ? f : texel}), res, 3});
    Spv::Put(s.types, 59, {s.T(32, {9, block}), pc, 9});
    const u32 pcv = s.T(32, {9, i4});
    Spv::Put(s.types, 59, {s.T(32, {0, img}), tex, 0});
    const u32 c0 = s.Const(i, 0), c1 = s.Const(i, 1), c2 = s.Const(i, 2);
    Spv::Put(s.body, 54, {v, main, 0, fn});
    Spv::Put(s.body, 248, {s.Id()});
    const u32 k = s.Op(61, i4, {s.Op(65, pcv, {pc, c0})});
    const u32 lx = s.Op(81, i, {k, 0}), ly = s.Op(81, i, {k, 1});
    const u32 fc = s.Op(61, v4, {coord});
    const u32 px = s.Op(110, i, {s.Op(81, f, {fc, 0})}), py = s.Op(110, i, {s.Op(81, f, {fc, 1})});
    u32 x, y, sample = 0;
    if (to_ms) { // pixel and sample to the flat texel
        const u32 n = s.Op(61, i, {sid});
        const u32 dx = s.Op(197, i, {s.Op(199, i, {n, c1}), s.Op(199, i, {s.Op(195, i, {n, c1}), c2})}); // (s & 1) | ((s >> 1) & 2)
        const u32 dy = s.Op(199, i, {s.Op(195, i, {n, c1}), c1});
        x = s.Op(128, i, {s.Op(196, i, {px, lx}), dx});
        y = s.Op(128, i, {s.Op(196, i, {py, ly}), dy});
    } else {     // flat texel to its pixel and sample
        const u32 mx = s.Op(199, i, {px, s.Op(130, i, {s.Op(196, i, {c1, lx}), c1})}), my = s.Op(199, i, {py, s.Op(130, i, {s.Op(196, i, {c1, ly}), c1})});
        sample = s.Op(197, i, {s.Op(197, i, {s.Op(199, i, {mx, c1}), s.Op(196, i, {my, c1})}), s.Op(196, i, {s.Op(199, i, {mx, c2}), c1})});
        x = s.Op(195, i, {px, lx});
        y = s.Op(195, i, {py, ly});
    }
    const u32 im = s.Op(61, img, {tex}), at = s.Op(80, i2, {x, y});
    const u32 t = to_ms ? s.Op(95, texel, {im, at, 2, c0}) : s.Op(95, texel, {im, at, 0x40, sample}); // Lod 0 / Sample
    if (stencil) { // killed where the bit is clear; the stencil operation writes the bit elsewhere
        const u32 bit = s.Op(199, u, {s.Op(194, u, {s.Op(81, u, {t, 0}), s.Op(81, i, {k, 2})}), s.Const(u, 1)});
        const u32 clear = s.Op(170, b, {bit, s.Const(u, 0)});
        const u32 kill = s.Id(), go = s.Id();
        Spv::Put(s.body, 247, {go, 0});
        Spv::Put(s.body, 250, {clear, kill, go});
        Spv::Put(s.body, 248, {kill});
        Spv::Put(s.body, 252, {});
        Spv::Put(s.body, 248, {go});
    } else if (out == Out::Depth) {
        Spv::Put(s.body, 62, {res, s.Op(81, f, {t, 0})});
    } else {
        Spv::Put(s.body, 62, {res, t});
    }
    Spv::Put(s.body, 253, {});
    Spv::Put(s.body, 56, {});
    return s.Done();
}

bool IsDepth(SampleKind k) { return k == SampleKind::Depth || k == SampleKind::DepthStencil; }
} // namespace

SampleCopier::~SampleCopier() {
    const Functions& f = dev_.fn();
    const VkDevice d = dev_.device();
    std::string why;
    dev_.Flush(why); // nothing recorded may still use them
    for (auto& [k, p] : passes_) {
        if (p.main) f.vkDestroyPipeline(d, p.main, nullptr);
        if (p.stencil) f.vkDestroyPipeline(d, p.stencil, nullptr);
        if (p.pass) f.vkDestroyRenderPass(d, p.pass, nullptr);
    }
    if (layout_) f.vkDestroyPipelineLayout(d, layout_, nullptr);
    if (set_layout_) f.vkDestroyDescriptorSetLayout(d, set_layout_, nullptr);
}

std::string SampleCopier::Layouts() {
    if (layout_) return {};
    const Functions& f = dev_.fn();
    const VkDescriptorSetLayoutBinding b{0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo sl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    sl.bindingCount = 1;
    sl.pBindings = &b;
    if (VkResult r = f.vkCreateDescriptorSetLayout(dev_.device(), &sl, nullptr, &set_layout_); r) return std::string("vkCreateDescriptorSetLayout failed: ") + ResultName(r);
    const VkPushConstantRange pr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &set_layout_;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &pr;
    if (VkResult r = f.vkCreatePipelineLayout(dev_.device(), &pl, nullptr, &layout_); r) return std::string("vkCreatePipelineLayout failed: ") + ResultName(r);
    return {};
}

std::string SampleCopier::MakePipeline(const Key& key, bool stencil, VkRenderPass pass, VkPipeline& out) {
    const auto [format, kind, lx, ly, to_ms] = key;
    const Functions& f = dev_.fn();
    const VkDevice d = dev_.device();
    const Out o = stencil ? Out::StencilBit : IsDepth(kind) ? Out::Depth : kind == SampleKind::Sint ? Out::Sint : kind == SampleKind::Uint ? Out::Uint : Out::Float;
    const std::vector<u32> code[2] = {VertexShader(), FragmentShader(o, to_ms)};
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
    if (!r) {
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vs{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vs.viewportCount = vs.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.lineWidth = 1;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = to_ms ? static_cast<VkSampleCountFlagBits>(1u << (lx + ly)) : VK_SAMPLE_COUNT_1_BIT;
        ms.sampleShadingEnable = to_ms;
        ms.minSampleShading = 1;
        VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        if (stencil) {
            ds.stencilTestEnable = VK_TRUE;
            ds.front = {VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_COMPARE_OP_ALWAYS, 0xFF, 0xFF, 0xFF};
            ds.back = ds.front;
        } else if (IsDepth(kind)) {
            ds.depthTestEnable = ds.depthWriteEnable = VK_TRUE;
            ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;
        }
        VkPipelineColorBlendAttachmentState ba{};
        ba.colorWriteMask = 0xF;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = IsDepth(kind) ? 0 : 1;
        cb.pAttachments = &ba;
        const VkDynamicState dyn[3] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK};
        VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dy.dynamicStateCount = stencil ? 3 : 2;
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
        gi.renderPass = pass;
        r = f.vkCreateGraphicsPipelines(d, VK_NULL_HANDLE, 1, &gi, nullptr, &out);
    }
    for (VkShaderModule m : mod) if (m) f.vkDestroyShaderModule(d, m, nullptr);
    return r ? std::string("the sample copy pipeline failed: ") + ResultName(r) : std::string();
}

std::string SampleCopier::Prepare(VkFormat format, SampleKind kind, SampleCell cell, bool to_ms) {
    const Key key{format, kind, cell.x_log2, cell.y_log2, to_ms};
    if (passes_.count(key)) return {};
    if (!dev_.caps().sample_rate_shading) return "multisampled surfaces (the Vulkan device has no sample rate shading)";
    if (std::string e = Layouts(); !e.empty()) return e;
    const bool depth = IsDepth(kind);
    const VkImageLayout at = depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    // every texel is written: nothing is loaded; stencil starts from 0 and gets its set bits
    const VkAttachmentDescription a{0, format, to_ms ? static_cast<VkSampleCountFlagBits>(cell.samples()) : VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                    VK_ATTACHMENT_STORE_OP_STORE, kind == SampleKind::DepthStencil ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                    kind == SampleKind::DepthStencil ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE, at, at};
    const VkAttachmentReference ref{0, at};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = depth ? 0 : 1;
    sub.pColorAttachments = depth ? nullptr : &ref;
    sub.pDepthStencilAttachment = depth ? &ref : nullptr;
    VkRenderPassCreateInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rp.attachmentCount = 1;
    rp.pAttachments = &a;
    rp.subpassCount = 1;
    rp.pSubpasses = &sub;
    Pass& p = passes_[key];
    if (VkResult r = dev_.fn().vkCreateRenderPass(dev_.device(), &rp, nullptr, &p.pass); r) return std::string("vkCreateRenderPass failed: ") + ResultName(r);
    if (std::string e = MakePipeline(key, false, p.pass, p.main); !e.empty()) return e;
    if (kind == SampleKind::DepthStencil) return MakePipeline(key, true, p.pass, p.stencil);
    return {};
}

std::string SampleCopier::Record(VkCommandBuffer cmd, VkFormat format, SampleKind kind, SampleCell cell, bool to_ms, const Side& src, const Side& dst, u32 width,
                                 u32 height) {
    if (std::string e = Prepare(format, kind, cell, to_ms); !e.empty()) return e;
    const Pass& p = passes_.at(Key{format, kind, cell.x_log2, cell.y_log2, to_ms});
    const Functions& f = dev_.fn();
    const VkDevice d = dev_.device();
    const u32 w = to_ms ? width : width << cell.x_log2, h = to_ms ? height : height << cell.y_log2;
    const bool stencil = kind == SampleKind::DepthStencil;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
    const VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 2};
    VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.maxSets = 2;
    pi.poolSizeCount = 1;
    pi.pPoolSizes = &ps;
    if (VkResult r = f.vkCreateDescriptorPool(d, &pi, nullptr, &pool); r) return std::string("vkCreateDescriptorPool failed: ") + ResultName(r);
    dev_.Defer([&f, d, pool] { f.vkDestroyDescriptorPool(d, pool, nullptr); });
    VkDescriptorSet set[2] = {};
    const VkDescriptorSetLayout sl[2] = {set_layout_, set_layout_};
    VkDescriptorSetAllocateInfo sa{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    sa.descriptorPool = pool;
    sa.descriptorSetCount = stencil ? 2 : 1;
    sa.pSetLayouts = sl;
    if (VkResult r = f.vkAllocateDescriptorSets(d, &sa, set); r) return std::string("vkAllocateDescriptorSets failed: ") + ResultName(r);
    const VkImageLayout read = IsDepth(kind) ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    const VkDescriptorImageInfo ii[2] = {{VK_NULL_HANDLE, src.sampled, read}, {VK_NULL_HANDLE, src.stencil, read}};
    for (u32 i = 0; i < sa.descriptorSetCount; ++i) {
        VkWriteDescriptorSet wd{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        wd.dstSet = set[i];
        wd.descriptorCount = 1;
        wd.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        wd.pImageInfo = &ii[i];
        f.vkUpdateDescriptorSets(d, 1, &wd, 0, nullptr);
    }
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = p.pass;
    fi.attachmentCount = 1;
    fi.pAttachments = &dst.attachment;
    fi.width = w;
    fi.height = h;
    fi.layers = 1;
    if (VkResult r = f.vkCreateFramebuffer(d, &fi, nullptr, &fb); r) return std::string("vkCreateFramebuffer failed: ") + ResultName(r);
    dev_.Defer([&f, d, fb] { f.vkDestroyFramebuffer(d, fb, nullptr); });

    VkClearValue clear{};
    VkRenderPassBeginInfo rb{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rb.renderPass = p.pass;
    rb.framebuffer = fb;
    rb.renderArea = {{0, 0}, {w, h}};
    rb.clearValueCount = 1;
    rb.pClearValues = &clear;
    f.vkCmdBeginRenderPass(cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
    const VkViewport vp{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1};
    const VkRect2D sc{{0, 0}, {w, h}};
    f.vkCmdSetViewport(cmd, 0, 1, &vp);
    f.vkCmdSetScissor(cmd, 0, 1, &sc);
    i32 k[4] = {static_cast<i32>(cell.x_log2), static_cast<i32>(cell.y_log2), 0, 0};
    f.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.main);
    f.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &set[0], 0, nullptr);
    f.vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof k, k);
    f.vkCmdDraw(cmd, 3, 1, 0, 0);
    if (stencil) {
        f.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.stencil);
        f.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &set[1], 0, nullptr);
        for (i32 bit = 0; bit < 8; ++bit) {
            k[2] = bit;
            f.vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 1u << bit);
            f.vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof k, k);
            f.vkCmdDraw(cmd, 3, 1, 0, 0);
        }
    }
    f.vkCmdEndRenderPass(cmd);
    return {};
}

} // namespace nexus::gpu::vk
