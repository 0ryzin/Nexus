// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Vulkan renderer (GPU step E2). Original NEXUS code; see renderer.h.
//
// Register meanings are from NVIDIA's open-gpu-doc class header clb197.h (MIT) and the field layout
// in envytools' rnndb gf100_3d.xml (MIT; used as a reference only, no code copied). Not confirmed
// by either: that for a pitch-layout colour target SET_COLOR_TARGET_WIDTH holds the pitch in bytes
// (NEXUS assumes it; docs/stage2/RENDERER.md lists it among the unconfirmed semantics).
#include "gpu/vk/renderer.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <bit>
#include <cstring>

#include "gpu/block_linear.h"
#include "gpu/formats.h"
#include "gpu/gpu.h"
#include "gpu/vk/formats.h"
#include "gpu/vk/global_memory.h"
#include "gpu/vk/surfaces.h"
#include "gpu/vk/texture_plan.h"

namespace nexus::gpu::vk {

namespace {

constexpr u32 kCbufBytes = 65536; // the shaders declare 4096 x vec4 per constant buffer

float F(u32 v) { return std::bit_cast<float>(v); }

std::string Hex(u32 v) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%X", v);
    return b;
}

VkShaderStageFlagBits VkStage(shader::SpirvStage s) {
    switch (s) {
    case shader::SpirvStage::Vertex: return VK_SHADER_STAGE_VERTEX_BIT;
    case shader::SpirvStage::TessControl: return VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT;
    case shader::SpirvStage::TessEval: return VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
    case shader::SpirvStage::Geometry: return VK_SHADER_STAGE_GEOMETRY_BIT;
    case shader::SpirvStage::Fragment: return VK_SHADER_STAGE_FRAGMENT_BIT;
    default: return VK_SHADER_STAGE_COMPUTE_BIT;
    }
}

// BEGIN_OP topology as a Vulkan topology (false for the ones Vulkan has no list for).
bool Topology(u32 t, VkPrimitiveTopology& out) {
    static const int kMap[15] = {
        VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, -1 /*LINE_LOOP*/,
        VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN, -1 /*QUADS*/, -1 /*QUAD_STRIP*/, -1 /*POLYGON*/,
        VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY, VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY,
        VK_PRIMITIVE_TOPOLOGY_PATCH_LIST};
    if (t >= 15 || kMap[t] < 0) return false;
    out = static_cast<VkPrimitiveTopology>(kMap[t]);
    return true;
}

// SET_DEPTH_FUNC / compare values: OpenGL 0x200..0x207 and D3D 1..8, both in Vulkan's order
bool CompareOp(u32 v, VkCompareOp& out) {
    if (v >= 0x200 && v <= 0x207) { out = static_cast<VkCompareOp>(v - 0x200); return true; }
    if (v >= 1 && v <= 8) { out = static_cast<VkCompareOp>(v - 1); return true; }
    return false;
}

bool StencilOp(u32 v, VkStencilOp& out) {
    switch (v) {
    case 0x1E00: case 1: out = VK_STENCIL_OP_KEEP; return true;
    case 0x0000: case 2: out = VK_STENCIL_OP_ZERO; return true;
    case 0x1E01: case 3: out = VK_STENCIL_OP_REPLACE; return true;
    case 0x1E02: case 4: out = VK_STENCIL_OP_INCREMENT_AND_CLAMP; return true;
    case 0x1E03: case 5: out = VK_STENCIL_OP_DECREMENT_AND_CLAMP; return true;
    case 0x150A: case 6: out = VK_STENCIL_OP_INVERT; return true;
    case 0x8507: case 7: out = VK_STENCIL_OP_INCREMENT_AND_WRAP; return true;
    case 0x8508: case 8: out = VK_STENCIL_OP_DECREMENT_AND_WRAP; return true;
    default: return false;
    }
}

bool BlendOp(u32 v, VkBlendOp& out) {
    switch (v) {
    case 0x8006: case 1: out = VK_BLEND_OP_ADD; return true;
    case 0x800A: case 2: out = VK_BLEND_OP_SUBTRACT; return true;
    case 0x800B: case 3: out = VK_BLEND_OP_REVERSE_SUBTRACT; return true;
    case 0x8007: case 4: out = VK_BLEND_OP_MIN; return true;
    case 0x8008: case 5: out = VK_BLEND_OP_MAX; return true;
    default: return false;
    }
}

// Dual-source factors (SRC1) and D3D's BOTHSRCALPHA pair are not mapped.
bool BlendFactor(u32 v, VkBlendFactor& out) {
    switch (v) {
    case 0x4000: case 0x1: out = VK_BLEND_FACTOR_ZERO; return true;
    case 0x4001: case 0x2: out = VK_BLEND_FACTOR_ONE; return true;
    case 0x4300: case 0x3: out = VK_BLEND_FACTOR_SRC_COLOR; return true;
    case 0x4301: case 0x4: out = VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR; return true;
    case 0x4302: case 0x5: out = VK_BLEND_FACTOR_SRC_ALPHA; return true;
    case 0x4303: case 0x6: out = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; return true;
    case 0x4304: case 0x7: out = VK_BLEND_FACTOR_DST_ALPHA; return true;
    case 0x4305: case 0x8: out = VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA; return true;
    case 0x4306: case 0x9: out = VK_BLEND_FACTOR_DST_COLOR; return true;
    case 0x4307: case 0xA: out = VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR; return true;
    case 0x4308: case 0xB: out = VK_BLEND_FACTOR_SRC_ALPHA_SATURATE; return true;
    case 0xC001: case 0xE: out = VK_BLEND_FACTOR_CONSTANT_COLOR; return true;
    case 0xC002: case 0xF: out = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR; return true;
    case 0xC003: out = VK_BLEND_FACTOR_CONSTANT_ALPHA; return true;
    case 0xC004: out = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA; return true;
    default: return false;
    }
}

} // namespace

