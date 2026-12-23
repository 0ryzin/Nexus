// SPDX-License-Identifier: GPL-3.0-or-later
// Smoothing and scaling of the finished picture (see picture_filter.h). The shaders are assembled here as SPIR-V words.
// Original NEXUS code.
#include "gpu/vk/picture_filter.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <numbers>

#include "gpu/vk/spv_asm.h"

namespace nexus::gpu::vk {

ScaleFilter FilterFor(u32 setting) {
    switch (setting) {
    case 0: case 1: case 2: case 3: case 4: case 7: return static_cast<ScaleFilter>(setting);
    default: return ScaleFilter::Lanczos;
    }
}

namespace {
constexpr u32 kMostTaps = 32;

double Sinc(double x) { return x == 0 ? 1 : std::sin(std::numbers::pi * x) / (std::numbers::pi * x); }
struct Kernel { double reach; double (*at)(double); };
Kernel KernelOf(ScaleFilter f) {
    switch (f) {
    case ScaleFilter::Nearest: return {0.5, [](double x) { return x >= -0.5 && x < 0.5 ? 1.0 : 0.0; }};
    case ScaleFilter::Bicubic: // Keys' cubic through the points (Catmull-Rom)
        return {2, [](double x) { x = std::fabs(x); return x < 1 ? 1.5 * x * x * x - 2.5 * x * x + 1 : x < 2 ? -0.5 * x * x * x + 2.5 * x * x - 4 * x + 2 : 0.0; }};
    case ScaleFilter::Gaussian: return {2, [](double x) { return std::fabs(x) < 2 ? std::exp(-2 * x * x) : 0.0; }};
    case ScaleFilter::Lanczos: return {3, [](double x) { return std::fabs(x) < 3 ? Sinc(x) * Sinc(x / 3) : 0.0; }};
    default: return {1, [](double x) { return std::max(0.0, 1 - std::fabs(x)); }}; // bilinear
    }
}
} // namespace

std::vector<float> ScaleWeights(ScaleFilter filter, u32 src, u32 dst, bool flip, u32& taps) {
    const double ratio = double(src) / dst, wide = std::max(ratio, 1.0); // (a smaller picture: the kernel covers what falls together)
    const Kernel k = KernelOf(filter);
    // Area: how much of the place's own square each texel covers
    const double reach = filter == ScaleFilter::Area ? ratio / 2 + 0.5 : k.reach * wide;
    taps = std::clamp(static_cast<u32>(std::ceil(2 * reach)) + 1, 1u, kMostTaps);
    std::vector<float> out(size_t{dst} * (taps + 1));
    std::vector<double> w(taps);
    for (u32 i = 0; i < dst; ++i) {
        const double centre = (i + 0.5) * ratio - 0.5;
        const i64 first = static_cast<i64>(std::ceil(centre - std::min(reach, taps / 2.0)));
        double sum = 0;
        for (u32 t = 0; t < taps; ++t) {
            const double x = double(first + t) - centre;
            w[t] = filter == ScaleFilter::Area ? std::max(0.0, std::min(x + 0.5, ratio / 2) - std::max(x - 0.5, -ratio / 2)) : k.at(x / wide);
            sum += w[t];
        }
        float* const o = &out[size_t{flip ? dst - 1 - i : i} * (taps + 1)];
        o[0] = static_cast<float>(first);
        for (u32 t = 0; t < taps; ++t) o[1 + t] = static_cast<float>(sum ? w[t] / sum : t == 0);
    }
    return out;
}

namespace {
// What both fragment programs have in common, and shorter names for the instructions.
struct Program {
    Spv s;
    u32 main, coord, res, tex, table, linear, pc, glsl;
    u32 v, b, i, f, i2, f2, v4, img;
    u32 fi; // pointer to a variable
    Program() {
        main = s.Id(); coord = s.Id(); res = s.Id(); tex = s.Id(); table = s.Id(); linear = s.Id(); pc = s.Id(); glsl = s.Id();
        Spv::Put(s.head, 17, {1});                                   // Shader
        Spv::Put(s.head, 11, {glsl, 0x4C534C47, 0x6474732E, 0x3035342E, 0}); // "GLSL.std.450"
        Spv::Put(s.head, 14, {0, 1});
        Spv::Put(s.head, 15, {4, main, kMainName[0], kMainName[1], coord, res});
        Spv::Put(s.head, 16, {main, 7});                             // OriginUpperLeft
        Spv::Put(s.deco, 71, {coord, 11, 15});                       // FragCoord
        Spv::Put(s.deco, 71, {res, 30, 0});
        for (auto [var, at] : {std::pair(tex, 0u), std::pair(table, 1u), std::pair(linear, 2u)}) { Spv::Put(s.deco, 71, {var, 34, 0}); Spv::Put(s.deco, 71, {var, 33, at}); }
        v = s.T(19, {}); b = s.T(20, {}); i = s.T(21, {32, 1}); f = s.T(22, {32});
        const u32 fn = s.T(33, {v}), i4 = s.T(23, {i, 4});
        i2 = s.T(23, {i, 2}); f2 = s.T(23, {f, 2}); v4 = s.T(23, {f, 4});
        img = s.T(25, {f, 1, 0, 0, 0, 1, 0});
        const u32 both = s.T(27, {img});
        const u32 floats = s.T(29, {f}), block = s.T(30, {floats}), push = s.T(30, {i4, i4});
        Spv::Put(s.deco, 71, {floats, 6, 4});                        // ArrayStride
        Spv::Put(s.deco, 71, {block, 3});                            // BufferBlock (SPIR-V 1.0's storage buffer)
        Spv::Put(s.deco, 72, {block, 0, 35, 0});
        Spv::Put(s.deco, 72, {block, 0, 24});                        // NonWritable
        Spv::Put(s.deco, 71, {push, 2});
        Spv::Put(s.deco, 72, {push, 0, 35, 0});
        Spv::Put(s.deco, 72, {push, 1, 35, 16});
        Spv::Put(s.types, 59, {s.T(32, {1, v4}), coord, 1});
        Spv::Put(s.types, 59, {s.T(32, {3, v4}), res, 3});
        Spv::Put(s.types, 59, {s.T(32, {0, img}), tex, 0});
        Spv::Put(s.types, 59, {s.T(32, {0, both}), linear, 0});
        Spv::Put(s.types, 59, {s.T(32, {2, block}), table, 2});
        Spv::Put(s.types, 59, {s.T(32, {9, push}), pc, 9});
        word = s.T(32, {2, f});
        push_word = s.T(32, {9, i});
        both_ = both;
        fi = s.T(32, {7, i});
        fv = s.T(32, {7, v4});
        c0 = s.Const(i, 0); c1 = s.Const(i, 1);
        Spv::Put(s.body, 54, {v, main, 0, fn});
        Spv::Put(s.body, 248, {s.Id()});
    }
    u32 word, push_word, both_, fv, c0, c1;
    u32 I(u32 n) { return s.Const(i, n); }
    u32 F(float x) { u32 w; std::memcpy(&w, &x, 4); return s.Const(f, w); }
    u32 Push(u32 n) { return s.Op(61, i, {s.Op(65, push_word, {pc, I(n / 4), I(n % 4)})}); }
    u32 Table(u32 at) { return s.Op(61, f, {s.Op(65, word, {table, c0, at})}); }
    u32 AddI(u32 x, u32 y) { return s.Op(128, i, {x, y}); }
    u32 MulI(u32 x, u32 y) { return s.Op(132, i, {x, y}); }
    u32 Add(u32 x, u32 y) { return s.Op(129, f, {x, y}); }
    u32 Sub(u32 x, u32 y) { return s.Op(131, f, {x, y}); }
    u32 Mul(u32 x, u32 y) { return s.Op(133, f, {x, y}); }
    u32 Div(u32 x, u32 y) { return s.Op(136, f, {x, y}); }
    u32 Fn(u32 op, u32 type, std::initializer_list<u32> a) { // of GLSL.std.450
        const u32 id = s.Id();
        s.body.push_back(static_cast<u32>(a.size() + 5) << 16 | 12);
        s.body.insert(s.body.end(), {type, id, glsl, op});
        s.body.insert(s.body.end(), a);
        return id;
    }
    u32 Min(u32 x, u32 y) { return Fn(37, f, {x, y}); }
    u32 Max(u32 x, u32 y) { return Fn(40, f, {x, y}); }
    u32 Part(u32 vec, u32 n) { return s.Op(81, f, {vec, n}); }
    std::vector<u32> End(u32 colour) { // opaque
        Spv::Put(s.body, 62, {res, s.Op(80, v4, {Part(colour, 0), Part(colour, 1), Part(colour, 2), F(1)})});
        Spv::Put(s.body, 253, {});
        Spv::Put(s.body, 56, {});
        return s.Done();
    }
};

// Push constants: taps across, taps down, where the rows' records begin, -, the last column, the last row.
std::vector<u32> ScaleProgram() {
    Program p;
    Spv& s = p.s;
    // (the variables stand at the start of the function's first block)
    const u32 x = s.Op(59, p.fi, {7}), y = s.Op(59, p.fi, {7}), sum = s.Op(59, p.fv, {7});
    const u32 zero = p.F(0);
    Spv::Put(s.body, 62, {sum, s.Op(80, p.v4, {zero, zero, zero, zero})});
    const u32 at = s.Op(61, p.v4, {p.coord});
    const u32 px = s.Op(110, p.i, {p.Part(at, 0)}), py = s.Op(110, p.i, {p.Part(at, 1)});
    const u32 taps_x = p.Push(0), taps_y = p.Push(1);
    const u32 col = p.MulI(px, p.AddI(taps_x, p.c1)), row = p.AddI(p.Push(2), p.MulI(py, p.AddI(taps_y, p.c1)));
    const u32 first_x = s.Op(110, p.i, {p.Table(col)}), first_y = s.Op(110, p.i, {p.Table(row)});
    const u32 last_x = p.Push(4), last_y = p.Push(5), im = s.Op(61, p.img, {p.tex});
    const auto loop = [&](u32 var, u32 count, const std::function<void(u32)>& body) {
        const u32 head = s.Id(), test = s.Id(), in = s.Id(), next = s.Id(), out = s.Id();
        Spv::Put(s.body, 62, {var, p.c0});
        Spv::Put(s.body, 249, {head});
        Spv::Put(s.body, 248, {head});
        Spv::Put(s.body, 246, {out, next, 0});
        Spv::Put(s.body, 249, {test});
        Spv::Put(s.body, 248, {test});
        const u32 n = s.Op(61, p.i, {var});
        Spv::Put(s.body, 250, {s.Op(177, p.b, {n, count}), in, out});
        Spv::Put(s.body, 248, {in});
        body(n);
        Spv::Put(s.body, 249, {next});
        Spv::Put(s.body, 248, {next});
        Spv::Put(s.body, 62, {var, p.AddI(s.Op(61, p.i, {var}), p.c1)});
        Spv::Put(s.body, 249, {head});
        Spv::Put(s.body, 248, {out});
    };
    const auto inside = [&](u32 n, u32 last) { return p.Fn(45, p.i, {n, p.c0, last}); }; // SClamp
    loop(y, taps_y, [&](u32 ty) {
        const u32 wy = p.Table(p.AddI(row, p.AddI(ty, p.c1))), sy = inside(p.AddI(first_y, ty), last_y);
        loop(x, taps_x, [&](u32 tx) {
            const u32 w = p.Mul(wy, p.Table(p.AddI(col, p.AddI(tx, p.c1)))), sx = inside(p.AddI(first_x, tx), last_x);
            const u32 texel = s.Op(95, p.v4, {im, s.Op(80, p.i2, {sx, sy}), 2, p.c0}); // fetched from level 0
            Spv::Put(s.body, 62, {sum, s.Op(129, p.v4, {s.Op(61, p.v4, {sum}), s.Op(142, p.v4, {texel, w})})});
        });
    });
    return p.End(s.Op(61, p.v4, {sum}));
}

// Edges are found by the brightness of the four diagonal neighbours and blurred along their direction, unless that takes the
// result outside the range of brightness around. (The idea is FXAA's, as Timothy Lottes described it; written anew.)
std::vector<u32> EdgeProgram() {
    Program p;
    Spv& s = p.s;
    const u32 both = s.Op(61, p.both_, {p.linear}), at = s.Op(61, p.v4, {p.coord});
    const u32 one = p.F(1), w = p.Div(one, s.Op(111, p.f, {p.AddI(p.Push(4), p.c1)})), h = p.Div(one, s.Op(111, p.f, {p.AddI(p.Push(5), p.c1)}));
    const u32 cx = p.Part(at, 0), cy = p.Part(at, 1), lod = p.F(0);
    const auto look = [&](u32 dx, u32 dy) { // that many texels from the pixel's centre
        const u32 u = p.Mul(p.Add(cx, dx), w), v = p.Mul(p.Add(cy, dy), h);
        return s.Op(88, p.v4, {both, s.Op(80, p.f2, {u, v}), 2, lod});
    };
    const u32 wr = p.F(0.299f), wg = p.F(0.587f), wb = p.F(0.114f);
    const auto luma = [&](u32 c) { return p.Add(p.Add(p.Mul(p.Part(c, 0), wr), p.Mul(p.Part(c, 1), wg)), p.Mul(p.Part(c, 2), wb)); };
    const u32 plus = p.F(1), minus = p.F(-1), none = p.F(0);
    const u32 nw = luma(look(minus, minus)), ne = luma(look(plus, minus)), sw = luma(look(minus, plus)), se = luma(look(plus, plus));
    const u32 here = look(none, none), m = luma(here);
    const u32 low = p.Min(m, p.Min(p.Min(nw, ne), p.Min(sw, se))), high = p.Max(m, p.Max(p.Max(nw, ne), p.Max(sw, se)));
    // the edge runs across the slope of the brightness
    const u32 dx = p.Sub(p.Add(sw, se), p.Add(nw, ne)), dy = p.Sub(p.Add(nw, sw), p.Add(ne, se));
    const u32 floor = p.Max(p.Mul(p.Add(p.Add(nw, ne), p.Add(sw, se)), p.F(1.0f / 32)), p.F(1.0f / 128));
    const u32 scale = p.Div(one, p.Add(p.Min(p.Fn(4, p.f, {dx}), p.Fn(4, p.f, {dy})), floor));
    const u32 lo8 = p.F(-8), hi8 = p.F(8);
    const u32 ex = p.Fn(43, p.f, {p.Mul(dx, scale), lo8, hi8}), ey = p.Fn(43, p.f, {p.Mul(dy, scale), lo8, hi8});
    const auto along = [&](float t) { const u32 k = p.F(t); return look(p.Mul(ex, k), p.Mul(ey, k)); };
    const u32 half = p.F(0.5f);
    const auto mean = [&](u32 a, u32 b) { return s.Op(142, p.v4, {s.Op(129, p.v4, {a, b}), half}); };
    const u32 inner = mean(along(-1.0f / 6), along(1.0f / 6)), outer = mean(inner, mean(along(-0.5f), along(0.5f)));
    const u32 l = luma(outer), outside = s.Op(166, p.b, {s.Op(184, p.b, {l, low}), s.Op(186, p.b, {l, high})});
    // flat places stay as they are
    const u32 flat = s.Op(184, p.b, {p.Sub(high, low), p.Max(p.F(1.0f / 24), p.Mul(high, p.F(0.125f)))});
    u32 out[3];
    for (u32 k = 0; k < 3; ++k) out[k] = s.Op(169, p.f, {flat, p.Part(here, k), s.Op(169, p.f, {outside, p.Part(inner, k), p.Part(outer, k)})});
    return p.End(s.Op(80, p.v4, {out[0], out[1], out[2], one}));
}

void Barrier(const Functions& f, VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst, VkPipelineStageFlags s0,
             VkPipelineStageFlags s1) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src;
    b.dstAccessMask = dst;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    f.vkCmdPipelineBarrier(cmd, s0, s1, 0, 0, nullptr, 0, nullptr, 1, &b);
}
} // namespace

