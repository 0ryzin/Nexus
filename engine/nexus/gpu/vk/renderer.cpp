// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Vulkan renderer (GPU step E2). Original NEXUS code; see renderer.h.
//
// Register meanings are from NVIDIA's open-gpu-doc class header clb197.h (MIT) and the field layout
// in envytools' rnndb gf100_3d.xml (MIT; used as a reference only, no code copied). Not confirmed
// by either: that for a pitch-layout colour target SET_COLOR_TARGET_WIDTH holds the pitch in bytes
// (NEXUS assumes it; docs/stage2/RENDERER.md lists it among the unconfirmed semantics).
#include "gpu/vk/renderer.h"
#include "gpu/surface_copy.h"
#include "gpu/vk/table_run.h"
#include "gpu/vk/disk_cache.h"
#include "gpu/vk/presenter.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <functional>

#include "gpu/block_linear.h"
#include "gpu/formats.h"
#include "gpu/gpu.h"
#include "gpu/pixel.h"
#include "gpu/vk/formats.h"
#include "gpu/storage_image.h"
#include "gpu/vk/global_memory.h"
#include "gpu/vk/limits.h"
#include "gpu/vk/textures.h"
#include "gpu/vk/surfaces.h"
#include "gpu/vk/texture_plan.h"

namespace nexus::gpu::vk {

namespace {
const char* const kNoVertices = "vertices in unmapped GPU memory are read as zeros";

// The storage image records of one program (gpu/storage_image.h), in a uniform buffer of their own.
struct ImageBlock {
    u32 binding = 0;
    VkShaderStageFlagBits stage = VK_SHADER_STAGE_COMPUTE_BIT;
    std::vector<u32> words;
    Device::Buffer buffer;
    VkDescriptorBufferInfo info{};
    // The descriptor write points at `info`: the block must stay where it is until the update.
    bool Write(Device& dev, VkDescriptorSet set, std::vector<VkWriteDescriptorSet>& writes, std::string& why) {
        const VkDeviceSize bytes = words.size() * 4;
        if (!dev.Transient(bytes, 256, buffer, why)) return false;
        std::memcpy(buffer.map, words.data(), bytes);
        info = {buffer.buffer, buffer.offset, bytes};
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = set;
        w.dstBinding = binding;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        w.pBufferInfo = &info;
        writes.push_back(w);
        return true;
    }
};

constexpr u32 kCbufBytes = 65536; // the shaders declare 4096 x vec4 per constant buffer

// The constant buffers of one operation in one piece of transient memory: of each, the bytes its program
// can reach (CompiledShader::cbuf_bytes), zeros past the guest's buffer and for one that is not bound.
struct Constants {
    struct Part { const ConstantBufferBinding* b; u32 bytes; VkDeviceSize at = 0; CopiedConstants* keep = nullptr; };
    std::vector<Part> parts;
    Device::Buffer buffer;
    std::function<bool(u64 address, u64 size, VkBuffer&, VkDeviceSize&)> in_place; // (VulkanRenderer::ReadInPlace)
    bool short_buffers = false; // a binding may be shorter than what the program can reach
    std::function<CopiedConstants*(u64 address, u32 size, bool& there)> copied; // (VulkanRenderer::Copied)
    std::vector<VkDescriptorBufferInfo> direct; // by part: where it is read in place
    void Add(const ConstantBufferBinding* b, u32 bytes) { parts.push_back({b, bytes ? bytes : kCbufBytes}); }
    std::string Read(Device& dev, AddressSpace& as, std::vector<std::string>& notices) {
        VkDeviceSize total = 0;
        direct.assign(parts.size(), {});
        for (size_t k = 0; k < parts.size(); ++k) {
            Part& p = parts[k];
            VkDescriptorBufferInfo& d = direct[k];
            // (a program that indexes its constants could go past the buffer's end: robustBufferAccess, with the buffer's own size)
            const u32 there = std::min(p.b->size & ~15u, p.bytes);
            if (in_place && p.b->valid && !p.b->host && there && (there == p.bytes || short_buffers) && in_place(p.b->address, there, d.buffer, d.offset) && d.offset % 256 == 0) { d.range = there; continue; }
            d = {};
            // (what is past the binding's end reads as zeros by itself then: a program that indexes its constants can reach 64 KiB)
            if (short_buffers) p.bytes = std::clamp(p.b->valid ? (p.b->size + 15) & ~15u : 0u, 16u, p.bytes);
            if (copied && p.b->valid && !p.b->host && there >= 512 && there == p.bytes) { // as an earlier draw of this batch had it
                bool same = false;
                p.keep = copied(p.b->address, there, same);
                if (same) { d = p.keep->at; continue; }
            }
            p.at = total;
            total += (p.bytes + 255u) & ~255u; // (minUniformBufferOffsetAlignment is at most 256)
        }
        if (!total) return {};
        std::string why;
        if (!dev.Transient(total, 256, buffer, why)) return why;
        for (size_t k = 0; k < parts.size(); ++k) {
            if (direct[k].buffer) continue;
            const Part& p = parts[k];
            u8* const to = static_cast<u8*>(buffer.map) + p.at;
            const u32 n = p.b->valid ? std::min(p.b->size, p.bytes) : 0;
            if (n && !p.b->Read(as, 0, to, n)) { // left from work that is over, or bound longer than what is mapped: what is there counts
                u32 first = 0;
                const bool some = as.Read(p.b->address, &first, 4);
                as.ReadZeros(p.b->address, to, n);
                notices.push_back(some ? "a constant buffer is only partly in mapped GPU memory: the rest is read as zeros" : "a constant buffer in unmapped GPU memory is read as zeros");
            }
            std::memset(to + n, 0, p.bytes - n);
            if (p.keep) p.keep->at = {buffer.buffer, buffer.offset + p.at, p.bytes};
        }
        return {};
    }
    VkDescriptorBufferInfo Info(size_t i) const { if (direct[i].buffer) return direct[i]; return {buffer.buffer, buffer.offset + parts[i].at, parts[i].bytes}; }
};

float F(u32 v) { return std::bit_cast<float>(v); }

std::string Hex(u32 v) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%X", v);
    return b;
}
std::string At(u64 address) {
    char b[24];
    std::snprintf(b, sizeof b, "0x%llx", static_cast<unsigned long long>(address));
    return b;
}

VkShaderStageFlagBits VkStage(shader::SpirvStage s) {
    switch (s) {
    case shader::SpirvStage::Vertex: return VK_SHADER_STAGE_VERTEX_BIT;
    case shader::SpirvStage::TessControl: return VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT;
    case shader::SpirvStage::Task: return VK_SHADER_STAGE_TASK_BIT_EXT;
    case shader::SpirvStage::Mesh: return VK_SHADER_STAGE_MESH_BIT_EXT;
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
    case 0xC900: case 0x10: out = VK_BLEND_FACTOR_SRC1_COLOR; return true;
    case 0xC901: case 0x11: out = VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR; return true;
    case 0xC902: case 0x12: out = VK_BLEND_FACTOR_SRC1_ALPHA; return true;
    case 0xC903: case 0x13: out = VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA; return true;
    default: return false;
    }
}

bool Src1(VkBlendFactor f) { return f >= VK_BLEND_FACTOR_SRC1_COLOR && f <= VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA; }
// Direct3D 9's two factors for the source that decide the destination's too.
void BothAlpha(u32& src, u32& dst) {
    if (src == 0xC) { src = 0x5; dst = 0x6; }        // BOTHSRCALPHA: as, 1 - as
    else if (src == 0xD) { src = 0x6; dst = 0x5; }   // BOTHINVSRCALPHA: 1 - as, as
}

// State that changes what a draw does and that this renderer does not carry out: refused when a program turns it
// on, so that it is never ignored in silence. Everything else the engine only stores has no effect on results
// (hints, buffer sizes, counters) or is read somewhere in this file (docs/stage2/RENDERER.md, "State").
void UnsupportedState(const u32* regs, bool fills_rectangles, std::vector<std::string>& notices) {
    static constexpr struct { u32 method, mask, inert; const char* what; } kState[] = {
        {0x0DB4, 1, 0, "polygon smoothing (SET_POLY_SMOOTH)"},
        {0x0DD0, 3, 0, "iterated blending (SET_ITERATED_BLEND)"},
        {0x0DF8, 0x1FFFF, 0, "a window offset (SET_WINDOW_OFFSET_X)"},
        {0x0DFC, 0x3FFFF, 0, "a window offset (SET_WINDOW_OFFSET_Y)"},
        {0x113C, 3, 0, "filling through a triangle (SET_FILL_VIA_TRIANGLE)"},
        {0x11F0, 1, 0, "target layers offset by the viewport (SET_OFFSET_RENDER_TARGET_INDEX)"},
        {0x1354, 1, 0, "a colour key (SET_GLOBAL_COLOR_KEY)"},
        {0x15B8, 1, 1, "writing sRGB targets without encoding (SET_SRGB_WRITE)"},
        {0x15E4, 1, 1, "inner polygon edges (SET_EDGE_FLAG)"},
        {0x15F4, 0xFF, 0, "SET_VERTEX_GLOBAL_BASE_OFFSET_A"},
        {0x15F8, 0xFFFFFFFF, 0, "SET_VERTEX_GLOBAL_BASE_OFFSET_B"},
        {0x161C, 1, 0, "a vertex id taken from an attribute (SET_VERTEX_ID_COPY)"},
        {0x166C, 1, 0, "line stipple"},
        {0x1688, 1, 0, "two-sided lighting"},
        {0x168C, 1, 0, "polygon stipple"},
        {0x1620, 0xFFFFFFFF, 0, "primitive ids with an offset (ADD_TO_PRIMITIVE_ID)"},
        {0x1624, 0xFFFFFFFF, 0, "primitive ids with an offset (LOAD_PRIMITIVE_ID)"},
        {0x1924, 1, 0, "pixel centres at integers (SET_VIEWPORT_PIXEL)"},
        {0x197C, 1, 0, "the clip id test"},
    };
    for (const auto& s : kState)
        if ((regs[s.method / 4] & s.mask) != s.inert && !(s.method == 0x113C && fills_rectangles)) notices.push_back(std::string(s.what) + " is left out");
}

// The multisample state of a draw. Registers: clb197.h (names below); the default sample positions,
// and that byte i of SET_ANTI_ALIAS_SAMPLE_POSITIONS is sample i's (x 3:0, y 7:4, in sixteenths),
// from deko3d's gpu_3d_ms.cpp, whose 2x, 4x and 8x patterns are exactly Vulkan's standard ones.
struct Multisample {
    u32 samples = 1;
    float min_shading = 0.0f;       // > 0: per-sample shading
    VkSampleMask mask = 0xFFFFFFFF;
    bool alpha_to_coverage = false, alpha_to_one = false;
    bool custom_positions = false;  // positions[] differ from the standard ones
    u8 positions[16] = {};
};
std::string ReadMultisample(const u32* regs, u32 samples, const Capabilities& caps, Multisample& out, std::vector<std::string>& notices) {
    auto reg = [regs](u32 m) { return regs[m / 4]; };
    out.samples = samples;
    const bool enable = reg(0x1534) & 1; // SET_ANTI_ALIAS_ENABLE
    if (reg(0x0FB4) & 1) { // SET_TIR: rasterising at another rate than the targets'
        SampleCell r;
        if (!SampleCellOf(reg(0x0FB8) & 7, r) || r.samples() != samples) notices.push_back("rasterising with more samples than the targets have (SET_TIR, SET_ANTI_ALIAS_RASTER) is left out");
    }
    if (reg(0x11F8) & 1) notices.push_back("coverage to colour (SET_COVERAGE_TO_COLOR) is left out");
    if (samples > 1) {
        const u32 passes = reg(0x0754) & 0xF; // SET_HYBRID_ANTI_ALIAS_CONTROL PASSES (rnndb SAMPLE_SHADING MIN_SAMPLES)
        if (passes > 1) {
            if (!caps.sample_rate_shading) return "per-sample shading (the Vulkan device has none)";
            out.min_shading = std::min(1.0f, static_cast<float>(passes) / static_cast<float>(samples));
        }
        out.alpha_to_coverage = enable && (reg(0x153C) & 1); // SET_ANTI_ALIAS_ALPHA_CONTROL
    }
    out.alpha_to_one = enable && (reg(0x153C) >> 4 & 1);
    if (out.alpha_to_one && !caps.alpha_to_one) { notices.push_back("alpha to one is left out (the Vulkan device has no alphaToOne)"); out.alpha_to_one = false; }
    if (enable) { // SET_SAMPLE_MASK_X0_Y0 .. X1_Y1: one mask for each pixel of a 2x2 block
        const u32 m = reg(0x0FBC) & 0xFFFF;
        for (u32 i = 1; i < 4; ++i)
            if (((reg(0x0FBC + 4 * i) ^ m) & ((1u << samples) - 1)) != 0) { notices.push_back("sample masks that differ between neighbouring pixels: the first is taken for all"); break; }
        out.mask = m;
    }
    // positions: the pattern repeats over the 16 entries (they serve several pixels of a block)
    static const u8 kStandard[4][8] = {{0x88}, {0xCC, 0x44}, {0x26, 0x6E, 0xA2, 0xEA}, {0x59, 0xB7, 0x9D, 0x35, 0xD3, 0x71, 0xFB, 0x1F}};
    const u8* standard = kStandard[std::countr_zero(samples)];
    bool any = false;
    for (u32 i = 0; i < 16; ++i) {
        out.positions[i] = static_cast<u8>(reg(0x11E0 + 4 * (i / 4)) >> (8 * (i % 4)));
        any |= out.positions[i] != 0;
    }
    if (!enable) { // every sample is covered as the pixel's centre is (OpenGL's rule for disabled multisampling)
        if (samples == 1) return {};
        std::fill(out.positions, out.positions + 16, u8{0x88});
    } else if (!any) { // never set: the standard positions
        return {};
    } else {
        for (u32 i = samples; i < 16; ++i)
            if (out.positions[i] != out.positions[i % samples]) return "sample positions that differ between neighbouring pixels";
    }
    if (std::equal(standard, standard + samples, out.positions)) return {};
    if (!caps.sample_locations || !(caps.sample_location_counts & samples))
    {
        notices.push_back(enable ? "the samples keep the standard positions instead of the game's (the Vulkan device has no VK_EXT_sample_locations for " + std::to_string(samples) + " samples)"
                                 : "multisampled targets with SET_ANTI_ALIAS_ENABLE off get smoothed edges (the Vulkan device has no VK_EXT_sample_locations)");
        return {};
    }
    out.custom_positions = true;
    return {};
}

// What a program's use of lanes asks of the device's subgroups.
std::string SubgroupGap(const shader::CompiledShader& sh, const Capabilities& caps, VkShaderStageFlags stage) {
    if (sh.uses_float64 && (!caps.float64 || !caps.int64)) return "renderer: doubles in a shader (the Vulkan device has no 64-bit floats)";
    if (sh.uses_lanes && !(caps.lane_stages & stage)) return "renderer: lane masks (the Vulkan device has no subgroup ballots in this stage)";
    if (sh.uses_shuffle && !(caps.shuffle_stages & stage)) return "renderer: SHFL (the Vulkan device has no subgroup shuffles in this stage)";
    if (sh.uses_quad && !(caps.quad_stages & stage)) return "renderer: SHFL within a quad (the Vulkan device has no quad operations in this stage)";
    return {};
}
} // namespace

std::vector<u32> VulkanRenderer::TargetsOf(const SurfaceSet& s) {
    std::vector<u32> key(std::max(s.locations, static_cast<u32>(s.colors.size())));
    for (const ColorSurface& c : s.colors) key[c.location] = c.format;
    key.push_back(s.has_depth ? s.depth.format : 0);
    key.push_back(s.cell.samples());
    return key;
}

bool VulkanRenderer::TextureCacheDefault() {
    const char* e = std::getenv("NEXUS_VK_TEXTURE_CACHE");
    return !(e && e[0] == '0');
}

bool VulkanRenderer::Overlapped() { // NEXUS_VK_OVERLAP=0: every batch is waited for
    static const bool on = [] { const char* e = std::getenv("NEXUS_VK_OVERLAP"); return !(e && e[0] == '0'); }();
    return on;
}

void VulkanRenderer::Attach(AddressSpace& as) {
    if (as.access_observer() == this) return;
    as.SetAccessObserver(this);
    observed_.insert(&as);
}

std::string VulkanRenderer::Flush(AddressSpace& as) {
    // The game may look at what was drawn from here on. Render targets are guarded: guest memory holds their pages, and whoever
    // touches one waits for the device then (SurfaceCache::BeforeHeldAccess; the others are written back below). So the device can go on
    // by itself, unless programs use guest memory in place, or a report is on its way there.
    std::string why;
    if (Overlapped()) if (std::string e = surfaces_.SendAhead(as); !e.empty()) return "renderer: " + e;
    if (batch_in_place_ && dev_.busy()) ++why_waited_.sync;
    if (batch_in_place_ || !Overlapped() ? !FlushBatch(why) : !dev_.Kick(why)) return "renderer: " + why;
    return AfterWork(as);
}
// Before an operation: signals that waited long enough go, and a device with nothing to do gets what there is, so that it works on a
// picture's first half while the second is recorded.
std::string VulkanRenderer::KeepBusy(AddressSpace& as) {
    if (holds_ && !HoldOn()) return Submit(as, true);
    if (!surfaces_.concurrent || !Overlapped() || ++since_looked_ < 48 || !dev_.batch_open() || dev_.results_wanted()) return {};
    since_looked_ = 0;
    std::string why;
    if (!dev_.Poll(0, why)) return "renderer: " + why;
    if (dev_.flying() || !dev_.batch_open()) return {};
    ++kept_busy_;
    if (holds_) return Submit(as, true);
    return dev_.KickOn(why) ? std::string() : "renderer: " + why;
}
std::string VulkanRenderer::Submit(AddressSpace& as, bool last) {
    if (!Overlapped()) return Flush(as);
    static const bool hold = [] { const char* e = std::getenv("NEXUS_VK_HOLD"); return !(e && e[0] == '0'); }();
    if (hold && !last && surfaces_.concurrent && dev_.batch_open() && dev_.flying() >= 2 && HoldOn()) { // the device has enough to do: this signal goes with the next ones
        if (std::string e = surfaces_.SendAhead(as); !e.empty()) return "renderer: " + e; // (what the signal says is there is there when it comes)
        holds_ = true;
        ++signals_held_;
        return AfterWork(as);
    }
    holds_ = false;
    kicked_ = std::chrono::steady_clock::now();
    small_moves_ = 0;
    if (std::string e = surfaces_.SendAhead(as); !e.empty()) return "renderer: " + e;
    std::string why;
    if (!dev_.KickOn(why)) return "renderer: " + why;
    return AfterWork(as);
}
bool VulkanRenderer::Later(AddressSpace& as, u64 address, u32 bytes, std::function<void()> f, const u64* value) {
    if (holds_ && dev_.batch_open()) {
        counters_.Later(as, address, bytes, [this, f = std::move(f)] {
            const bool was = std::exchange(signalling_, true);
            f();
            signalling_ = was;
        }, value);
        return true;
    }
    // Only where someone could tell: programs use guest memory in place, or reports and signals before this one still wait.
    if (!Overlapped() || !dev_.busy() || !(batch_in_place_ || counters_.any_pending())) return false;
    std::string why;
    if (dev_.batch_open() && !dev_.KickOn(why)) return false; // (the next call says why)
    if (!dev_.busy()) return false;
    counters_.Later(as, address, bytes, [this, f = std::move(f)] {
        const bool was = signalling_;
        signalling_ = true;
        f();
        signalling_ = was;
    }, value);
    return true;
}
bool VulkanRenderer::Poll(u64 ns) {
    if (!counters_.any_pending()) return false;
    std::string why;
    return dev_.Poll(ns, why) && counters_.any_pending();
}
std::string VulkanRenderer::AfterWork(AddressSpace& as) {
    if (std::string e = surfaces_.Synchronise(as); !e.empty()) return "renderer: " + e;
    if (std::string e = surfaces_.TakeError(); !e.empty()) return "renderer: " + e;
    if (const auto now = std::chrono::steady_clock::now(); now - budget_looked_ > std::chrono::milliseconds(500)) { // other programs come and go
        budget_looked_ = now;
        const VkDeviceSize all = dev_.ImageBudget();
        if (!fixed_budgets) { // what the targets do not need is the textures'
            surfaces_.set_budget(all / 8 * 3);
            textures_.set_budget(std::max(all / 8 * 5, all - std::min(all, VkDeviceSize{surfaces_.image_bytes()} + all / 16)));
        }
    }
    return {};
}

std::string VulkanRenderer::Report(const ReportCall& r, AddressSpace& as) {
    Attach(as);
    if (!r.report && Overlapped()) { // only a value that says "this far": as a syncpoint
        if (std::string e = Submit(as, false); !e.empty()) return e;
        const u64 value = r.four_words || !r.high_word ? r.payload : 0;
        if (as.Find(r.address) && Later(as, r.address, r.four_words ? 16 : 4, [this, r, &as] { counters_.Release(r, as); }, &value)) return {};
        return counters_.Release(r, as);
    }
    return counters_.Report(r, as);
}

bool VulkanRenderer::FlushBatch(std::string& why) {
    batch_in_place_ = false;
    uses_.Clear();
    return dev_.Flush(why);
}

bool VulkanRenderer::FindFrame(const GuestMemory& memory, u64 address, GuestFrame& f) const {
    if ((f.transform & ~3u) || (f.layout != 1 && f.layout != 3) || !f.width || !f.height) return false;
    const u32 pitch = f.pitch ? f.pitch : f.width * 4;
    const BlockLinear bl{pitch, f.height, 1, f.block_height_log2, 0};
    const u64 bytes = f.layout == 3 ? bl.size() : u64{pitch} * f.height;
    const auto over = surfaces_.DirtyOver({&memory, address, address + bytes});
    if (over.size() != 1) return false;
    const CachedSurface& s = *over[0];
    if (!s.place || s.place.lo != address || s.is_depth || s.layers.volume || s.color.bpp != 4 || s.cell.samples() != 1 || s.width < f.width || s.height < f.height) return false;
    if (s.color.pitch != (f.layout == 1)) return false;
    if (s.color.pitch ? s.color.pitch_bytes != pitch : s.color.bl.blocks_x() != bl.blocks_x() || s.color.bl.block_height_log2 != bl.block_height_log2 || s.color.bl.block_depth_log2) return false;
    f.image = s.image;
    f.layer = 0;
    f.image_layout = SurfaceLayout(s);
    f.image_access = SurfaceAccess(s);
    return true;
}