VkRenderPass VulkanRenderer::RenderPass(const SurfaceSet& s, std::string& why) {
    std::vector<u32> key;
    for (const ColorSurface& c : s.colors) key.push_back(c.format);
    key.push_back(s.has_depth ? s.depth.format : 0);
    if (auto it = render_passes_.find(key); it != render_passes_.end()) return it->second;
    std::vector<VkAttachmentDescription> att;
    std::vector<VkAttachmentReference> refs;
    for (const ColorSurface& c : s.colors) {
        refs.push_back({static_cast<u32>(att.size()), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL});
        att.push_back({0, c.format, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                       VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL});
    }
    VkAttachmentReference zref{static_cast<u32>(att.size()), VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    if (s.has_depth)
        att.push_back({0, s.depth.format, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_LOAD,
                       VK_ATTACHMENT_STORE_OP_STORE, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL});
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = static_cast<u32>(refs.size());
    sub.pColorAttachments = refs.data();
    sub.pDepthStencilAttachment = s.has_depth ? &zref : nullptr;
    VkRenderPassCreateInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rp.attachmentCount = static_cast<u32>(att.size());
    rp.pAttachments = att.data();
    rp.subpassCount = 1;
    rp.pSubpasses = &sub;
    VkRenderPass pass = VK_NULL_HANDLE;
    if (VkResult r = dev_.fn().vkCreateRenderPass(dev_.device(), &rp, nullptr, &pass); r) {
        why = std::string("vkCreateRenderPass failed: ") + ResultName(r);
        return VK_NULL_HANDLE;
    }
    render_passes_.emplace(key, pass);
    return pass;
}

VulkanRenderer::~VulkanRenderer() {
    for (auto& [key, p] : pipelines_) Destroy(p);
    for (auto& [key, p] : compute_pipelines_) Destroy(p);
    for (auto& [key, smp] : samplers_) dev_.fn().vkDestroySampler(dev_.device(), smp, nullptr);
    for (auto& [key, rp] : render_passes_) dev_.fn().vkDestroyRenderPass(dev_.device(), rp, nullptr);
}

void VulkanRenderer::Destroy(Pipeline& p) {
    const Functions& f = dev_.fn();
    VkDevice d = dev_.device();
    if (p.pipeline) f.vkDestroyPipeline(d, p.pipeline, nullptr);
    if (p.layout) f.vkDestroyPipelineLayout(d, p.layout, nullptr);
    if (p.set_layout) f.vkDestroyDescriptorSetLayout(d, p.set_layout, nullptr);
    for (VkShaderModule m : p.modules) f.vkDestroyShaderModule(d, m, nullptr);
    p = Pipeline{};
}

std::string VulkanRenderer::Draw(const DrawCall& d, AddressSpace& as) {
    const Functions& f = dev_.fn();
    const VkDevice device = dev_.device();
    const Capabilities& caps = dev_.caps();
    if (!d.regs) return "renderer: the draw carries no 3D engine state";
    auto reg = [&](u32 method) { return d.regs[method / 4]; };

    // ---- what this renderer does not carry out yet: a gap, never a silent skip ----
    if (reg(0x1438)) return "renderer: a base instance (SET_GLOBAL_BASE_INSTANCE_INDEX) is not supported yet";
    if (reg(0x1118)) return "renderer: SET_VERTEX_ID_BASE is not supported yet";
    if (reg(0x037C) & 1) {} else return "renderer: rasterizer discard (SET_RASTER_ENABLE false) is not supported yet";
    if (reg(0x19BC) & 1) return "renderer: the depth bounds test is not supported yet";
    if ((reg(0x193C) >> 3) & 3) return "renderer: depth clamping (SET_VIEWPORT_CLIP_CONTROL PIXEL_MIN_Z/MAX_Z) is not supported yet";
    if (reg(0x19C0) & 1) return "renderer: SET_BLEND_FLOAT_OPTION ZERO_TIMES_ANYTHING_IS_ZERO is not supported yet";
    if (reg(0x1534) & 1) return "renderer: multisampling (SET_ANTI_ALIAS_ENABLE) is not supported yet (GPU step E4)";
    if (reg(0x1918) & 1) return "renderer: face culling is not supported yet (GPU step E4: front-face orientation)";
    if (reg(0x15CC) & 0x1FFFF) return "renderer: layered rendering (SET_RT_LAYER) is not supported yet";
    if (reg(0x13AC) & 0x11) return "renderer: lower-left window origin / Y flip (SET_WINDOW_ORIGIN) is not supported yet";
    if (!(reg(0x192C) & 1)) return "renderer: draws with the viewport transform disabled are not supported yet";
    if (!(reg(0x193C) & 1)) return "renderer: the -1..1 clip-space depth range (SET_VIEWPORT_CLIP_CONTROL) is not supported yet (GPU step E4)";

    // ---- stages ----
    std::vector<u32> slots; // pipeline slots in use (1 vertex, 2 tessellation init, 3 tessellation, 4 geometry, 5 pixel)
    for (u32 j = 0; j < 6; ++j) {
        const DrawStage& s = d.stages[j];
        if (!s.enabled) continue;
        if (!s.shader || !s.shader->Ok()) return "renderer: a pipeline stage has no compiled shader";
        if (s.shader->uses_global) {
            if (!s.shader->global_unresolved.empty()) return "renderer: global memory: " + s.shader->global_unresolved;
            if (!caps.buffer_device_address || !caps.int64) return "renderer: global memory needs buffer device addresses and 64-bit integers on the Vulkan device";
            if (s.shader->global_writes && (s.stage == shader::SpirvStage::Fragment ? !caps.fragment_stores_and_atomics : !caps.vertex_stores_and_atomics))
                return "renderer: global memory writes in this stage (the Vulkan device does not allow stores there)";
        }
        slots.push_back(j);
    }
    const bool has_vertex = d.stages[1].enabled, has_pixel = d.stages[5].enabled;
    const bool tess = d.stages[2].enabled || d.stages[3].enabled, geometry = d.stages[4].enabled;
    if (!has_vertex) return "renderer: a draw without a vertex program";
    if (!has_pixel) return "renderer: draws without a pixel program are not supported yet";
    if (d.stages[5].shader->reads_front_face) // Vulkan's FrontFacing follows the pipeline's front face, whose match with SET_FRONT_FACE is not confirmed
        return "renderer: pixel programs that read the front-face input are not supported yet (front-face orientation not confirmed)";
    if (tess && !(d.stages[2].enabled && d.stages[3].enabled)) return "renderer: tessellation needs both tessellation programs";
    if (tess && !caps.tessellation) return "renderer: the Vulkan device has no tessellation shaders";
    if (geometry && !caps.geometry) return "renderer: the Vulkan device has no geometry shaders";

    VkPrimitiveTopology topology;
    if (!Topology(d.topology, topology)) return "renderer: topology " + std::to_string(d.topology) + " (line loops, quads, polygons) is not supported yet";
    if (topology == VK_PRIMITIVE_TOPOLOGY_POINT_LIST && !tess && !geometry) return "renderer: points (point size) are not supported yet (GPU step E4)";
    if (topology == VK_PRIMITIVE_TOPOLOGY_LINE_LIST || topology == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP ||
        topology == VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY || topology == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY)
        if (!tess && !geometry) return "renderer: lines (line width) are not supported yet (GPU step E4)";
    if ((topology >= VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY && topology <= VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY) && !caps.geometry)
        return "renderer: adjacency topologies need geometry shaders on the Vulkan device";
    if ((topology == VK_PRIMITIVE_TOPOLOGY_PATCH_LIST) != tess) return "renderer: patch topology and tessellation programs do not match";
    const u32 patch_points = reg(0x0DCC) & 0xFF;
    if (tess && (patch_points == 0 || patch_points > 32)) return "renderer: patch size " + std::to_string(patch_points);

    // ---- render targets: colour (CT_SELECT) and depth (SET_ZT_SELECT) ----
    SurfaceSet surf(dev_);
    if ((reg(0x121C) & 0xF) == 0) return "renderer: draws without colour targets are not supported yet";
    if (std::string e = surf.Read(d.regs, as, true, {}, reg(0x1538) & 1); !e.empty()) return "renderer: " + e;
    const u32 count = static_cast<u32>(surf.colors.size());
    const u32 fb_w = surf.width, fb_h = surf.height;
    // SET_CT_WRITE(i), SET_BLEND(i) and the per-target blend state are read per position in the
    // CT_SELECT list. Whether the index is the position or the target number is not confirmed,
    // so the two must agree where the list is not in order.
    std::vector<VkPipelineColorBlendAttachmentState> blend(count);
    const bool per_target = reg(0x12E4) & 1;
    for (u32 k = 0; k < count; ++k) {
        auto mask = [&](u32 i) {
            const u32 w = reg(0x1A00 + 4 * i);
            return VkColorComponentFlags((w & 1 ? VK_COLOR_COMPONENT_R_BIT : 0) | (w & 0x10 ? VK_COLOR_COMPONENT_G_BIT : 0) |
                                         (w & 0x100 ? VK_COLOR_COMPONENT_B_BIT : 0) | (w & 0x1000 ? VK_COLOR_COMPONENT_A_BIT : 0));
        };
        auto state = [&](u32 i, VkPipelineColorBlendAttachmentState& b) -> std::string {
            b = VkPipelineColorBlendAttachmentState{};
            b.colorWriteMask = mask(i);
            if (!(reg(0x1360 + 4 * i) & 1)) return {};
            b.blendEnable = VK_TRUE;
            // per target: 0x1E00 + 32 j (separate alpha, colour op/src/dst, alpha op/src/dst); otherwise the common state
            const u32 sep = per_target ? reg(0x1E00 + 32 * i) : reg(0x133C);
            const u32 cop = per_target ? reg(0x1E04 + 32 * i) : reg(0x1340), csrc = per_target ? reg(0x1E08 + 32 * i) : reg(0x1344),
                      cdst = per_target ? reg(0x1E0C + 32 * i) : reg(0x1348);
            u32 aop = per_target ? reg(0x1E10 + 32 * i) : reg(0x134C), asrc = per_target ? reg(0x1E14 + 32 * i) : reg(0x1350),
                adst = per_target ? reg(0x1E18 + 32 * i) : reg(0x1358);
            if (!(sep & 1)) { aop = cop; asrc = csrc; adst = cdst; } // without separate alpha, alpha blends like colour
            if (!BlendOp(cop, b.colorBlendOp) || !BlendOp(aop, b.alphaBlendOp)) return "blend operation " + Hex(cop) + "/" + Hex(aop);
            if (!BlendFactor(csrc, b.srcColorBlendFactor) || !BlendFactor(cdst, b.dstColorBlendFactor) ||
                !BlendFactor(asrc, b.srcAlphaBlendFactor) || !BlendFactor(adst, b.dstAlphaBlendFactor))
                return "blend factors " + Hex(csrc) + ", " + Hex(cdst) + ", " + Hex(asrc) + ", " + Hex(adst) + " (dual-source and D3D both-alpha factors are not supported yet)";
            return {};
        };
        if (std::string e = state(k, blend[k]); !e.empty()) return "renderer: " + e;
        VkPipelineColorBlendAttachmentState other;
        if (std::string e = state(surf.colors[k].index, other); !e.empty()) return "renderer: " + e;
        if (std::memcmp(&other, &blend[k], sizeof other) != 0)
            return "renderer: write masks or blend state that differ between list position and target number in a reordered CT_SELECT list";
        if (blend[k].blendEnable && surf.colors[k].integer) return "renderer: blending into an integer colour target";
        if (k == 0 && (reg(0x12EC) & 1) && surf.colors[k].integer) return "renderer: the alpha test with an integer colour target";
        if (k && std::memcmp(&blend[k], &blend[0], sizeof blend[0]) != 0 && !caps.independent_blend)
            return "renderer: different blend state per target (the Vulkan device has no independent blending)";
    }
    // ---- logic operation (SET_LOGIC_OP, SET_LOGIC_OP_FUNC 0x1500..0x150F: the OpenGL order, which is Vulkan's) ----
    const bool logic = reg(0x19C4) & 1;
    VkLogicOp logic_op = VK_LOGIC_OP_COPY;
    if (logic) {
        const u32 fn = reg(0x19C8);
        if (fn < 0x1500 || fn > 0x150F) return "renderer: logic operation " + Hex(fn);
        if (!caps.logic_op) return "renderer: logic operations (the Vulkan device has none)";
        logic_op = static_cast<VkLogicOp>(fn - 0x1500);
        for (const ColorSurface& c : surf.colors) // Vulkan applies logic operations to integer and normalised formats only
            if (!c.integer && (c.format == VK_FORMAT_R32G32B32A32_SFLOAT || c.format == VK_FORMAT_R16G16B16A16_SFLOAT || c.format == VK_FORMAT_R32G32_SFLOAT ||
                               c.format == VK_FORMAT_R16G16_SFLOAT || c.format == VK_FORMAT_R32_SFLOAT || c.format == VK_FORMAT_R16_SFLOAT ||
                               c.format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 || c.format == VK_FORMAT_R8G8B8A8_SRGB || c.format == VK_FORMAT_B8G8R8A8_SRGB))
                return "renderer: a logic operation on a float or sRGB colour target";
    }
    // ---- depth test ----
    const bool depth_test = surf.has_depth && (reg(0x12CC) & 1);  // without a depth target there is nothing to test against (assumed)
    const bool depth_write = surf.has_depth && (reg(0x12E8) & 1);
    VkCompareOp depth_op = VK_COMPARE_OP_ALWAYS;
    if (depth_test && !CompareOp(reg(0x130C), depth_op)) return "renderer: depth function " + Hex(reg(0x130C));
    // ---- stencil test (one-sided: the same state for both faces) ----
    const bool stencil_test = surf.has_depth && surf.depth.stencil && (reg(0x1380) & 1); // no stencil buffer: nothing to test (assumed)
    VkStencilOpState sop{};
    if (stencil_test) {
        auto face = [&](u32 fail, u32 zfail, u32 zpass, u32 func, VkStencilOpState& o) {
            return StencilOp(reg(fail), o.failOp) && StencilOp(reg(zfail), o.depthFailOp) && StencilOp(reg(zpass), o.passOp) && CompareOp(reg(func), o.compareOp);
        };
        if (!face(0x1384, 0x1388, 0x138C, 0x1390, sop))
            return "renderer: stencil operations " + Hex(reg(0x1384)) + ", " + Hex(reg(0x1388)) + ", " + Hex(reg(0x138C)) + " or function " + Hex(reg(0x1390));
        sop.reference = reg(0x1394) & 0xFF;
        sop.compareMask = reg(0x1398) & 0xFF;
        sop.writeMask = reg(0x139C) & 0xFF;
        if (reg(0x1594) & 1) { // SET_TWO_SIDED_STENCIL_TEST: back-face state; facing needs the front-face orientation (not confirmed)
            VkStencilOpState back{};
            const bool same = face(0x1598, 0x159C, 0x15A0, 0x15A4, back) && (reg(0x0F54) & 0xFF) == sop.reference &&
                              (reg(0x0F5C) & 0xFF) == sop.compareMask && (reg(0x0F58) & 0xFF) == sop.writeMask &&
                              back.failOp == sop.failOp && back.depthFailOp == sop.depthFailOp && back.passOp == sop.passOp && back.compareOp == sop.compareOp;
            if (!same) return "renderer: two-sided stencil with different back-face state is not supported yet (front-face orientation)";
        }
    }

    // ---- viewport 0 and the scissor rectangle ----
    VkViewport vp{};
    {
        const float sx = F(reg(0x0A00)), sy = F(reg(0x0A04)), sz = F(reg(0x0A08));
        const float ox = F(reg(0x0A0C)), oy = F(reg(0x0A10)), oz = F(reg(0x0A14));
        if (!(sx > 0.0f) || !(sy != 0.0f) || !std::isfinite(sx) || !std::isfinite(sy))
            return "renderer: viewport scale " + std::to_string(sx) + ", " + std::to_string(sy) + " is not supported yet";
        // window = scale * ndc + offset, as Vulkan's x + width/2 * (ndc + 1) with a negative height for a negative scale
        vp.x = ox - sx; vp.width = 2.0f * sx;
        vp.y = oy - sy; vp.height = 2.0f * sy;
        vp.minDepth = oz; vp.maxDepth = oz + sz;
        if (!(vp.minDepth >= 0.0f && vp.minDepth <= 1.0f && vp.maxDepth >= 0.0f && vp.maxDepth <= 1.0f))
            return "renderer: a depth range outside 0..1 is not supported yet";
    }
    int x0 = 0, y0 = 0, x1 = static_cast<int>(fb_w), y1 = static_cast<int>(fb_h);
    {
        const u32 ch = reg(0x0FF4), cv = reg(0x0FF8); // SET_SURFACE_CLIP: X 15:0, WIDTH 31:16
        x0 = std::max<int>(x0, ch & 0xFFFF); x1 = std::min<int>(x1, (ch & 0xFFFF) + (ch >> 16));
        y0 = std::max<int>(y0, cv & 0xFFFF); y1 = std::min<int>(y1, (cv & 0xFFFF) + (cv >> 16));
        if (reg(0x0E00) & 1) { // SET_SCISSOR_ENABLE(0); XMIN 15:0, XMAX 31:16
            const u32 h = reg(0x0E04), v = reg(0x0E08);
            x0 = std::max<int>(x0, h & 0xFFFF); x1 = std::min<int>(x1, h >> 16);
            y0 = std::max<int>(y0, v & 0xFFFF); y1 = std::min<int>(y1, v >> 16);
        }
    }
    VkRect2D scissor{{x0, y0}, {static_cast<u32>(std::max(0, x1 - x0)), static_cast<u32>(std::max(0, y1 - y0))}};

    // ---- vertex streams ----
    struct Stream { u32 stride = 0; u64 address = 0, limit = 0; u32 need = 0; VkDeviceSize offset = 0; bool used = false; };
    std::array<Stream, 16> streams{};
    std::vector<VkVertexInputAttributeDescription> attrs;
    const u32 inputs = d.stages[1].shader->input_slots;
    for (u32 i = 0; i < 32; ++i) {
        if (!(inputs >> i & 1)) continue;
        const u32 a = reg(0x1160 + 4 * i);
        if (a & 0x40) return "renderer: constant vertex attributes (SOURCE inactive) are not supported yet";
        const u32 s = a & 0x1F, offset = (a >> 7) & 0x3FFF;
        if (s >= 16) return "renderer: vertex stream " + std::to_string(s);
        const VkFormat fmt = VertexAttributeFormat(a);
        if (fmt == VK_FORMAT_UNDEFINED) return "renderer: vertex attribute format " + Hex(a) + " is not supported yet";
        VkFormatProperties fp{};
        f.vkGetPhysicalDeviceFormatProperties(dev_.physical(), fmt, &fp);
        if (!(fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)) return "renderer: the Vulkan device cannot read vertex format " + Hex(a);
        if (offset > 2047) return "renderer: vertex attribute offset " + std::to_string(offset) + " above Vulkan's guaranteed 2047";
        Stream& st = streams[s];
        if (!st.used) {
            const u32 fmt_reg = reg(0x1C00 + 16 * s);
            if (!(fmt_reg & 0x1000)) return "renderer: a vertex attribute reads disabled stream " + std::to_string(s);
            if (reg(0x1880 + 4 * s) & 1) return "renderer: per-instance vertex streams (SET_VERTEX_STREAM_INSTANCE) are not supported yet";
            st.used = true;
            st.stride = fmt_reg & 0xFFF;
            if (st.stride > 2048) return "renderer: vertex stride " + std::to_string(st.stride) + " above Vulkan's guaranteed 2048";
            st.address = (u64{reg(0x1C04 + 16 * s) & 0xFF} << 32) | reg(0x1C08 + 16 * s);
            st.limit = (u64{reg(0x1F00 + 8 * s) & 0xFF} << 32) | reg(0x1F04 + 8 * s);
        }
        st.need = std::max(st.need, offset + VertexFormatBytes(fmt));
        attrs.push_back({i, s, fmt, offset});
    }
    // ---- indices (indexed draws): read here, so that the vertex streams are read up to the largest index ----
    std::vector<u8> indices;
    bool restart = false;
    const i32 base_vertex = static_cast<i32>(reg(0x1434)); // SET_GLOBAL_BASE_VERTEX_INDEX
    u64 last_vertex = d.vertex_count ? u64{d.first_vertex} + d.vertex_count - 1 : 0;
    if (d.indexed) {
        if (d.index_size != 1 && d.index_size != 2 && d.index_size != 4) return "renderer: index size " + std::to_string(d.index_size);
        if ((reg(0x1644) & 1) && d.inline_indices) return "renderer: primitive restart with inline indices is not supported yet";
        if (reg(0x1644) & 1) { // SET_DA_PRIMITIVE_RESTART
            const bool strip = topology == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP || topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP ||
                               topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN || topology == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY ||
                               topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY;
            const u32 all_ones = d.index_size == 4 ? 0xFFFFFFFFu : (1u << (8 * d.index_size)) - 1;
            if (!strip) return "renderer: primitive restart with list topologies is not supported yet";
            if (reg(0x1648) != all_ones) return "renderer: primitive restart index " + Hex(reg(0x1648)) + " (only all ones is supported yet)";
            restart = true;
        }
        if (d.inline_indices) { // DRAW_INLINE_INDEX*: the indices came in the pushbuffer
            if (d.index_size != 4 || d.inline_indices->size() != d.vertex_count) return "renderer: inline index count";
            indices.resize(u64{d.vertex_count} * 4);
            std::memcpy(indices.data(), d.inline_indices->data(), indices.size());
        } else {
            const u64 start = d.index_address + u64{d.first_vertex} * d.index_size, bytes = u64{d.vertex_count} * d.index_size;
            if (bytes > (64u << 20)) return "renderer: more than 64 MiB of indices";
            if (bytes && (start < d.index_address || start + bytes - 1 > d.index_limit))
                return "renderer: indices past the index buffer's limit (SET_INDEX_BUFFER_C/D)";
            indices.resize(bytes);
            if (bytes && !as.Read(start, indices.data(), bytes)) return "renderer: the index buffer is in unmapped GPU memory";
        }
        const u32 restart_value = d.index_size == 4 ? 0xFFFFFFFFu : (1u << (8 * d.index_size)) - 1;
        i64 lo = INT64_MAX, hi = -1;
        for (u32 i = 0; i < d.vertex_count; ++i) {
            u32 v = 0;
            std::memcpy(&v, &indices[u64{i} * d.index_size], d.index_size);
            if (restart && v == restart_value) continue;
            lo = std::min<i64>(lo, v);
            hi = std::max<i64>(hi, v);
        }
        if (hi >= 0 && lo + base_vertex < 0) return "renderer: a negative vertex index (index + base vertex)";
        last_vertex = hi >= 0 ? static_cast<u64>(hi + base_vertex) : 0;
        if (d.index_size == 1) { // Vulkan has no 8-bit indices without VK_EXT_index_type_uint8: widened to 16 bits
            std::vector<u8> wide(u64{d.vertex_count} * 2);
            for (u32 i = 0; i < d.vertex_count; ++i) {
                const u16 v = indices[i] == 0xFF ? (restart ? 0xFFFF : 0xFF) : indices[i];
                std::memcpy(&wide[u64{i} * 2], &v, 2);
            }
            indices.swap(wide);
        }
    } else if (base_vertex) {
        // a vertex array with a base vertex: whether the GPU adds it to the vertex index is not confirmed
        return "renderer: SET_GLOBAL_BASE_VERTEX_INDEX with a non-indexed draw is not supported yet";
    }
    std::vector<VkVertexInputBindingDescription> bindings;
    VkDeviceSize vertex_bytes = 0;
    for (u32 s = 0; s < 16; ++s) {
        Stream& st = streams[s];
        if (!st.used) continue;
        bindings.push_back({s, st.stride, VK_VERTEX_INPUT_RATE_VERTEX});
        const u64 last = last_vertex;
        const u64 need = last * st.stride + st.need;
        if (need > (64u << 20)) return "renderer: a vertex stream of more than 64 MiB";
        st.need = static_cast<u32>(need);
        st.offset = vertex_bytes;
        vertex_bytes += (need + 15) & ~u64{15};
    }

    // ---- constant buffers ----
    struct Cbuf { u32 binding; VkShaderStageFlagBits stage; const ConstantBufferBinding* b; };
    std::vector<Cbuf> cbufs;
    for (u32 j : slots)
        for (u32 i = 0; i < 18; ++i)
            if (d.stages[j].shader->cbufs_used >> i & 1) cbufs.push_back({j * 18 + i, VkStage(d.stages[j].stage), &d.stages[j].cbufs[i]});

    // ---- textures and samplers: handle -> TIC and TSC indices -> descriptors -> plans ----
    struct Tex {
        u32 binding = 0;
        VkShaderStageFlagBits stage = VK_SHADER_STAGE_VERTEX_BIT;
        TexturePlan plan;
        VkSamplerCreateInfo sci{};
        std::vector<u32> sampler_key;
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkSampler sampler = VK_NULL_HANDLE;
        VkDeviceSize staging_offset = 0;
    };
    std::vector<Tex> texs;
    {
        for (u32 j : slots) {
            const shader::CompiledShader& sh = *d.stages[j].shader;
            for (u32 r = 0; r < sh.textures.size(); ++r) {
                if (r >= 32) return "renderer: more than 32 textures in one stage";
                const auto& [handle, use] = sh.textures[r];
                TextureDescriptors desc;
                std::string why_tex;
                if (!ReadTextureDescriptors(d.regs, d.stages[j].cbufs.data(), as, handle, desc, why_tex)) return "renderer: " + why_tex;
                const u32 tic = desc.tic_index, tsc = desc.tsc_index;
                const u32* tic_w = desc.tic;
                const u32* tsc_w = desc.tsc;
                const auto kind_it = sh.iface.texture_kind.find(handle);
                const shader::AttrType kind = kind_it == sh.iface.texture_kind.end() ? shader::AttrType::Float : kind_it->second;
                Tex t;
                t.binding = sh.iface.texture_binding_base + r;
                t.stage = VkStage(d.stages[j].stage);
                if (std::string e = PlanTexture(tic_w, use, kind, dev_, t.plan); !e.empty())
                    return "renderer: texture " + std::to_string(tic) + " (handle " + std::to_string(handle) + "): " + e;
                if (std::string e = PlanSampler(tsc_w, t.plan, caps, t.sci); !e.empty())
                    return "renderer: sampler " + std::to_string(tsc) + " (handle " + std::to_string(handle) + "): " + e;
                if (t.sci.maxLod < t.sci.minLod) return "renderer: sampler " + std::to_string(tsc) + " with a maximum level below its minimum";
                if (t.sci.minFilter == VK_FILTER_LINEAR || t.sci.magFilter == VK_FILTER_LINEAR || t.sci.mipmapMode == VK_SAMPLER_MIPMAP_MODE_LINEAR) {
                    VkFormatProperties fp{};
                    f.vkGetPhysicalDeviceFormatProperties(dev_.physical(), t.plan.format, &fp);
                    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT))
                        return std::string("renderer: the Vulkan device cannot filter texture format ") + t.plan.storage.name + " linearly";
                }
                t.sampler_key.assign(tsc_w, tsc_w + 8);
                t.sampler_key.push_back(t.plan.image_type);
                texs.push_back(std::move(t));
            }
        }
    }

    // ---- global memory: the guest buffers behind the programs' base pointers ----
    // Each base pointer (a 64-bit word in a constant buffer) names a guest buffer; it is made
    // available from the pointer to the end of its GPU mapping, at most 64 MiB (accesses past that
    // read and write the scratch area: see RENDERER.md). Overlapping windows are merged.
    GlobalWindows gw(dev_);
    std::vector<std::pair<u32, VkShaderStageFlagBits>> gbindings; // table binding, stage
    for (u32 j : slots) {
        const shader::CompiledShader& sh = *d.stages[j].shader;
        if (!sh.uses_global) continue;
        gbindings.push_back({sh.iface.global_table_binding, VkStage(d.stages[j].stage)});
        if (std::string e = gw.Add(sh, d.stages[j].cbufs.data(), as); !e.empty()) return "renderer: " + e;
    }
    const bool global_writes = gw.writes();

    // ---- pipeline (cached by everything it is built from) ----
    std::vector<u64> key;
    for (u32 j : slots) key.push_back(reinterpret_cast<u64>(d.stages[j].shader.get()));
    key.push_back(~0ull);
    key.push_back(topology);
    key.push_back(tess ? patch_points : 0);
    key.push_back(restart);
    for (u32 k = 0; k < count; ++k) {
        key.push_back(static_cast<u32>(surf.colors[k].format));
        u64 b[4] = {};
        std::memcpy(b, &blend[k], std::min(sizeof b, sizeof blend[k]));
        for (u64 w : b) key.push_back(w);
    }
    key.push_back(surf.has_depth ? surf.depth.format : 0);
    key.push_back(logic ? 0x100u | static_cast<u32>(logic_op) : 0u);
    key.push_back(u64{depth_test} | u64{depth_write} << 1 | u64{static_cast<u32>(depth_op)} << 2 | u64{stencil_test} << 8);
    if (stencil_test) {
        key.push_back(u64{static_cast<u32>(sop.failOp)} | u64{static_cast<u32>(sop.passOp)} << 8 | u64{static_cast<u32>(sop.depthFailOp)} << 16 |
                      u64{static_cast<u32>(sop.compareOp)} << 24 | u64{sop.compareMask} << 32 | u64{sop.writeMask} << 40 | u64{sop.reference} << 48);
    }
    key.push_back(~0ull);
    for (auto& b : bindings) key.push_back(u64{b.binding} << 32 | b.stride);
    for (auto& a : attrs) key.push_back(u64{a.location} << 48 | u64{a.binding} << 40 | u64{static_cast<u32>(a.format)} << 16 | a.offset);
    std::string why_rp;
    auto it = pipelines_.find(key);
    if (it == pipelines_.end()) {
        Pipeline p;
        auto fail = [&](const char* what, VkResult r) { Destroy(p); return std::string("renderer: ") + what + " failed: " + ResultName(r); };
        std::vector<VkDescriptorSetLayoutBinding> lb;
        for (const Cbuf& c : cbufs) lb.push_back({c.binding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, static_cast<VkShaderStageFlags>(c.stage), nullptr});
        for (const Tex& t : texs) lb.push_back({t.binding, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, static_cast<VkShaderStageFlags>(t.stage), nullptr});
        for (auto [binding, stage] : gbindings) lb.push_back({binding, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, static_cast<VkShaderStageFlags>(stage), nullptr});
        VkDescriptorSetLayoutCreateInfo sl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        sl.bindingCount = static_cast<u32>(lb.size());
        sl.pBindings = lb.data();
        if (VkResult r = f.vkCreateDescriptorSetLayout(device, &sl, nullptr, &p.set_layout); r) return fail("vkCreateDescriptorSetLayout", r);
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &p.set_layout;
        if (VkResult r = f.vkCreatePipelineLayout(device, &pl, nullptr, &p.layout); r) return fail("vkCreatePipelineLayout", r);

        p.render_pass = RenderPass(surf, why_rp);
        if (!p.render_pass) { Destroy(p); return "renderer: " + why_rp; }

        std::vector<VkPipelineShaderStageCreateInfo> stages;
        for (u32 j : slots) {
            const auto& spv = d.stages[j].shader->spirv;
            VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            mi.codeSize = spv.size() * 4;
            mi.pCode = spv.data();
            VkShaderModule m;
            if (VkResult r = f.vkCreateShaderModule(device, &mi, nullptr, &m); r) return fail("vkCreateShaderModule", r);
            p.modules.push_back(m);
            VkPipelineShaderStageCreateInfo si{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
            si.stage = VkStage(d.stages[j].stage);
            si.module = m;
            si.pName = "main";
            stages.push_back(si);
        }
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        vi.vertexBindingDescriptionCount = static_cast<u32>(bindings.size());
        vi.pVertexBindingDescriptions = bindings.data();
        vi.vertexAttributeDescriptionCount = static_cast<u32>(attrs.size());
        vi.pVertexAttributeDescriptions = attrs.data();
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = topology;
        ia.primitiveRestartEnable = restart ? VK_TRUE : VK_FALSE;
        VkPipelineTessellationStateCreateInfo ts{VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO};
        ts.patchControlPoints = patch_points;
        VkPipelineViewportStateCreateInfo vs{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vs.viewportCount = 1;
        vs.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        dss.depthTestEnable = depth_test;
        dss.depthWriteEnable = depth_write;
        dss.depthCompareOp = depth_op;
        dss.stencilTestEnable = stencil_test;
        dss.front = dss.back = sop;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = count;
        cb.pAttachments = blend.data();
        cb.logicOpEnable = logic;
        cb.logicOp = logic_op;
        const VkDynamicState dyn[3] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS};
        VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        ds.dynamicStateCount = 3;
        ds.pDynamicStates = dyn;
        VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gi.stageCount = static_cast<u32>(stages.size());
        gi.pStages = stages.data();
        gi.pVertexInputState = &vi;
        gi.pInputAssemblyState = &ia;
        gi.pTessellationState = tess ? &ts : nullptr;
        gi.pViewportState = &vs;
        gi.pRasterizationState = &rs;
        gi.pMultisampleState = &ms;
        gi.pColorBlendState = &cb;
        gi.pDepthStencilState = surf.has_depth ? &dss : nullptr;
        gi.pDynamicState = &ds;
        gi.layout = p.layout;
        gi.renderPass = p.render_pass;
        if (VkResult r = f.vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gi, nullptr, &p.pipeline); r) return fail("vkCreateGraphicsPipelines", r);
        for (u32 j : slots) keep_.push_back(d.stages[j].shader);
        it = pipelines_.emplace(key, p).first;
    }
    const Pipeline& pipe = it->second;

    // ---- per-draw resources ----
    std::string why;
    Device::Buffer vertices, uniforms, index_buffer, tex_staging;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    auto cleanup = [&]() {
        if (pool) f.vkDestroyDescriptorPool(device, pool, nullptr);
        surf.Destroy();
        dev_.DestroyBuffer(vertices);
        dev_.DestroyBuffer(uniforms);
        dev_.DestroyBuffer(index_buffer);
        dev_.DestroyBuffer(tex_staging);
        gw.Destroy();
        for (Tex& t : texs) {
            if (t.view) f.vkDestroyImageView(device, t.view, nullptr);
            if (t.image) f.vkDestroyImage(device, t.image, nullptr);
            if (t.memory) f.vkFreeMemory(device, t.memory, nullptr);
        }
    };
    auto fail = [&](const std::string& what) { cleanup(); return "renderer: " + what; };
    auto failr = [&](const char* what, VkResult r) { return fail(std::string(what) + " failed: " + ResultName(r)); };

    if (std::string e = surf.Create(pipe.render_pass); !e.empty()) return fail(e);
    if (vertex_bytes) {
        if (!dev_.CreateBuffer(vertex_bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, true, vertices, why)) return fail(why);
        std::memset(vertices.map, 0, vertex_bytes);
        for (u32 s = 0; s < 16; ++s) {
            const Stream& st = streams[s];
            if (!st.used) continue;
            // bytes past SET_VERTEX_STREAM_LIMIT are not read (they stay zero: what the GPU returns there is not confirmed)
            const u64 avail = st.limit >= st.address ? st.limit - st.address + 1 : 0;
            const u64 n = std::min<u64>(st.need, avail);
            if (n && !as.Read(st.address, static_cast<u8*>(vertices.map) + st.offset, n)) return fail("vertex stream " + std::to_string(s) + " is in unmapped GPU memory");
        }
    }
    if (!indices.empty()) {
        if (!dev_.CreateBuffer(indices.size(), VK_BUFFER_USAGE_INDEX_BUFFER_BIT, true, index_buffer, why)) return fail(why);
        std::memcpy(index_buffer.map, indices.data(), indices.size());
    }
    // texture images: every level and layer read from guest memory and packed for the upload
    {
        VkDeviceSize bytes = 0;
        for (Tex& t : texs) {
            t.staging_offset = bytes;
            const TextureLayout& l = t.plan.layout;
            for (u32 i = 0; i < l.levels; ++i)
                bytes += ((u64{l.level[i].width_el} * l.level[i].height_el * l.level[i].depth * l.level[i].element_bytes + 15) & ~u64{15}) * l.layers;
        }
        if (bytes > (512ull << 20)) return fail("more than 512 MiB of textures in one draw");
        if (bytes && !dev_.CreateBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true, tex_staging, why)) return fail(why);
        for (Tex& t : texs) {
            const TexturePlan& p = t.plan;
            const TextureLayout& l = p.layout;
            std::vector<u8> guest(l.total_bytes);
            if (!as.Read(p.header.address, guest.data(), guest.size()))
                return fail("texture at " + Hex(static_cast<u32>(p.header.address >> 32)) + ":" + Hex(static_cast<u32>(p.header.address)) + " is in unmapped GPU memory");
            u8* out = static_cast<u8*>(tex_staging.map) + t.staging_offset;
            for (u32 k = 0; k < l.layers; ++k)
                for (u32 i = 0; i < l.levels; ++i) {
                    const TextureLevel& lv = l.level[i];
                    const u8* in = guest.data() + u64{k} * l.layer_stride + lv.offset;
                    u8* o = out;
                    for (u32 z = 0; z < lv.depth; ++z)
                        for (u32 y = 0; y < lv.height_el; ++y)
                            for (u32 x = 0; x < lv.width_el; ++x, o += lv.element_bytes) std::memcpy(o, in + lv.Offset(x, y, z), lv.element_bytes);
                    out += (u64(o - out) + 15) & ~u64{15};
                }
            VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ii.imageType = p.image_type;
            ii.format = p.format;
            if (p.cube) ii.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
            ii.extent = {l.level[0].width, l.level[0].height, l.level[0].depth};
            ii.mipLevels = l.levels;
            ii.arrayLayers = l.layers;
            ii.samples = VK_SAMPLE_COUNT_1_BIT;
            ii.tiling = VK_IMAGE_TILING_OPTIMAL;
            ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            if (VkResult r = f.vkCreateImage(device, &ii, nullptr, &t.image); r) return failr("vkCreateImage (texture)", r);
            VkMemoryRequirements req;
            f.vkGetImageMemoryRequirements(device, t.image, &req);
            u32 type = dev_.MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            if (type == ~0u) type = dev_.MemoryType(req.memoryTypeBits, 0);
            VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            ai.allocationSize = req.size;
            ai.memoryTypeIndex = type;
            if (VkResult r = f.vkAllocateMemory(device, &ai, nullptr, &t.memory); r) return failr("vkAllocateMemory (texture)", r);
            if (VkResult r = f.vkBindImageMemory(device, t.image, t.memory, 0); r) return failr("vkBindImageMemory (texture)", r);
            VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vi.image = t.image;
            vi.viewType = p.view_type;
            vi.format = p.format;
            vi.components = p.swizzle;
            vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, p.base_level, p.level_count, 0, l.layers};
            if (VkResult r = f.vkCreateImageView(device, &vi, nullptr, &t.view); r) return failr("vkCreateImageView (texture)", r);
            auto sit = samplers_.find(t.sampler_key);
            if (sit == samplers_.end()) {
                VkSampler smp;
                if (VkResult r = f.vkCreateSampler(device, &t.sci, nullptr, &smp); r) return failr("vkCreateSampler", r);
                sit = samplers_.emplace(t.sampler_key, smp).first;
            }
            t.sampler = sit->second;
        }
    }
    if (!cbufs.empty()) {
        if (!dev_.CreateBuffer(VkDeviceSize{kCbufBytes} * cbufs.size(), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, true, uniforms, why)) return fail(why);
        std::memset(uniforms.map, 0, uniforms.size);
        for (size_t i = 0; i < cbufs.size(); ++i) {
            const ConstantBufferBinding* b = cbufs[i].b;
            if (!b->valid) continue; // an unbound constant buffer reads as zero here
            const u32 n = std::min(b->size, kCbufBytes);
            if (n && !as.Read(b->address, static_cast<u8*>(uniforms.map) + i * kCbufBytes, n)) return fail("a constant buffer is in unmapped GPU memory");
        }
    }
    {
        VkDescriptorPoolSize ps[3] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, std::max<u32>(1, static_cast<u32>(cbufs.size()))},
                                      {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, std::max<u32>(1, static_cast<u32>(texs.size()))},
                                      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, std::max<u32>(1, static_cast<u32>(gbindings.size()))}};
        VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pi.maxSets = 1;
        pi.poolSizeCount = 3;
        pi.pPoolSizes = ps;
        if (VkResult r = f.vkCreateDescriptorPool(device, &pi, nullptr, &pool); r) return failr("vkCreateDescriptorPool", r);
    }
    VkDescriptorSet set;
    VkDescriptorSetAllocateInfo sa{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    sa.descriptorPool = pool;
    sa.descriptorSetCount = 1;
    sa.pSetLayouts = &pipe.set_layout;
    if (VkResult r = f.vkAllocateDescriptorSets(device, &sa, &set); r) return failr("vkAllocateDescriptorSets", r);
    std::vector<VkDescriptorBufferInfo> infos(cbufs.size());
    std::vector<VkWriteDescriptorSet> writes(cbufs.size());
    for (size_t i = 0; i < cbufs.size(); ++i) {
        infos[i] = {uniforms.buffer, i * kCbufBytes, kCbufBytes};
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[i].dstSet = set;
        writes[i].dstBinding = cbufs[i].binding;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        writes[i].pBufferInfo = &infos[i];
    }
    std::vector<VkDescriptorImageInfo> image_infos(texs.size());
    for (size_t i = 0; i < texs.size(); ++i) {
        image_infos[i] = {texs[i].sampler, texs[i].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = set;
        w.dstBinding = texs[i].binding;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = &image_infos[i];
        writes.push_back(w);
    }
    // the global memory table: { uvec4 header (x: range count); u64 e[193] }: range k at e[3k..3k+2]
    // (guest base, size, host device address), e[192] the scratch area's address
    VkDescriptorBufferInfo table_info{};
    if (!gbindings.empty()) {
        if (std::string e = gw.Create(as); !e.empty()) return fail(e);
        table_info = gw.table();
        for (auto [binding, stage] : gbindings) {
            (void)stage;
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = set;
            w.dstBinding = binding;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            w.pBufferInfo = &table_info;
            writes.push_back(w);
        }
    }
    if (!writes.empty()) f.vkUpdateDescriptorSets(device, static_cast<u32>(writes.size()), writes.data(), 0, nullptr);

    // ---- record: upload, draw, read back ----
    const bool ok = dev_.Submit([&](VkCommandBuffer cmd) {
        for (Tex& t : texs) {
            const TextureLayout& l = t.plan.layout;
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcAccessMask = 0;
            b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = t.image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, l.levels, 0, l.layers};
            f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
            std::vector<VkBufferImageCopy> regions;
            VkDeviceSize off = t.staging_offset;
            for (u32 k = 0; k < l.layers; ++k)
                for (u32 i = 0; i < l.levels; ++i) {
                    const TextureLevel& lv = l.level[i];
                    VkBufferImageCopy c{};
                    c.bufferOffset = off;
                    c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i, k, 1};
                    c.imageExtent = {lv.width, lv.height, lv.depth};
                    regions.push_back(c);
                    off += (u64{lv.width_el} * lv.height_el * lv.depth * lv.element_bytes + 15) & ~u64{15};
                }
            f.vkCmdCopyBufferToImage(cmd, tex_staging.buffer, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, static_cast<u32>(regions.size()), regions.data());
            b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        }
        surf.RecordUpload(cmd);
        VkRenderPassBeginInfo rb{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rb.renderPass = pipe.render_pass;
        rb.framebuffer = surf.framebuffer;
        rb.renderArea = {{0, 0}, {fb_w, fb_h}};
        f.vkCmdBeginRenderPass(cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
        if (scissor.extent.width && scissor.extent.height && d.vertex_count) {
            f.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe.pipeline);
            f.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe.layout, 0, 1, &set, 0, nullptr);
            for (u32 s = 0; s < 16; ++s)
                if (streams[s].used) f.vkCmdBindVertexBuffers(cmd, s, 1, &vertices.buffer, &streams[s].offset);
            f.vkCmdSetViewport(cmd, 0, 1, &vp);
            f.vkCmdSetScissor(cmd, 0, 1, &scissor);
            const float constants[4] = {F(reg(0x131C)), F(reg(0x1320)), F(reg(0x1324)), F(reg(0x1328))}; // SET_BLEND_CONST_*
            f.vkCmdSetBlendConstants(cmd, constants);
            if (d.indexed) {
                f.vkCmdBindIndexBuffer(cmd, index_buffer.buffer, 0, d.index_size == 4 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
                f.vkCmdDrawIndexed(cmd, d.vertex_count, 1, 0, base_vertex, d.instance);
            } else {
                f.vkCmdDraw(cmd, d.vertex_count, 1, d.first_vertex, d.instance);
            }
        }
        f.vkCmdEndRenderPass(cmd);
        if (global_writes) { // the programs' stores, visible to the host once the submission is done
            VkMemoryBarrier gb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            gb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            gb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &gb, 0, nullptr, 0, nullptr);
        }
        surf.RecordReadback(cmd);
    }, why);
    if (!ok) return fail(why);

    // ---- tightly packed rows -> guest layout, written back ----
    if (std::string e = surf.WriteBack(as); !e.empty()) return fail(e);
    if (std::string e = gw.WriteBack(as); !e.empty()) return fail(e); // the programs' stores and atomics
    cleanup();
    ++draws_;
    return {};
}