PictureFilter::~PictureFilter() {
    const Functions& f = dev_.fn();
    const VkDevice d = dev_.device();
    std::string why;
    dev_.Flush(why);
    Destroy(smooth_);
    Destroy(out_);
    if (src_view_) f.vkDestroyImageView(d, src_view_, nullptr);
    if (weights_.buffer) dev_.DestroyBuffer(weights_);
    if (scale_) f.vkDestroyPipeline(d, scale_, nullptr);
    if (edges_) f.vkDestroyPipeline(d, edges_, nullptr);
    if (pass_) f.vkDestroyRenderPass(d, pass_, nullptr);
    if (layout_) f.vkDestroyPipelineLayout(d, layout_, nullptr);
    if (pool_) f.vkDestroyDescriptorPool(d, pool_, nullptr);
    if (set_layout_) f.vkDestroyDescriptorSetLayout(d, set_layout_, nullptr);
    if (sampler_) f.vkDestroySampler(d, sampler_, nullptr);
}

void PictureFilter::Destroy(Target& t) {
    const Functions& f = dev_.fn();
    if (t.frame) f.vkDestroyFramebuffer(dev_.device(), t.frame, nullptr);
    if (t.view) f.vkDestroyImageView(dev_.device(), t.view, nullptr);
    if (t.image) f.vkDestroyImage(dev_.device(), t.image, nullptr);
    if (t.memory) f.vkFreeMemory(dev_.device(), t.memory, nullptr);
    t = {};
}