// The pool of textures, for an operation whose programs take handles from anywhere.
std::string VulkanRenderer::PreparePool(AddressSpace& as, const u32* regs, int sampler_via_header) {
    if (!pool_) pool_ = std::make_unique<TexturePool>(dev_, textures_, surfaces_);
    return pool_->Prepare(as, regs, sampler_via_header, samplers_, [this](const u32* tic, const shader::ir::TexBinding& use) { return TextureProblem(tic, use); });
}
std::string VulkanRenderer::BeforeInPlace(const GlobalWindows& gw, AddressSpace& as) {
    if (gw.reach_all()) {
        const SurfaceCache::Because why_now(surfaces_, "a program that can reach anything");
        if (std::string e = surfaces_.FlushPlace({}, &as, true); !e.empty()) return e;
    } else if (surfaces_.any_dirty()) {
        const SurfaceCache::Because why_now(surfaces_, "what a program reaches in place");
        for (const GlobalWindows::Reach& r : gw.reach())
            if (r.device) continue;
            else {
                std::string e;
                ForPlaces(as, r.address, r.size, [&](const AddressSpace::Place& p) { if (e.empty()) e = surfaces_.FlushPlace(p, &as, r.rows); });
                if (!e.empty()) return e;
            }
    }
    return {};
}
void VulkanRenderer::InPlaceUses::Clear() {
    for (const InPlaceUse& u : list) Print(u, false);
    list.clear();
    by_place.clear();
    anywhere[0] = anywhere[1] = {};
}
void VulkanRenderer::InPlaceUses::Print(const InPlaceUse& u, bool on) {
    const auto of = [&](Footprint& f) { if (on) f.Add(u.at.lo, u.at.hi); else f.Remove(u.at.lo, u.at.hi); };
    of(all);
    if (u.write) of(writes);
}
void VulkanRenderer::InPlaceUses::Forget(u64 done) { // what batches that have ended used
    if (list.size() < limit) return;
    std::erase_if(list, [&](const InPlaceUse& u) { if (u.batch > done) return false; Print(u, false); return true; });
    by_place.clear();
    for (size_t k = 0; k < list.size(); ++k) by_place[Key(list[k].at)] = k;
    limit = std::max<size_t>(256, list.size() * 2);
}
void VulkanRenderer::NoteInPlace(const AddressSpace::Place& at, bool write) {
    const u64 batch = dev_.batches() + 1;
    changes += write;
    uses_.Forget(dev_.completed());
    if (!at) { uses_.anywhere[write] = {{}, write, batch, program_, write ? batch : 0}; return; }
    const auto [it, fresh] = uses_.by_place.try_emplace(InPlaceUses::Key(at), uses_.list.size());
    if (!fresh) { // (draws that follow each other use much the same)
        InPlaceUse& u = uses_.list[it->second];
        u.batch = batch;
        if (write) { if (!u.write) { u.write = true; uses_.writes.Add(at.lo, at.hi); } u.program = program_; u.written = batch; }
        return;
    }
    uses_.list.push_back({at, write, batch, program_, write ? batch : 0});
    uses_.Print(uses_.list.back(), true);
}
const VulkanRenderer::InPlaceUse* VulkanRenderer::InPlaceUses::Over(const AddressSpace::Place& at, bool writes_only, u64 done) const {
    for (const bool w : {true, false}) if ((w || !writes_only) && anywhere[w].batch > done) return &anywhere[w];
    if (list.empty()) return nullptr;
    if (at && !(writes_only ? writes : all).Maybe(at.lo, at.hi)) return nullptr;
    for (const InPlaceUse& u : list) if (u.Until(writes_only) > done && (!at || u.at.Overlaps(at))) return &u;
    return nullptr;
}
bool VulkanRenderer::ReadInPlace(AddressSpace& as, u64 address, u64 size, VkBuffer& buffer, VkDeviceSize& offset) {
    if (!size) return false;
    if (CachedSurface* m = surfaces_.NewestMirror(as, address, size)) { // programs wrote it, into the graphics card's memory
        surfaces_.Uses(m);
        buffer = m->mirror.buffer;
        offset = m->mirror.offset + (address - m->address);
        ++spared;
        return true;
    }
    if (!dev_.busy() || !view_.available()) return false;
    const bool maybe_drawn = surfaces_.any_dirty() && surfaces_.MaybeDirty(address, size);
    if (!batch_in_place_ && !maybe_drawn) return false;
    const AddressSpace::Place at = as.Resolve(address, size);
    if (!at) return false;
    const u64 done = dev_.completed();
    // (what was drawn there goes to memory by the card's own hand first, below: Ocarina of Time draws the constants of its light)
    if (!(batch_in_place_ && uses_.Over(at, true, done)) && !(maybe_drawn && !surfaces_.DirtyOver(at).empty())) return false;
    if (!view_.Reach(as, address, size, buffer, offset)) { buffer = VK_NULL_HANDLE; return false; }
    if (surfaces_.any_dirty() && !surfaces_.FlushPlace(at, &as).empty()) { buffer = VK_NULL_HANDLE; return false; } // (the usual way says why)
    read_in_place_.push_back(at);
    ++spared;
    return true;
}
// Constants of 512 bytes and more that several draws of a batch have bound (a view, a material): copied once, as long as nothing writes there.
CopiedConstants* VulkanRenderer::Copied(AddressSpace& as, u64 address, u32 size, bool& there) {
    there = false;
    if (copied_batch_ != dev_.batches()) { copied_.clear(); copied_batch_ = dev_.batches(); } // (the copies go with their batch)
    CopiedConstants& c = copied_[address * 0x9E3779B97F4A7C15ull ^ size ^ u64{as.id()} << 48];
    if (c.address != address || c.size != size || c.as_id != as.id()) c = CopiedConstants{address, as.id(), size, 0, false, {}, {}};
    ++c.seen;
    if (c.seen > 2 && c.at.buffer && c.watched && Same(as, address, size, c.stamp)) { there = true; ++constants_reused; return &c; }
    c.at = {};
    c.watched = c.seen >= 2; // (not watched for one draw: that would make the game's writes there slow)
    if (c.watched) Mark(as, address, size, c.stamp);
    return &c;
}
bool VulkanRenderer::ReadDirectly(AddressSpace& as, u64 address, u64 size, VkBuffer& buffer, VkDeviceSize& offset) {
    if (ReadInPlace(as, address, size, buffer, offset)) return true;
    if (!size || !view_.available()) return false;
    const AddressSpace::Place at = as.Resolve(address, size);
    if (!at) return false;
    if (surfaces_.any_dirty() && !surfaces_.FlushPlace(at, &as).empty()) return false;
    if (!view_.Reach(as, address, size, buffer, offset)) { buffer = VK_NULL_HANDLE; return false; }
    read_in_place_.push_back(at);
    return true;
}
// How much of [address, limit] is mapped, from its start on: games give a buffer's end more generously than it is.
u64 VulkanRenderer::Mapped(const AddressSpace& as, u64 address, u64 limit) {
    u64 n = 0;
    for (const u64 all = limit - address + 1; n < all;) {
        u64 base = 0;
        const AddressSpace::Mapping* const m = as.Find(address + n, &base);
        if (!m) break;
        n = std::min(all, base + m->size - address);
    }
    return n;
}
bool VulkanRenderer::OnTheCard(AddressSpace& as, u64 address, u64 size) {
    if (!dev_.caps().indirect || !view_.available() || !dev_.caps().direct_images) return false;
    if (surfaces_.any_dirty() && surfaces_.NewestMirror(as, address, size)) return true;
    return batch_in_place_ && dev_.busy() && UseOver(as, address, size, true) != nullptr;
}
std::string VulkanRenderer::WaitedMostFor() const {
    std::lock_guard<std::mutex> g(waited_lock_);
    std::vector<std::pair<u64, std::string>> most;
    for (const auto& [why, n] : waited_for_) {
        char b[160];
        std::snprintf(b, sizeof b, "%llu (%.0f ms) %s after program 0x%llx%s", static_cast<unsigned long long>(n.times), static_cast<double>(n.ns) / 1e6, std::get<0>(why).c_str(), static_cast<unsigned long long>(std::get<1>(why)), std::get<2>(why) ? " (it can write anywhere)" : "");
        most.emplace_back(n.ns, b + n.first);
    }
    std::sort(most.rbegin(), most.rend());
    std::string s;
    for (size_t k = 0; k < most.size() && k < 12; ++k) s += "\n    " + most[k].second;
    return s;
}
const VulkanRenderer::InPlaceUse* VulkanRenderer::UseOver(const AddressSpace& as, u64 gpu_addr, u64 size, bool writes_only) const {
    const u64 done = dev_.completed();
    if (const AddressSpace::Place at = as.Resolve(gpu_addr, size)) return uses_.Over(at, writes_only, done);
    if (!uses_.Over({}, writes_only, done)) return nullptr;
    // Where no memory is, nothing is in the way. (A place that is not known counts as everywhere: Ocarina of Time writes a signal to address 0
    // several times a picture, and waited for all of the card's work each time.)
    if (size <= 4096 && !as.Find(gpu_addr) && !as.Find(gpu_addr + size - 1)) return nullptr;
    const InPlaceUse* u = nullptr;
    ForPlaces(as, gpu_addr, size, [&](const AddressSpace::Place& p) { if (!u) u = uses_.Over(p, writes_only, done); });
    return u;
}
bool VulkanRenderer::InTheWay(const AddressSpace& as, u64 gpu_addr, u64 size, Kind kind) {
    if (kind == Kind::Map) return false; // (the work goes by the host's addresses, which stay until it is done)
    const InPlaceUse* const u = UseOver(as, gpu_addr, size, kind == Kind::Read);
    if (u) {
        if (kind == Kind::Read && (awaited_.size() < 1024 || awaited_.count(u->program))) ++awaited_[u->program].waits;
        std::lock_guard<std::mutex> g(waited_lock_);
        const char* const what = reading_ == kCommands && as.reading ? as.reading : reading_;
        waited_last_ = nullptr;
        if (const std::tuple key{std::string(kind == Kind::Read ? "to read " : "to write over ") + what, u->program, !u->at}; waited_for_.size() < 256 || waited_for_.count(key)) {
            waited_last_ = &waited_for_[key];
            if (!waited_last_->times++) {
                char b[160];
                const AddressSpace::Place at = as.Resolve(gpu_addr, size);
                std::snprintf(b, sizeof b, "; the first: %llu bytes at 0x%llx, %lld bytes into %llu that it writes", static_cast<unsigned long long>(size), static_cast<unsigned long long>(gpu_addr),
                              at && u->at ? static_cast<long long>(at.lo - u->at.lo) : -1, static_cast<unsigned long long>(u->at.hi - u->at.lo));
                waited_last_->first = b;
            }
        }
    }
    return u != nullptr;
}

void VulkanRenderer::TellUntraced(const shader::CompiledShader& sh, u64 program) {
    if (sh.global_unresolved.empty() || untraced_told_.size() > 64 || !untraced_told_.insert(program).second) return;
    char b[40];
    std::snprintf(b, sizeof b, "0x%llx", static_cast<unsigned long long>(program));
    notices.push_back(std::string("program ") + b + " uses memory through a pointer whose origin is not known" + (sh.global_stores_anywhere ? " and writes there" : "") + ": " + sh.global_unresolved);
}

void VulkanRenderer::ChooseBuffers(GlobalWindows& gw, AddressSpace& as, std::vector<GlobalWindows::Reach*>& out) {
    if (!gw.in_place() || !dev_.caps().direct_images || gw.reach_all()) return; // (a pointer that can point into any of them)
    ++buffer_turn_;
    for (const auto& [address, size] : surfaces_.looked_at) { // what the processor reads again and again is left where it is
        if (looked_at_.size() > 4096) looked_at_.clear();
        LookedAt& l = looked_at_[address];
        l.size = std::max(l.size, size);
        if (++l.times >= 3) { l.times = 0; l.until = buffer_turn_ + 20000; }
    }
    surfaces_.looked_at.clear();
    // Small ones that programs write share their pages with other things, for which the processor would wait. Very large ones that
    // are filled anew all the time, and read at some places only, are better read where they are.
    constexpr u64 kWritten = u64{32} << 10, kRead = u64{4} << 10, kMost = u64{64} << 20;
    std::vector<GlobalWindows::Reach*> rest;
    for (GlobalWindows::Reach& r : gw.reach()) {
        bool good = r.sized && r.size >= (r.write ? kWritten : kRead) && r.size <= kMost && GlobalWindows::Reached(as, r.address, r.size) == r.size;
        if (good)
            if (const auto it = buffer_uses_.find({r.address, r.size}); it != buffer_uses_.end()) good = it->second.not_before <= buffer_turn_;
        if (good && r.write && !looked_at_.empty())
            for (auto it = looked_at_.lower_bound(r.address > (kMost) ? r.address - kMost : 0); it != looked_at_.end() && it->first < r.address + r.size; ++it)
                if (it->second.until > buffer_turn_ && r.address < it->first + it->second.size) { good = false; break; }
        (good ? out : rest).push_back(&r);
    }
    // what is reached in place as well stays there, if one of the two writes
    for (bool again = true; again;) {
        again = false;
        for (size_t k = 0; k < out.size(); ++k)
            if (std::any_of(rest.begin(), rest.end(), [&](const GlobalWindows::Reach* q) { return (q->write || out[k]->write) && q->address < out[k]->address + out[k]->size && out[k]->address < q->address + q->size; })) {
                rest.push_back(out[k]);
                out.erase(out.begin() + static_cast<std::ptrdiff_t>(k--));
                again = true;
            }
    }
}

void VulkanRenderer::FillHints(const shader::CompiledShader& sh, const GlobalWindows& gw, std::vector<u32>& words) const {
    const size_t from = sh.images.size() * shader::ir::kImageWords;
    words.resize(from + sh.global_hints.size() * shader::kHintWords);
    for (size_t k = 0; k < sh.global_hints.size(); ++k) {
        u32* const w = &words[from + k * shader::kHintWords];
        std::memset(w, 0, shader::kHintWords * 4);
        for (const GlobalWindows::Reach& r : gw.reach()) {
            if (r.shader != &sh || r.base != sh.global_hints[k]) continue;
            const u64 to = r.device ? r.device : gw.in_place() ? view_.Find(r.address, r.size) : 0;
            if (!to) break; // (not in one piece: the program looks in the table)
            w[0] = static_cast<u32>(r.address);
            w[1] = static_cast<u32>(r.address >> 32);
            w[2] = static_cast<u32>(std::min<u64>(r.size, ~u32{0}));
            w[4] = static_cast<u32>(to);
            w[5] = static_cast<u32>(to >> 32);
            break;
        }
    }
}

std::string VulkanRenderer::MirrorImages(const std::vector<ImageRecordsOf>& of, AddressSpace& as, GlobalWindows& gw) {
    written_mirrors_.clear();
    struct Use { u64 address, size; bool write; u32* record; GlobalWindows::Reach* buffer = nullptr; u64 bytes = 0; }; // `bytes`: of a row
    std::vector<Use> uses;
    for (const ImageRecordsOf& o : of)
        for (u32 k : o.shader->global_images) {
            using namespace shader::ir;
            u32* const w = &o.words->at(size_t{k} * kImageWords);
            if (!w[ImgWidth]) continue; // no image
            const u64 row = u64{w[ImgWidth]} * std::max(TextureComponents(k < o.shader->iface.image_shape.size() ? o.shader->iface.image_shape[k] & 0x7F : 0x0Fu).bytes, 1u);
            u64 size = row;
            if (w[ImgSliceBytes]) {
                const u64 slice = w[ImgSliceBytes], layers = std::max(w[ImgLayers], 1u);
                size = o.shader->images[k].dim == TexDim::D3 ? slice * ((layers + (1u << w[ImgBlockDepth]) - 1) >> w[ImgBlockDepth]) : w[ImgLayerBytes] && layers > 1 ? u64{w[ImgLayerBytes]} * (layers - 1) + slice : slice;
            } else if (w[ImgStride]) {
                size = u64{w[ImgStride]} * w[ImgHeight];
            }
            uses.push_back({u64{w[ImgAddrLo]} | u64{w[ImgAddrHi]} << 32, (size + 15) & ~u64{15}, o.shader->global_images_written.count(k) != 0, w, nullptr, row});
        }
    std::vector<GlobalWindows::Reach*> buffers;
    ChooseBuffers(gw, as, buffers);
    for (GlobalWindows::Reach* b : buffers) {
        const u64 whole = (b->size + 15) & ~u64{15};
        uses.push_back({b->address, GlobalWindows::Reached(as, b->address, whole) == whole ? whole : b->size, b->write, nullptr, b});
    }
    if (uses.empty()) return {};
    std::sort(uses.begin(), uses.end(), [](const Use& a, const Use& b) { return a.address < b.address; });
    for (size_t k = 0; k < uses.size();) {
        u64 end = uses[k].address + uses[k].size;
        bool write = uses[k].write;
        size_t n = k + 1;
        for (; n < uses.size() && uses[n].address < end; ++n) { end = std::max(end, uses[n].address + uses[n].size); write |= uses[n].write; }
        CachedSurface* m = nullptr;
        const bool only_buffers = std::all_of(uses.begin() + static_cast<std::ptrdiff_t>(k), uses.begin() + static_cast<std::ptrdiff_t>(n), [](const Use& u) { return u.buffer != nullptr; });
        const u64 fills = surfaces_.mirror_uploads;
        if (std::string e = surfaces_.Mirror(as, uses[k].address, end - uses[k].address, m, only_buffers); !e.empty()) {
            if (!only_buffers) return e;
            k = n; // (no room: in place)
            continue;
        }
        const bool filled = surfaces_.mirror_uploads != fills;
        m->writes_shape = CachedSurface::kMixed;
        if (const u32* const w = n == k + 1 && uses[k].address == m->address ? uses[k].record : nullptr; w && w[shader::ir::ImgSliceBytes]) { // one picture
            using namespace shader::ir;
            BlockLinear b;
            b.width_bytes = static_cast<u32>(uses[k].bytes); b.height = w[ImgHeight]; b.depth = std::max(w[ImgLayers], 1u); b.block_height_log2 = w[ImgBlockHeight]; b.block_depth_log2 = w[ImgBlockDepth];
            m->writes_shape = CachedSurface::Shape(b);
        }
        for (; k < n; ++k) {
            const u64 to = m->mirror.address + (uses[k].address - m->address);
            if (GlobalWindows::Reach* const b = uses[k].buffer) {
                b->device = to;
                m->buffer = true;
                if (buffer_uses_.size() > 8192) buffer_uses_.clear();
                BufferUse& u = buffer_uses_[{b->address, b->size}];
                ++u.uses;
                u.fills += filled;
                if (u.fills >= 4 && u.fills * 2 > u.uses && b->size > (u64{256} << 10)) u = {0, 0, buffer_turn_ + 20000};
                if (u.uses >= 1000) u.uses /= 2, u.fills /= 2;
                continue;
            }
            uses[k].record[shader::ir::ImgAddrLo] = static_cast<u32>(to);
            uses[k].record[shader::ir::ImgAddrHi] = static_cast<u32>(to >> 32);
        }
        if (write && std::find(written_mirrors_.begin(), written_mirrors_.end(), m) == written_mirrors_.end()) written_mirrors_.push_back(m);
    }
    std::string why;
    if (!written_mirrors_.empty() && !dev_.As("images of programs written on").Record([&](VkCommandBuffer cmd) { // (work before this may still read them)
            VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            dev_.fn().vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &b, 0, nullptr, 0, nullptr);
        }, why)) return why;
    return {};
}
void VulkanRenderer::WroteMirrors() {
    for (CachedSurface* m : written_mirrors_) surfaces_.WroteMirror(m);
    written_mirrors_.clear();
}

void VulkanRenderer::AfterInPlace(const GlobalWindows& gw, const AddressSpace& as) {
    if (!read_in_place_.empty()) {
        if (!batch_in_place_) uses_.Clear();
        batch_in_place_ = true;
        for (const AddressSpace::Place& at : read_in_place_) NoteInPlace(at, false);
        read_in_place_.clear();
    }
    if (!gw.in_place() || gw.empty()) return;
    if (!batch_in_place_) uses_.Clear();
    batch_in_place_ = true; // (only now: reading what the work needs may have waited for the work before it)
    if (gw.writes_anywhere()) surfaces_.in_place.Add({}, true);
    // What is only read, through a pointer that is not understood or into a buffer whose end is not known, counts as reading near where
    // the pointer points, or nowhere. If it counted as reading everything, whatever the game's commands write next, the constants of the next
    // draw for one, would wait until the card is done: a wait for each draw (most materials of Ocarina of Time's world; one picture took
    // the better part of a minute). Commands that write into a buffer which such a program of the same batches still reads can come
    // too early for it; no game is known that does so. NEXUS_VK_CAREFUL=1 waits.
    static const bool careful = [] { const char* e = std::getenv("NEXUS_VK_CAREFUL"); return e && e[0] == '1'; }();
    if (gw.reach_all() && (careful || gw.writes_anywhere())) NoteInPlace({}, gw.writes_anywhere());
    for (const GlobalWindows::Reach& r : gw.reach()) {
        if (r.device) continue;
        if (r.write) ForPlaces(as, r.address, r.size, [&](const AddressSpace::Place& p) { surfaces_.in_place.Add(p, r.rows); });
        if (!r.write && r.rows && !careful) {
            constexpr u64 kNear = u64{64} << 10;
            const u64 from = std::max(r.address, r.at & ~u64{0xFFF}), to = std::min(r.address + r.size, r.at + kNear);
            if (from < to) ForPlaces(as, from, to - from, [&](const AddressSpace::Place& p) { NoteInPlace(p, false); });
        } else ForPlaces(as, r.address, r.size, [&](const AddressSpace::Place& p) { NoteInPlace(p, r.write); });
    }
}

// A volume that is drawn is usually made once and used by every picture after (a table of colours, noise): what it holds
// and what its program was given are told, so that a wrong one can be seen.
// How full the constants a draw's programs read are, and the first of them as numbers: a program that gets zeros, infinities or
// nothing where a brightness or a colour should be shows black.
std::string VulkanRenderer::ConstantsOf(const DrawCall& d, AddressSpace& as) {
    char b[200];
    std::string line;
    for (u32 j : {1u, 4u, 5u}) {
        if (!d.stages[j].enabled || !d.stages[j].shader) continue;
        const shader::CompiledShader& sh = *d.stages[j].shader;
        std::snprintf(b, sizeof b, "\n    stage %u, %zu bytes of code; constants", j, sh.guest.size());
        line += b;
        for (u32 i = 0; i < 18; ++i) {
            if (!(sh.cbufs_used >> i & 1)) continue;
            const ConstantBufferBinding& k = d.stages[j].cbufs[i];
            const u32 n = k.valid ? std::min(k.size, sh.cbuf_bytes[i] ? sh.cbuf_bytes[i] : 0x10000u) : 0;
            u32 there = 0, set = 0, odd = 0, told = 0;
            std::string values;
            for (u32 at = 0; at + 4 <= n; at += 4) {
                u32 v = 0;
                if (!k.Read(as, at, &v, 4)) continue;
                ++there;
                set += v != 0;
                const bool no_number = (v & 0x7F800000) == 0x7F800000;
                odd += no_number;
                const float f = std::bit_cast<float>(v);
                const bool plain = !no_number && std::fabs(f) >= 1e-6f && std::fabs(f) < 1e7f; // (others are handles and addresses)
                if ((no_number && odd <= 6) || (plain && told < 24)) { told += plain; std::snprintf(b, sizeof b, " %x=%g", at, f); values += b; }
            }
            std::snprintf(b, sizeof b, " %u: %u bytes of %u at 0x%llx, %u there, %u words not 0, %u not numbers", i, n, k.valid ? k.size : 0, static_cast<unsigned long long>(k.address), there * 4, set, odd);
            line += b + (values.empty() ? "" : " (" + values.substr(1) + ")") + ";";
        }
    }
    return line;
}

void VulkanRenderer::LogTable(const DrawCall& d, const SurfaceSet& surf, const TextureSet& textures, AddressSpace& as) {
    if (surf.colors.empty() || !surf.colors[0].layers.volume || surf.colors[0].pitch || surf.colors[0].width > 64) return;
    const ColorSurface& c = surf.colors[0];
    u32& seen = tables_[d.stages[5].program_address];
    if (seen >= 2 || tables_.size() > 12) return;
    ++seen;
    char b[240];
    std::snprintf(b, sizeof b, "volume drawn at 0x%llx, format %x, %u x %u x %u (blocks %u, %u): draw 0x%llx 0x%llx (%u x %u):", static_cast<unsigned long long>(c.address), c.nv_format, c.width, c.height,
                  c.bl.depth, c.bl.block_height_log2, c.bl.block_depth_log2, static_cast<unsigned long long>(d.stages[1].program_address), static_cast<unsigned long long>(d.stages[5].program_address),
                  d.vertex_count, d.instance_count);
    std::string line = b + TextureTexels(as, c.address, c.bl, c.bpp, std::max(c.bl.depth, 1u)) + textures.Describe();
    line += ConstantsOf(d, as);
    scene_.Keep(std::move(line));
}

std::string VulkanRenderer::MendTable(const DrawCall& d, const SurfaceSet& surf, AddressSpace& as) {
    const ColorSurface& c = surf.colors[0];
    const bool colours = c.nv_format == 0xD1 || c.nv_format == 0xDF; // (others can be all zeros and right: looked into twice, for the report)
    if (surf.colors.size() != 1 || !CanRunTable(d, c)) return {};
    const u64 program = d.stages[5].program_address;
    if (const auto it = table_right_.find(program); it != table_right_.end() && !distrust_tables && (it->second || !colours)) return {};
    std::vector<u8> volume(c.bl.size());
    if (!as.Read(c.address, volume.data(), volume.size())) return {};
    if (!colours && !Uniform(c, volume)) { table_right_[program] = true; return {}; }
    // The card's own is good: nothing is worked out, for this one and the next ones. (Those of Final Fantasy Resonance were replaced by one
    // that changes no colours for as long as the processor could not work them out itself: each time its colours moved from
    // one place's to the next one's, which took a wait for the card and 10 ms, and the look of the place was lost.)
    if (colours && !distrust_tables && GradesColours(c, volume)) {
        table_right_[program] = true;
        scene_.Keep("a table at " + At(c.address) + ": as it should be");
        return {};
    }
    if (table_right_.size() < 256) table_right_[program] = false;
    u64 key = program ^ (u64{c.width} << 16 | u64{c.nv_format} << 8 | c.bl.block_height_log2 << 4 | c.bl.block_depth_log2) * 0x9E3779B97F4A7C15ull;
    for (u32 j : {1u, 4u}) key = (key ^ (d.stages[j].enabled ? d.stages[j].program_address : 0)) * 0x100000001B3ull;
    for (u32 j : {1u, 4u, 5u})
        for (u32 i = 0; i < 18 && d.stages[j].enabled; ++i) {
            const ConstantBufferBinding& k = d.stages[j].cbufs[i];
            if (!k.valid || !(d.stages[j].shader->cbufs_used >> i & 1)) continue;
            for (u32 at = 0, v = 0; at + 4 <= std::min(k.size, d.stages[j].shader->cbuf_bytes[i]); at += 4) if (k.Read(as, at, &v, 4)) key = (key ^ v) * 0x100000001B3ull;
        }
    if (mended_.size() > 32) mended_.clear();
    auto [it, fresh] = mended_.try_emplace(key);
    const char* how = "worked out on the processor instead";
    if (fresh) {
        std::string told = "a table at " + At(c.address) + ":";
        std::vector<u8> own = volume;
        const auto from = std::chrono::steady_clock::now();
        const bool ran = RunTable(d, c, as, own, told);
        told += "; " + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - from).count()) + " ms";
        if (ran && !Uniform(c, own)) {
            const u32 off = colours ? TexelsApart(c, volume, own) : 0;
            told += "\n    " + std::to_string(off) + " of " + std::to_string(c.width * c.height * std::max(c.bl.depth, 1u)) + " texels of the graphics card's are something else";
            if (colours && !distrust_tables && off * 20 < c.width * c.height * std::max(c.bl.depth, 1u)) { // the card does it right: not looked at again
                table_right_[program] = true;
                mended_.erase(it);
                scene_.Keep(std::move(told));
                return {};
            }
            it->second = std::move(own);
        } else if (colours && NeutralTable(c, volume)) {
            it->second = std::move(volume);
            told += "\n    a table that changes no colours is used";
            how = "one that changes no colours is used instead";
        }
        scene_.Keep(std::move(told));
    }
    if (!colours || it->second.size() != c.bl.size()) return {};
    if (!as.Write(c.address, it->second.data(), it->second.size())) return {};
    return std::string("a table of colours did not come out of the graphics card: ") + how;
}