// CLEAR_SURFACE (clb197.h): Z_ENABLE 0, STENCIL_ENABLE 1, R/G/B/A_ENABLE 2..5, MRT_SELECT 9:6 (a
// position in the CT_SELECT list), RT_ARRAY_INDEX 25:10. The area is the surface clip, narrowed by
// SET_CLEAR_SURFACE_CONTROL's choices: the clear rectangle (SET_CLEAR_RECT_*), scissor 0 and
// viewport clip 0. Values: SET_COLOR_CLEAR_VALUE(0..3) (floats), SET_Z_CLEAR_VALUE (float),
// SET_STENCIL_CLEAR_VALUE (7:0).
std::string VulkanRenderer::Clear(const ClearCall& c, AddressSpace& as) {
    if (!c.regs) return "renderer: the clear carries no 3D engine state";
    auto reg = [&](u32 m) { return c.regs[m / 4]; };
    const u32 v = c.value;
    const bool z = v & 1, st = v & 2;
    const u32 rgba = (v >> 2) & 0xF, k = (v >> 6) & 0xF;
    if ((v >> 10) & 0xFFFF) return "renderer: clearing an array layer other than 0 (RT_ARRAY_INDEX) is not supported yet";
    if (rgba && rgba != 0xF) return "renderer: clearing only some colour components is not supported yet";
    const u32 control = reg(0x10F8);
    if (st && (control & 1)) return "renderer: stencil clears that respect the stencil mask are not supported yet";
    if (!rgba && !z && !st) return {}; // nothing selected: nothing to do
    std::vector<u32> pos;
    if (rgba) {
        const u32 ct = reg(0x121C);
        if (k >= (ct & 0xF)) return "renderer: CLEAR_SURFACE MRT_SELECT " + std::to_string(k) + " past SET_CT_SELECT's count";
        if (((ct >> (4 + 3 * k)) & 7) != k) return "renderer: a colour clear with a reordered CT_SELECT list is not supported yet";
        pos.push_back(k);
    }
    const bool want_depth = z || st;
    if (want_depth && !(reg(0x1538) & 1)) return "renderer: a depth or stencil clear without a depth target (SET_ZT_SELECT)";
    SurfaceSet surf(dev_);
    if (std::string e = surf.Read(c.regs, as, false, pos, want_depth); !e.empty()) return "renderer: " + e;
    if (rgba && surf.colors[0].integer) return "renderer: clearing integer colour targets is not supported yet";

    int x0 = 0, y0 = 0, x1 = static_cast<int>(surf.width), y1 = static_cast<int>(surf.height);
    auto narrow = [&](int a0, int b0, int a1, int b1) { x0 = std::max(x0, a0); y0 = std::max(y0, b0); x1 = std::min(x1, a1); y1 = std::min(y1, b1); };
    {
        const u32 h = reg(0x0FF4), w = reg(0x0FF8);
        narrow(h & 0xFFFF, w & 0xFFFF, (h & 0xFFFF) + (h >> 16), (w & 0xFFFF) + (w >> 16));
    }
    if (control & 0x10) narrow(reg(0x0D6C) & 0xFFFF, reg(0x0D70) & 0xFFFF, reg(0x0D6C) >> 16, reg(0x0D70) >> 16);
    if ((control & 0x100) && (reg(0x0E00) & 1)) narrow(reg(0x0E04) & 0xFFFF, reg(0x0E08) & 0xFFFF, reg(0x0E04) >> 16, reg(0x0E08) >> 16);
    if (control & 0x1000) {
        const u32 h = reg(0x0C00), w = reg(0x0C04); // SET_VIEWPORT_CLIP_HORIZONTAL/VERTICAL(0): X0/Y0 15:0, WIDTH/HEIGHT 31:16
        narrow(h & 0xFFFF, w & 0xFFFF, (h & 0xFFFF) + (h >> 16), (w & 0xFFFF) + (w >> 16));
    }
    if (x1 <= x0 || y1 <= y0) { ++clears_; return {}; } // an empty area

    std::string why;
    const VkRenderPass pass = RenderPass(surf, why);
    if (!pass) return "renderer: " + why;
    if (std::string e = surf.Create(pass); !e.empty()) return "renderer: " + e;
    std::vector<VkClearAttachment> atts;
    if (rgba) {
        VkClearAttachment a{VK_IMAGE_ASPECT_COLOR_BIT, 0, {}};
        for (int i = 0; i < 4; ++i) a.clearValue.color.float32[i] = F(reg(0x0D80 + 4 * i));
        atts.push_back(a);
    }
    if (want_depth) {
        VkClearAttachment a{0, 0, {}};
        if (z) a.aspectMask |= VK_IMAGE_ASPECT_DEPTH_BIT;
        if (st && surf.depth.stencil) a.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
        a.clearValue.depthStencil = {F(reg(0x0D90)), reg(0x0DA0) & 0xFF};
        if (a.aspectMask) atts.push_back(a);
        if (z && !(a.clearValue.depthStencil.depth >= 0.0f && a.clearValue.depthStencil.depth <= 1.0f))
            return "renderer: a depth clear value outside 0..1";
    }
    const VkClearRect rect{{{x0, y0}, {static_cast<u32>(x1 - x0), static_cast<u32>(y1 - y0)}}, 0, 1};
    const Functions& f = dev_.fn();
    const bool ok = dev_.Submit([&](VkCommandBuffer cmd) {
        surf.RecordUpload(cmd);
        VkRenderPassBeginInfo rb{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rb.renderPass = pass;
        rb.framebuffer = surf.framebuffer;
        rb.renderArea = {{0, 0}, {surf.width, surf.height}};
        f.vkCmdBeginRenderPass(cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
        if (!atts.empty()) f.vkCmdClearAttachments(cmd, static_cast<u32>(atts.size()), atts.data(), 1, &rect);
        f.vkCmdEndRenderPass(cmd);
        surf.RecordReadback(cmd);
    }, why);
    if (!ok) return "renderer: " + why;
    if (std::string e = surf.WriteBack(as); !e.empty()) return "renderer: " + e;
    ++clears_;
    return {};
}

// A compute launch: the program's constant buffers (the QMD's eight), its global memory and shared
// memory (in the program), one vkCmdDispatch of the grid, then the global memory written back.
std::string VulkanRenderer::Dispatch(const ComputeCall& c, AddressSpace& as) {
    const Functions& f = dev_.fn();
    const VkDevice device = dev_.device();
    const Capabilities& caps = dev_.caps();
    if (!c.shader || !c.shader->Ok()) return "renderer: a compute launch without a compiled program";
    const shader::CompiledShader& sh = *c.shader;
    if (!sh.textures.empty()) return "renderer: textures in compute programs are not supported yet";
    if (sh.cbufs_used >> 8) return "renderer: a compute program reads a constant buffer slot above 7 (the QMD binds 0..7)";
    if (sh.uses_global) {
        if (!sh.global_unresolved.empty()) return "renderer: global memory: " + sh.global_unresolved;
        if (!caps.buffer_device_address || !caps.int64) return "renderer: global memory needs buffer device addresses and 64-bit integers on the Vulkan device";
    }
    for (u32 k = 0; k < 3; ++k)
        if (c.grid[k] > 65535) return "renderer: a compute grid of more than 65535 blocks in one dimension (Vulkan's guaranteed limit)";
    if (!c.grid[0] || !c.grid[1] || !c.grid[2]) { ++dispatches_; return {}; } // an empty grid: nothing runs

    // pipeline, cached by program
    auto it = compute_pipelines_.find(&sh);
    if (it == compute_pipelines_.end()) {
        Pipeline p;
        auto failp = [&](const char* what, VkResult r) { Destroy(p); return std::string("renderer: ") + what + " failed: " + ResultName(r); };
        std::vector<VkDescriptorSetLayoutBinding> lb;
        for (u32 i = 0; i < 8; ++i)
            if (sh.cbufs_used >> i & 1) lb.push_back({sh.iface.cbuf_binding_base + i, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
        if (sh.uses_global) lb.push_back({sh.iface.global_table_binding, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
        VkDescriptorSetLayoutCreateInfo sl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        sl.bindingCount = static_cast<u32>(lb.size());
        sl.pBindings = lb.data();
        if (VkResult r = f.vkCreateDescriptorSetLayout(device, &sl, nullptr, &p.set_layout); r) return failp("vkCreateDescriptorSetLayout", r);
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &p.set_layout;
        if (VkResult r = f.vkCreatePipelineLayout(device, &pl, nullptr, &p.layout); r) return failp("vkCreatePipelineLayout", r);
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = sh.spirv.size() * 4;
        mi.pCode = sh.spirv.data();
        VkShaderModule m;
        if (VkResult r = f.vkCreateShaderModule(device, &mi, nullptr, &m); r) return failp("vkCreateShaderModule", r);
        p.modules.push_back(m);
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = m;
        ci.stage.pName = "main";
        ci.layout = p.layout;
        if (VkResult r = f.vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &p.pipeline); r) return failp("vkCreateComputePipelines", r);
        keep_.push_back(c.shader);
        it = compute_pipelines_.emplace(&sh, p).first;
    }
    const Pipeline& pipe = it->second;

    // resources
    std::string why;
    GlobalWindows gw(dev_);
    if (std::string e = gw.Add(sh, c.cbufs.data(), as); !e.empty()) return "renderer: " + e;
    Device::Buffer uniforms;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    auto cleanup = [&] {
        if (pool) f.vkDestroyDescriptorPool(device, pool, nullptr);
        dev_.DestroyBuffer(uniforms);
        gw.Destroy();
    };
    auto fail = [&](const std::string& e) { cleanup(); return "renderer: " + e; };
    std::vector<u32> slots;
    for (u32 i = 0; i < 8; ++i) if (sh.cbufs_used >> i & 1) slots.push_back(i);
    if (!slots.empty()) {
        if (!dev_.CreateBuffer(VkDeviceSize{kCbufBytes} * slots.size(), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, true, uniforms, why)) return fail(why);
        std::memset(uniforms.map, 0, uniforms.size);
        for (size_t k = 0; k < slots.size(); ++k) {
            const ConstantBufferBinding& b = c.cbufs[slots[k]];
            if (!b.valid) continue; // not bound: reads as zero here
            const u32 n = std::min(b.size, kCbufBytes);
            if (n && !as.Read(b.address, static_cast<u8*>(uniforms.map) + k * kCbufBytes, n)) return fail("a compute constant buffer is in unmapped GPU memory");
        }
    }
    if (std::string e = gw.Create(as); !e.empty()) return fail(e);
    VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, std::max<u32>(1, static_cast<u32>(slots.size()))}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
    VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.maxSets = 1;
    pi.poolSizeCount = 2;
    pi.pPoolSizes = ps;
    if (VkResult r = f.vkCreateDescriptorPool(device, &pi, nullptr, &pool); r) return fail(std::string("vkCreateDescriptorPool failed: ") + ResultName(r));
    VkDescriptorSet set;
    VkDescriptorSetAllocateInfo sa{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    sa.descriptorPool = pool;
    sa.descriptorSetCount = 1;
    sa.pSetLayouts = &pipe.set_layout;
    if (VkResult r = f.vkAllocateDescriptorSets(device, &sa, &set); r) return fail(std::string("vkAllocateDescriptorSets failed: ") + ResultName(r));
    std::vector<VkDescriptorBufferInfo> infos(slots.size() + 1);
    std::vector<VkWriteDescriptorSet> writes;
    for (size_t k = 0; k < slots.size(); ++k) {
        infos[k] = {uniforms.buffer, k * kCbufBytes, kCbufBytes};
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = set;
        w.dstBinding = sh.iface.cbuf_binding_base + slots[k];
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        w.pBufferInfo = &infos[k];
        writes.push_back(w);
    }
    if (sh.uses_global) {
        infos.back() = gw.table();
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = set;
        w.dstBinding = sh.iface.global_table_binding;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w.pBufferInfo = &infos.back();
        writes.push_back(w);
    }
    if (!writes.empty()) f.vkUpdateDescriptorSets(device, static_cast<u32>(writes.size()), writes.data(), 0, nullptr);
    const bool ok = dev_.Submit([&](VkCommandBuffer cmd) {
        f.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe.pipeline);
        f.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe.layout, 0, 1, &set, 0, nullptr);
        f.vkCmdDispatch(cmd, c.grid[0], c.grid[1], c.grid[2]);
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    }, why);
    if (!ok) return fail(why);
    if (std::string e = gw.WriteBack(as); !e.empty()) return fail(e);
    cleanup();
    ++dispatches_;
    return {};
}

} // namespace nexus::gpu::vk
