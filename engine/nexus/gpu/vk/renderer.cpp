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
#include "gpu/vk/texture_plan.h"

namespace nexus::gpu::vk {

namespace {

constexpr u32 kCbufBytes = 65536; // the shaders declare 4096 x vec4 per constant buffer

struct Target {
    u32 index = 0;           // colour target (SET_COLOR_TARGET_*(index))
    u64 address = 0;
    u32 nv_format = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
    u32 bpp = 0, width = 0, height = 0;
    bool pitch = false;
    u32 pitch_bytes = 0;
    BlockLinear bl;
    std::vector<u8> guest;   // the target's bytes in guest memory (read before, written after)
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDeviceSize staging_offset = 0;

    u64 GuestOffset(u32 x, u32 y) const { return pitch ? u64{y} * pitch_bytes + u64{x} * bpp : bl.Offset(x * bpp, y); }
};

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

} // namespace

VulkanRenderer::~VulkanRenderer() {
    for (auto& [key, p] : pipelines_) Destroy(p);
    for (auto& [key, smp] : samplers_) dev_.fn().vkDestroySampler(dev_.device(), smp, nullptr);
}

void VulkanRenderer::Destroy(Pipeline& p) {
    const Functions& f = dev_.fn();
    VkDevice d = dev_.device();
    if (p.pipeline) f.vkDestroyPipeline(d, p.pipeline, nullptr);
    if (p.render_pass) f.vkDestroyRenderPass(d, p.render_pass, nullptr);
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
    if (reg(0x12CC) & 1) return "renderer: depth test is not supported yet (GPU step E4)";
    if (reg(0x1538) & 1) return "renderer: depth/stencil targets (SET_ZT_SELECT) are not supported yet (GPU step E4)";
    if (reg(0x1380) & 1) return "renderer: stencil test is not supported yet (GPU step E4)";
    if (reg(0x12EC) & 1) return "renderer: alpha test is not supported yet (GPU step E4)";
    if (reg(0x19C4) & 1) return "renderer: logic operations are not supported yet (GPU step E4)";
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
        if (s.shader->uses_global) return "renderer: global memory access is not supported yet (GPU step E3)";
        slots.push_back(j);
    }
    const bool has_vertex = d.stages[1].enabled, has_pixel = d.stages[5].enabled;
    const bool tess = d.stages[2].enabled || d.stages[3].enabled, geometry = d.stages[4].enabled;
    if (!has_vertex) return "renderer: a draw without a vertex program";
    if (!has_pixel) return "renderer: draws without a pixel program are not supported yet";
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