// Small pictures of what a launch wrote, for the sheet: read from memory.
void VulkanRenderer::TileImages(const ComputeCall& c, const std::vector<u32>& images, AddressSpace& as) {
    std::string line;
    std::set<u64> seen;
    for (size_t k = 0; k < c.shader->images.size(); ++k) {
        const u32* const w = &images[k * shader::ir::kImageWords];
        if (!c.shader->global_images_written.count(static_cast<u32>(k)) || k >= c.shader->iface.image_shape.size()) continue;
        const u32 width = w[shader::ir::ImgWidth], height = w[shader::ir::ImgHeight], components = c.shader->iface.image_shape[k] & 0x7F;
        const u64 at = u64{w[shader::ir::ImgAddrLo]} | u64{w[shader::ir::ImgAddrHi]} << 32;
        const TextureStorage st = TextureComponents(components);
        if (width < 64 || height < 36 || !st.bytes || st.bytes > 16 || !seen.insert(at).second) continue;
        const BlockLinear bl{w[shader::ir::ImgStride] * 64, height, 1, w[shader::ir::ImgBlockHeight], w[shader::ir::ImgBlockDepth]};
        std::vector<float> px(SceneLog::kAcross * SceneLog::kDown * 4, 0.0f);
        for (u32 y = 0; y < SceneLog::kDown; ++y)
            for (u32 x = 0; x < SceneLog::kAcross; ++x) {
                const u32 tx = x * width / SceneLog::kAcross, ty = y * height / SceneLog::kDown;
                u8 t[16] = {};
                as.Read(at + (w[shader::ir::ImgSliceBytes] ? bl.Offset(tx * st.bytes, ty) : u64{ty} * w[shader::ir::ImgStride] + tx * st.bytes), t, st.bytes);
                float* const o = &px[(y * SceneLog::kAcross + x) * 4];
                u16 h[4];
                u32 v;
                std::memcpy(h, t, 8);
                std::memcpy(&v, t, 4);
                switch (components) { // the numbers of a texture header's formats
                case 0x01: std::memcpy(o, t, 16); break;                                      // R32_G32_B32_A32
                case 0x03: for (u32 n = 0; n < 4; ++n) o[n] = HalfToF32(h[n]); break;         // R16_G16_B16_A16
                case 0x21: DecodePixel(PixelLayoutOf(0xE0), t, o); break;                     // BF10GF11RF11
                case 0x08: DecodePixel(PixelLayoutOf(0xD5), t, o); break;                     // A8B8G8R8
                case 0x09: DecodePixel(PixelLayoutOf(0xD1), t, o); break;                     // A2B10G10R10
                case 0x0C: o[0] = HalfToF32(h[0]); o[1] = HalfToF32(h[1]); break;             // R16_G16
                case 0x1B: o[0] = o[1] = o[2] = HalfToF32(h[0]); break;                       // R16
                case 0x0F: std::memcpy(o, t, 4); o[1] = o[2] = o[0]; break;                   // R32
                default: o[0] = o[1] = o[2] = static_cast<float>(t[0]) / 255.0f; break;
                }
            }
        line += (line.empty() ? "" : ",") + scene_.Tile(px, components != 0x08 && components != 0x09);
    }
    if (!line.empty()) scene_.Add("    (pictures of them:" + line + ")");
}

void VulkanRenderer::LogDispatch(const ComputeCall& c, const std::vector<u32>& images, const std::string& textures, AddressSpace& as) {
    char b[200];
    std::snprintf(b, sizeof b, "launch 0x%llx (%u x %u x %u)", static_cast<unsigned long long>(c.program_address), c.grid[0], c.grid[1], c.grid[2]);
    std::string line = b + textures;
    for (size_t k = 0; k < c.shader->images.size(); ++k) { // some texels of what it wrote, as they are in memory
        const u32* const w = &images[k * shader::ir::kImageWords];
        if (!c.shader->global_images_written.count(static_cast<u32>(k)) || !w[shader::ir::ImgWidth] || k >= c.shader->iface.image_shape.size()) continue;
        const TextureStorage st = TextureComponents(c.shader->iface.image_shape[k] & 0x7F);
        const u64 at = u64{w[shader::ir::ImgAddrLo]} | u64{w[shader::ir::ImgAddrHi]} << 32;
        std::snprintf(b, sizeof b, "\n    -> image at 0x%llx, %s (type %u) %u x %u x %u:", static_cast<unsigned long long>(at), st.name ? st.name : "?", c.shader->iface.image_shape[k] >> 7 & 7,
                      w[shader::ir::ImgWidth], w[shader::ir::ImgHeight], w[shader::ir::ImgLayers]);
        line += b;
        for (u32 q = 1; q < 4 && st.bytes && st.bytes <= 16; ++q) {
            const u32 x = w[shader::ir::ImgWidth] * q / 4, y = w[shader::ir::ImgHeight] * q / 4;
            const BlockLinear bl{w[shader::ir::ImgStride] * 64, w[shader::ir::ImgHeight], 1, w[shader::ir::ImgBlockHeight], w[shader::ir::ImgBlockDepth]};
            const u64 off = w[shader::ir::ImgSliceBytes] ? bl.Offset(x * st.bytes, y) : u64{y} * w[shader::ir::ImgStride] + x * st.bytes;
            u8 texel[16] = {};
            if (!as.Read(at + off, texel, st.bytes)) { line += " unmapped"; continue; }
            line += ' ';
            for (u32 i = st.bytes; i--;) { std::snprintf(b, sizeof b, "%02x", texel[i]); line += b; }
        }
    }
    scene_.Other(line);
    if (scene_.sheet()) TileImages(c, images, as);
}

bool VulkanRenderer::BeforeAccess(AddressSpace& as, u64 gpu_addr, u64 size, Kind kind) {
    // recorded work that reads or writes guest memory in place must run before anything else touches it
    if (signalling_) return true;
    if (batch_in_place_ && !dev_.busy()) { batch_in_place_ = false; uses_.Clear(); }
    if (batch_in_place_ && !surfaces_.flushing() && InTheWay(as, gpu_addr, size, kind)) {
        ++(kind == Kind::Read ? why_waited_.read : kind == Kind::Write ? why_waited_.write : why_waited_.map);
        const auto from = std::chrono::steady_clock::now();
        // Not for everything that is on its way: for the batches that do it there.
        bool ok = true;
        while (ok) {
            const InPlaceUse* const u = UseOver(as, gpu_addr, size, kind == Kind::Read);
            if (!u) break;
            const u64 batch = u->Until(kind == Kind::Read);
            if (!Overlapped() || dev_.results_wanted()) { ok = FlushBatch(flush_error_); break; }
            ok = (batch <= dev_.batches() || dev_.Kick(flush_error_)) && dev_.WaitFor(batch, flush_error_);
        }
        if (waited_last_) {
            std::lock_guard<std::mutex> g(waited_lock_);
            waited_last_->ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count());
        }
        if (!ok) return false;
    }
    const u64 end = gpu_addr + size < gpu_addr ? ~u64{0} : gpu_addr + size;
    if (dev_.busy() && counters_.Pending(as, gpu_addr, end)) { // a report that is still to be written
        ++why_waited_.report;
        const auto from = std::chrono::steady_clock::now();
        if (!FlushBatch(flush_error_)) return false;
        std::lock_guard<std::mutex> g(waited_lock_);
        const std::tuple key{std::string(kind == Kind::Read ? "to read " : kind == Kind::Write ? "to write over " : "to map ") + (reading_ == kCommands && as.reading ? as.reading : reading_) + " where a signal or a report is still to come: " + counters_.What(as, gpu_addr, end), u64{0}, false};
        if (waited_for_.size() < 256 || waited_for_.count(key)) {
            Waited& w = waited_for_[key];
            if (!w.times++) { char b[64]; std::snprintf(b, sizeof b, "; the first: %llu bytes at 0x%llx", static_cast<unsigned long long>(size), static_cast<unsigned long long>(gpu_addr)); w.first = b; }
            w.ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count());
        }
    }
    if (!surfaces_.any_dirty() || surfaces_.flushing()) return true;
    const SurfaceCache::Because why_now(surfaces_, reading_ == kCommands && as.reading ? as.reading : reading_, kind == Kind::Read ? 1 : 2);
    flush_error_ = surfaces_.Flush(as, gpu_addr, end);
    return flush_error_.empty();
}

bool VulkanRenderer::Untouched(const AddressSpace& as, u64 gpu_addr, u64 size, const u8* host) const {
    const AddressSpace::Place at = as.Resolve(gpu_addr, size);
    return at && !uses_.Over(at, true, dev_.completed()) && !counters_.Pending(as, gpu_addr, gpu_addr + size) && surfaces_.Untouched(at, gpu_addr, host, size);
}
void VulkanRenderer::Mark(AddressSpace& as, u64 gpu_addr, u64 size, MemoryStamp& stamp) {
    GuestStamp s;
    surfaces_.Stamp(as, gpu_addr, size, s);
    stamp = s.cpu;
    stamp.device = s.in_place;
}
bool VulkanRenderer::Same(AddressSpace& as, u64 gpu_addr, u64 size, MemoryStamp& stamp) {
    if (!stamp.valid) return false;
    const AddressSpace::Place at = as.Resolve(gpu_addr, size);
    if (surfaces_.MaybeDirty(at)) return false;
    GuestStamp s{stamp, stamp.device};
    if (!surfaces_.Unchanged(as, gpu_addr, size, at, s, true)) return false;
    stamp = s.cpu;
    stamp.device = s.in_place;
    return true;
}
bool VulkanRenderer::SameCode(AddressSpace& as, u64 gpu_addr, const std::vector<u8>& code, MemoryStamp& stamp) {
    if (!stamp.valid) return false;
    const AddressSpace::Place at = as.Resolve(gpu_addr, code.size());
    if (!at || !surfaces_.OnlyMirrors(at) || surfaces_.in_place.Copied(at, stamp.device)) return false;
    stamp.device = surfaces_.in_place.now(); // (the next look need not go through those writes again)
    if (as.Unchanged(gpu_addr, code.size(), stamp)) return true;
    // the processor (or what went back to memory) wrote there: is it something else now?
    MemoryStamp fresh;
    Mark(as, gpu_addr, code.size(), fresh); // first: a write from now on makes it look again
    static thread_local std::vector<HostRun> runs;
    static thread_local std::vector<u8> now;
    runs.clear();
    if (!fresh.valid || !const_cast<GuestMemory*>(at.memory)->HostRuns(at.lo, code.size(), runs)) return false;
    if (now.size() < code.size()) now.resize(code.size());
    u64 found = 0;
    for (const HostRun& r : runs) {
        if (!r.host || r.addr != at.lo + found) return false;
        HostLoad(now.data() + found, r.host, r.size);
        found += r.size;
    }
    if (found != code.size() || std::memcmp(now.data(), code.data(), code.size())) return false;
    stamp = fresh;
    return true;
}
void VulkanRenderer::Destroyed(AddressSpace& as) {
    ++changes;
    if (scene_.on()) scene_.EndPass();
    if (std::string why; counters_.any_pending()) FlushBatch(why); // (signals in its memory)
    surfaces_.Flush(as); // pages that are still held get their bytes; what was not synchronised is lost
    counters_.Forget(as);
    surfaces_.Forget(as.id());
    if (pool_) pool_->Forget();
    textures_.Forget(as.id());
    streams_.Forget(as.id());
    observed_.erase(&as);
}

VulkanRenderer::~VulkanRenderer() {
    std::string why;
    dev_.Flush(why); // recorded work finishes before the pipelines and caches go
    pool_.reset();
    textures_.Clear();
    streams_.Clear();
    for (AddressSpace* as : observed_) { surfaces_.Flush(*as); as->SetAccessObserver(nullptr); }
    for (auto& [key, smp] : samplers_) dev_.fn().vkDestroySampler(dev_.device(), smp, nullptr);
}

std::shared_ptr<shader::ShaderCache> VulkanRenderer::NewShaderCache() { return std::make_shared<shader::ShaderCache>(ShaderConfig(dev_)); }
std::string VulkanRenderer::TextureProblem(const u32 tic[8], const shader::ir::TexBinding& use) {
    std::array<u32, 9> key{};
    std::copy(tic, tic + 8, key.begin());
    key[8] = static_cast<u32>(use.dim) | u32{use.array} << 4 | u32{use.shadow} << 5 | u32{use.ms} << 6;
    if (const auto it = texture_problems_.find(key); it != texture_problems_.end()) return it->second;
    const TextureHeader h = DecodeTic(tic);
    TexturePlan plan;
    std::string e = PlanTexture(tic, use, SampledType(h) == 3 ? shader::AttrType::Sint : SampledType(h) == 4 ? shader::AttrType::Uint : shader::AttrType::Float, dev_, plan);
    if (texture_problems_.size() > 8192) texture_problems_.clear();
    return texture_problems_[key] = std::move(e);
}

void VulkanRenderer::TrimSamplers() {
    if (samplers_.size() < sampler_limit) return;
    std::vector<VkSampler> old;
    for (auto& [key, smp] : samplers_) old.push_back(smp);
    samplers_.clear();
    ++textures_.sampler_era;
    dev_.Defer([this, old] { for (VkSampler s : old) dev_.fn().vkDestroySampler(dev_.device(), s, nullptr); }); // (after the batch that uses them)
}