std::string PictureFilter::Setup() {
    if (edges_) return {};
    const Functions& f = dev_.fn();
    const VkDevice d = dev_.device();
    const auto bad = [](const char* what, VkResult r) { return std::string(what) + ": " + ResultName(r); };
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (VkResult r = sampler_ ? VK_SUCCESS : f.vkCreateSampler(d, &si, nullptr, &sampler_); r) return bad("vkCreateSampler", r);
    const VkDescriptorSetLayoutBinding b[3] = {{0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                               {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                               {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}};
    VkDescriptorSetLayoutCreateInfo sl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    sl.bindingCount = 3;
    sl.pBindings = b;
    if (VkResult r = set_layout_ ? VK_SUCCESS : f.vkCreateDescriptorSetLayout(d, &sl, nullptr, &set_layout_); r) return bad("vkCreateDescriptorSetLayout", r);
    const VkPushConstantRange pr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &set_layout_;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &pr;
    if (VkResult r = layout_ ? VK_SUCCESS : f.vkCreatePipelineLayout(d, &pl, nullptr, &layout_); r) return bad("vkCreatePipelineLayout", r);
    const VkDescriptorPoolSize ps[3] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 2}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2}};
    VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.maxSets = 2;
    pi.poolSizeCount = 3;
    pi.pPoolSizes = ps;
    if (VkResult r = pool_ ? VK_SUCCESS : f.vkCreateDescriptorPool(d, &pi, nullptr, &pool_); r) return bad("vkCreateDescriptorPool", r);
    const VkDescriptorSetLayout two[2] = {set_layout_, set_layout_};
    VkDescriptorSetAllocateInfo sa{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    sa.descriptorPool = pool_;
    sa.descriptorSetCount = 2;
    sa.pSetLayouts = two;
    if (VkResult r = sets_[0] ? VK_SUCCESS : f.vkAllocateDescriptorSets(d, &sa, sets_); r) return bad("vkAllocateDescriptorSets", r);
    const VkAttachmentDescription a{0, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_STORE,
                                    VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    const VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    VkRenderPassCreateInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rp.attachmentCount = 1;
    rp.pAttachments = &a;
    rp.subpassCount = 1;
    rp.pSubpasses = &sub;
    if (VkResult r = pass_ ? VK_SUCCESS : f.vkCreateRenderPass(d, &rp, nullptr, &pass_); r) return bad("vkCreateRenderPass", r);
    if (!scale_) if (std::string e = MakePipeline(ScaleProgram(), scale_); !e.empty()) return e;
    return MakePipeline(EdgeProgram(), edges_);
}

std::string PictureFilter::MakePipeline(const std::vector<u32>& fragment, VkPipeline& out) {
    const Functions& f = dev_.fn();
    const VkDevice d = dev_.device();
    const std::vector<u32> vertex = FullTargetVertexShader();
    VkShaderModule mod[2] = {};
    VkPipelineShaderStageCreateInfo st[2] = {};
    VkResult r = VK_SUCCESS;
    for (int k = 0; k < 2 && !r; ++k) {
        const std::vector<u32>& code = k ? fragment : vertex;
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = code.size() * 4;
        mi.pCode = code.data();
        r = f.vkCreateShaderModule(d, &mi, nullptr, &mod[k]);
        st[k] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        st[k].stage = k ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
        st[k].module = mod[k];
        st[k].pName = "main";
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
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState ba{};
        ba.colorWriteMask = 0xF;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = 1;
        cb.pAttachments = &ba;
        const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dy.dynamicStateCount = 2;
        dy.pDynamicStates = dyn;
        VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gi.stageCount = 2;
        gi.pStages = st;
        gi.pVertexInputState = &vi;
        gi.pInputAssemblyState = &ia;
        gi.pViewportState = &vs;
        gi.pRasterizationState = &rs;
        gi.pMultisampleState = &ms;
        gi.pColorBlendState = &cb;
        gi.pDynamicState = &dy;
        gi.layout = layout_;
        gi.renderPass = pass_;
        r = f.vkCreateGraphicsPipelines(d, dev_.pipeline_cache(), 1, &gi, nullptr, &out);
    }
    for (VkShaderModule m : mod) if (m) f.vkDestroyShaderModule(d, m, nullptr);
    return r ? std::string("the picture filter's pipeline: ") + ResultName(r) : std::string();
}

std::string PictureFilter::Make(Target& t, u32 w, u32 h) {
    if (t.image && t.w == w && t.h == h) return {};
    std::string why;
    dev_.Flush(why);
    Destroy(t);
    const Functions& f = dev_.fn();
    const VkDevice d = dev_.device();
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_R8G8B8A8_UNORM;
    ii.extent = {w, h, 1};
    ii.mipLevels = ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkResult r = f.vkCreateImage(d, &ii, nullptr, &t.image);
    if (!r) {
        VkMemoryRequirements req;
        f.vkGetImageMemoryRequirements(d, t.image, &req);
        u32 type = dev_.MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (type == ~0u) type = dev_.MemoryType(req.memoryTypeBits, 0);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = type;
        r = f.vkAllocateMemory(d, &ai, nullptr, &t.memory);
        if (!r) r = f.vkBindImageMemory(d, t.image, t.memory, 0);
    }
    if (!r) {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = t.image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = ii.format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        r = f.vkCreateImageView(d, &vi, nullptr, &t.view);
    }
    if (!r) {
        VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fi.renderPass = pass_;
        fi.attachmentCount = 1;
        fi.pAttachments = &t.view;
        fi.width = w;
        fi.height = h;
        fi.layers = 1;
        r = f.vkCreateFramebuffer(d, &fi, nullptr, &t.frame);
    }
    if (r) { Destroy(t); return std::string("the picture filter's image: ") + ResultName(r); }
    t.w = w;
    t.h = h;
    return {};
}

std::string PictureFilter::Bind(VkDescriptorSet set, VkImageView view) {
    const VkDescriptorImageInfo im{sampler_, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorBufferInfo bi{weights_.buffer, weights_.offset, VK_WHOLE_SIZE};
    VkWriteDescriptorSet w[3] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
    for (u32 k = 0; k < 3; ++k) {
        w[k].dstSet = set;
        w[k].dstBinding = k;
        w[k].descriptorCount = 1;
        w[k].descriptorType = k == 0 ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : k == 1 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w[k].pImageInfo = &im;
        w[k].pBufferInfo = &bi;
    }
    dev_.fn().vkUpdateDescriptorSets(dev_.device(), 3, w, 0, nullptr);
    return {};
}

std::string PictureFilter::Prepare(const Request& r) {
    if (std::string e = Setup(); !e.empty()) return e;
    const bool same = src_view_ && r.src == now_.src && r.format == now_.format && r.width == now_.width && r.height == now_.height && r.out_width == now_.out_width &&
                      r.out_height == now_.out_height && r.filter == now_.filter && r.smooth_edges == now_.smooth_edges && r.flip_x == now_.flip_x && r.flip_y == now_.flip_y;
    if (same) return {};
    std::string why;
    if (!dev_.Flush(why)) return why; // the sets are written anew
    const Functions& f = dev_.fn();
    if (src_view_) f.vkDestroyImageView(dev_.device(), src_view_, nullptr);
    src_view_ = VK_NULL_HANDLE;
    std::vector<float> across = ScaleWeights(r.filter, r.width, r.out_width, r.flip_x, taps_x_), down = ScaleWeights(r.filter, r.height, r.out_height, r.flip_y, taps_y_);
    across.insert(across.end(), down.begin(), down.end());
    if (across.size() * 4 > weights_.size) {
        if (weights_.buffer) dev_.DestroyBuffer(weights_);
        weights_ = {};
        if (!dev_.CreateBuffer(across.size() * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, weights_, why)) return why;
    }
    std::memcpy(weights_.map, across.data(), across.size() * 4);
    if (r.smooth_edges) if (std::string e = Make(smooth_, r.width, r.height); !e.empty()) return e;
    if (std::string e = Make(out_, r.out_width, r.out_height); !e.empty()) return e;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = r.src;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = r.format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (VkResult e = f.vkCreateImageView(dev_.device(), &vi, nullptr, &src_view_); e) return std::string("vkCreateImageView (picture): ") + ResultName(e);
    if (r.smooth_edges) Bind(sets_[0], src_view_);
    Bind(sets_[1], r.smooth_edges ? smooth_.view : src_view_);
    now_ = r;
    return {};
}

void PictureFilter::Draw(VkCommandBuffer cmd, const Target& to, VkPipeline pipe, VkDescriptorSet set, const i32 (&push)[8]) {
    const Functions& f = dev_.fn();
    Barrier(f, cmd, to.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    VkRenderPassBeginInfo rb{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rb.renderPass = pass_;
    rb.framebuffer = to.frame;
    rb.renderArea = {{0, 0}, {to.w, to.h}};
    f.vkCmdBeginRenderPass(cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
    const VkViewport vp{0, 0, static_cast<float>(to.w), static_cast<float>(to.h), 0, 1};
    f.vkCmdSetViewport(cmd, 0, 1, &vp);
    f.vkCmdSetScissor(cmd, 0, 1, &rb.renderArea);
    f.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    f.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &set, 0, nullptr);
    f.vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof push, push);
    f.vkCmdDraw(cmd, 3, 1, 0, 0);
    f.vkCmdEndRenderPass(cmd);
}

void PictureFilter::Record(VkCommandBuffer cmd) {
    const Functions& f = dev_.fn();
    const Request& r = now_;
    const i32 push[8] = {static_cast<i32>(taps_x_), static_cast<i32>(taps_y_), static_cast<i32>(r.out_width * (taps_x_ + 1)), 0, static_cast<i32>(r.width) - 1, static_cast<i32>(r.height) - 1, 0, 0};
    Barrier(f, cmd, r.src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    if (r.smooth_edges) {
        Draw(cmd, smooth_, edges_, sets_[0], push);
        Barrier(f, cmd, smooth_.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    }
    Draw(cmd, out_, scale_, sets_[1], push);
    Barrier(f, cmd, out_.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    Barrier(f, cmd, r.src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, 0, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
}

} // namespace nexus::gpu::vk