    // ---- colour targets ----
    const u32 ct = reg(0x121C);
    const u32 count = ct & 0xF;
    if (count == 0 || count > 8) return "renderer: draws without colour targets are not supported yet";
    if (count > 1 && !(reg(0x0FAC) & 1)) return "renderer: several colour targets with SET_CT_MRT_ENABLE false are not supported yet";
    std::vector<Target> targets(count);
    u32 fb_w = ~0u, fb_h = ~0u;
    for (u32 k = 0; k < count; ++k) {
        Target& t = targets[k];
        t.index = (ct >> (4 + 3 * k)) & 7;
        const u32 base = 0x0800 + t.index * 64;
        t.address = (u64{reg(base) & 0xFF} << 32) | reg(base + 4);
        const u32 width = reg(base + 8) & 0x0FFFFFFF, height = reg(base + 0xC) & 0x1FFFF;
        t.nv_format = reg(base + 0x10) & 0xFF;
        const u32 mem = reg(base + 0x14);
        const ColorFormatInfo info = ColorFormat(t.nv_format);
        t.format = ColorTargetFormat(t.nv_format);
        if (t.format == VK_FORMAT_UNDEFINED)
            return "renderer: colour target format " + Hex(t.nv_format) + (info.name ? std::string(" (") + info.name + ")" : std::string()) + " is not supported yet";
        VkFormatProperties fp{};
        f.vkGetPhysicalDeviceFormatProperties(dev_.physical(), t.format, &fp);
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT))
            return "renderer: the Vulkan device cannot render to colour format " + std::string(info.name);
        t.bpp = info.bytes;
        t.pitch = (mem >> 12) & 1;
        if (t.pitch) {
            if (width % t.bpp) return "renderer: pitch " + std::to_string(width) + " is not a whole number of pixels";
            t.pitch_bytes = width;
            t.width = width / t.bpp;
        } else {
            if (mem & 0xF) return "renderer: colour target block width other than one GOB";
            t.width = width;
            t.bl = BlockLinear{t.width * t.bpp, height, 1, (mem >> 4) & 0xF, (mem >> 8) & 0xF};
            if (t.bl.block_height_log2 > 5 || t.bl.block_depth_log2 > 5) return "renderer: colour target block size " + Hex(mem);
        }
        t.height = height;
        if (t.width == 0 || t.height == 0 || t.width > 16384 || t.height > 16384)
            return "renderer: colour target size " + std::to_string(t.width) + "x" + std::to_string(t.height);
        const u64 bytes = t.pitch ? u64{t.pitch_bytes} * t.height : t.bl.size();
        t.guest.resize(bytes);
        if (!as.Read(t.address, t.guest.data(), t.guest.size())) return "renderer: colour target " + std::to_string(t.index) + " is in unmapped GPU memory";
        fb_w = std::min(fb_w, t.width);
        fb_h = std::min(fb_h, t.height);
    }
    // SET_CT_WRITE(i): read per position in the CT_SELECT list. Whether the index is the position
    // or the target number is not confirmed, so the two must agree when the list is not in order.
    std::vector<VkColorComponentFlags> masks(count);
    for (u32 k = 0; k < count; ++k) {
        auto mask = [&](u32 i) {
            const u32 w = reg(0x1A00 + 4 * i);
            return VkColorComponentFlags((w & 1 ? VK_COLOR_COMPONENT_R_BIT : 0) | (w & 0x10 ? VK_COLOR_COMPONENT_G_BIT : 0) |
                                         (w & 0x100 ? VK_COLOR_COMPONENT_B_BIT : 0) | (w & 0x1000 ? VK_COLOR_COMPONENT_A_BIT : 0));
        };
        masks[k] = mask(k);
        if (mask(targets[k].index) != masks[k]) return "renderer: SET_CT_WRITE with a reordered CT_SELECT list is not supported yet";
        if (reg(0x1360 + 4 * k) & 1 || reg(0x1360 + 4 * targets[k].index) & 1) return "renderer: blending is not supported yet (GPU step E4)";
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
        if (reg(0x1644) & 1) { // SET_DA_PRIMITIVE_RESTART
            const bool strip = topology == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP || topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP ||
                               topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN || topology == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY ||
                               topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY;
            const u32 all_ones = d.index_size == 4 ? 0xFFFFFFFFu : (1u << (8 * d.index_size)) - 1;
            if (!strip) return "renderer: primitive restart with list topologies is not supported yet";
            if (reg(0x1648) != all_ones) return "renderer: primitive restart index " + Hex(reg(0x1648)) + " (only all ones is supported yet)";
            restart = true;
        }
        const u64 start = d.index_address + u64{d.first_vertex} * d.index_size, bytes = u64{d.vertex_count} * d.index_size;
        if (bytes > (64u << 20)) return "renderer: more than 64 MiB of indices";
        if (bytes && (start < d.index_address || start + bytes - 1 > d.index_limit))
            return "renderer: indices past the index buffer's limit (SET_INDEX_BUFFER_C/D)";
        indices.resize(bytes);
        if (bytes && !as.Read(start, indices.data(), bytes)) return "renderer: the index buffer is in unmapped GPU memory";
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
        const u32 handle_slot = reg(0x2608) & 0x1F;   // SET_BINDLESS_TEXTURE: CONSTANT_BUFFER_SLOT_SELECT
        const bool via_header = reg(0x1234) & 1;      // SET_SAMPLER_BINDING: VIA_HEADER_BINDING (sampler index = header index)
        const u64 tic_pool = (u64{reg(0x1574) & 0xFF} << 32) | reg(0x1578), tsc_pool = (u64{reg(0x155C) & 0xFF} << 32) | reg(0x1560);
        const u32 tic_max = reg(0x157C) & 0x3FFFFF, tsc_max = reg(0x1564) & 0xFFFFF;
        for (u32 j : slots) {
            const shader::CompiledShader& sh = *d.stages[j].shader;
            for (u32 r = 0; r < sh.textures.size(); ++r) {
                if (r >= 32) return "renderer: more than 32 textures in one stage";
                const auto& [handle, use] = sh.textures[r];
                if (handle_slot >= 18) return "renderer: texture handle constant buffer slot " + std::to_string(handle_slot);
                const ConstantBufferBinding& cb = d.stages[j].cbufs[handle_slot];
                if (!cb.valid || u64{handle} * 4 + 4 > cb.size)
                    return "renderer: texture handle " + std::to_string(handle) + " outside the bound texture constant buffer (slot " + std::to_string(handle_slot) + ")";
                u32 word = 0;
                if (!as.Read(cb.address + u64{handle} * 4, &word, 4)) return "renderer: the texture constant buffer is in unmapped GPU memory";
                const u32 tic = word & 0xFFFFF, tsc = via_header ? tic : word >> 20;
                if (tic > tic_max) return "renderer: texture header index " + std::to_string(tic) + " past the pool's maximum " + std::to_string(tic_max);
                if (tsc > tsc_max) return "renderer: sampler index " + std::to_string(tsc) + " past the pool's maximum " + std::to_string(tsc_max);
                u32 tic_w[8], tsc_w[8];
                if (!as.Read(tic_pool + u64{tic} * 32, tic_w, 32)) return "renderer: the texture header pool is in unmapped GPU memory";
                if (!as.Read(tsc_pool + u64{tsc} * 32, tsc_w, 32)) return "renderer: the sampler pool is in unmapped GPU memory";
                Tex t;
                t.binding = sh.iface.texture_binding_base + r;
                t.stage = VkStage(d.stages[j].stage);
                if (std::string e = PlanTexture(tic_w, use, dev_, t.plan); !e.empty())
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

    // ---- pipeline (cached by everything it is built from) ----
    std::vector<u64> key;
    for (u32 j : slots) key.push_back(reinterpret_cast<u64>(d.stages[j].shader.get()));
    key.push_back(~0ull);
    key.push_back(topology);
    key.push_back(tess ? patch_points : 0);
    key.push_back(restart);
    for (u32 k = 0; k < count; ++k) key.push_back(u64{static_cast<u32>(targets[k].format)} << 8 | masks[k]);
    key.push_back(~0ull);
    for (auto& b : bindings) key.push_back(u64{b.binding} << 32 | b.stride);
    for (auto& a : attrs) key.push_back(u64{a.location} << 48 | u64{a.binding} << 40 | u64{static_cast<u32>(a.format)} << 16 | a.offset);
    auto it = pipelines_.find(key);
    if (it == pipelines_.end()) {
        Pipeline p;
        auto fail = [&](const char* what, VkResult r) { Destroy(p); return std::string("renderer: ") + what + " failed: " + ResultName(r); };
        std::vector<VkDescriptorSetLayoutBinding> lb;
        for (const Cbuf& c : cbufs) lb.push_back({c.binding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, static_cast<VkShaderStageFlags>(c.stage), nullptr});
        for (const Tex& t : texs) lb.push_back({t.binding, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, static_cast<VkShaderStageFlags>(t.stage), nullptr});
        VkDescriptorSetLayoutCreateInfo sl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        sl.bindingCount = static_cast<u32>(lb.size());
        sl.pBindings = lb.data();
        if (VkResult r = f.vkCreateDescriptorSetLayout(device, &sl, nullptr, &p.set_layout); r) return fail("vkCreateDescriptorSetLayout", r);
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &p.set_layout;
        if (VkResult r = f.vkCreatePipelineLayout(device, &pl, nullptr, &p.layout); r) return fail("vkCreatePipelineLayout", r);

        std::vector<VkAttachmentDescription> att(count);
        std::vector<VkAttachmentReference> refs(count);
        for (u32 k = 0; k < count; ++k) {
            att[k] = {0, targets[k].format, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE,
                      VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                      VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
            refs[k] = {k, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        }
        VkSubpassDescription sub{};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = count;
        sub.pColorAttachments = refs.data();
        VkRenderPassCreateInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
        rp.attachmentCount = count;
        rp.pAttachments = att.data();
        rp.subpassCount = 1;
        rp.pSubpasses = &sub;
        if (VkResult r = f.vkCreateRenderPass(device, &rp, nullptr, &p.render_pass); r) return fail("vkCreateRenderPass", r);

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
        std::vector<VkPipelineColorBlendAttachmentState> blend(count);
        for (u32 k = 0; k < count; ++k) blend[k].colorWriteMask = masks[k];
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = count;
        cb.pAttachments = blend.data();
        const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        ds.dynamicStateCount = 2;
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
    Device::Buffer staging, vertices, uniforms, index_buffer, tex_staging;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    auto cleanup = [&]() {
        if (pool) f.vkDestroyDescriptorPool(device, pool, nullptr);
        if (framebuffer) f.vkDestroyFramebuffer(device, framebuffer, nullptr);
        for (Target& t : targets) {
            if (t.view) f.vkDestroyImageView(device, t.view, nullptr);
            if (t.image) f.vkDestroyImage(device, t.image, nullptr);
            if (t.memory) f.vkFreeMemory(device, t.memory, nullptr);
        }
        dev_.DestroyBuffer(staging);
        dev_.DestroyBuffer(vertices);
        dev_.DestroyBuffer(uniforms);
        dev_.DestroyBuffer(index_buffer);
        dev_.DestroyBuffer(tex_staging);
        for (Tex& t : texs) {
            if (t.view) f.vkDestroyImageView(device, t.view, nullptr);
            if (t.image) f.vkDestroyImage(device, t.image, nullptr);
            if (t.memory) f.vkFreeMemory(device, t.memory, nullptr);
        }
    };
    auto fail = [&](const std::string& what) { cleanup(); return "renderer: " + what; };
    auto failr = [&](const char* what, VkResult r) { return fail(std::string(what) + " failed: " + ResultName(r)); };

    VkDeviceSize staging_bytes = 0;
    for (Target& t : targets) {
        t.staging_offset = staging_bytes;
        staging_bytes += (u64{t.width} * t.height * t.bpp + 15) & ~u64{15};
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = t.format;
        ii.extent = {t.width, t.height, 1};
        ii.mipLevels = 1;
        ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (VkResult r = f.vkCreateImage(device, &ii, nullptr, &t.image); r) return failr("vkCreateImage", r);
        VkMemoryRequirements req;
        f.vkGetImageMemoryRequirements(device, t.image, &req);
        u32 type = dev_.MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (type == ~0u) type = dev_.MemoryType(req.memoryTypeBits, 0);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = type;
        if (VkResult r = f.vkAllocateMemory(device, &ai, nullptr, &t.memory); r) return failr("vkAllocateMemory", r);
        if (VkResult r = f.vkBindImageMemory(device, t.image, t.memory, 0); r) return failr("vkBindImageMemory", r);
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = t.image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = t.format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (VkResult r = f.vkCreateImageView(device, &vi, nullptr, &t.view); r) return failr("vkCreateImageView", r);
    }
    if (!dev_.CreateBuffer(staging_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, staging, why)) return fail(why);
    for (Target& t : targets) { // guest layout -> tightly packed rows
        u8* out = static_cast<u8*>(staging.map) + t.staging_offset;
        for (u32 y = 0; y < t.height; ++y)
            for (u32 x = 0; x < t.width; ++x) std::memcpy(out + (u64{y} * t.width + x) * t.bpp, t.guest.data() + t.GuestOffset(x, y), t.bpp);
    }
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
        VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, std::max<u32>(1, static_cast<u32>(cbufs.size()))},
                                      {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, std::max<u32>(1, static_cast<u32>(texs.size()))}};
        VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pi.maxSets = 1;
        pi.poolSizeCount = 2;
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
    if (!writes.empty()) f.vkUpdateDescriptorSets(device, static_cast<u32>(writes.size()), writes.data(), 0, nullptr);

    std::vector<VkImageView> views;
    for (Target& t : targets) views.push_back(t.view);
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = pipe.render_pass;
    fi.attachmentCount = count;
    fi.pAttachments = views.data();
    fi.width = fb_w;
    fi.height = fb_h;
    fi.layers = 1;
    if (VkResult r = f.vkCreateFramebuffer(device, &fi, nullptr, &framebuffer); r) return failr("vkCreateFramebuffer", r);

    // ---- record: upload, draw, read back ----
    const bool ok = dev_.Submit([&](VkCommandBuffer cmd) {
        auto barrier = [&](VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst,
                           VkPipelineStageFlags s0, VkPipelineStageFlags s1) {
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcAccessMask = src;
            b.dstAccessMask = dst;
            b.oldLayout = from;
            b.newLayout = to;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            f.vkCmdPipelineBarrier(cmd, s0, s1, 0, 0, nullptr, 0, nullptr, 1, &b);
        };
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
        for (Target& t : targets) {
            barrier(t.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferImageCopy c{};
            c.bufferOffset = t.staging_offset;
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageExtent = {t.width, t.height, 1};
            f.vkCmdCopyBufferToImage(cmd, staging.buffer, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
            barrier(t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
        }
        VkRenderPassBeginInfo rb{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rb.renderPass = pipe.render_pass;
        rb.framebuffer = framebuffer;
        rb.renderArea = {{0, 0}, {fb_w, fb_h}};
        f.vkCmdBeginRenderPass(cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
        if (scissor.extent.width && scissor.extent.height && d.vertex_count) {
            f.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe.pipeline);
            f.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe.layout, 0, 1, &set, 0, nullptr);
            for (u32 s = 0; s < 16; ++s)
                if (streams[s].used) f.vkCmdBindVertexBuffers(cmd, s, 1, &vertices.buffer, &streams[s].offset);
            f.vkCmdSetViewport(cmd, 0, 1, &vp);
            f.vkCmdSetScissor(cmd, 0, 1, &scissor);
            if (d.indexed) {
                f.vkCmdBindIndexBuffer(cmd, index_buffer.buffer, 0, d.index_size == 4 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
                f.vkCmdDrawIndexed(cmd, d.vertex_count, 1, 0, base_vertex, d.instance);
            } else {
                f.vkCmdDraw(cmd, d.vertex_count, 1, d.first_vertex, d.instance);
            }
        }
        f.vkCmdEndRenderPass(cmd);
        for (Target& t : targets) {
            barrier(t.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferImageCopy c{};
            c.bufferOffset = t.staging_offset;
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageExtent = {t.width, t.height, 1};
            f.vkCmdCopyImageToBuffer(cmd, t.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging.buffer, 1, &c);
        }
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    }, why);
    if (!ok) return fail(why);

    // ---- tightly packed rows -> guest layout, written back ----
    for (Target& t : targets) {
        const u8* in = static_cast<const u8*>(staging.map) + t.staging_offset;
        for (u32 y = 0; y < t.height; ++y)
            for (u32 x = 0; x < t.width; ++x) std::memcpy(t.guest.data() + t.GuestOffset(x, y), in + (u64{y} * t.width + x) * t.bpp, t.bpp);
        if (!as.Write(t.address, t.guest.data(), t.guest.size())) return fail("colour target " + std::to_string(t.index) + " could not be written back");
    }
    cleanup();
    ++draws_;
    return {};
}

} // namespace nexus::gpu::vk