std::string VulkanRenderer::Draw(const DrawCall& d, AddressSpace& as) {
    Attach(as);
    if (std::string e = KeepBusy(as); !e.empty()) return e;
    dev_.BeginOperation();
    view_.BeginOperation();
    streams_.BeginOperation();
    TrimSamplers();
    read_in_place_.clear();
    program_ = d.stages[5].enabled ? d.stages[5].program_address : d.stages[1].program_address;
    const Reading reading{*this};
    reading_ = "vertices and indices";
    const Functions& f = dev_.fn();
    const VkDevice device = dev_.device();
    const Capabilities& caps = dev_.caps();
    if (!d.regs) return "renderer: the draw carries no 3D engine state";
    auto reg = [&](u32 method) { return d.regs[method / 4]; };

    // ---- what this renderer does not carry out yet: a gap, never a silent skip ----
    // SET_GLOBAL_BASE_INSTANCE_INDEX (rnndb VB_INSTANCE_BASE) offsets per-instance vertex fetches
    // only (as nouveau uses it for OpenGL's base instance); the shader's instance id does not include it
    const u32 base_instance = reg(0x1438);
    const bool discard = !(reg(0x037C) & 1); // SET_RASTER_ENABLE false: the programs run (for their stores), nothing is drawn
    UnsupportedState(d.regs, d.fills_rectangles, notices);
    // ---- depth clipping and clamping. SET_VIEWPORT_Z_CLIP (0xD7C; rnndb DEPTH_CLIP_NEGATIVE_Z,
    // deko3d SetDepthMode) chooses the clip range: -w..w (OpenGL) or 0..w. SET_VIEWPORT_CLIP_CONTROL:
    // GEOMETRY_CLIP 13:11 says whether primitives are clipped in z (FRUSTUM_XYZ_CLIP 3, FRUSTUM_Z_CLIP
    // 5); PIXEL_MIN_Z/MAX_Z 3/4 clamp or clip each pixel's depth to the viewport's range. Pixel clipping,
    // or clamping with z clipping, is Vulkan's ordinary behaviour; clamping without z clipping is
    // Vulkan's depth clamp. deko3d sets 0x181D (XYZ clip, both clamps) or, with depth clamp, 0x101A
    // (XY clip, both clamps).
    const u32 clip_control = reg(0x193C);
    const bool negative_one_to_one = !(reg(0x0D7C) & 1) && (reg(0x192C) & 1);
    const u32 geometry_clip = (clip_control >> 11) & 7;
    const bool z_clipped = geometry_clip == 3 || geometry_clip == 5;
    const bool clamp_near = clip_control >> 3 & 1, clamp_far = clip_control >> 4 & 1;
    bool depth_clamp = false;
    if (!z_clipped && (clamp_near || clamp_far)) {
        // (at one plane only: the last program clips at the other, StageInterface::clip_z)
        if (!caps.depth_clamp) return "renderer: depth clamping (the Vulkan device has no depthClamp)";
        depth_clamp = true;
    }
    // SET_VIEWPORT_SCALE_OFFSET off: positions are pixels already (StageInterface::window_width) and depths 0..1
    const bool transform = reg(0x192C) & 1;
    // (SET_BLEND_FLOAT_OPTION ZERO_TIMES_ANYTHING_IS_ZERO, 0x19C0, which deko3d always sets, matters only for
    // blending infinities and NaNs in float targets with a zero factor; Vulkan leaves that case open)
    // SET_WINDOW_ORIGIN MODE (bit 0) LOWER_LEFT: rows of the window count upwards from the bottom of the surface clip
    // (WindowRows, renderer.h); FLIP_Y (bit 4) is handled below
    if (reg(0x13AC) & ~0x11u) return "renderer: SET_WINDOW_ORIGIN " + Hex(reg(0x13AC));
    const WindowRows rows(d.regs);

    // ---- stages ----
    std::vector<u32> slots; // pipeline slots in use (1 vertex, 2 tessellation init, 3 tessellation, 4 geometry, 5 pixel)
    for (u32 j = 0; j < 6; ++j) {
        const DrawStage& s = d.stages[j];
        if (!s.enabled) continue;
        if (!s.shader || !s.shader->Ok()) return "renderer: a pipeline stage has no compiled shader";
        if (s.shader->uses_global) {
            // a pointer the compiler could not trace works through the view (every mapping is in its table)
            if (!s.shader->global_unresolved.empty() && !view_.available()) return "renderer: global memory: " + s.shader->global_unresolved;
            if (!caps.buffer_device_address || !caps.int64) return "renderer: global memory needs buffer device addresses and 64-bit integers on the Vulkan device";
            if (s.shader->global_writes && (s.stage == shader::SpirvStage::Fragment ? !caps.fragment_stores_and_atomics : !caps.vertex_stores_and_atomics))
                return "renderer: global memory writes in this stage (the Vulkan device does not allow stores there)";
        }
        if (std::string e = SubgroupGap(*s.shader, caps, VkStage(s.stage)); !e.empty()) return e;
        if (s.shader->uses_vote && !(caps.vote_stages & VkStage(s.stage))) return "renderer: VOTE in this stage (the Vulkan device has no subgroup votes there)";
        if (s.shader->interpolates_at_offset && !caps.sample_rate_shading) return "renderer: interpolation at an offset (the Vulkan device has no sampleRateShading)";
        slots.push_back(j);
    }
    { // the device's descriptor limits, per stage and for the pipeline's one set
        static const char* const kStageName[6] = {"vertex program A", "vertex program", "tessellation control program",
                                                  "tessellation evaluation program", "geometry program", "pixel program"};
        StageResources total;
        for (u32 j : slots) {
            const shader::CompiledShader& sh = *d.stages[j].shader;
            StageResources r;
            r.uniform_buffers = static_cast<u32>(std::popcount(sh.cbufs_used)) + sh.Records();
            r.storage_buffers = sh.uses_global ? 1 : 0;
            r.textures = static_cast<u32>(sh.textures.size() - sh.iface.texture_absent.size());
            if (std::string e = CheckStageResources(kStageName[j], r, caps.limits); !e.empty()) return "renderer: " + e;
            total.uniform_buffers += r.uniform_buffers;
            total.storage_buffers += r.storage_buffers;
            total.textures += r.textures;
        }
        if (std::string e = CheckSetResources(total, caps.limits); !e.empty()) return "renderer: " + e;
    }
    const bool has_vertex = d.stages[1].enabled, has_pixel = d.stages[5].enabled;
    const bool tess = !d.mesh && (d.stages[2].enabled || d.stages[3].enabled), geometry = d.stages[4].enabled;
    if (!has_vertex) return "renderer: a draw without a vertex program";
    const u32 last_stage = d.mesh ? (d.stages[3].enabled ? 3 : 1) : geometry ? 4 : d.stages[3].enabled ? 3 : 1; // the last program before rasterisation
    const shader::CompiledShader* const last = d.stages[last_stage].shader.get();
    // (without a pixel program what a draw writes to colour targets is undefined: they are left as they are, and the
    // draw is one of depth and stencil only)
    if (tess && !(d.stages[2].enabled && d.stages[3].enabled)) return "renderer: tessellation needs both tessellation programs";
    if (d.mesh) { // a mesh program keeps what it writes in the memory that its threads share
        const shader::StageInterface::Mesh& m = last->iface.mesh;
        if (!caps.mesh) return "renderer: the Vulkan device has no mesh shaders";
        if (m.vertices > caps.mesh_vertices || m.primitives > caps.mesh_primitives || m.threads > caps.mesh_threads || m.payload_words * 4 > caps.mesh_payload || last->mesh_bytes > caps.mesh_shared)
            return "renderer: a mesh program of " + std::to_string(m.vertices) + " vertices, " + std::to_string(m.primitives) + " primitives, " + std::to_string(m.threads) + " threads and " + std::to_string(last->mesh_bytes) + " bytes, more than the Vulkan device takes";
    }
    if (tess && !caps.tessellation) return "renderer: the Vulkan device has no tessellation shaders";
    if (geometry && !caps.geometry) return "renderer: the Vulkan device has no geometry shaders";

    // ---- the provoking vertex, whose values flat inputs take (SET_PROVOKING_VERTEX: OpenGL's last or Direct3D's first)
    const bool provoking_last = reg(0x1684) & 1;
    const bool flat_inputs = has_pixel && d.stages[5].shader->flat_inputs;
    if (provoking_last && flat_inputs && !caps.provoking_vertex_last) notices.push_back("flat inputs come from the first vertex instead of the last (the Vulkan device has no VK_EXT_provoking_vertex)");
    // ---- primitive type. Line loops, quads, quad strips and polygons are drawn from a 32-bit index list (below) in
    // whose primitives the provoking vertex is the one OpenGL names for the original.
    VkPrimitiveTopology topology;
    u32 convert = 0; // 2 line loop, 7 quads, 8 quad strip, 9 polygon
    if (tess) topology = VK_PRIMITIVE_TOPOLOGY_PATCH_LIST; // (whatever BEGIN says: the vertices make patches; games send triangles, and Lichii does the same)
    else if (!Topology(d.topology, topology)) {
        switch (d.topology) {
        case 2: topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; convert = 2; break;
        case 7: case 8: case 9: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; convert = d.topology; break;
        default: return "renderer: topology " + std::to_string(d.topology);
        }
        if (geometry) return "renderer: line loops, quads or polygons with geometry programs";
    }
    if (topology == VK_PRIMITIVE_TOPOLOGY_PATCH_LIST && !tess) topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; // (as Lichii draws patches without tessellation programs)
    // ---- points: the size comes from the vertex program (the 3D engine compiles SET_POINT_SIZE into it
    // when SET_ATTRIBUTE_POINT_SIZE is off); smooth points and generated texture coordinates are refused
    if (topology == VK_PRIMITIVE_TOPOLOGY_POINT_LIST && !tess && !geometry) {
        if (reg(0x1658) & 1) notices.push_back("smooth points (SET_POINT_SMOOTH) are drawn as squares");
        // (SET_POINT_SPRITE_SELECT TEXTUREn GENERATE fills the fixed-function texture coordinates, a[0x300]..,
        // which the shader compiler refuses in a pixel program that reads them)
        const bool program_size = reg(0x1910) & 1;
        if ((program_size || F(reg(0x1518)) != 1.0f) && !caps.large_points) notices.push_back("points are drawn one pixel large (the Vulkan device has no large points)");
    }
    // ---- lines: SET_LINE_WIDTH_FLOAT; with SET_ALIASED_LINE_WIDTH_ENABLE (rnndb LINE_WIDTH_SEPARATE) lines that are
    // not smooth have a width of their own (as Lichii takes it)
    float line_width = 1.0f;
    const auto limit_width = [&](float& w) { // to what the device draws
        if (!(w > 0.0f)) w = 1.0f;
        const float to = caps.wide_lines ? std::clamp(w, caps.line_widths[0], caps.line_widths[1]) : 1.0f;
        if (to != w) notices.push_back("lines are drawn " + std::to_string(to) + " pixels wide at the most (the Vulkan device draws no wider ones)");
        w = to;
    };
    bool smooth_lines = false;
    if (topology == VK_PRIMITIVE_TOPOLOGY_LINE_LIST || topology == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP ||
        topology == VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY || topology == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY) {
        // SET_ANTI_ALIASED_LINE: Vulkan's smooth rectangular lines (coverage into alpha; the coverage
        // a Switch computes is not documented, so edge pixels may differ)
        smooth_lines = reg(0x1570) & 1;
        line_width = F(reg((reg(0x020C) & 1) && !smooth_lines ? 0x13B4 : 0x13B0));
        if (smooth_lines && !caps.smooth_lines) {
            notices.push_back("smooth lines are drawn with hard edges (the Vulkan device has no VK_EXT_line_rasterization smoothLines)");
            smooth_lines = false;
        }
        limit_width(line_width);
    }
    if ((topology >= VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY && topology <= VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY) && !caps.geometry)
        return "renderer: adjacency topologies need geometry shaders on the Vulkan device";
    const u32 patch_points = reg(0x0DCC) & 0xFF;
    if (tess && (patch_points == 0 || patch_points > 32)) return "renderer: patch size " + std::to_string(patch_points);

    // ---- render targets: colour (CT_SELECT) and depth (SET_ZT_SELECT) ----
    SurfaceSet surf(dev_, surfaces_);
    if (std::string e = surf.Read(d.regs, true, {}, reg(0x1538) & 1); !e.empty()) return "renderer: " + e;
    const u32 count = surf.locations;
    const u32 fb_w = surf.width, fb_h = surf.height;
    // ---- multisampling: the targets' mode is SET_ANTI_ALIAS (surf.cell) ----
    Multisample msaa;
    if (std::string e = ReadMultisample(d.regs, surf.cell.samples(), caps, msaa, notices); !e.empty()) return "renderer: " + e;
    // SET_CT_WRITE(i), SET_BLEND(i) and the per-target blend state are read per position in the
    // CT_SELECT list. Whether the index is the position or the target number is not confirmed,
    // so the two must agree where the list is not in order.
    std::vector<VkPipelineColorBlendAttachmentState> blend(count);
    const bool per_target = reg(0x12E4) & 1;
    for (const ColorSurface& target : surf.colors) {
        const u32 k = target.location;
        auto mask = [&](u32 i) {
            const u32 w = reg(0x1A00 + 4 * (reg(0x0F90) & 1 ? 0 : i)) /* SET_SINGLE_CT_WRITE_CONTROL: the first for all */;
            return VkColorComponentFlags((w & 1 ? VK_COLOR_COMPONENT_R_BIT : 0) | (w & 0x10 ? VK_COLOR_COMPONENT_G_BIT : 0) |
                                         (w & 0x100 ? VK_COLOR_COMPONENT_B_BIT : 0) | (w & 0x1000 ? VK_COLOR_COMPONENT_A_BIT : 0));
        };
        auto state = [&](u32 i, VkPipelineColorBlendAttachmentState& b) -> std::string {
            b = VkPipelineColorBlendAttachmentState{};
            const bool no_alpha = UnusedAlpha(target.nv_format);
            if (target.nv_format == 0xFD || target.nv_format == 0xFE) notices.push_back("the constant in a colour target's unused byte (Z8, O8) is not written");
            if (target.nv_format == 0xFB || target.nv_format == 0xFC) notices.push_back("the constant in a colour target's unused bit (Z1, O1) is not written");
            b.colorWriteMask = has_pixel ? mask(i) & ~(no_alpha ? VkColorComponentFlags(VK_COLOR_COMPONENT_A_BIT) : 0) : 0;
            if (AlphaOnly(target.nv_format)) b.colorWriteMask = b.colorWriteMask & VK_COLOR_COMPONENT_A_BIT ? VK_COLOR_COMPONENT_R_BIT : 0;
            if (!(reg(0x1360 + 4 * i) & 1) || target.integer) return {}; // (integers are not blended: OpenGL's rule)
            b.blendEnable = VK_TRUE;
            // per target: 0x1E00 + 32 j (separate alpha, colour op/src/dst, alpha op/src/dst); otherwise the common state
            const u32 sep = per_target ? reg(0x1E00 + 32 * i) : reg(0x133C);
            const u32 cop = per_target ? reg(0x1E04 + 32 * i) : reg(0x1340);
            u32 csrc = per_target ? reg(0x1E08 + 32 * i) : reg(0x1344), cdst = per_target ? reg(0x1E0C + 32 * i) : reg(0x1348);
            u32 aop = per_target ? reg(0x1E10 + 32 * i) : reg(0x134C), asrc = per_target ? reg(0x1E14 + 32 * i) : reg(0x1350),
                adst = per_target ? reg(0x1E18 + 32 * i) : reg(0x1358);
            if (!(sep & 1)) { aop = cop; asrc = csrc; adst = cdst; } // without separate alpha, alpha blends like colour
            BothAlpha(csrc, cdst);
            BothAlpha(asrc, adst);
            if (!BlendOp(cop, b.colorBlendOp) || !BlendOp(aop, b.alphaBlendOp)) return "blend operation " + Hex(cop) + "/" + Hex(aop);
            if (!BlendFactor(csrc, b.srcColorBlendFactor) || !BlendFactor(cdst, b.dstColorBlendFactor) ||
                !BlendFactor(asrc, b.srcAlphaBlendFactor) || !BlendFactor(adst, b.dstAlphaBlendFactor))
                return "blend factors " + Hex(csrc) + ", " + Hex(cdst) + ", " + Hex(asrc) + ", " + Hex(adst);
            if (no_alpha) // the target's alpha reads as 1
                for (VkBlendFactor* x : {&b.srcColorBlendFactor, &b.dstColorBlendFactor, &b.srcAlphaBlendFactor, &b.dstAlphaBlendFactor}) {
                    if (*x == VK_BLEND_FACTOR_DST_ALPHA) *x = VK_BLEND_FACTOR_ONE;
                    else if (*x == VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA || *x == VK_BLEND_FACTOR_SRC_ALPHA_SATURATE) *x = VK_BLEND_FACTOR_ZERO;
                }
            if (AlphaOnly(target.nv_format)) { // red is blended as alpha is
                auto red = [](VkBlendFactor f) {
                    return f == VK_BLEND_FACTOR_DST_ALPHA ? VK_BLEND_FACTOR_DST_COLOR : f == VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA ? VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR
                         : f == VK_BLEND_FACTOR_CONSTANT_COLOR ? VK_BLEND_FACTOR_CONSTANT_ALPHA : f == VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR ? VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA
                         : f == VK_BLEND_FACTOR_SRC1_COLOR ? VK_BLEND_FACTOR_SRC1_ALPHA : f == VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR ? VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA
                         : f == VK_BLEND_FACTOR_SRC_ALPHA_SATURATE ? VK_BLEND_FACTOR_ONE : f; // (the source's red is its alpha)
                };
                b.colorBlendOp = b.alphaBlendOp;
                b.srcColorBlendFactor = red(b.srcAlphaBlendFactor);
                b.dstColorBlendFactor = red(b.dstAlphaBlendFactor);
            }
            if (Src1(b.srcColorBlendFactor) || Src1(b.dstColorBlendFactor) || Src1(b.srcAlphaBlendFactor) || Src1(b.dstAlphaBlendFactor)) { // the pixel program's second colour
                if (!caps.dual_source_blend) return "dual-source blending (the Vulkan device has no dualSrcBlend)";
                if (count > 1) return "dual-source blending with several colour targets (Vulkan guarantees one)";
            }
            return {};
        };
        if (std::string e = state(k, blend[k]); !e.empty()) return "renderer: " + e;
        VkPipelineColorBlendAttachmentState other;
        if (std::string e = state(target.index, other); !e.empty()) return "renderer: " + e;
        if (std::memcmp(&other, &blend[k], sizeof other) != 0)
            return "renderer: write masks or blend state that differ between list position and target number in a reordered CT_SELECT list";
        if (std::memcmp(&blend[k], &blend[surf.colors[0].location], sizeof blend[0]) != 0 && !caps.independent_blend)
            return "renderer: different blend state per target (the Vulkan device has no independent blending)";
    }
    if (!caps.independent_blend && !surf.colors.empty()) std::fill(blend.begin(), blend.end(), VkPipelineColorBlendAttachmentState(blend[surf.colors[0].location])); // (positions without a target too)
    // ---- logic operation (SET_LOGIC_OP, SET_LOGIC_OP_FUNC 0x1500..0x150F: the OpenGL order, which is Vulkan's) ----
    const bool logic = reg(0x19C4) & 1;
    VkLogicOp logic_op = VK_LOGIC_OP_COPY;
    if (logic) {
        const u32 fn = reg(0x19C8);
        if (fn < 0x1500 || fn > 0x150F) return "renderer: logic operation " + Hex(fn);
        if (!caps.logic_op) return "renderer: logic operations (the Vulkan device has none)";
        logic_op = static_cast<VkLogicOp>(fn - 0x1500);
        // (float and sRGB targets are written as without one, in Vulkan as in OpenGL)
    }
    // ---- depth test ----
    const bool depth_test = surf.has_depth && surf.depth.has_depth() && (reg(0x12CC) & 1);  // without a depth target there is nothing to test against (assumed)
    const bool depth_write = surf.has_depth && (reg(0x12E8) & 1) && !(reg(0x07F8) & 1); // SET_ZT_READ_ONLY ENABLE_Z
    bool depth_bounds = surf.has_depth && surf.depth.has_depth() && (reg(0x19BC) & 1); // SET_DEPTH_BOUNDS_TEST: the stored depth against MIN..MAX
    if (depth_bounds && !caps.depth_bounds) { // games use it to leave work out: more is shaded, mostly with the same result
        notices.push_back("the depth bounds test is left out (the Vulkan device has none)");
        depth_bounds = false;
    }
    VkCompareOp depth_op = VK_COMPARE_OP_ALWAYS;
    if (depth_test && !CompareOp(reg(0x130C), depth_op)) return "renderer: depth function " + Hex(reg(0x130C));
    // ---- stencil test (one-sided: the same state for both faces) ----
    const bool stencil_test = surf.has_depth && surf.depth.stencil && (reg(0x1380) & 1); // no stencil buffer: nothing to test (assumed)
    VkStencilOpState sop{}, sop_back{};
    if (stencil_test) {
        auto face = [&](u32 fail, u32 zfail, u32 zpass, u32 func, VkStencilOpState& o) {
            return StencilOp(reg(fail), o.failOp) && StencilOp(reg(zfail), o.depthFailOp) && StencilOp(reg(zpass), o.passOp) && CompareOp(reg(func), o.compareOp);
        };
        if (!face(0x1384, 0x1388, 0x138C, 0x1390, sop))
            return "renderer: stencil operations " + Hex(reg(0x1384)) + ", " + Hex(reg(0x1388)) + ", " + Hex(reg(0x138C)) + " or function " + Hex(reg(0x1390));
        sop.reference = reg(0x1394) & 0xFF;
        sop.compareMask = reg(0x1398) & 0xFF;
        sop.writeMask = reg(0x139C) & 0xFF;
        sop_back = sop;
        if (reg(0x1594) & 1) { // SET_TWO_SIDED_STENCIL_TEST: the back face's own state (SET_BACK_STENCIL_*)
            if (!face(0x1598, 0x159C, 0x15A0, 0x15A4, sop_back))
                return "renderer: back stencil operations " + Hex(reg(0x1598)) + ", " + Hex(reg(0x159C)) + ", " + Hex(reg(0x15A0)) + " or function " + Hex(reg(0x15A4));
            sop_back.reference = reg(0x0F54) & 0xFF;
            sop_back.writeMask = reg(0x0F58) & 0xFF;
            sop_back.compareMask = reg(0x0F5C) & 0xFF;
        }
        if (reg(0x07F8) & 0x10) sop.writeMask = sop_back.writeMask = 0; // SET_ZT_READ_ONLY ENABLE_STENCIL
    }
    // ---- facing: SET_FRONT_FACE (0x191C, OpenGL's CW 0x900 / CCW 0x901), culling (OGL_SET_CULL 0x1918,
    // OGL_SET_CULL_FACE 0x1920) and SET_WINDOW_ORIGIN FLIP_Y. The hardware decides facing from the
    // winding in framebuffer coordinates (+Y down) after the viewport transform, as Vulkan does, and
    // FLIP_Y reverses it: deko3d (hardware-tested on the Switch) and nouveau's nvc0 driver both write
    // their API's front face straight to SET_FRONT_FACE with an upper-left origin; see
    // docs/stage2/RENDERER.md ("Front face") for the sources and what is not confirmed.
    VkFrontFace front_face = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    VkCullModeFlags cull_mode = VK_CULL_MODE_NONE;
    {
        const bool cull = reg(0x1918) & 1;
        const bool facing_used = cull || (has_pixel && d.stages[5].shader->reads_front_face) || (stencil_test && (reg(0x1594) & 1));
        if (facing_used) {
            const u32 ff = reg(0x191C);
            if (ff != 0x900 && ff != 0x901) return "renderer: SET_FRONT_FACE " + Hex(ff);
            const bool ccw = (ff == 0x901) != (((reg(0x13AC) >> 4) & 1) != 0);
            front_face = ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
        }
        if (cull) {
            switch (reg(0x1920)) {
            case 0x404: cull_mode = VK_CULL_MODE_FRONT_BIT; break;
            case 0x405: cull_mode = VK_CULL_MODE_BACK_BIT; break;
            case 0x408: cull_mode = VK_CULL_MODE_FRONT_AND_BACK; break;
            default: return "renderer: OGL_SET_CULL_FACE " + Hex(reg(0x1920));
            }
        }
    }

    if (face_pass_) cull_mode = face_pass_ == 1 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_FRONT_BIT;

    // ---- polygons: how they are filled (SET_FRONT/BACK_POLYGON_MODE), and their depth bias for that way of filling
    const bool polygons = topology >= VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST && topology != VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY && topology != VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY;
    VkPolygonMode polygon_mode = VK_POLYGON_MODE_FILL;
    if (polygons) {
        const u32 front = reg(0x0DAC), back = reg(0x0DB0); // (0: never written)
        const u32 mode = cull_mode == VK_CULL_MODE_FRONT_BIT ? back : front;
        if (cull_mode == VK_CULL_MODE_NONE && front != back) { // drawn once for each side
            for (face_pass_ = 1; face_pass_ <= 2; ++face_pass_)
                if (std::string e = Draw(d, as); !e.empty()) { face_pass_ = 0; return e; }
            face_pass_ = 0;
            return {};
        }
        if (mode == 0x1B00) polygon_mode = VK_POLYGON_MODE_POINT;
        else if (mode == 0x1B01) polygon_mode = VK_POLYGON_MODE_LINE;
        else if (mode != 0x1B02 && mode != 0) return "renderer: SET_FRONT_POLYGON_MODE " + Hex(mode);
        if (polygon_mode == VK_POLYGON_MODE_LINE) { // SET_LINE_WIDTH_FLOAT holds for the outlines too
            line_width = F(reg((reg(0x020C) & 1) && !(reg(0x1570) & 1) ? 0x13B4 : 0x13B0));
            limit_width(line_width);
        }
        if (polygon_mode != VK_POLYGON_MODE_FILL && !caps.fill_mode_non_solid) return "renderer: polygons drawn as lines or points (the Vulkan device has no fillModeNonSolid)";
    }
    // SET_POLY_OFFSET_POINT/LINE/FILL enable the bias for polygons drawn that way. SET_DEPTH_BIAS counts halves of the
    // smallest step of the depth format: deko3d and nouveau both write twice the constant factor of their API.
    const bool depth_bias = polygons && surf.has_depth && (reg(polygon_mode == VK_POLYGON_MODE_FILL ? 0x0DC8 : polygon_mode == VK_POLYGON_MODE_LINE ? 0x0DC4 : 0x0DC0) & 1);
    float bias_clamp = F(reg(0x187C));
    if (depth_bias && bias_clamp != 0.0f && !caps.depth_bias_clamp) {
        notices.push_back("the depth bias has no upper limit (the Vulkan device has no depthBiasClamp)");
        bias_clamp = 0.0f;
    }
    // ---- conservative rasterisation (SET_CONSERVATIVE_RASTER)
    bool conservative = reg(0x1148) & 1;
    if (conservative && !caps.conservative_raster) {
        notices.push_back("conservative rasterisation is left out: pixels that are only touched are not drawn (the Vulkan device has no VK_EXT_conservative_rasterization)");
        conservative = false;
    }
    // ---- window clip rectangles (SET_WINDOW_CLIP_ENABLE, _TYPE, _HORIZONTAL/_VERTICAL(0..7)): draw only inside or only outside
    std::vector<VkRect2D> windows;
    bool windows_exclusive = false;
    if (reg(0x194C) & 1) {
        const u32 type = reg(0x1950) & 3;
        if (type == 3) return "renderer: SET_WINDOW_CLIP_TYPE 3";
        windows_exclusive = type == 1;
        for (u32 n = 0; n < 8 && type != 2; ++n) {
            const u32 h = reg(0x0D00 + 8 * n), v = reg(0x0D04 + 8 * n);
            const u32 x0 = h & 0xFFFF, x1 = h >> 16;
            const auto [y0, y1] = rows.Range(v & 0xFFFF, v >> 16);
            if (x1 > x0 && y1 > y0) windows.push_back({{static_cast<i32>(x0), y0}, {x1 - x0, static_cast<u32>(y1 - y0)}});
        }
        if (type == 2 || (!windows_exclusive && windows.empty())) { ++draws_; return {}; } // CLIPALL, or inside of nothing
        if (windows.size() > caps.max_discard_rectangles) return "renderer: " + std::to_string(windows.size()) + " window clip rectangles (the Vulkan device takes " + std::to_string(caps.max_discard_rectangles) + ")";
    }

    // ---- the layers (SET_RT_LAYER: the program chooses, or the register does: gpu/engines.cpp then
    // compiled the program without its layer output)
    if (reg(0x15CC) & 0x10000) {
        if (last->writes_layer && last_stage != 4 && !caps.vertex_layer) return "renderer: a layer chosen by a vertex or tessellation program (the Vulkan device has no VK_EXT_shader_viewport_index_layer)";
    } else {
        const u32 l = reg(0x15CC) & 0xFFFF;
        if (l >= surf.layers) { ++draws_; return {}; } // past the array: nothing is drawn (taken from the clipping of layers in OpenGL)
        surf.SelectLayers(l, 1);
    }
    // ---- viewports and scissor rectangles: all 16 when the program chooses one, else number 0 ----
    if (last->writes_viewport && (!caps.multi_viewport || (last_stage != 4 && !caps.vertex_layer)))
        return "renderer: a viewport chosen by the program (not supported by the Vulkan device)";
    const u32 viewport_count = last->writes_viewport ? 16 : 1;
    std::array<VkViewport, 16> viewports{};
    std::array<VkRect2D, 16> scissors{};
    bool any_area = false;
    for (u32 n = 0; n < viewport_count; ++n) {
        VkViewport& vp = viewports[n];
        const u32 vb = 0x0A00 + n * 32;
        const float sx = std::fabs(F(reg(vb))), sy = F(reg(vb + 4)), sz = F(reg(vb + 8)); // (a negative X scale: PositionSwizzle)
        const float ox = F(reg(vb + 0xC)), oy = F(reg(vb + 0x10)), oz = F(reg(vb + 0x14));
        if (!transform) {
            const WindowSize size = SizeOfWindow(d.regs);
            vp = {0, rows.lower_left ? static_cast<float>(rows.height) : 0.0f, static_cast<float>(size.width), rows.lower_left ? -static_cast<float>(size.height) : static_cast<float>(size.height), 0, 1};
        } else if (viewport_count > 1 && (!(sx > 0.0f) || sy == 0.0f)) { // one the guest has not set: it covers nothing
            vp = {0, 0, 1, 1, 0, 1};
            continue;
        }
        if (transform && (sx == 0.0f || sy == 0.0f || !std::isfinite(sx) || !std::isfinite(sy))) { vp = {0, 0, 1, 1, 0, 1}; continue; } // without a width or height: nothing is covered (the scissor stays empty)
        if (PositionSwizzle(d.regs, n) != PositionSwizzle(d.regs, 0)) return "renderer: viewports with different coordinate swizzles or X directions";
        if (transform) {
            // window = scale * ndc + offset, as Vulkan's x + width/2 * (ndc + 1) with a negative height for a negative scale
            vp.x = ox - sx; vp.width = 2.0f * sx;
            vp.y = oy - sy; vp.height = 2.0f * sy;
            if (rows.lower_left) { vp.y = static_cast<float>(rows.height) - vp.y; vp.height = -vp.height; }
            // window z = scale * ndc + offset, ndc in -1..1 or 0..1 (SET_VIEWPORT_Z_CLIP)
            if (negative_one_to_one) { vp.minDepth = oz - sz; vp.maxDepth = oz + sz; }
            else { vp.minDepth = oz; vp.maxDepth = oz + sz; }
        }
        // SET_VIEWPORT_CLIP_CONTROL MIN_Z_ZERO_MAX_Z_ONE (deko3d ForceDepthRangeZeroToOne): taken as
        // limiting the range to 0..1 (inferred from its names; docs/stage2/RENDERER.md)
        if (clip_control & 1) {
            vp.minDepth = std::clamp(vp.minDepth, 0.0f, 1.0f);
            vp.maxDepth = std::clamp(vp.maxDepth, 0.0f, 1.0f);
        }
        if (!(vp.minDepth >= 0.0f && vp.minDepth <= 1.0f && vp.maxDepth >= 0.0f && vp.maxDepth <= 1.0f) &&
            (!caps.depth_range_unrestricted || !std::isfinite(vp.minDepth) || !std::isfinite(vp.maxDepth))) { // as near as the device can
            notices.push_back("a depth range outside 0..1 is limited to it (the Vulkan device has no VK_EXT_depth_range_unrestricted)");
            vp.minDepth = vp.minDepth > 0.0f ? std::min(vp.minDepth, 1.0f) : 0.0f; // (not a number: 0)
            vp.maxDepth = vp.maxDepth > 0.0f ? std::min(vp.maxDepth, 1.0f) : 0.0f;
        }
        int x0 = 0, y0 = 0, x1 = static_cast<int>(fb_w), y1 = static_cast<int>(fb_h);
        const u32 ch = reg(0x0FF4), cv = reg(0x0FF8); // SET_SURFACE_CLIP: X 15:0, WIDTH 31:16
        if (ch >> 16 && cv >> 16) { // (0: never set)
            x0 = std::max<int>(x0, ch & 0xFFFF); x1 = std::min<int>(x1, (ch & 0xFFFF) + (ch >> 16));
            y0 = std::max<int>(y0, cv & 0xFFFF); y1 = std::min<int>(y1, (cv & 0xFFFF) + (cv >> 16));
        }
        const u32 sb = 0x0E00 + n * 16;
        if (transform && (reg(sb) & 1)) { // SET_SCISSOR_ENABLE(n); XMIN 15:0, XMAX 31:16. (With the transform off the Lichii renderer leaves the scissors out.)
            const u32 h = reg(sb + 4), v = reg(sb + 8);
            const auto [top, bottom] = rows.Range(v & 0xFFFF, v >> 16);
            x0 = std::max<int>(x0, h & 0xFFFF); x1 = std::min<int>(x1, h >> 16);
            y0 = std::max(y0, top); y1 = std::min(y1, bottom);
        }
        scissors[n] = {{std::min(x0, static_cast<int>(fb_w)), std::min(y0, static_cast<int>(fb_h))}, {static_cast<u32>(std::max(0, x1 - x0)), static_cast<u32>(std::max(0, y1 - y0))}};
        any_area |= scissors[n].extent.width && scissors[n].extent.height;
    }

    // ---- vertex streams ----
    // A per-instance stream (SET_VERTEX_STREAM_INSTANCE, rnndb VERTEX_ARRAY_PER_INSTANCE) is read at
    // element base_instance + instance / divisor (rnndb VERTEX_ARRAY_DIVISOR at 0x1C0C, the OpenGL
    // rule nouveau programs it with). For one instance that element is uploaded and bound with stride 0; for
    // several (always from instance 0) the elements are, one for each instance, bound per instance.
    struct Stream { u32 stride = 0; u64 address = 0, limit = 0; u32 need = 0; VkDeviceSize offset = 0; bool used = false, instance = false; u32 divisor = 1, element = 0; VkBuffer kept = VK_NULL_HANDLE;
        // A stream that the device cannot read as it is (a format, an offset or a stride): its attributes one after the other
        // as four 32-bit components each, `host_stride` a vertex (gpu/vk/formats.h, DecodeVertex).
        bool wide = false; u32 host_stride = 0; std::vector<std::pair<u32, VkFormat>> parts;
        std::vector<u8> Widen(const u8* in, u64 bytes) const {
            const u64 n = stride ? bytes / stride + 1 : 1; // (the last may be a part; what is missing is zeros)
            std::vector<u8> out(n * 16 * parts.size());
            for (u64 v = 0; v < n; ++v)
                for (size_t k = 0; k < parts.size(); ++k) {
                    const u64 at = v * stride + parts[k].first, len = VertexFormatBytes(parts[k].second);
                    if (at + len <= bytes) DecodeVertex(parts[k].second, in + at, reinterpret_cast<u32*>(&out[(v * parts.size() + k) * 16]));
                }
            return out;
        } };
    std::array<Stream, 16> streams{};
    std::vector<VkVertexInputAttributeDescription> attrs, const_attrs;
    const u32 inputs = d.stages[1].shader->input_slots;
    for (u32 i = 0; i < 32; ++i) {
        if (!(inputs >> i & 1)) continue;
        const u32 a = reg(0x1160 + 4 * i);
        if (a & 0x40) { // SOURCE INACTIVE: read from the constant binding (below)
            const u32 type = (a >> 27) & 7;
            const VkFormat cf = type == 3 ? VK_FORMAT_R32G32B32A32_SINT : type == 4 ? VK_FORMAT_R32G32B32A32_UINT : VK_FORMAT_R32G32B32A32_SFLOAT;
            const_attrs.push_back({i, 0, cf, cf == VK_FORMAT_R32G32B32A32_SFLOAT ? 0u : 16u});
            continue;
        }
        const u32 s = a & 0x1F, offset = (a >> 7) & 0x3FFF;
        if (s >= 16) return "renderer: vertex stream " + std::to_string(s);
        const VkFormat fmt = VertexAttributeFormat(a);
        if (fmt == VK_FORMAT_UNDEFINED) return "renderer: vertex attribute format " + Hex(a) + " is not supported yet";
        VkFormatProperties fp{};
        fp = dev_.FormatProperties(fmt);
        const bool direct = (fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) && offset <= 2047 && caps.vertex_formats;
        Stream& st = streams[s];
        if (!st.used) {
            const u32 fmt_reg = reg(0x1C00 + 16 * s);
            if (!(fmt_reg & 0x1000)) { // a stream that is switched off reads as zeros (Lichii binds nothing for it)
                const_attrs.push_back({i, 0, direct ? fmt : WideVertexFormat(fmt), 32});
                continue;
            }
            st.used = true;
            st.stride = fmt_reg & 0xFFF;
            st.wide = st.stride > 2048; // (what every device has)
            st.address = (u64{reg(0x1C04 + 16 * s) & 0xFF} << 32) | reg(0x1C08 + 16 * s);
            if (reg(0x1880 + 4 * s) & 1) {
                const u32 divisor = reg(0x1C0C + 16 * s);
                st.instance = true;
                st.divisor = divisor;
                // (0, which the class headers do not explain, is taken as Vulkan's: every instance reads the first element)
                if (!d.indirect) st.address += (u64{base_instance} + (divisor ? d.instance / divisor : 0)) * st.stride; // (the card adds it itself then)
            }
            st.limit = (u64{reg(0x1F00 + 8 * s) & 0xFF} << 32) | reg(0x1F04 + 8 * s);
        }
        st.need = std::max(st.need, offset + VertexFormatBytes(fmt));
        st.wide |= !direct;
        attrs.push_back({i, s, fmt, offset});
    }
    for (VkVertexInputAttributeDescription& at : attrs) {
        Stream& st = streams[at.binding];
        if (!st.wide) continue;
        st.parts.push_back({at.offset, at.format});
        at.offset = static_cast<u32>(st.parts.size() - 1) * 16;
        at.format = WideVertexFormat(at.format);
    }
    for (Stream& st : streams) st.host_stride = !st.wide ? st.stride : st.stride ? static_cast<u32>(st.parts.size()) * 16 : 0;
    // ---- indices (indexed draws): read here, so that the vertex streams are read up to the largest index ----
    const bool indirect = d.indirect != 0;
    const auto needed = [&](const char* w) { why_counts = w; return std::string(kNotIndirect); };
    if (indirect) {
        if (convert) return needed("line loops, quads or polygons");
        if (!caps.indirect) return needed("the device cannot take them");
        if (d.mesh || d.inline_indices) return needed("a mesh, or indices that came with the commands");
        if (d.indexed && d.index_size == 1) return needed("indices of one byte");
        if (reg(0x0744) & 1) return needed("transform feedback");
        if (trial_.on) return needed("a draw that is looked into");
    }
    std::vector<u8> indices;
    bool restart = false; // Vulkan's: an index of all ones cuts a strip
    bool rare_cuts = false; // as `cuts`, but the cut index is expected not to be there
    bool cuts = false;    // the guest's where Vulkan's does not do: any index (SET_DA_PRIMITIVE_RESTART_INDEX) in any topology
    const u32 cut_index = reg(0x1648);
    // SET_GLOBAL_BASE_VERTEX_INDEX is added to every index. (To the vertices of a non-indexed draw too: assumed;
    // deko3d and nouveau both take care to reset it for those.)
    const i32 base_vertex = static_cast<i32>(reg(0x1434));
    u64 last_vertex = 0;
    const StreamCache::Indices* kept_indices = nullptr;
    VkBuffer kept_index_buffer = VK_NULL_HANDLE;
    VkDeviceSize kept_index_offset = 0;
    if (d.indexed) {
        if (d.index_size != 1 && d.index_size != 2 && d.index_size != 4) return "renderer: index size " + std::to_string(d.index_size);
        const u32 all_ones = d.index_size == 4 ? 0xFFFFFFFFu : (1u << (8 * d.index_size)) - 1;
        if ((reg(0x1644) & 1) && cut_index <= all_ones) { // (narrow indices never equal a wider restart index)
            const bool strip = topology == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP || topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP ||
                               topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN || topology == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY ||
                               topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY;
            restart = strip && !convert && cut_index == all_ones;
            cuts = !restart; // done to the indices below
            // Lists have no pieces to cut, and some games leave the cut index switched on for all they draw: where it is not among the
            // indices, they are as they are. (Not looked for in a draw whose counts only the card knows.)
            if (cuts && !strip && !convert && cut_index == all_ones && !d.inline_indices) { cuts = false; rare_cuts = true; }
        }
        if (indirect) {
            if (cuts) return needed("a cut index");
            const u64 n = d.index_limit < d.index_address ? 0 : Mapped(as, d.index_address, d.index_limit) / d.index_size * d.index_size;
            if (!n) return needed("its indices are nowhere");
            if (!ReadDirectly(as, d.index_address, n, kept_index_buffer, kept_index_offset)) { // in several pieces of memory: a copy of all of them
                if (n > (u64{48} << 20)) return needed("its indices are not in one piece for the card, and too many");
                if (const StreamCache::Indices* const k = streams_.Find(as, d.index_address, n, d.index_size, restart)) { kept_index_buffer = k->buffer.buffer; kept_index_offset = k->buffer.offset; }
                else {
                    indices.resize(n);
                    if (!as.ReadZeros(d.index_address, indices.data(), n)) notices.push_back("indices in unmapped GPU memory are read as zeros");
                    streams_.Keep(as, d.index_address, n, d.index_size, restart, indices, 0, 0);
                }
            }
            if (kept_index_offset % d.index_size) return needed("where its indices begin");
        } else if (d.inline_indices) { // DRAW_INLINE_INDEX*: the indices came in the pushbuffer
            if (d.index_size != 4 || d.inline_indices->size() != d.vertex_count) return "renderer: inline index count";
            indices.resize(u64{d.vertex_count} * 4);
            std::memcpy(indices.data(), d.inline_indices->data(), indices.size());
        } else {
            const u64 start = d.index_address + u64{d.first_vertex} * d.index_size, bytes = u64{d.vertex_count} * d.index_size;
            if (bytes > (64u << 20)) return "renderer: more than 64 MiB of indices";
            // indices past SET_INDEX_BUFFER_C/D's limit are not read: they are 0 (what the GPU takes there is not confirmed)
            const u64 inside = start < d.index_address || start > d.index_limit ? 0 : std::min(bytes, d.index_limit - start + 1);
            if (!convert && !cuts && inside == bytes) kept_indices = streams_.Find(as, start, bytes, d.index_size, restart);
            if (kept_indices && rare_cuts && kept_indices->hi >= static_cast<i64>(cut_index)) { kept_indices = nullptr; cuts = true; }
            if (!kept_indices) indices.resize(bytes);
            if (inside && !kept_indices && !as.ReadZeros(start, indices.data(), inside)) notices.push_back("indices in unmapped GPU memory are read as zeros");
        }
        i64 lo = INT64_MAX, hi = -1;
        if (kept_indices) { lo = kept_indices->lo; hi = kept_indices->hi; kept_index_buffer = kept_indices->buffer.buffer; kept_index_offset = kept_indices->buffer.offset; }
        for (u32 i = 0; i < d.vertex_count && !kept_indices && !indirect; ++i) {
            u32 v = 0;
            std::memcpy(&v, &indices[u64{i} * d.index_size], d.index_size);
            if (rare_cuts && v == cut_index) cuts = true;
            if ((restart || cuts) && v == cut_index) continue;
            lo = std::min<i64>(lo, v);
            hi = std::max<i64>(hi, v);
        }
        if (hi >= 0 && lo + base_vertex < 0) return "renderer: a negative vertex index (index + base vertex)";
        last_vertex = hi >= 0 ? static_cast<u64>(hi + base_vertex) : 0;
        if (d.index_size == 1 && !kept_indices) { // Vulkan has no 8-bit indices without VK_EXT_index_type_uint8: widened to 16 bits
            std::vector<u8> wide(u64{d.vertex_count} * 2);
            for (u32 i = 0; i < d.vertex_count; ++i) {
                const u16 v = indices[i] == 0xFF ? (restart ? 0xFFFF : 0xFF) : indices[i];
                std::memcpy(&wide[u64{i} * 2], &v, 2);
            }
            indices.swap(wide);
        }
        if (!indirect && !kept_indices && !convert && !cuts && !d.inline_indices && d.vertex_count && d.index_address + (u64{d.first_vertex} + d.vertex_count) * d.index_size - 1 <= d.index_limit)
            streams_.Keep(as, d.index_address + u64{d.first_vertex} * d.index_size, u64{d.vertex_count} * d.index_size, d.index_size, restart, indices, lo, hi);
    } else if (!indirect) {
        const i64 from = i64{d.first_vertex} + base_vertex;
        if (from < 0 || from + d.vertex_count > 0xFFFFFFFFll) return "renderer: a negative vertex index (first vertex + base vertex)";
        if (d.vertex_count) last_vertex = static_cast<u64>(from) + d.vertex_count - 1;
    }
    // ---- line loops, quads, quad strips and polygons, and cuts that Vulkan does not make: a 32-bit index list ----
    bool indexed = d.indexed;
    u32 index_size = d.index_size == 1 ? 2 : d.index_size; // (8-bit indices were widened above)
    u32 draw_count = d.vertex_count;
    u64 guest_vertices = 0, guest_primitives = 0; // (of converted ones, for the counters)
    const u32 first = d.first_vertex + static_cast<u32>(base_vertex); // (of a non-indexed draw)
    if (convert || cuts) {
        std::vector<u32> src(d.vertex_count), out;
        for (u32 i = 0; i < d.vertex_count; ++i) {
            if (!indexed) { src[i] = d.first_vertex + i; continue; }
            u32 v = 0;
            std::memcpy(&v, &indices[u64{i} * index_size], index_size);
            src[i] = v;
        }
        // vertices to a primitive of a list; 0: a strip or fan, whose pieces Vulkan cuts at an index of all ones
        u32 list = 0;
        switch (topology) {
        case VK_PRIMITIVE_TOPOLOGY_POINT_LIST: list = 1; break;
        case VK_PRIMITIVE_TOPOLOGY_LINE_LIST: list = 2; break;
        case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST: list = 3; break;
        case VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY: list = 4; break;
        case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY: list = 6; break;
        case VK_PRIMITIVE_TOPOLOGY_PATCH_LIST: list = patch_points; break;
        default: break;
        }
        out.reserve(src.size() * 2);
        const auto piece = [&](const u32* s, u32 n) {
            guest_vertices += n;
            guest_primitives += convert == 2 ? (n >= 2 ? n : 0) : convert == 7 ? n / 4 : convert == 8 ? (n >= 4 ? (n - 2) / 2 : 0) : convert == 9 ? n >= 3 : 0;
            const auto triangle = [&](u32 v0, u32 v1, u32 v2) { out.insert(out.end(), {v0, v1, v2}); };
            if (convert == 7) { // quad (a, b, c, e), its winding: a is the first vertex and e the last
                for (u32 q = 0; q + 3 < n; q += 4) {
                    const u32 va = s[q], vb = s[q + 1], vc = s[q + 2], ve = s[q + 3];
                    if (provoking_last) { triangle(va, vb, ve); triangle(vb, vc, ve); } else { triangle(va, vb, vc); triangle(va, vc, ve); }
                }
            } else if (convert == 8) { // quad k of the strip has the outline 2k, 2k+1, 2k+3, 2k+2: 2k is first, 2k+3 last
                for (u32 q = 0; q + 3 < n; q += 2) {
                    const u32 va = s[q], vb = s[q + 1], vc = s[q + 3], ve = s[q + 2];
                    triangle(va, vb, vc);
                    if (provoking_last) triangle(ve, va, vc); else triangle(va, vc, ve);
                }
            } else if (convert == 9) { // polygon: its first vertex gives the value, always
                for (u32 q = 1; q + 1 < n; ++q) { if (provoking_last) triangle(s[q], s[q + 1], s[0]); else triangle(s[0], s[q], s[q + 1]); }
            } else if (list) {
                out.insert(out.end(), s, s + n / list * list);
            } else if (n && (convert != 2 || n >= 2)) { // a strip or fan; a loop is a strip closed by its first vertex
                if (!out.empty()) out.push_back(0xFFFFFFFFu);
                out.insert(out.end(), s, s + n);
                if (convert == 2) out.push_back(s[0]);
            }
        };
        u32 from = 0;
        for (u32 i = 0; i <= d.vertex_count; ++i)
            if (i == d.vertex_count || (cuts && src[i] == cut_index)) { piece(src.data() + from, i - from); from = i + 1; }
        restart = !list && cuts;
        indices.resize(out.size() * 4);
        if (!out.empty()) std::memcpy(indices.data(), out.data(), indices.size());
        indexed = true;
        index_size = 4;
        draw_count = static_cast<u32>(out.size());
    }
    // What a vertex program reads as its vertex id: the index plus SET_VERTEX_ID_BASE (deko3d sets that to the base
    // vertex, so that gl_VertexID includes it as OpenGL wants); without indices it counts from the first vertex if
    // SET_DA_OUTPUT VERTEX_ID_USES_ARRAY_START, else from 0 (rnndb VERTEX_ID_GEN_MODE). Vulkan's vertex index has the
    // base or first vertex in it: the program gets the difference.
    if (indirect && (d.stages[1].shader->reads_vertex_id || d.stages[1].shader->reads_instance_id) && !d.stages[1].shader->iface.indirect) return needed("its vertex program's numbers");
    const i32 vertex_id_offset = indirect ? (d.ids_from_base ? 0 : static_cast<i32>(reg(0x1118))) : static_cast<i32>(reg(0x1118)) - base_vertex - (d.indexed || (reg(0x164C) & 0x1000) ? 0 : static_cast<i32>(d.first_vertex));
    if (d.instance_count > 1 && d.instance) return "renderer: several instances that do not start at 0"; // (the engine never asks)
    std::vector<VkVertexInputBindingDescription> bindings;
    VkDeviceSize vertex_bytes = 0;
    for (u32 s = 0; s < 16; ++s) {
        Stream& st = streams[s];
        if (!st.used) continue;
        const bool per_instance = st.instance && (d.instance_count > 1 || indirect);
        bindings.push_back({s, st.instance && !per_instance ? 0u : st.host_stride, per_instance ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX});
        if (indirect) { // all of the stream, where it is
            if (st.wide) return needed("vertices in a format that the device does not have");
            if (st.instance && st.divisor != 1) return needed("a divisor of instances");
            if (st.limit < st.address || !ReadDirectly(as, st.address, Mapped(as, st.address, st.limit), st.kept, st.offset)) return needed("its vertices are not in one piece for the card");
            continue;
        }
        const u64 last = per_instance ? d.instance_count - 1 : st.instance ? 0 : last_vertex;
        st.element = st.need;
        // An index far outside (a cut index that is not switched on, or a wrong one) does not ask for gigabytes: its
        // vertex is outside the buffer, where robustBufferAccess gives zeros or something that is there.
        const u64 need = std::min<u64>(last * st.stride + st.need, 64u << 20);
        st.need = static_cast<u32>(need);
        if (!st.wide && !(per_instance && st.divisor != 1) && st.limit >= st.address && need <= st.limit - st.address + 1 && ReadInPlace(as, st.address, need, st.kept, st.offset)) continue;
        if (!st.instance && st.limit >= st.address && need <= st.limit - st.address + 1) {
            u64 layout = 0;
            if (st.wide) {
                layout = 0xCBF29CE484222325ull ^ st.stride;
                for (const auto& [at, format] : st.parts) layout = (layout ^ (at | u64{static_cast<u32>(format)} << 16)) * 0x100000001B3ull;
                layout |= 1;
            }
            if (const Device::Buffer* kept = streams_.Vertices(as, st.address, need, layout, [&st](const std::vector<u8>& g) { return st.Widen(g.data(), g.size()); })) { st.kept = kept->buffer; st.offset = kept->offset; continue; }
        }
        st.offset = vertex_bytes;
        vertex_bytes += st.wide ? (st.stride ? need / st.stride + 1 : 1) * 16 * st.parts.size() : (need + 15) & ~u64{15};
    }
    // Attributes whose source is inactive read a constant: (0, 0, 0, 1) as floats or integers, from a
    // stride-0 binding in the first unused stream slot. The class headers have no method to set the
    // value; (0, 0, 0, 1) is OpenGL's default and an assumption (docs/stage2/RENDERER.md).
    u32 const_binding = 16;
    VkDeviceSize const_offset = 0;
    if (!const_attrs.empty()) {
        for (u32 s = 0; s < 16 && const_binding == 16; ++s) if (!streams[s].used) const_binding = s;
        if (const_binding == 16) return "renderer: constant vertex attributes with all 16 vertex streams in use";
        bindings.push_back({const_binding, 0, VK_VERTEX_INPUT_RATE_VERTEX});
        for (auto& ca : const_attrs) { ca.binding = const_binding; attrs.push_back(ca); }
        const_offset = vertex_bytes;
        vertex_bytes += 48; // the floats, the integers, and zeros
    }

    VkBuffer counts_buffer = VK_NULL_HANDLE;
    VkDeviceSize counts_offset = 0;
    if (indirect && (!ReadDirectly(as, d.indirect, d.indexed ? 20 : 16, counts_buffer, counts_offset) || counts_offset % 4)) return needed("its counts are not in one piece for the card");

    // ---- constant buffers ----
    struct Cbuf { u32 binding; VkShaderStageFlagBits stage; const ConstantBufferBinding* b; u32 bytes; };
    std::vector<Cbuf> cbufs;
    for (u32 j : slots)
        for (u32 i = 0; i < 18; ++i)
            if (d.stages[j].shader->cbufs_used >> i & 1) cbufs.push_back({j * 18 + i, VkStage(d.stages[j].stage), &d.stages[j].cbufs[i], d.stages[j].shader->cbuf_bytes[i]});

    // diagnostics: NEXUS_DRAW_DUMP=n prints the programs and constants of the first n draws, for tools/shader_dump
    static std::atomic<int> dump{[] { const char* e = std::getenv("NEXUS_DRAW_DUMP"); return e ? std::atoi(e) : 0; }()};
    if (dump > 0 && dump-- > 0) {
        std::fprintf(stderr, "[draw] topology %u, %u from %u, instances %u; registers", d.topology, d.vertex_count, d.first_vertex, d.instance_count);
        for (u32 m : {0x320u, 0x324u, 0x328u, 0x32Cu, 0x334u, 0x338u, 0x37Cu, 0xDCCu, 0xDACu, 0xDB0u, 0xDB4u, 0x1918u, 0x191Cu, 0x1920u, 0x12CCu, 0x192Cu, 0x193Cu}) std::fprintf(stderr, " %x=%x", m, d.regs[m / 4]);
        std::fprintf(stderr, "\n");
        for (u32 j : slots) {
            const auto& g = d.stages[j].shader->guest;
            std::fprintf(stderr, "[draw] stage %u program %zu bytes:", j, g.size());
            for (size_t k = 0; k + 8 <= g.size(); k += 8) { u64 w; std::memcpy(&w, &g[k], 8); std::fprintf(stderr, " %016llx", static_cast<unsigned long long>(w)); }
            std::fprintf(stderr, "\n");
        }
        for (const Cbuf& c : cbufs) {
            std::vector<u32> w(std::min<u32>({c.bytes, c.b->size, 0x400}) / 4);
            if (!w.empty() && !as.Read(c.b->address, w.data(), w.size() * 4)) w.clear();
            while (!w.empty() && !w.back()) w.pop_back();
            std::fprintf(stderr, "[draw] constants %u.%u (%u of %u bytes):", c.binding / 18, c.binding % 18, c.bytes, c.b->size);
            for (u32 x : w) std::fprintf(stderr, " %x", x);
            std::fprintf(stderr, "\n");
        }
    }

    // ---- textures and samplers: handle -> TIC and TSC indices -> descriptors -> plans ----
    reading_ = "texture handles and pointers";
    TextureSet texset(dev_, surfaces_.copier(), texture_cache_on_ ? &textures_ : nullptr, &surfaces_, as.id());
    texset.whole = scene_.on();
    for (u32 j : slots)
        if (std::string e = texset.Add(*d.stages[j].shader, VkStage(d.stages[j].stage), d.regs, d.stages[j].cbufs.data(), as, -1, &d.stages[j].textures); !e.empty())
            return "renderer: " + e;

    GlobalWindows gw(dev_, &view_);
    gw.set_program(program_);
    std::vector<std::pair<u32, VkShaderStageFlagBits>> gbindings; // table binding, stage
    for (u32 j : slots) {
        const shader::CompiledShader& sh = *d.stages[j].shader;
        if (!sh.uses_global) continue;
        gbindings.push_back({sh.iface.global_table_binding, VkStage(d.stages[j].stage)});
        if (std::string e = gw.Add(sh, d.stages[j].cbufs.data(), as); !e.empty()) return "renderer: " + e;
        TellUntraced(sh, d.stages[j].program_address);
    }
    // ---- storage images: their records, a uniform buffer for each stage that has some ----
    std::vector<ImageBlock> images;
    for (u32 j : slots) {
        const shader::CompiledShader& sh = *d.stages[j].shader;
        if (!sh.Records()) continue;
        ImageBlock b;
        b.binding = sh.iface.image_binding;
        b.stage = VkStage(d.stages[j].stage);
        if (!sh.images.empty()) if (std::string e = ImageRecords(sh, d.regs, d.stages[j].cbufs.data(), as, b.words, notices); !e.empty()) return "renderer: " + e;
        if (!sh.images.empty() && !sh.iface.direct_images) if (std::string e = gw.AddImages(sh, b.words, as); !e.empty()) return "renderer: " + e;
        images.push_back(std::move(b));
    }
    const bool global_writes = gw.writes();

    // ---- pipeline ----
    std::vector<ShaderPtr> programs;
    for (u32 j : slots) programs.push_back(d.stages[j].shader);
    GraphicsState g;
    g.topology = topology;
    g.patch_points = tess ? patch_points : 0;
    g.restart = restart;
    g.viewports = viewport_count;
    g.windows = static_cast<u32>(windows.size());
    g.windows_exclusive = windows_exclusive;
    g.depth_clamp = depth_clamp;
    g.discard = discard;
    g.polygon_mode = polygon_mode;
    g.depth_bias = depth_bias;
    g.cull_mode = cull_mode;
    g.front_face = front_face;
    g.smooth_lines = smooth_lines;
    g.provoking_last = provoking_last && caps.provoking_vertex_last; // (without flat inputs it is not seen, except by transform feedback)
    g.conservative = conservative;
    g.negative_one_to_one = negative_one_to_one && caps.depth_clip_control; // (otherwise the program has halved the depths: HalvesDepth)
    g.samples = msaa.samples;
    g.min_shading = std::bit_cast<u32>(msaa.min_shading);
    g.sample_mask = msaa.mask;
    g.alpha_to_coverage = msaa.alpha_to_coverage;
    g.alpha_to_one = msaa.alpha_to_one;
    g.custom_positions = msaa.custom_positions;
    if (msaa.custom_positions) std::memcpy(g.positions, msaa.positions, 16);
    g.depth_test = depth_test;
    g.depth_write = depth_write;
    g.depth_op = depth_op;
    g.stencil_test = stencil_test;
    g.depth_bounds = depth_bounds;
    if (stencil_test)
        for (int side = 0; side < 2; ++side) {
            const VkStencilOpState& o = side ? sop_back : sop;
            const u32 v[4] = {static_cast<u32>(o.failOp), static_cast<u32>(o.passOp), static_cast<u32>(o.depthFailOp), static_cast<u32>(o.compareOp)};
            std::memcpy(g.stencil[side], v, sizeof v);
        }
    g.logic = logic;
    g.logic_op = logic ? logic_op : 0;
    g.targets = TargetsOf(surf);
    g.blend = std::move(blend);
    g.bindings = std::move(bindings);
    g.attributes = std::move(attrs);
    if (clamp_all_ && caps.depth_clamp && !depth_test && !depth_write && !depth_bounds) g.depth_clamp = true;
    if (trial_.on) {
        for (VkPipelineColorBlendAttachmentState& b : g.blend) b = VkPipelineColorBlendAttachmentState{};
        g.depth_write = false;
        if (trial_.no_cull || trial_.bare) g.cull_mode = 0;
        if (trial_.clamp || trial_.bare) g.depth_clamp = caps.depth_clamp;
        if (trial_.bare) {
            g.depth_test = g.stencil_test = g.depth_bounds = false;
            g.sample_mask = ~0u;
            g.alpha_to_coverage = false;
        }
    }
    std::string why_pipe;
    // A piece of the scene may be missing for a moment while its pipeline is made: such draws come again in the next
    // picture. What may be drawn once and kept (with no depth test, or depth alone: a shadow) is waited for as long as
    // that is not seen as a stop (Patience). What covers a target and what leaves something behind in memory waits.
    const bool scenery = depth_test && !g.blend.empty();
    const bool piece = !trial_.on && (d.mesh || u64{d.vertex_count} * std::max(d.instance_count, 1u) > 6) && !global_writes && std::all_of(slots.begin(), slots.end(), [&](u32 j) { return d.stages[j].shader->images.empty(); }) && !((reg(0x0744) & 1) && d.feedback_offset);
    bool later = false;
    const Pipeline* const made = pipelines_.Graphics(g, programs, why_pipe, piece ? &later : nullptr, !scenery);
    if (later) { ++left_out_; return {}; }
    if (!made) return "renderer: " + why_pipe;
    const Pipeline& pipe = *made;

    // ---- per-draw resources ----
    std::string why;
    Device::Buffer vertices, index_buffer;
    Constants constants;
    auto cleanup = [&]() {
        surf.Destroy();
        dev_.DestroyBuffer(vertices);
        dev_.DestroyBuffer(constants.buffer);
        dev_.DestroyBuffer(index_buffer);
        for (ImageBlock& b : images) dev_.DestroyBuffer(b.buffer);
        gw.Destroy();
        texset.Destroy();
    };
    auto fail = [&](const std::string& what) { cleanup(); return "renderer: " + what; };
    auto failr = [&](const char* what, VkResult r) { return fail(std::string(what) + " failed: " + ResultName(r)); };

    written_mirrors_.clear();
    if (!images.empty() || !gbindings.empty()) {
        std::vector<ImageRecordsOf> direct;
        size_t k = 0;
        for (u32 j : slots) if (const shader::CompiledShader& sh = *d.stages[j].shader; sh.Records()) { if (sh.iface.direct_images && !sh.images.empty()) direct.push_back({&sh, &images[k].words}); ++k; }
        reading_ = "storage images";
        if (std::string e = MirrorImages(direct, as, gw); !e.empty()) return fail(e);
    }
    reading_ = "targets";
    if (std::string e = surf.Acquire(as, pipe.render_pass); !e.empty()) return fail(e);
    notices.insert(notices.end(), surf.notices.begin(), surf.notices.end());
    reading_ = "vertices and indices";
    if (vertex_bytes) {
        if (!dev_.Transient(vertex_bytes, 256, vertices, why)) return fail(why);
        std::memset(vertices.map, 0, vertex_bytes);
        for (u32 s = 0; s < 16; ++s) {
            const Stream& st = streams[s];
            if (!st.used || st.kept) continue;
            // bytes past SET_VERTEX_STREAM_LIMIT are not read (they stay zero: what the GPU returns there is not confirmed)
            const u64 avail = st.limit >= st.address ? st.limit - st.address + 1 : 0;
            // (a wide stream: into a copy first)
            std::vector<u8> guest(st.wide ? st.need : 0);
            u8* const base = st.wide ? guest.data() : static_cast<u8*>(vertices.map) + st.offset;
            const auto widen = [&] {
                if (!st.wide) return;
                const std::vector<u8> out = st.Widen(guest.data(), guest.size());
                std::memcpy(static_cast<u8*>(vertices.map) + st.offset, out.data(), out.size());
            };
            if (st.instance && d.instance_count > 1 && st.divisor != 1) { // each element for `divisor` instances
                for (u32 k = 0; k < d.instance_count; ++k) {
                    u8* const to = base + u64{k} * st.stride;
                    const u64 at = st.divisor ? u64{k / st.divisor} * st.stride : 0, m = at < avail ? std::min<u64>(st.element, avail - at) : 0;
                    if (st.divisor ? k % st.divisor : k) { if (st.stride) std::memcpy(to, to - st.stride, st.element); }
                    else if (m && !as.ReadZeros(st.address + at, to, m)) notices.push_back(kNoVertices);
                }
                widen();
                continue;
            }
            const u64 n = std::min<u64>(st.need, avail);
            if (n && !as.ReadZeros(st.address, base, n)) notices.push_back(kNoVertices);
            widen();
        }
        if (const_binding < 16) {
            const float fone[4] = {0, 0, 0, 1.0f};
            const u32 ione[4] = {0, 0, 0, 1};
            std::memcpy(static_cast<u8*>(vertices.map) + const_offset, fone, 16);
            std::memcpy(static_cast<u8*>(vertices.map) + const_offset + 16, ione, 16);
        }
    }
    if (!indices.empty()) {
        if (!dev_.Transient(indices.size(), 16, index_buffer, why)) return fail(why);
        std::memcpy(index_buffer.map, indices.data(), indices.size());
    }
    reading_ = "textures";
    bool pooled = false;
    for (u32 j : slots) pooled |= d.stages[j].shader->uses_pool;
    if (pooled) if (std::string e = PreparePool(as, d.regs, -1); !e.empty()) return fail(e);
    if (std::string e = texset.Create(as, samplers_); !e.empty()) return fail(e);
    notices.insert(notices.end(), texset.notices.begin(), texset.notices.end());
    reading_ = "constants";
    constants.short_buffers = caps.robust_buffers;
    constants.in_place = [&](u64 address, u64 size, VkBuffer& b, VkDeviceSize& at) { return ReadInPlace(as, address, size, b, at); };
    // (not where something below could send the batch off, with which the copies go)
    if (std::string e = counters_.MakeRoom(); !e.empty()) return fail(e);
    if (gbindings.empty() && !(reg(0x0744) & 1) && !scene_.on() && !trial_.on) constants.copied = [&](u64 address, u32 size, bool& there) { return Copied(as, address, size, there); };
    for (const Cbuf& c : cbufs) constants.Add(c.b, c.bytes);
    if (std::string e = constants.Read(dev_, as, notices); !e.empty()) return fail(e);
    VkDescriptorSet set;
    if (!dev_.AllocateSet(pipe.set_layout, set, why)) return fail(why);
    std::vector<VkDescriptorBufferInfo> infos(cbufs.size());
    std::vector<VkWriteDescriptorSet> writes(cbufs.size());
    for (size_t i = 0; i < cbufs.size(); ++i) {
        infos[i] = constants.Info(i);
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[i].dstSet = set;
        writes[i].dstBinding = cbufs[i].binding;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        writes[i].pBufferInfo = &infos[i];
    }
    std::vector<VkDescriptorImageInfo> image_infos;
    texset.AddWrites(set, image_infos, writes);
    // the global memory table (layout in gpu/vk/global_memory.h)
    VkDescriptorBufferInfo table_info{};
    if (!gbindings.empty()) {
        if (gw.in_place()) { // shaders reach guest memory directly, past the access hook
            if (std::string e = BeforeInPlace(gw, as); !e.empty()) return fail(e);
        }
        if (std::string e = gw.Create(as); !e.empty()) return fail(e);
        if (gw.in_place() && !view_.left_out.empty()) notices.push_back(view_.left_out);
        size_t k = 0;
        for (u32 j : slots) if (const shader::CompiledShader& sh = *d.stages[j].shader; sh.Records()) { if (!sh.global_hints.empty()) FillHints(sh, gw, images[k].words); ++k; }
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
    for (ImageBlock& b : images)
        if (!b.Write(dev_, set, writes, why)) return fail(why);
    if (!writes.empty()) f.vkUpdateDescriptorSets(device, static_cast<u32>(writes.size()), writes.data(), 0, nullptr);

    // ---- transform feedback: buffers of this draw's own, holding the guest's bytes, copied back after it ----
    struct Feedback { bool on = false; u64 address = 0; u64 size = 0; Device::Buffer buf; } feedback[4];
    Device::Buffer feedback_counters;
    VkQueryPool feedback_query = VK_NULL_HANDLE;
    bool feedback_on = false;
    struct FeedbackGuard {
        std::function<void()> f;
        ~FeedbackGuard() { f(); }
    } feedback_guard{[&] {
        for (Feedback& x : feedback) dev_.DestroyBuffer(x.buf);
        dev_.DestroyBuffer(feedback_counters);
        if (feedback_query) dev_.Defer([&f, device, feedback_query] { f.vkDestroyQueryPool(device, feedback_query, nullptr); });
    }};
    // what cannot be captured is drawn all the same, and told
    std::string no_feedback;
    if ((reg(0x0744) & 1) && d.feedback_offset) {
        if (!caps.transform_feedback) no_feedback = "the Vulkan device has no VK_EXT_transform_feedback";
        else if (convert) no_feedback = "line loops, quads or polygons";
        for (u32 b = 0; b < 4 && no_feedback.empty(); ++b) {
            if (!(reg(0x0380 + 32 * b) & 1)) continue;
            const u64 size = reg(0x038C + 32 * b), at = d.feedback_offset[b];
            if (!last->iface.feedback_stride[b] || last->iface.feedback_stride[b] % 4) no_feedback = "a stride of " + std::to_string(last->iface.feedback_stride[b]);
            else if (size < at + 4) no_feedback = "a full buffer";
            else if (size - at > (u64{64} << 20)) no_feedback = "a buffer of more than 64 MiB";
        }
        if (!no_feedback.empty()) notices.push_back("transform feedback captures nothing: " + no_feedback);
    }
    if ((reg(0x0744) & 1) && d.feedback_offset && no_feedback.empty()) {
        for (u32 b = 0; b < 4; ++b) {
            if (!(reg(0x0380 + 32 * b) & 1)) continue;
            Feedback& x = feedback[b];
            const u64 size = reg(0x038C + 32 * b), at = d.feedback_offset[b];
            x.address = (u64{reg(0x0384 + 32 * b) & 0xFF} << 32 | reg(0x0388 + 32 * b)) + at;
            x.size = size > at ? (size - at) & ~u64{3} : 0;
            if (!dev_.CreateBuffer(x.size, VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT, true, x.buf, why, true)) return fail(why);
            if (!as.Read(x.address, x.buf.map, x.size)) return fail("a transform feedback buffer is in unmapped GPU memory");
            x.on = feedback_on = true;
        }
        if (feedback_on) {
            if (!dev_.CreateBuffer(16, VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_COUNTER_BUFFER_BIT_EXT, true, feedback_counters, why, true)) return fail(why);
            std::memset(feedback_counters.map, 0, 16);
            VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            qi.queryType = VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT;
            qi.queryCount = 1;
            if (VkResult r = f.vkCreateQueryPool(device, &qi, nullptr, &feedback_query); r) return failr("vkCreateQueryPool", r);
        }
    }

    // ---- counters: queries around the draw ----
    // A draw that the scene's report explains: how many samples it covers on the card, besides what the processor makes of it.
    const bool explain = scene_.on() && !scene_.sheet() && !feedback_on && !d.mesh && explained_.size() < (d.vertex_count <= 6 && d.instance_count <= 1 ? 120u : 60u) && explained_.insert(d.stages[1].program_address * 31 + d.stages[5].program_address).second;
    if (explain && !dev_.Flush(why)) return fail(why); // (what came before is counted, and not for this one)
    const u64 samples_before = counters_.samples();
    Counters::Queries queries;
    if (std::string e = counters_.Prepare(reg(0x1514) & 1, queries); !e.empty()) return fail(e);
    queries.tess = tess;
    queries.geometry = geometry;
    VkQueryPool covered = VK_NULL_HANDLE;
    if (trial_.on || (explain && queries.samples < 0)) {
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType = VK_QUERY_TYPE_OCCLUSION;
        qi.queryCount = 1;
        if (f.vkCreateQueryPool(device, &qi, nullptr, &covered)) covered = VK_NULL_HANDLE;
    }
    if (convert) { // drawn as other primitives: the guest's own numbers
        queries.exact_input = true;
        queries.vertices = guest_vertices;
        queries.primitives = guest_primitives;
    }

    // ---- record: upload, draw, read back ----
    std::string record_error;
    // a draw to the targets of the one before goes on in its render pass, unless something has to happen
    // first (an upload) or is not ordered inside a pass (what programs store in guest memory)
    const bool go_on = !texset.uploads() && !surf.uploaded_bytes && !feedback_on && !global_writes && !covered;
    const bool ok = dev_.RecordPass({pipe.render_pass, surf.framebuffer, fb_w, fb_h}, go_on, [&](VkCommandBuffer cmd) {
        if (std::string e = texset.RecordUpload(cmd, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT); !e.empty()) { record_error = e; return; }
        if (std::string e = surf.RecordUpload(cmd); !e.empty()) { record_error = e; return; }
        if (feedback_on) f.vkCmdResetQueryPool(cmd, feedback_query, 0, 1);
        if (covered) f.vkCmdResetQueryPool(cmd, covered, 0, 1);
    }, [&](VkCommandBuffer cmd) {
        if (!record_error.empty()) return;
        counters_.Begin(cmd, queries);
        if (covered) f.vkCmdBeginQuery(cmd, covered, 0, 0);
        if ((any_area || feedback_on) && draw_count) {
            f.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe.pipeline);
            f.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe.layout, 0, 1, &set, 0, nullptr);
            if (pooled) { const VkDescriptorSet pool = pool_->set(); f.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe.layout, 1, 1, &pool, 0, nullptr); }
            for (u32 s = 0; s < 16; ++s)
                if (streams[s].used) {
                    const VkDeviceSize at = streams[s].offset + (streams[s].kept ? 0 : vertices.offset);
                    f.vkCmdBindVertexBuffers(cmd, s, 1, streams[s].kept ? &streams[s].kept : &vertices.buffer, &at);
                }
            if (const_binding < 16) {
                const VkDeviceSize at = vertices.offset + const_offset;
                f.vkCmdBindVertexBuffers(cmd, const_binding, 1, &vertices.buffer, &at);
            }
            f.vkCmdSetViewport(cmd, 0, viewport_count, viewports.data());
            f.vkCmdSetScissor(cmd, 0, viewport_count, scissors.data());
            const float constants[4] = {F(reg(0x131C)), F(reg(0x1320)), F(reg(0x1324)), F(reg(0x1328))}; // SET_BLEND_CONST_*
            f.vkCmdSetBlendConstants(cmd, constants);
            f.vkCmdSetLineWidth(cmd, line_width);
            if (stencil_test)
                for (int side = 0; side < 2; ++side) {
                    const VkStencilOpState& o = side ? sop_back : sop;
                    const VkStencilFaceFlags face = side ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT;
                    f.vkCmdSetStencilCompareMask(cmd, face, o.compareMask);
                    f.vkCmdSetStencilWriteMask(cmd, face, o.writeMask);
                    f.vkCmdSetStencilReference(cmd, face, o.reference);
                }
            if (depth_bias) f.vkCmdSetDepthBias(cmd, F(reg(0x15BC)) / 2.0f, bias_clamp, F(reg(0x156C)));
            if (depth_bounds) {
                float lo = F(reg(0x0F9C)), hi = F(reg(0x0FA0)); // SET_DEPTH_BOUNDS_MIN, _MAX
                if (!caps.depth_range_unrestricted) { lo = std::clamp(lo, 0.0f, 1.0f); hi = std::clamp(hi, 0.0f, 1.0f); }
                f.vkCmdSetDepthBounds(cmd, lo, hi);
            }
            if (!windows.empty()) dev_.set_discard_rectangles()(cmd, 0, static_cast<u32>(windows.size()), windows.data());
            if (d.stages[1].shader->reads_vertex_id) f.vkCmdPushConstants(cmd, pipe.layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 4, &vertex_id_offset);
            if (feedback_on) {
                for (u32 b = 0; b < 4; ++b) {
                    const VkDeviceSize zero = 0;
                    if (feedback[b].on) dev_.feedback().bind(cmd, b, 1, &feedback[b].buf.buffer, &zero, &feedback[b].size);
                }
                f.vkCmdBeginQuery(cmd, feedback_query, 0, 0);
                dev_.feedback().begin(cmd, 0, 0, nullptr, nullptr);
            }
            dev_.Mark(cmd, {false, {d.stages[1].program_address, d.stages[5].program_address}, {draw_count, d.instance_count, 1}, d.stages[5].shader ? d.stages[5].shader->cache_key : d.stages[1].shader->cache_key});
            if (indexed) {
                f.vkCmdBindIndexBuffer(cmd, kept_index_buffer ? kept_index_buffer : index_buffer.buffer, kept_index_buffer ? kept_index_offset : index_buffer.offset, index_size == 4 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
                if (indirect) f.vkCmdDrawIndexedIndirect(cmd, counts_buffer, counts_offset, 1, 20);
                else f.vkCmdDrawIndexed(cmd, draw_count, d.instance_count, 0, base_vertex, d.instance);
            } else if (d.mesh) {
                for (u32 k = 0; k < std::max(d.instance_count, 1u); ++k) dev_.draw_mesh()(cmd, draw_count, 1, 1);
            } else if (indirect) {
                f.vkCmdDrawIndirect(cmd, counts_buffer, counts_offset, 1, 16);
            } else {
                f.vkCmdDraw(cmd, draw_count, d.instance_count, first, d.instance);
            }
            if (feedback_on) { // the counter buffer receives how far each buffer was written
                VkBuffer counters[4];
                VkDeviceSize offsets[4];
                for (u32 b = 0; b < 4; ++b) { counters[b] = feedback[b].on ? feedback_counters.buffer : VK_NULL_HANDLE; offsets[b] = 4 * b; }
                dev_.feedback().end(cmd, 0, 4, counters, offsets);
                f.vkCmdEndQuery(cmd, feedback_query, 0);
            }
        }
        if (covered) f.vkCmdEndQuery(cmd, covered, 0);
        counters_.End(cmd, queries);
        if (global_writes) { // the programs' stores, visible to the host once the submission is done
            dev_.EndPass();
            VkMemoryBarrier gb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            gb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            gb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &gb, 0, nullptr, 0, nullptr);
        }
    }, why);
    if (!ok) return fail(why);
    if (!record_error.empty()) return fail(record_error);
    counters_.Recorded(queries);
    if (feedback_on && draw_count) { // where the next draw goes on depends on how much this one wrote: waited for
        if (!dev_.Flush(why)) return fail(why);
        u64 prims[2] = {};
        if (VkResult r = f.vkGetQueryPoolResults(device, feedback_query, 0, 1, 16, prims, 16, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT); r) return failr("vkGetQueryPoolResults", r);
        counters_.AddFeedback(prims[0], prims[1]);
        for (u32 b = 0; b < 4; ++b) {
            if (!feedback[b].on) continue;
            u32 n;
            std::memcpy(&n, static_cast<const u8*>(feedback_counters.map) + 4 * b, 4);
            n = static_cast<u32>(std::min<u64>(n, feedback[b].size));
            if (n && !as.Write(feedback[b].address, feedback[b].buf.map, n)) return fail("a transform feedback buffer is in unmapped GPU memory");
            d.feedback_offset[b] += n;
        }
        counters_.SetFeedbackBytes(d.feedback_offset[0]);
    }

    // the targets are now newer than guest memory: written back at the next synchronisation point,
    // or before anything else reads or writes their memory (gpu/vk/surfaces.h)
    surf.Written();
    WroteMirrors();
    AfterInPlace(gw, as);
    texset.Recorded();
    if (std::string e = gw.WriteBack(as); !e.empty()) return fail(e); // the programs' stores and atomics
    if (scene_.on()) {
        char b[200];
        std::snprintf(b, sizeof b, "draw 0x%llx 0x%llx (%u x %u%s%s)", static_cast<unsigned long long>(d.stages[1].program_address), static_cast<unsigned long long>(d.stages[5].program_address), d.vertex_count, d.instance_count,
                      depth_test ? ", depth" : "", g.blend.empty() ? "" : ", blend");
        if (!scene_.sheet()) scene_.Draw(b, surf.targets(), texset.Describe() + texset.Volumes(as));
        else {
            scene_.Draw(b, surf.targets(), texset.Describe());
            for (const CachedSurface* s : surf.targets())
                if (std::string what; scene_.Worse(*s, what)) scene_.Add(std::string("after ") + b + ": " + what + texset.Describe() + ConstantsOf(d, as) + texset.Contents(as));
        }
    }
    LogTable(d, surf, texset, as);
    std::string told;
    bool lost = false, inside = false; // (inside: the processor finds its depths between the planes)
    if (explain) {
        char b[700];
        std::snprintf(b, sizeof b, "draw 0x%llx 0x%llx (colour mask %x):", static_cast<unsigned long long>(d.stages[1].program_address), static_cast<unsigned long long>(d.stages[5].program_address), d.regs ? d.regs[0x1A00 / 4] : 0);
        float box[4];
        told = b + ConstantsOf(d, as) + DescribeDraw(d, as, box, inside);
        const VkViewport& vp = viewports[0];
        const VkRect2D& sc = scissors[0];
        std::snprintf(b, sizeof b, "\n    as drawn: %u %s, %u instances, vertex id %+d, area %d; viewport %g %g %g %g depth %g..%g%s; scissor %d %d %u %u; cull %u front %u, clamp %d, discard %d, samples %u mask %x, polygons %u, windows %u; restart %d",
                      draw_count, indexed ? "indices" : "vertices", d.instance_count, vertex_id_offset, any_area, vp.x, vp.y, vp.width, vp.height, vp.minDepth, vp.maxDepth, negative_one_to_one ? " from -1..1" : "",
                      sc.offset.x, sc.offset.y, sc.extent.width, sc.extent.height, cull_mode, front_face, depth_clamp, discard, msaa.samples, msaa.mask, polygon_mode, static_cast<u32>(windows.size()), restart);
        told += b;
        for (const VkPipelineColorBlendAttachmentState& x : g.blend) {
            std::snprintf(b, sizeof b, "; blending %u: %u %u %u, %u %u %u, writes %x", x.blendEnable, x.colorBlendOp, x.srcColorBlendFactor, x.dstColorBlendFactor, x.alphaBlendOp, x.srcAlphaBlendFactor, x.dstAlphaBlendFactor, x.colorWriteMask);
            told += b;
        }
        told += texset.Contents(as);
        if (!dev_.Flush(why)) return fail(why);
        u64 n = counters_.samples() - samples_before;
        if (covered && f.vkGetQueryPoolResults(device, covered, 0, 1, 8, &n, 8, VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) n = 0;
        told += "\n    on the card: " + std::to_string(n) + " samples covered";
        const auto edge = [](float v, u32 most) { return static_cast<i32>(std::clamp(std::isfinite(v) ? v : 0.0f, 0.0f, static_cast<float>(most))); };
        for (const CachedSurface* s : surf.targets()) {
            const i32 x0 = edge(std::floor(box[0]), s->width), y0 = edge(std::floor(box[1]), s->height), x1 = edge(std::ceil(box[2]), s->width), y1 = edge(std::ceil(box[3]), s->height);
            const VkRect2D part{{x0, y0}, {static_cast<u32>(std::max(x1 - x0, 0)), static_cast<u32>(std::max(y1 - y0, 0))}};
            if (s->is_depth || !part.extent.width || !part.extent.height) continue;
            told += "\n    there afterwards: " + scene_.Look(*s, &part);
        }
        const float x0 = std::max(box[0], static_cast<float>(sc.offset.x)), y0 = std::max(box[1], static_cast<float>(sc.offset.y));
        const float x1 = std::min(box[2], static_cast<float>(sc.offset.x) + static_cast<float>(sc.extent.width)), y1 = std::min(box[3], static_cast<float>(sc.offset.y) + static_cast<float>(sc.extent.height));
        lost = !n && !discard && x1 - x0 >= 4 && y1 - y0 >= 4;
    }
    if (trial_.on) {
        if (!dev_.Flush(why)) return fail(why);
        trial_.samples = 0;
        if (covered && f.vkGetQueryPoolResults(device, covered, 0, 1, 8, &trial_.samples, 8, VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) trial_.samples = 0;
    }
    if (covered) dev_.Defer([this, covered] { dev_.fn().vkDestroyQueryPool(dev_.device(), covered, nullptr); });
    cleanup();
    if (lost && !global_writes) told += LookForLoss(d, as, inside, negative_one_to_one, depth_test || depth_write || depth_bounds);
    if (explain) scene_.Keep(std::move(told));
    if (!surf.colors.empty() && surf.colors[0].layers.volume)
        if (std::string s = MendTable(d, surf, as); !s.empty()) notices.push_back(std::move(s));
    if (!scene_.on()) surfaces_.Trim();
    view_.BeginOperation(); // (what it does not use any more goes)
    ++draws_;
    return {};
}

std::string VulkanRenderer::LookForLoss(const DrawCall& d, AddressSpace& as, bool inside, bool negative_one_to_one, bool depth_used) {
    const auto with = [&](Trial t) {
        t.on = true;
        trial_ = t;
        const std::string e = Draw(d, as);
        const u64 n = trial_.samples;
        trial_ = {};
        return e.empty() ? n : 0;
    };
    const u64 again = with({}), no_cull = with({.no_cull = true}), clamp = with({.clamp = true}), bare = with({.bare = true});
    std::string s = "\n    LOST: it should be in the picture. Drawn again: " + std::to_string(again) + " samples; without culling " + std::to_string(no_cull) + "; without the depth planes " + std::to_string(clamp) +
                    "; without any test " + std::to_string(bare);
    if (again || !clamp || !inside) return s;
    // The planes take what lies on them or between them. First NEXUS brings the depths to 0..1 itself; if that is not enough, the
    // planes are left out where no depth is used.
    if (negative_one_to_one && dev_.caps().depth_clip_control) {
        dev_.DistrustDepthClipControl();
        s += ". From now on the depths are halved in the programs";
        notices.push_back("this graphics driver loses draws whose depths go from -1 to 1: NEXUS brings them to 0..1 itself");
    } else if (!depth_used && !clamp_all_) {
        clamp_all_ = true;
        s += ". From now on nothing is clipped in depth where no depth is used";
        notices.push_back("this graphics driver loses draws on the near or far plane: where no depth is used, nothing is clipped there");
    }
    return s;
}

// CLEAR_SURFACE (clb197.h): Z_ENABLE 0, STENCIL_ENABLE 1, R/G/B/A_ENABLE 2..5, MRT_SELECT 9:6 (a
// position in the CT_SELECT list), RT_ARRAY_INDEX 25:10. The area is the surface clip, narrowed by
// SET_CLEAR_SURFACE_CONTROL's choices: the clear rectangle (SET_CLEAR_RECT_*), scissor 0 and
// viewport clip 0. Values: SET_COLOR_CLEAR_VALUE(0..3) (floats), SET_Z_CLEAR_VALUE (float),
// SET_STENCIL_CLEAR_VALUE (7:0).
std::string VulkanRenderer::Clear(const ClearCall& c, AddressSpace& as) {
    Attach(as);
    dev_.BeginOperation();
    view_.BeginOperation();
    if (!c.regs) return "renderer: the clear carries no 3D engine state";
    auto reg = [&](u32 m) { return c.regs[m / 4]; };
    const u32 v = c.value;
    const bool z = v & 1, st = v & 2;
    const u32 rgba = (v >> 2) & 0xF, k = (v >> 6) & 0xF;
    const u32 layer = (v >> 10) & 0xFFFF;
    const u32 control = reg(0x10F8);
    // RESPECT_STENCIL_MASK: the front mask (deko3d sets it, and only it, for a clear of some stencil bits)
    const u32 stencil_mask = control & 1 ? reg(0x139C) & 0xFF : 0xFF;
    if (!rgba && !z && !st) return {}; // nothing selected: nothing to do
    std::vector<u32> pos;
    if (rgba) {
        const u32 ct = reg(0x121C);
        if (k >= (ct & 0xF)) return "renderer: CLEAR_SURFACE MRT_SELECT " + std::to_string(k) + " past SET_CT_SELECT's count";
        // (the position in the list, as OpenGL's draw buffers are; the class header does not say)
        pos.push_back(k);
    }
    const bool want_depth = z || st;
    if (want_depth && !(reg(0x1538) & 1)) return "renderer: a depth or stencil clear without a depth target (SET_ZT_SELECT)";
    SurfaceSet surf(dev_, surfaces_);
    if (std::string e = surf.Read(c.regs, false, pos, want_depth); !e.empty()) return "renderer: " + e;
    if (layer >= surf.layers || (surf.colors.empty() && !surf.has_depth)) { ++clears_; return {}; } // past the array: nothing there
    surf.SelectLayers(layer, 1);

    int x0 = 0, y0 = 0, x1 = static_cast<int>(surf.width), y1 = static_cast<int>(surf.height);
    auto narrow = [&](int a0, int b0, int a1, int b1) { x0 = std::max(x0, a0); y0 = std::max(y0, b0); x1 = std::min(x1, a1); y1 = std::min(y1, b1); };
    {
        const u32 h = reg(0x0FF4), w = reg(0x0FF8);
        if (h >> 16 && w >> 16) narrow(h & 0xFFFF, w & 0xFFFF, (h & 0xFFFF) + (h >> 16), (w & 0xFFFF) + (w >> 16));
    }
    const WindowRows rows(c.regs);
    auto window = [&](u32 h, u32 a, u32 b) { const auto [top, bottom] = rows.Range(a, b); narrow(h & 0xFFFF, top, h >> 16, bottom); };
    if (control & 0x10) window(reg(0x0D6C), reg(0x0D70) & 0xFFFF, reg(0x0D70) >> 16);
    if ((control & 0x100) && (reg(0x0E00) & 1)) window(reg(0x0E04), reg(0x0E08) & 0xFFFF, reg(0x0E08) >> 16);
    if (control & 0x1000) {
        const u32 h = reg(0x0C00), w = reg(0x0C04); // SET_VIEWPORT_CLIP_HORIZONTAL/VERTICAL(0): X0/Y0 15:0, WIDTH/HEIGHT 31:16
        window(h, w & 0xFFFF, (w & 0xFFFF) + (w >> 16));
        x1 = std::min<int>(x1, (h & 0xFFFF) + (h >> 16));
    }
    if (x1 <= x0 || y1 <= y0) { ++clears_; return {}; } // an empty area

    std::string why;
    const VkRenderPass pass = pipelines_.RenderPass(TargetsOf(surf), why);
    if (!pass) return "renderer: " + why;
    if (std::string e = surf.Acquire(as, pass); !e.empty()) return "renderer: " + e;
    notices.insert(notices.end(), surf.notices.begin(), surf.notices.end());
    std::vector<VkClearAttachment> atts;
    MaskedClear::Request part; // what a write mask limits: some components, some stencil bits
    part.pass = pass;
    part.samples = surf.cell.samples();
    part.area = {{x0, y0}, {static_cast<u32>(x1 - x0), static_cast<u32>(y1 - y0)}};
    part.colors = static_cast<u32>(surf.colors.size());
    if (!surf.colors.empty()) { // the value's words are the target's type: floats, or integers for integer formats (deko3d copies them as they are)
        const ColorSurface& c0 = surf.colors[0];
        const NumKind nk = ColorFormat(c0.nv_format).kind;
        part.kind = nk == NumKind::Sint ? SampleKind::Sint : nk == NumKind::Uint ? SampleKind::Uint : SampleKind::Float;
        VkClearAttachment a{VK_IMAGE_ASPECT_COLOR_BIT, 0, {}};
        for (int i = 0; i < 4; ++i) a.clearValue.color.uint32[i] = part.color[i] = reg(0x0D80 + 4 * i);
        if (AlphaOnly(c0.nv_format)) {
            a.clearValue.color.uint32[0] = part.color[0] = reg(0x0D8C);
            if (rgba & 8) atts.push_back(a);
        } else if (rgba == 0xF || (rgba == 7 && UnusedAlpha(c0.nv_format))) atts.push_back(a);
        else part.color_mask = rgba; // R 0, G 1, B 2, A 3, as Vulkan's
    }
    if (want_depth) {
        VkClearAttachment a{0, 0, {}};
        if (z && surf.depth.has_depth()) a.aspectMask |= VK_IMAGE_ASPECT_DEPTH_BIT;
        if (st && surf.depth.stencil) {
            if (stencil_mask == 0xFF) a.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
            else part.stencil_mask = stencil_mask;
            part.stencil = reg(0x0DA0) & 0xFF;
        }
        a.clearValue.depthStencil = {F(reg(0x0D90)) > 0.0f ? std::min(F(reg(0x0D90)), 1.0f) : 0.0f, reg(0x0DA0) & 0xFF}; // (as OpenGL limits it; not a number: 0)
        if (a.aspectMask) atts.push_back(a);
    }
    const bool partial = part.color_mask || part.stencil_mask;
    if (partial)
        if (std::string e = masked_clear_.Prepare(part); !e.empty()) return "renderer: " + e;
    const VkClearRect rect{{{x0, y0}, {static_cast<u32>(x1 - x0), static_cast<u32>(y1 - y0)}}, 0, 1};
    const Functions& f = dev_.fn();
    std::string record_error;
    const bool ok = dev_.RecordPass({pass, surf.framebuffer, surf.width, surf.height}, !surf.uploaded_bytes, [&](VkCommandBuffer cmd) {
        if (std::string e = surf.RecordUpload(cmd); !e.empty()) record_error = e;
    }, [&](VkCommandBuffer cmd) {
        if (!record_error.empty()) return;
        if (!atts.empty()) f.vkCmdClearAttachments(cmd, static_cast<u32>(atts.size()), atts.data(), 1, &rect);
        if (partial) masked_clear_.Record(cmd, part);
    }, why);
    if (!ok) return "renderer: " + why;
    if (!record_error.empty()) return "renderer: " + record_error;
    surf.Written();
    if (scene_.on()) scene_.Draw("clear " + Hex(c.value), surf.targets(), "");
    if (!scene_.on()) surfaces_.Trim();
    ++clears_;
    return {};
}

// A 2D engine copy whose source is a render target that is newer than guest memory. The destination becomes a
// surface like a render target.
namespace {
// Images moved to a layout for a copy, and back.
void ForCopy(const Functions& f, VkCommandBuffer cmd, const CachedSurface& s, VkImageLayout to, VkAccessFlags access, bool back) {
    VkImageMemoryBarrier m{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    m.srcAccessMask = back ? access : SurfaceAccess(s);
    m.dstAccessMask = back ? SurfaceAccess(s) : access;
    m.oldLayout = back ? to : SurfaceLayout(s);
    m.newLayout = back ? SurfaceLayout(s) : to;
    m.srcQueueFamilyIndex = m.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    m.image = s.image;
    m.subresourceRange = {s.aspect, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS};
    f.vkCmdPipelineBarrier(cmd, back ? VkPipelineStageFlags(VK_PIPELINE_STAGE_TRANSFER_BIT) : SurfaceStages(s), back ? SurfaceStages(s) : VkPipelineStageFlags(VK_PIPELINE_STAGE_TRANSFER_BIT), 0, 0, nullptr, 0, nullptr, 1, &m);
}
} // namespace

// Games keep a copy of their depth target to read it while they draw to it. Through their memory it cost Ocarina of Time 16 ms in each picture.
bool VulkanRenderer::CopyDepth(const BlitCall& b, AddressSpace& as, std::string& why) {
    if (b.src.format != b.dst.format || b.src.bpp != b.dst.bpp) return false;
    CachedSurface* const src = surfaces_.FindDepth(as, b.src);
    CachedSurface* const dst = src && src->dirty ? surfaces_.FindDepth(as, b.dst) : nullptr;
    if (!dst || dst == src || src->format != dst->format || src->depth.nv_format != dst->depth.nv_format || !src->place || !dst->place || src->place.Overlaps(dst->place)) return false;
    const i32 w = b.dst.x1 - b.dst.x0, h = b.dst.y1 - b.dst.y0;
    if (b.src.x1 - b.src.x0 != w || b.src.y1 - b.src.y0 != h || w <= 0 || h <= 0 || b.src.x0 < 0 || b.src.y0 < 0 || static_cast<u32>(b.src.x1) > src->width || static_cast<u32>(b.src.y1) > src->height) return false;
    const bool whole = !b.dst.x0 && !b.dst.y0 && static_cast<u32>(w) == dst->width && static_cast<u32>(h) == dst->height;
    if (!whole && !dst->dirty) return false;
    if (!dst->dirty) {
        if (!surfaces_.OnlyMirrors(dst->place)) return false;
        if (why = surfaces_.Supersede(as, *dst); !why.empty()) return false; // what is newest there now goes first
    }
    const bool ok = dev_.As("a target copied to a target").Record([&](VkCommandBuffer cmd) {
        const Functions& f = dev_.fn();
        const VkImageCopy r{{src->aspect, 0, 0, 1}, {b.src.x0, b.src.y0, 0}, {dst->aspect, 0, 0, 1}, {b.dst.x0, b.dst.y0, 0}, {static_cast<u32>(w), static_cast<u32>(h), 1}};
        ForCopy(f, cmd, *src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, false);
        ForCopy(f, cmd, *dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, false);
        f.vkCmdCopyImage(cmd, src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
        ForCopy(f, cmd, *src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, true);
        ForCopy(f, cmd, *dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, true);
    }, why);
    if (!ok) return false;
    dst->shadow.clear();
    dst->known = true;
    surfaces_.MarkDirty(dst);
    ++rect_copies_;
    return true;
}

bool VulkanRenderer::CopyRect(const RectCopy& r, AddressSpace& as, std::string& why) {
    if (!r.row_bytes || !r.rows) return false;
    if (surfaces_.any_dirty() && CopyDrawnRect(r, as, why)) return true;
    return why.empty() && MoveRect(r, as, why);
}

// Where a side's rows are, from its address: the bytes from the first that is used to the last. (Of blocks: their rows, of one slice's layer.)
static std::pair<u64, u64> RangeOf(const RectSide& s, u32 row_bytes, u32 rows) {
    if (s.pitch) return {u64{s.y} * s.pitch_bytes + s.x, u64{s.y + rows - 1} * s.pitch_bytes + s.x + row_bytes};
    const u64 line = s.bl.block_bytes() * s.bl.blocks_x(), layer = u64{s.z >> s.bl.block_depth_log2} * s.bl.blocks_y();
    return {(layer + s.y / s.bl.block_rows()) * line, (layer + (s.y + rows - 1) / s.bl.block_rows() + 1) * line};
}

// The game's own copies between buffers, textures and targets, where one of the two is still in the graphics card's hands. (Final
// Fantasy Resonance copies what a program has just made in each picture, and puts new texels into pictures that are being drawn to;
// Ocarina of Time copies over pictures of other sizes. Each waited for all the work before it: 1 to 8 ms.)
bool VulkanRenderer::MoveRect(const RectCopy& r, AddressSpace& as, std::string& why) {
    const auto no = [this](const char* w) { why_moved = w; return false; };
    if (!view_.available() || !dev_.caps().direct_images) return no("the device cannot");
    if (!RectMover::Fits(r)) return no("not in whole words");
    const auto [from_lo, from_hi] = r.data ? std::pair{u64{0}, u64{r.row_bytes} * r.rows} : RangeOf(r.src, r.row_bytes, r.rows);
    const auto [to_lo, to_hi] = RangeOf(r.dst, r.row_bytes, r.rows);
    if (from_hi - from_lo > u64{256} << 20 || to_hi - to_lo > u64{256} << 20) return no("too large");
    const AddressSpace::Place in = r.data ? AddressSpace::Place{} : as.Resolve(r.src.address + from_lo, from_hi - from_lo), out = as.Resolve(r.dst.address + to_lo, to_hi - to_lo);
    if (out && in && in.Overlaps(out)) return no("the two are in the same memory");
    Attach(as);
    if (!out || (!r.data && !in)) return MoveInPieces(r, from_lo, from_hi, to_lo, to_hi, as, why);
    const u64 done = dev_.completed();
    const bool busy = batch_in_place_ && dev_.busy(), source = !r.data && ((surfaces_.any_dirty() && !surfaces_.DirtyOver(in).empty()) || (busy && uses_.Over(in, true, done)));
    const bool drawn = surfaces_.any_dirty() && !surfaces_.DirtyOver(out).empty();
    if (!source && !drawn && !(busy && uses_.Over(out, false, done))) return no("nothing to wait for");
    // (all of a picture from the game's memory: what was drawn there need not come back, see Overwritten)
    if (!source && drawn && !r.dst.pitch && !r.dst.x && !r.dst.y && r.row_bytes == r.dst.bl.width_bytes && r.rows == r.dst.bl.height && r.dst.bl.depth <= 1 &&
        surfaces_.Under(as, r.dst.address, r.row_bytes, r.rows) && surfaces_.DirtyOver(out).size() == 1) return no("over a whole picture");
    // A few words at a time (constants): not without end, each parts the card's work before it from that after it; then one wait frees them all.
    // (Where a picture was drawn, the processor's way would bring all of that back first.)
    if (r.data && !drawn && u64{r.row_bytes} * r.rows <= 4096 && ++small_moves_ > 64) return no("many small ones");
    if (!mover_.Ready()) return no("the device cannot");
    dev_.BeginOperation();
    view_.BeginOperation();
    surfaces_.BeginOperation();
    u64 from = 0, to = 0; // the device's addresses of the first bytes
    bool in_memory = false;
    Device::Buffer staging;
    if (r.data) {
        if (!dev_.Transient(from_hi, 16, staging, why)) return false;
        if (!staging.address) { dev_.DestroyBuffer(staging); return false; }
        std::memcpy(staging.map, r.data, from_hi);
        from = staging.address;
    } else {
        const auto reach = [&] {
            CachedSurface* const m = surfaces_.NewestMirror(as, r.src.address + from_lo, from_hi - from_lo);
            if (m) { surfaces_.Uses(m); from = m->mirror.address + (r.src.address + from_lo - m->address); return true; }
            in_memory = true;
            return surfaces_.FlushPlace(in, &as).empty() && (from = view_.Reach(as, r.src.address + from_lo, from_hi - from_lo)) != 0;
        };
        if (!reach()) return no("where it comes from is out of the card's reach");
    }
    CachedSurface* const over = surfaces_.NewestMirror(as, r.dst.address + to_lo, to_hi - to_lo);
    if (over) { surfaces_.Uses(over); to = over->mirror.address + (r.dst.address + to_lo - over->address); }
    else if (!surfaces_.FlushPlace(out, &as).empty() || !(to = view_.Reach(as, r.dst.address + to_lo, to_hi - to_lo))) { dev_.DestroyBuffer(staging); return no("where it goes is out of the card's reach"); }
    if (in_memory && !(from = view_.Find(r.src.address + from_lo, from_hi - from_lo))) return false; // (the table may be new)
    RectCopy c = r;
    if (r.data) { c.src = RectSide{}; c.src.pitch_bytes = r.row_bytes; }
    const bool ok = dev_.As("rows and blocks moved").Record([&](VkCommandBuffer cmd) { mover_.Record(cmd, c, from - from_lo, to - to_lo); }, why);
    dev_.DestroyBuffer(staging);
    if (!ok) return false;
    if (in_memory) { if (!batch_in_place_) uses_.Clear(); batch_in_place_ = true; NoteInPlace(in, false); }
    if (over) {
        over->writes_shape = r.dst.pitch ? CachedSurface::kMixed : CachedSurface::Shape(r.dst.bl);
        if (over->address != r.dst.address) over->writes_shape = CachedSurface::kMixed;
        surfaces_.WroteMirror(over);
    } else CopiedTo(as, r.dst.address + to_lo, to_hi - to_lo, out);
    ++rect_moves_;
    return true;
}

// The same where one of the two is in several pieces of memory: put together in a buffer of the card, moved there, and back to the pieces.
bool VulkanRenderer::MoveInPieces(const RectCopy& r, u64 from_lo, u64 from_hi, u64 to_lo, u64 to_hi, AddressSpace& as, std::string& why) {
    const auto no = [this](const char* w) { why_moved = w; return false; };
    const u64 n_in = from_hi - from_lo, n_out = to_hi - to_lo;
    if ((n_in | n_out | from_lo | to_lo) & 3 || n_in + n_out > u64{48} << 20 || !mover_.Ready()) return no("in several pieces");
    const auto in = r.data ? std::vector<AddressSpace::Place>{} : as.Places(r.src.address + from_lo, n_in), out = as.Places(r.dst.address + to_lo, n_out);
    const auto all = [](const std::vector<AddressSpace::Place>& v, u64 size) { u64 n = 0; for (const auto& p : v) n += p.hi - p.lo; return n == size; };
    if ((!r.data && !all(in, n_in)) || !all(out, n_out)) return no("in several pieces, with holes");
    for (const auto& a : in) for (const auto& b : out) if (a.Overlaps(b)) return no("the two are in the same memory");
    const u64 done = dev_.completed();
    const auto busy = [&](const std::vector<AddressSpace::Place>& v, bool read) {
        for (const auto& p : v) if ((surfaces_.any_dirty() && !surfaces_.DirtyOver(p).empty()) || (batch_in_place_ && dev_.busy() && uses_.Over(p, read, done))) return true;
        return false;
    };
    const bool source = busy(in, true);
    if (!source && !busy(out, false)) return no("nothing to wait for");
    if (!source && !r.dst.pitch && !r.dst.x && !r.dst.y && r.row_bytes == r.dst.bl.width_bytes && r.rows == r.dst.bl.height && r.dst.bl.depth <= 1 && surfaces_.Under(as, r.dst.address, r.row_bytes, r.rows)) return no("over a whole picture");
    for (const auto* v : {&in, &out}) for (const auto& p : *v) if (surfaces_.any_dirty() && !surfaces_.FlushPlace(p, &as).empty()) return no("what was drawn there does not come back");
    dev_.BeginOperation();
    view_.BeginOperation();
    surfaces_.BeginOperation();
    struct Piece { VkBuffer buffer; VkDeviceSize offset, size, at; u64 address; AddressSpace::Place place; };
    std::vector<Piece> parts[2];
    for (const int k : {0, 1}) {
        u64 at = 0;
        for (const auto& p : k ? out : in) { const u64 n = p.hi - p.lo; parts[k].push_back({VK_NULL_HANDLE, 0, n, at, (k ? r.dst.address + to_lo : r.src.address + from_lo) + at, p}); at += n; }
        for (Piece& p : parts[k]) if (!view_.Reach(as, p.address, p.size, p.buffer, p.offset)) return no("in several pieces, out of the card's reach");
    }
    for (auto& v : parts) for (Piece& p : v) if (!view_.Find(p.address, p.size, p.buffer, p.offset)) return no("in several pieces, out of the card's reach"); // (the table may be new)
    Device::Buffer a, b;
    if (!dev_.Transient(n_in, 256, a, why)) return false;
    if (!dev_.Transient(n_out, 256, b, why)) { dev_.DestroyBuffer(a); return false; }
    RectCopy c = r;
    if (r.data) { c.src = RectSide{}; c.src.pitch_bytes = r.row_bytes; std::memcpy(a.map, r.data, n_in); }
    const bool ok = a.address && b.address && dev_.As("rows and blocks moved, in several pieces").Record([&](VkCommandBuffer cmd) {
        const Functions& f = dev_.fn();
        VkMemoryBarrier m{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        m.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        m.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &m, 0, nullptr, 0, nullptr);
        for (const Piece& p : parts[0]) { const VkBufferCopy x{p.offset, a.offset + p.at, p.size}; f.vkCmdCopyBuffer(cmd, p.buffer, a.buffer, 1, &x); }
        for (const Piece& p : parts[1]) { const VkBufferCopy x{p.offset, b.offset + p.at, p.size}; f.vkCmdCopyBuffer(cmd, p.buffer, b.buffer, 1, &x); } // (what is beside the rectangle)
        mover_.Record(cmd, c, a.address - from_lo, b.address - to_lo);
        f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &m, 0, nullptr, 0, nullptr);
        for (const Piece& p : parts[1]) { const VkBufferCopy x{b.offset + p.at, p.offset, p.size}; f.vkCmdCopyBuffer(cmd, b.buffer, p.buffer, 1, &x); }
        m.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        m.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &m, 0, nullptr, 0, nullptr);
    }, why);
    dev_.DestroyBuffer(a);
    dev_.DestroyBuffer(b);
    if (!ok) return false;
    if (!batch_in_place_) uses_.Clear();
    batch_in_place_ = true;
    for (const Piece& p : parts[0]) NoteInPlace(p.place, false);
    for (const Piece& p : parts[1]) CopiedTo(as, p.address, p.size, p.place);
    ++rect_moves_;
    return true;
}

bool VulkanRenderer::CopyDrawnRect(const RectCopy& r, AddressSpace& as, std::string& why) {
    u32 from_slice = 0, to_slice = 0;
    CachedSurface* const src = r.data ? nullptr : surfaces_.FindDirty(as, r.src, r.row_bytes, r.rows, from_slice);
    CachedSurface* const dst = surfaces_.FindDirty(as, r.dst, r.row_bytes, r.rows, to_slice);
    if ((!src && !dst) || (src && src == dst)) return false;
    // (the slices of a volume are layers of its image as well)
    const auto offset = [](const CachedSurface& s, const RectSide& side) { return VkOffset3D{static_cast<i32>(side.x / s.color.bpp), static_cast<i32>(side.y), 0}; };
    const auto layer = [](u32 slice) { return VkImageSubresourceLayers{VK_IMAGE_ASPECT_COLOR_BIT, 0, slice, 1}; };
    Attach(as);
    if (src && !dst && !r.dst.pitch) { // to a picture that is in the game's memory: by the way of the 2D engine's copies
        if (src->layers.volume || r.dst.z || r.dst.x % src->color.bpp) return false;
        const u32 bpp = src->color.bpp;
        BlitCall b;
        const auto surface = [&](const RectSide& s, BlitSurface& o, u32 width, u32 height) {
            o.format = src->color.nv_format; o.bpp = bpp; o.width = width; o.height = height; o.address = s.address; o.bl = s.bl; o.bl.width_bytes = width * bpp; o.bl.height = height; o.bl.depth = 1;
            o.x0 = static_cast<i32>(s.x / bpp); o.x1 = static_cast<i32>((s.x + r.row_bytes) / bpp); o.y0 = static_cast<i32>(s.y); o.y1 = static_cast<i32>(s.y + r.rows);
        };
        if (r.dst.bl.width_bytes % bpp || r.dst.bl.block_depth_log2) return false;
        surface(r.src, b.src, src->width, src->height);
        surface(r.dst, b.dst, r.dst.bl.width_bytes / bpp, r.dst.bl.height);
        return Blit(b, as, why);
    }
    dev_.BeginOperation();
    view_.BeginOperation();
    if (src && dst) {
        if (src->color.bpp != dst->color.bpp || !src->place || !dst->place || src->place.Overlaps(dst->place)) return false;
        const VkImageCopy c{layer(from_slice), offset(*src, r.src), layer(to_slice), offset(*dst, r.dst), {r.row_bytes / dst->color.bpp, r.rows, 1}};
        const bool ok = dev_.As("a slice copied to a slice").Record([&](VkCommandBuffer cmd) {
            const Functions& f = dev_.fn();
            ForCopy(f, cmd, *src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, false);
            ForCopy(f, cmd, *dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, false);
            f.vkCmdCopyImage(cmd, src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
            ForCopy(f, cmd, *src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, true);
            ForCopy(f, cmd, *dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, true);
        }, why);
        if (!ok) return false;
    } else if (dst) { // new texels for a part of a picture (an atlas that is drawn to as well, for one): the rest of it stays where it is
        const u32 bpp = dst->color.bpp;
        VkBuffer from = VK_NULL_HANDLE;
        VkDeviceSize at = 0;
        u32 row = r.row_bytes;
        read_in_place_.clear();
        const u64 span = u64{r.src.pitch_bytes} * (r.rows - 1) + r.row_bytes;
        if (!r.data && r.src.pitch && r.src.pitch_bytes >= r.row_bytes && !(r.src.pitch_bytes % bpp) && ReadInPlace(as, r.src.address, span, from, at) && !(at % bpp) && !(at % 4)) row = r.src.pitch_bytes; // (programs made them)
        else {
            if (r.row_bytes == dst->width * bpp && r.rows == dst->height && dst->layers.count == 1) return false; // (all of it from the game's memory: that is the newest then, see Overwritten)
            read_in_place_.clear();
            Device::Buffer staging;
            if (!dev_.Transient(u64{r.row_bytes} * r.rows, 16, staging, why)) return false;
            u8* const to = static_cast<u8*>(staging.map);
            bool ok = true;
            if (r.data) std::memcpy(to, r.data, u64{r.row_bytes} * r.rows);
            else if (!r.src.pitch) ok = ReadRect(as, r.src.address, r.src.bl, {r.src.x, r.src.y, r.src.z, r.row_bytes, r.rows}, to);
            else if (r.src.pitch_bytes == r.row_bytes) ok = as.Read(r.src.address, to, u64{r.row_bytes} * r.rows);
            else for (u32 y = 0; y < r.rows && ok; ++y) ok = as.Read(r.src.address + u64{y} * r.src.pitch_bytes, to + u64{y} * r.row_bytes, r.row_bytes);
            if (!ok || !dst->dirty) return false; // (reading wrote it back: they share memory)
            from = staging.buffer;
            at = staging.offset;
        }
        const VkBufferImageCopy c{at, row / bpp, 0, layer(to_slice), offset(*dst, r.dst), {r.row_bytes / bpp, r.rows, 1}};
        const bool ok = dev_.As("rows copied into a target").Record([&](VkCommandBuffer cmd) {
            const Functions& f = dev_.fn();
            ForCopy(f, cmd, *dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, false);
            f.vkCmdCopyBufferToImage(cmd, from, dst->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
            ForCopy(f, cmd, *dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, true);
        }, why);
        if (!ok) return false;
        for (const auto& p : read_in_place_) NoteInPlace(p, false);
        if (!read_in_place_.empty()) batch_in_place_ = true;
    } else { // a part of a picture into rows
        const u32 bpp = src->color.bpp;
        if (!view_.available() || !dev_.caps().direct_images || r.dst.pitch_bytes < r.row_bytes || r.dst.pitch_bytes % bpp) return false;
        const u64 span = u64{r.dst.pitch_bytes} * (r.rows - 1) + r.row_bytes;
        const AddressSpace::Place out = as.Resolve(r.dst.address, span);
        if (!out || !src->place || src->place.Overlaps(out)) return false;
        if (!surfaces_.FlushPlace(out, &as).empty() || !src->dirty) return false;
        VkBuffer to = VK_NULL_HANDLE;
        VkDeviceSize at = 0;
        if (!view_.Reach(as, r.dst.address, span, to, at) || at % bpp || at % 4) return false;
        const VkBufferImageCopy c{at, r.dst.pitch_bytes / bpp, 0, layer(from_slice), offset(*src, r.src), {r.row_bytes / bpp, r.rows, 1}};
        const bool ok = dev_.As("a target copied into rows").Record([&](VkCommandBuffer cmd) {
            const Functions& f = dev_.fn();
            ForCopy(f, cmd, *src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, false);
            f.vkCmdCopyImageToBuffer(cmd, src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to, 1, &c);
            ForCopy(f, cmd, *src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, true);
            VkMemoryBarrier m{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            m.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            m.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &m, 0, nullptr, 0, nullptr);
        }, why);
        if (!ok) return false;
        CopiedTo(as, r.dst.address, span, out);
    }
    if (dst) { dst->shadow.clear(); surfaces_.MarkDirty(dst); }
    ++rect_copies_;
    return true;
}

bool VulkanRenderer::Blit(const BlitCall& b, AddressSpace& as, std::string& why) {
    Attach(as);
    dev_.BeginOperation();
    view_.BeginOperation();
    u32 layer = 0;
    CachedSurface* src = surfaces_.FindDirty(as, b.src, layer);
    SurfaceSet loaded(dev_, surfaces_);
    if (!src && CopyDepth(b, as, why)) return true;
    if (!why.empty()) return false;
    if (!src) {
        if (!b.load) return false;
        ColorSurface s;
        s.address = b.src.address;
        s.nv_format = b.src.format;
        s.format = ColorTargetFormat(b.src.format);
        if (s.format == VK_FORMAT_UNDEFINED || ColorFormat(b.src.format).kind != NumKind::Float) return false;
        s.bpp = b.src.bpp;
        s.width = b.src.width;
        s.height = b.src.height;
        s.pitch = b.src.pitch;
        s.pitch_bytes = b.src.pitch_bytes;
        s.bl = b.src.bl;
        if (s.pitch && (s.pitch_bytes % s.bpp || s.pitch_bytes < s.width * s.bpp)) return false;
        if (!as.Resolve(s.address, s.ChunkBytes())) return false;
        loaded.colors.push_back(s);
        loaded.width = s.width;
        loaded.height = s.height;
        loaded.layers = loaded.layer_count = 1;
        const VkRenderPass any = pipelines_.RenderPass(TargetsOf(loaded), why);
        if (!any) return false;
        if (why = loaded.Acquire(as, any); !why.empty()) return false;
        if (why = surfaces_.Get(as, s, SampleCell{}, src); !why.empty()) return false;
    }
    ColorSurface c;
    c.address = b.dst.address;
    c.nv_format = b.dst.format;
    c.format = ColorTargetFormat(b.dst.format);
    const ColorFormatInfo di = ColorFormat(b.dst.format), si = ColorFormat(b.src.format);
    const VkFormat read_as = ColorTargetFormat(b.src.format);
    if (c.format == VK_FORMAT_UNDEFINED || read_as == VK_FORMAT_UNDEFINED) return false;
    c.integer = di.kind != NumKind::Float;
    c.bpp = b.dst.bpp;
    c.width = b.dst.width;
    c.height = b.dst.height;
    c.pitch = b.dst.pitch;
    c.pitch_bytes = b.dst.pitch_bytes;
    c.bl = b.dst.bl;
    if (c.pitch && (c.pitch_bytes % c.bpp || c.pitch_bytes < c.width * c.bpp)) return false;
    const i32 sw = b.src.x1 - b.src.x0, sh = b.src.y1 - b.src.y0, dw = b.dst.x1 - b.dst.x0, dh = b.dst.y1 - b.dst.y0;
    const bool ms = src->cell.samples() > 1; // only its samples averaged (deko3d's and NVN's way to resolve)
    if (ms && !(b.linear && !c.integer && b.src.format == b.dst.format && src->format == c.format && sw == dw << src->cell.x_log2 && sh == dh << src->cell.y_log2 &&
                !(b.src.x0 & ((1 << src->cell.x_log2) - 1)) && !(b.src.y0 & ((1 << src->cell.y_log2) - 1)))) return false;
    const bool same = !ms && sw == dw && sh == dh && b.src.format == b.dst.format; // the bytes as they are
    const auto inside = [](i32 a, i32 z, u32 n) { return std::min(a, z) >= 0 && std::max(a, z) <= static_cast<i32>(n); };
    if (!inside(b.src.x0, b.src.x1, src->width) || !inside(b.src.y0, b.src.y1, src->height)) return false; // (edges repeated: on the CPU)
    if (!same && !ms) {
        // a blit converts, so the image must have the format the copy reads it as; alpha has no part in formats without
        if (src->format != read_as || si.kind != di.kind || (b.linear && c.integer)) return false;
        if (b.src.format != b.dst.format && (UnusedAlpha(b.src.format) || UnusedAlpha(b.dst.format))) return false;
        VkFormatProperties sp{}, dp{};
        sp = dev_.FormatProperties(src->format);
        dp = dev_.FormatProperties(c.format);
        if (!(sp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) || !(dp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) ||
            (b.linear && !(sp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT))) return false;
    }
    {   // the two may not share memory
        const u64 bytes = c.ChunkBytes();
        if (c.address < src->address + src->bytes && src->address < c.address + bytes) return false;
        const AddressSpace::Place p = as.Resolve(c.address, bytes);
        if (!p || !src->place || p.Overlaps(src->place)) return false;
    }
    SurfaceSet surf(dev_, surfaces_);
    surf.colors.push_back(c);
    surf.width = c.width;
    surf.height = c.height;
    surf.layers = surf.layer_count = 1;
    const VkRenderPass pass = pipelines_.RenderPass(TargetsOf(surf), why);
    if (!pass) return false;
    CachedSurface* dst = nullptr;
    if (why = surf.Acquire(as, pass); !why.empty()) return false;
    if (why = surfaces_.Get(as, c, SampleCell{}, dst); !why.empty()) return false;
    const Functions& f = dev_.fn();
    std::string record_error;
    const bool ok = dev_.As("a copy of the 2D engine").Record([&](VkCommandBuffer cmd) {
        if (!loaded.colors.empty()) if (record_error = loaded.RecordUpload(cmd); !record_error.empty()) return;
        if (record_error = surf.RecordUpload(cmd); !record_error.empty()) return;
        const auto barrier = [&](CachedSurface& s, VkImageLayout to, VkAccessFlags access, bool back) {
            VkImageMemoryBarrier m{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            m.srcAccessMask = back ? access : SurfaceAccess(s);
            m.dstAccessMask = back ? SurfaceAccess(s) : access;
            m.oldLayout = back ? to : SurfaceLayout(s);
            m.newLayout = back ? SurfaceLayout(s) : to;
            m.srcQueueFamilyIndex = m.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            m.image = s.image;
            m.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS};
            f.vkCmdPipelineBarrier(cmd, back ? VkPipelineStageFlags(VK_PIPELINE_STAGE_TRANSFER_BIT) : SurfaceStages(s),
                                   back ? SurfaceStages(s) : VkPipelineStageFlags(VK_PIPELINE_STAGE_TRANSFER_BIT), 0, 0, nullptr, 0, nullptr, 1, &m);
        };
        for (const bool back : {false, true}) {
            if (back) {
                if (ms) {
                    const VkImageResolve r{{VK_IMAGE_ASPECT_COLOR_BIT, 0, layer, 1}, {b.src.x0 >> src->cell.x_log2, b.src.y0 >> src->cell.y_log2, 0},
                                           {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {b.dst.x0, b.dst.y0, 0}, {static_cast<u32>(dw), static_cast<u32>(dh), 1}};
                    f.vkCmdResolveImage(cmd, src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
                } else if (same) {
                    const VkImageCopy r{{VK_IMAGE_ASPECT_COLOR_BIT, 0, layer, 1}, {b.src.x0, b.src.y0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                        {b.dst.x0, b.dst.y0, 0}, {static_cast<u32>(dw), static_cast<u32>(dh), 1}};
                    f.vkCmdCopyImage(cmd, src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
                } else {
                    VkImageBlit r{};
                    r.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, layer, 1};
                    r.srcOffsets[0] = {b.src.x0, b.src.y0, 0};
                    r.srcOffsets[1] = {b.src.x1, b.src.y1, 1};
                    r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                    r.dstOffsets[0] = {b.dst.x0, b.dst.y0, 0};
                    r.dstOffsets[1] = {b.dst.x1, b.dst.y1, 1};
                    f.vkCmdBlitImage(cmd, src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r,
                                     b.linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
                }
            }
            barrier(*src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, back);
            barrier(*dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, back);
        }
    }, why);
    if (!ok) return false;
    if (!record_error.empty()) { why = record_error; return false; }
    surf.Written();
    if (scene_.on()) scene_.Draw("2D copy", surf.targets(), "");
    if (!scene_.on()) surfaces_.Trim();
    ++blits_;
    return true;
}

// Programs on the graphics card make the counts of later draws and launches, and the game copies them to where these look for them. Copied
// by the processor, each of these copies would wait for all the work before it. The place is one of a program's writes from here on.
// The same where one side is in several pieces of memory: as many copies, if the card has something in hand there at all.
bool VulkanRenderer::AsItWillBe(AddressSpace& as, u64 address, u32 bytes, void* out, u64 now, bool& samples) {
    if (!dev_.busy() || !counters_.Pending(as, address, address + bytes) || InTheWay(as, address, bytes, Kind::Read)) return false;
    if (surfaces_.any_dirty() && surfaces_.NewestMirror(as, address, bytes)) return false;
    std::vector<u8> seen(bytes);
    const bool was = std::exchange(signalling_, true); // (nothing is waited for)
    const bool ok = as.Read(address, seen.data(), bytes);
    signalling_ = was;
    if (compared_.size() > 4096) compared_.clear();
    const auto known = compared_.find(address);
    if (!ok || !counters_.Overlay(as, address, bytes, seen.data(), now, known != compared_.end(), samples)) return false;
    if (samples && known == compared_.end()) compared_.emplace(address, 1);
    std::memcpy(out, seen.data(), bytes);
    return true;
}
bool VulkanRenderer::CopyPieces(u64 from, u64 to, u64 size, AddressSpace& as) {
    const auto in = as.Places(from, size), out = as.Places(to, size);
    const auto all = [size](const std::vector<AddressSpace::Place>& v) { u64 n = 0; for (const auto& p : v) n += p.hi - p.lo; return n == size; };
    if (in.empty() || out.empty() || in.size() + out.size() > 64 || !all(in) || !all(out)) return false; // (holes)
    for (const auto& a : in) for (const auto& b : out) if (a.Overlaps(b)) return false;
    const u64 done = dev_.completed();
    bool busy = false;
    for (const auto& p : in) busy |= (surfaces_.any_dirty() && !surfaces_.DirtyOver(p).empty()) || (batch_in_place_ && dev_.busy() && uses_.Over(p, true, done));
    for (const auto& p : out) busy |= (surfaces_.any_dirty() && !surfaces_.DirtyOver(p).empty()) || (batch_in_place_ && dev_.busy() && uses_.Over(p, false, done));
    if (!busy) return false;
    std::vector<u8> bytes;
    size_t i = 0, k = 0;
    for (u64 at = 0, in_end = in[0].hi - in[0].lo, out_end = out[0].hi - out[0].lo; at < size;) {
        const u64 n = std::min(in_end, out_end) - at;
        if (!CopyBytes(from + at, to + at, n, as)) { // (nothing to wait for there, for example)
            bytes.resize(n);
            if (!as.Read(from + at, bytes.data(), n) || !as.Write(to + at, bytes.data(), n)) return false;
        }
        at += n;
        if (at == in_end && ++i < in.size()) in_end += in[i].hi - in[i].lo;
        if (at == out_end && ++k < out.size()) out_end += out[k].hi - out[k].lo;
    }
    return true;
}
bool VulkanRenderer::CopyBytes(u64 from, u64 to, u64 size, AddressSpace& as) {
    if (!view_.available() || !dev_.caps().direct_images || !size || size > u64{64} << 20) return false;
    const AddressSpace::Place in = as.Resolve(from, size), out = as.Resolve(to, size);
    if (!in || !out) return CopyPieces(from, to, size, as);
    if (in.Overlaps(out)) return false;
    const CachedSurface* newest = surfaces_.NewestMirror(as, from, size);
    if (!newest) {
        // (a picture that was drawn where this goes: the card brings it to memory first, and then only what is beside the copy counts)
        const bool drawn = surfaces_.any_dirty() && (!surfaces_.DirtyOver(out).empty() || !surfaces_.DirtyOver(in).empty());
        if (!drawn && (!batch_in_place_ || !dev_.busy())) return false;
        const u64 done = dev_.completed();
        if (!drawn && !uses_.Over(in, true, done) && !uses_.Over(out, false, done)) return false; // (nothing to wait for)
        if (surfaces_.any_dirty() && !surfaces_.FlushPlace(in, &as).empty()) return false;
    }
    if (surfaces_.any_dirty() && !surfaces_.FlushPlace(out, &as).empty()) return false;
    dev_.BeginOperation();
    view_.BeginOperation();
    VkBuffer a = VK_NULL_HANDLE, b = VK_NULL_HANDLE;
    VkDeviceSize at = 0, bt = 0;
    if (newest && (newest = surfaces_.NewestMirror(as, from, size))) {
        a = newest->mirror.buffer;
        at = newest->mirror.offset + (from - newest->address);
    } else if (!view_.Reach(as, from, size, a, at)) return false;
    if (!view_.Reach(as, to, size, b, bt)) return false;
    if (!newest && !view_.Find(from, size, a, at)) return false; // (the table may be new)
    std::string why;
    const bool ok = dev_.As("a copy of bytes").Record([&](VkCommandBuffer cmd) {
        const Functions& f = dev_.fn();
        VkMemoryBarrier m{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        m.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        m.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &m, 0, nullptr, 0, nullptr);
        const VkBufferCopy c{at, bt, size};
        f.vkCmdCopyBuffer(cmd, a, b, 1, &c);
        m.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        m.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &m, 0, nullptr, 0, nullptr);
    }, why);
    if (!ok) return false;
    if (!newest) { if (!batch_in_place_) uses_.Clear(); batch_in_place_ = true; NoteInPlace(in, false); }
    CopiedTo(as, to, size, out);
    ++byte_copies_;
    return true;
}
bool VulkanRenderer::FillBytes(u64 to, u64 size, u32 word, AddressSpace& as) {
    if (!view_.available() || !dev_.caps().direct_images || !size || (size | to) & 3) return false;
    const AddressSpace::Place out = as.Resolve(to, size);
    if (!out) return false;
    Attach(as);
    const bool drawn = surfaces_.any_dirty() && !surfaces_.DirtyOver(out).empty();
    if (!drawn && !(batch_in_place_ && dev_.busy() && uses_.Over(out, false, dev_.completed()))) return false; // (nothing to wait for)
    dev_.BeginOperation();
    view_.BeginOperation();
    surfaces_.BeginOperation();
    VkBuffer b = VK_NULL_HANDLE;
    VkDeviceSize at = 0;
    CachedSurface* const over = surfaces_.NewestMirror(as, to, size);
    if (over) { surfaces_.Uses(over); b = over->mirror.buffer; at = over->mirror.offset + (to - over->address); }
    else if (!surfaces_.FlushPlace(out, &as).empty() || !view_.Reach(as, to, size, b, at)) return false;
    std::string why;
    if (at & 3 || !dev_.As("memory cleared").Record([&](VkCommandBuffer cmd) {
        const Functions& f = dev_.fn();
        VkMemoryBarrier m{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        m.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        m.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &m, 0, nullptr, 0, nullptr);
        f.vkCmdFillBuffer(cmd, b, at, size, word);
        m.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        m.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &m, 0, nullptr, 0, nullptr);
    }, why)) return false;
    if (over) { over->writes_shape = CachedSurface::kMixed; surfaces_.WroteMirror(over); } else CopiedTo(as, to, size, out);
    ++fills_;
    return true;
}
// The game's memory [to, to + size) gets new bytes from the copy just recorded.
void VulkanRenderer::CopiedTo(AddressSpace& as, u64 to, u64 size, const AddressSpace::Place& out) {
    if (!batch_in_place_) uses_.Clear();
    batch_in_place_ = true;
    program_ = to; // (what the list of waits calls it)
    surfaces_.in_place.Add(out, false, true);
    NoteInPlace(out, true);
    as.WrittenByDevice();
    std::vector<std::tuple<std::shared_ptr<GuestMemory>, u64, u64>> told;
    for (u64 k = 0; k < size;) {
        u64 base = 0;
        const AddressSpace::Mapping* const map = as.Find(to + k, &base);
        if (!map) break;
        const u64 n = std::min(size - k, base + map->size - (to + k));
        told.emplace_back(map->memory, map->cpu_addr + (to + k - base), n);
        k += n;
    }
    dev_.Defer([told = std::move(told)] { for (const auto& [mem, addr, n] : told) mem->NotifyDeviceWrite(addr, n); });
    view_.BeginOperation();
}

// A compute launch: the program's constant buffers (the QMD's eight), its global memory and shared
// memory (in the program), one vkCmdDispatch of the grid, then the global memory written back.
std::string VulkanRenderer::Dispatch(const ComputeCall& c, AddressSpace& as) {
    Attach(as);
    if (std::string e = KeepBusy(as); !e.empty()) return e;
    dev_.BeginOperation();
    view_.BeginOperation();
    TrimSamplers();
    read_in_place_.clear();
    program_ = c.program_address;
    const Reading reading{*this};
    reading_ = "texture handles and pointers";
    const Functions& f = dev_.fn();
    const VkDevice device = dev_.device();
    const Capabilities& caps = dev_.caps();
    if (!c.shader || !c.shader->Ok()) return "renderer: a compute launch without a compiled program";
    const shader::CompiledShader& sh = *c.shader;
    if (sh.cbufs_used >> 8) return "renderer: a compute program reads a constant buffer slot above 7 (the QMD binds 0..7)";
    if (std::string e = SubgroupGap(sh, caps, VK_SHADER_STAGE_COMPUTE_BIT); !e.empty()) return e;
    if (sh.uses_vote && !(caps.vote_stages & VK_SHADER_STAGE_COMPUTE_BIT)) return "renderer: VOTE in a compute program (the Vulkan device has no subgroup votes there)";
    if (sh.uses_global) {
        if (!sh.global_unresolved.empty() && !view_.available()) return "renderer: global memory: " + sh.global_unresolved;
        if (!caps.buffer_device_address || !caps.int64) return "renderer: global memory needs buffer device addresses and 64-bit integers on the Vulkan device";
    }
    // the device's limits, before anything is created: the block and shared memory are refused
    // when too large; a grid larger than maxComputeWorkGroupCount is split below
    {
        ComputeShape shape;
        for (u32 k = 0; k < 3; ++k) shape.block[k] = sh.iface.compute_block[k];
        shape.shared_bytes = sh.iface.compute_shared_bytes;
        if (std::string e = CheckComputeShape(shape, caps.limits); !e.empty()) return "renderer: " + e;
        StageResources res;
        res.uniform_buffers = static_cast<u32>(std::popcount(sh.cbufs_used & 0xFFu)) + sh.Records();
        res.storage_buffers = sh.uses_global ? 1 : 0;
        res.textures = static_cast<u32>(sh.textures.size() - sh.iface.texture_absent.size());
        if (std::string e = CheckStageResources("compute program", res, caps.limits); !e.empty()) return "renderer: " + e;
    }
    const auto needed = [&](const char* w) { why_counts = w; return std::string(kNotIndirect); };
    if (c.indirect && !caps.indirect) return needed("the device cannot take it");
    if (!c.grid[0] || !c.grid[1] || !c.grid[2]) { ++dispatches_; return {}; } // an empty grid: nothing runs
    const std::vector<DispatchPart> parts = SplitGrid(c.grid, caps.limits.workgroup_count);
    if (parts.empty()) return "renderer: the device reports a maxComputeWorkGroupCount of 0";

    std::string why_pipe;
    const Pipeline* const made = pipelines_.Compute(c.shader, why_pipe);
    if (!made) return "renderer: " + why_pipe;
    const Pipeline& pipe = *made;

    // resources
    std::string why;
    TextureSet texset(dev_, surfaces_.copier(), texture_cache_on_ ? &textures_ : nullptr, &surfaces_, as.id());
    texset.whole = scene_.on();
    if (std::string e = texset.Add(sh, VK_SHADER_STAGE_COMPUTE_BIT, c.regs, c.cbufs.data(), as, c.sampler_via_header ? 1 : 0, &c.textures); !e.empty())
        return "renderer: " + e;
    GlobalWindows gw(dev_, &view_);
    gw.set_program(program_);
    if (std::string e = gw.Add(sh, c.cbufs.data(), as); !e.empty()) return "renderer: " + e;
    TellUntraced(sh, c.program_address);
    ImageBlock images;
    images.binding = sh.iface.image_binding;
    if (!sh.images.empty()) {
        if (std::string e = ImageRecords(sh, c.regs, c.cbufs.data(), as, images.words, notices); !e.empty()) return "renderer: " + e;
        if (!sh.iface.direct_images) if (std::string e = gw.AddImages(sh, images.words, as); !e.empty()) return "renderer: " + e;
    }
    const std::vector<u32> guest_images = scene_.on() ? images.words : std::vector<u32>{}; // (as the game has them)
    Constants constants;
    auto cleanup = [&] {
        dev_.DestroyBuffer(constants.buffer);
        dev_.DestroyBuffer(images.buffer);
        gw.Destroy();
        texset.Destroy();
    };
    auto fail = [&](const std::string& e) { cleanup(); return "renderer: " + e; };
    std::vector<u32> slots;
    for (u32 i = 0; i < 8; ++i) if (sh.cbufs_used >> i & 1) slots.push_back(i);
    for (u32 k : slots) constants.Add(&c.cbufs[k], sh.cbuf_bytes[k]);
    reading_ = "constants";
    constants.short_buffers = caps.robust_buffers;
    constants.in_place = [&](u64 address, u64 size, VkBuffer& b, VkDeviceSize& at) { return ReadInPlace(as, address, size, b, at); };
    if (std::string e = constants.Read(dev_, as, notices); !e.empty()) return fail(e);
    reading_ = "textures";
    surfaces_.BeginOperation();
    written_mirrors_.clear();
    if ((sh.iface.direct_images && !sh.images.empty()) || sh.uses_global) {
        reading_ = "storage images";
        std::vector<ImageRecordsOf> direct;
        if (sh.iface.direct_images && !sh.images.empty()) direct.push_back({&sh, &images.words});
        if (std::string e = MirrorImages(direct, as, gw); !e.empty()) return fail(e);
        reading_ = "textures";
    }
    if (gw.in_place() && !gw.empty()) { // shaders reach guest memory directly, past the access hook
        if (std::string e = BeforeInPlace(gw, as); !e.empty()) return fail(e);
    }
    if (std::string e = gw.Create(as); !e.empty()) return fail(e);
    if (gw.in_place() && !view_.left_out.empty()) notices.push_back(view_.left_out);
    VkBuffer grid_buffer = VK_NULL_HANDLE;
    VkDeviceSize grid_offset = 0;
    if (c.indirect && (!ReadDirectly(as, c.indirect, c.indirect_packed ? c.indirect_packed : 12, grid_buffer, grid_offset) || (!c.indirect_packed && grid_offset % 4))) { cleanup(); return needed("it is not in one piece for the card"); }
    VkBuffer third_buffer = grid_buffer;
    VkDeviceSize third_offset = grid_offset + 6;
    if (c.indirect_third && !ReadDirectly(as, c.indirect_third, 2, third_buffer, third_offset)) { cleanup(); return needed("its third number is not where the card can read it"); }
    Device::Buffer grid_words; // three words, made of what is packed there
    if (c.indirect_packed) {
        if (!dev_.Transient(12, 16, grid_words, why)) return fail(why);
        const bool all = c.indirect_packed == 8 || c.indirect_third;
        const u32 words[3] = {0, 0, all ? 0 : c.grid[2]};
        std::memcpy(grid_words.map, words, sizeof words);
    }
    if (!sh.global_hints.empty()) FillHints(sh, gw, images.words);
    if (sh.uses_pool) if (std::string e = PreparePool(as, c.regs, c.sampler_via_header ? 1 : 0); !e.empty()) return fail(e);
    if (std::string e = texset.Create(as, samplers_); !e.empty()) return fail(e);
    notices.insert(notices.end(), texset.notices.begin(), texset.notices.end());
    VkDescriptorSet set;
    if (!dev_.AllocateSet(pipe.set_layout, set, why)) return fail(why);
    std::vector<VkDescriptorBufferInfo> infos(slots.size() + 1);
    std::vector<VkWriteDescriptorSet> writes;
    for (size_t k = 0; k < slots.size(); ++k) {
        infos[k] = constants.Info(k);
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
    std::vector<VkDescriptorImageInfo> image_infos;
    texset.AddWrites(set, image_infos, writes);
    if (sh.Records() && !images.Write(dev_, set, writes, why)) return fail(why);
    if (!writes.empty()) f.vkUpdateDescriptorSets(device, static_cast<u32>(writes.size()), writes.data(), 0, nullptr);
    std::string record_error;
    const bool ok = dev_.Record([&](VkCommandBuffer cmd) {
        if (std::string e = texset.RecordUpload(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT); !e.empty()) { record_error = e; return; }
        if (c.indirect_packed) {
            VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
            f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
            const VkBufferCopy to[2] = {{grid_offset, grid_words.offset, 6}, {third_offset, grid_words.offset + 8, 2}}; // 32 and 16 bits; 16 more
            f.vkCmdCopyBuffer(cmd, grid_buffer, grid_words.buffer, 1, &to[0]);
            if (c.indirect_packed == 8 || c.indirect_third) f.vkCmdCopyBuffer(cmd, third_buffer, grid_words.buffer, 1, &to[1]);
            mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
            f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        }
        f.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe.pipeline);
        f.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe.layout, 0, 1, &set, 0, nullptr);
        if (sh.uses_pool) { const VkDescriptorSet pool = pool_->set(); f.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe.layout, 1, 1, &pool, 0, nullptr); }
        dev_.Mark(cmd, {true, {c.program_address, 0}, {c.grid[0], c.grid[1], c.grid[2]}, c.shader->cache_key});
        if (!dev_.Told(c.program_address)) {
            char b[160];
            std::snprintf(b, sizeof b, "the first of %u x %u x %u groups of %u x %u x %u%s; %s", c.grid[0], c.grid[1], c.grid[2], sh.iface.compute_block[0], sh.iface.compute_block[1], sh.iface.compute_block[2], c.indirect ? ", by the card" : "", gw.writes() ? "writes to memory" : "writes images alone");
            dev_.Tell(c.program_address, b + texset.Describe().substr(0, 400));
        }
        for (const DispatchPart& d : parts) {
            if (c.indirect) f.vkCmdDispatchIndirect(cmd, c.indirect_packed ? grid_words.buffer : grid_buffer, c.indirect_packed ? grid_words.offset : grid_offset);
            else if (parts.size() == 1) f.vkCmdDispatch(cmd, d.count[0], d.count[1], d.count[2]);
            else f.vkCmdDispatchBase(cmd, d.base[0], d.base[1], d.base[2], d.count[0], d.count[1], d.count[2]);
        }
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        // the host, and the programs of later recorded work (which reach the same memory in place)
        mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    }, why);
    if (!ok) return fail(why);
    if (!record_error.empty()) return fail(record_error);
    WroteMirrors();
    AfterInPlace(gw, as);
    texset.Recorded();
    if (std::string e = gw.WriteBack(as); !e.empty()) return fail(e);
    if (scene_.on()) LogDispatch(c, guest_images, texset.Describe(), as);
    cleanup();
    view_.BeginOperation(); // (what it does not use any more goes)
    ++dispatches_;
    // A large launch goes on its way by itself: Windows takes the graphics card from a program whose one submission runs for 2 s
    u64 threads = 1;
    for (int k = 0; k < 3; ++k) threads *= u64{c.grid[k]} * sh.iface.compute_block[k];
    bool soon = false;
    if (const auto it = awaited_.find(c.program_address); it != awaited_.end()) {
        soon = ++it->second.launches < 8 || it->second.waits * 4 > it->second.launches;
        if (it->second.launches > 256) { it->second.launches /= 2; it->second.waits /= 2; }
    }
    if ((soon || threads >= u64{1} << 18) && dev_.busy() && !dev_.Kick(why)) return fail(why);
    return {};
}

} // namespace nexus::gpu::vk
