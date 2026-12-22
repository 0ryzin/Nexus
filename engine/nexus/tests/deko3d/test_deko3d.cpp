// SPDX-License-Identifier: GPL-3.0-or-later
// deko3d, the homebrew GPU driver for the Switch, driving NEXUS's GPU: deko3d's own source is built
// for this host (build_host.sh) and its driver calls go to NEXUS's GPU model (host_nv.cpp), so the
// command streams are the ones a real application's driver makes. Every image is read back through
// deko3d's own copy to a buffer. Shaders are assembled here (shader_programs.h) in deko3d's file
// format. Exits 77 where there is no Vulkan device. Original NEXUS code.
#include <deko3d.h>

#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "gpu/vk/renderer.h"
#include "host_nv.h"
#include "shader_programs.h"

using nexus::u32;
using nexus::u64;
using nexus::u8;

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } while (0)

namespace {

DkDevice dev;
DkQueue queue;
DkMemBlock cmd_mem, image_mem, code_mem, data_mem;
DkCmdBuf cmd;
const char* doing = "";
u32 image_top, code_top, data_top;

DkMemBlock Block(u32 size, u32 flags) {
    DkMemBlockMaker m;
    dkMemBlockMakerDefaults(&m, dev, (size + 0xFFF) & ~0xFFFu);
    m.flags = flags;
    return dkMemBlockCreate(&m);
}

DkImage Image(DkImageType type, DkImageFormat format, u32 w, u32 h, u32 layers = 1, u32 extra = 0, DkMsMode ms = DkMsMode_1x) {
    DkImageLayoutMaker lm;
    dkImageLayoutMakerDefaults(&lm, dev);
    lm.type = type;
    lm.format = format;
    lm.flags = DkImageFlags_UsageRender | (type == DkImageType_3D ? 0u : u32{DkImageFlags_Usage2DEngine}) | extra;
    lm.msMode = ms;
    lm.dimensions[0] = w;
    lm.dimensions[1] = h;
    lm.dimensions[2] = layers;
    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &lm);
    const u32 align = dkImageLayoutGetAlignment(&layout);
    image_top = (image_top + align - 1) & ~(align - 1);
    DkImage img;
    dkImageInitialize(&img, &layout, image_mem, image_top);
    image_top += static_cast<u32>(dkImageLayoutGetSize(&layout));
    return img;
}

// Records commands, submits them and waits.
void Do(const char* what, const std::function<void()>& record) {
    doing = what;
    dkCmdBufClear(cmd);
    dkCmdBufAddMemory(cmd, cmd_mem, 0, dkMemBlockGetSize(cmd_mem));
    record();
    dkQueueSubmitCommands(queue, dkCmdBufFinishList(cmd));
    dkQueueWaitIdle(queue);
}

// One layer of an image, tightly packed.
std::vector<u8> ReadBack(const char* what, DkImage& img, u32 w, u32 h, u32 bpp, u32 layer = 0) {
    std::vector<u8> out(size_t{w} * h * bpp);
    data_top = (data_top + 0xFF) & ~0xFFu;
    const u32 at = data_top;
    Do(what, [&] {
        DkImageView v;
        dkImageViewDefaults(&v, &img);
        const DkImageRect r{0, 0, layer, w, h, 1};
        const DkCopyBuf b{dkMemBlockGetGpuAddr(data_mem) + at, 0, 0};
        dkCmdBufCopyImageToBuffer(cmd, &v, &r, &b, 0);
    });
    std::memcpy(out.data(), static_cast<u8*>(dkMemBlockGetCpuAddr(data_mem)) + at, out.size());
    return out;
}
u32 Px(const std::vector<u8>& p, u32 w, u32 x, u32 y) { u32 v; std::memcpy(&v, &p[(size_t{y} * w + x) * 4], 4); return v; }

// A program in deko3d's file format (dksh.h): a control section with one program, then its code.
DkShader Shader(const std::vector<unsigned char>& program, u32 type) {
    struct { u32 magic, header, control, code, programs, count; } h{0x48534B44, 24, 256, 0, 24, 1};
    u32 p[16] = {};
    p[0] = type;
    p[2] = 16; // registers
    h.code = static_cast<u32>((program.size() + 0xFF) & ~size_t{0xFF});
    code_top = (code_top + 0xFF) & ~0xFFu;
    u8* at = static_cast<u8*>(dkMemBlockGetCpuAddr(code_mem)) + code_top;
    std::memcpy(at, &h, sizeof h);
    std::memcpy(at + 24, p, sizeof p);
    std::memcpy(at + 256, program.data(), program.size());
    DkShaderMaker m;
    dkShaderMakerDefaults(&m, code_mem, code_top);
    DkShader s;
    dkShaderInitialize(&s, &m);
    code_top += 256 + h.code;
    return s;
}

void Bind(DkImage& color, u32 w, u32 h, DkImage* depth = nullptr) {
    DkImageView cv, dv;
    dkImageViewDefaults(&cv, &color);
    if (depth) dkImageViewDefaults(&dv, depth);
    dkCmdBufBindRenderTarget(cmd, &cv, depth ? &dv : nullptr);
    const DkViewport vp{0, 0, float(w), float(h), 0, 1};
    const DkScissor sc{0, 0, w, h};
    dkCmdBufSetViewports(cmd, 0, &vp, 1);
    dkCmdBufSetScissors(cmd, 0, &sc, 1);
}

constexpr u32 kW = 64, kH = 48;


// ---- programs --------------------------------------------------------------------------------
using shader_programs::Ald;
using shader_programs::Ast;
using shader_programs::Header;
using shader_programs::Ipa;

// position = attribute 0; output 0 = attribute 1; the layer (0x64) or viewport index (0x68) = the instance.
std::vector<unsigned char> VertexSelect(u32 what) {
    Header h;
    h.Set(0, 5, 1); h.Set(5, 5, 3); h.Set(10, 4, 1);
    h.Set(192, 4, 0xF); h.Set(196, 4, 0xF); h.Set(432, 4, 0xF); h.Set(428, 4, 0xF);
    shader_asm::Asm a;
    a.Emit(Ald(0, 0x80, 4));
    a.Emit(Ald(4, 0x90, 4));
    a.Emit(Ald(8, 0x2F8, 1));
    a.Emit(Ast(0, 0x70, 4));
    a.Emit(Ast(4, 0x80, 4));
    a.Emit(Ast(8, what, 1));
    a.Exit();
    return shader_programs::Bytes(h, a);
}
// colour 0 = output 0 of the vertex program, all four components (screen linear).
std::vector<unsigned char> PixelColour() {
    Header h;
    h.Set(0, 5, 2); h.Set(5, 5, 3); h.Set(10, 4, 5);
    for (u32 c = 0; c < 4; ++c) h.Set(192 + 2 * c, 2, 3);
    h.Set(576, 4, 0xF);
    shader_asm::Asm a;
    for (u32 c = 0; c < 4; ++c) a.Emit(Ipa(c, 0x80 + 4 * c, 0));
    a.Exit();
    return shader_programs::Bytes(h, a);
}
// colour 0 = (point coordinate, 0, 1).
std::vector<unsigned char> PixelPointCoord() {
    Header h;
    h.Set(0, 5, 2); h.Set(5, 5, 3); h.Set(10, 4, 5);
    h.Set(576, 4, 0xF);
    shader_asm::Asm a;
    a.Emit(Ipa(0, 0x2E0, 0));
    a.Emit(Ipa(1, 0x2E4, 0));
    a.Mov32i(2, 0);
    a.Mov32i(3, 0x3F800000);
    a.Exit();
    return shader_programs::Bytes(h, a);
}

struct Vtx { float pos[4], colour[4]; };
u32 PutVertices(const std::vector<Vtx>& v) {
    data_top = (data_top + 0xFF) & ~0xFFu;
    const u32 at = data_top;
    std::memcpy(static_cast<u8*>(dkMemBlockGetCpuAddr(data_mem)) + at, v.data(), v.size() * sizeof(Vtx));
    data_top += static_cast<u32>(v.size() * sizeof(Vtx));
    return at;
}
// A triangle over the whole target.
std::vector<Vtx> Full(float r, float g, float b, float a, float z = 0.5f) {
    return {{{-1, -1, z, 1}, {r, g, b, a}}, {{3, -1, z, 1}, {r, g, b, a}}, {{-1, 3, z, 1}, {r, g, b, a}}};
}
void State(const DkShader& vs, const DkShader& ps, u32 vertices, u32 bytes) {
    DkShader const* list[2] = {&vs, &ps};
    dkCmdBufBindShaders(cmd, DkStageFlag_GraphicsMask, list, 2);
    DkRasterizerState rs;
    dkRasterizerStateDefaults(&rs);
    rs.cullMode = DkFace_None;
    DkColorState cs;
    dkColorStateDefaults(&cs);
    DkColorWriteState ws;
    dkColorWriteStateDefaults(&ws);
    DkDepthStencilState ds;
    dkDepthStencilStateDefaults(&ds);
    ds.depthTestEnable = ds.depthWriteEnable = 0;
    dkCmdBufBindRasterizerState(cmd, &rs);
    dkCmdBufBindColorState(cmd, &cs);
    dkCmdBufBindColorWriteState(cmd, &ws);
    dkCmdBufBindDepthStencilState(cmd, &ds);
    const DkVtxAttribState at[2] = {{0, 0, 0, DkVtxAttribSize_4x32, DkVtxAttribType_Float, 0}, {0, 0, 16, DkVtxAttribSize_4x32, DkVtxAttribType_Float, 0}};
    const DkVtxBufferState vb{sizeof(Vtx), 0};
    dkCmdBufBindVtxAttribState(cmd, at, 2);
    dkCmdBufBindVtxBufferState(cmd, &vb, 1);
    dkCmdBufBindVtxBuffer(cmd, 0, dkMemBlockGetGpuAddr(data_mem) + vertices, bytes);
}

// ---- tests -----------------------------------------------------------------------------------
void Clears() {
    DkImage c = Image(DkImageType_2D, DkImageFormat_RGBA8_Unorm, kW, kH);
    Do("a clear", [&] {
        Bind(c, kW, kH);
        dkCmdBufClearColorFloat(cmd, 0, DkColorMask_RGBA, 1.0f, 0.0f, 0.2f, 1.0f);
        const DkScissor sc{8, 4, 16, 8};
        dkCmdBufSetScissors(cmd, 0, &sc, 1);
        dkCmdBufClearColorFloat(cmd, 0, DkColorMask_G | DkColorMask_A, 0.5f, 1.0f, 0.6f, 0.0f); // two components, in the scissor
    });
    auto p = ReadBack("clear read back", c, kW, kH, 4);
    CHECK(Px(p, kW, 0, 0) == 0xFF3300FF && Px(p, kW, 63, 47) == 0xFF3300FF, "clear: %08X", Px(p, kW, 0, 0));
    CHECK(Px(p, kW, 8, 4) == 0x0033FFFF && Px(p, kW, 23, 11) == 0x0033FFFF, "clear of two components: %08X", Px(p, kW, 8, 4));
    CHECK(Px(p, kW, 7, 4) == 0xFF3300FF && Px(p, kW, 24, 11) == 0xFF3300FF && Px(p, kW, 8, 12) == 0xFF3300FF, "clear of two components stays in the scissor");

    // integer targets: the value's words are integers
    DkImage u = Image(DkImageType_2D, DkImageFormat_RGBA32_Uint, kW, kH), i = Image(DkImageType_2D, DkImageFormat_RG16_Sint, kW, kH);
    Do("integer clears", [&] {
        Bind(u, kW, kH);
        dkCmdBufClearColorUint(cmd, 0, DkColorMask_RGBA, 1, 0xFFFFFFFF, 0x80000000, 7);
        dkCmdBufClearColorUint(cmd, 0, DkColorMask_B, 9, 9, 0x12345678, 9);
        Bind(i, kW, kH);
        dkCmdBufClearColorSint(cmd, 0, DkColorMask_RGBA, -5, 1234, 0, 0);
    });
    auto pu = ReadBack("uint read back", u, kW, kH, 16);
    u32 w[4];
    std::memcpy(w, &pu[(10 * kW + 10) * 16], 16);
    CHECK(w[0] == 1 && w[1] == 0xFFFFFFFF && w[2] == 0x12345678 && w[3] == 7, "uint clear: %X %X %X %X", w[0], w[1], w[2], w[3]);
    auto pi = ReadBack("sint read back", i, kW, kH, 4);
    CHECK(Px(pi, kW, 5, 5) == ((1234u << 16) | 0xFFFBu), "sint clear: %08X", Px(pi, kW, 5, 5));

    // stencil: all bits, then some of them; the depth is kept
    DkImage z = Image(DkImageType_2D, DkImageFormat_Z24S8, kW, kH);
    Do("depth and stencil clears", [&] {
        Bind(c, kW, kH, &z);
        dkCmdBufClearDepthStencil(cmd, true, 1.0f, 0xFF, 0xA5);
        dkCmdBufClearDepthStencil(cmd, false, 0.0f, 0x0F, 0x3C);
    });
    auto pz = ReadBack("depth read back", z, kW, kH, 4);
    CHECK(Px(pz, kW, 3, 3) == 0xFFFFFFAC, "stencil clear through a mask: %08X (expected stencil AC in the low byte, depth FFFFFF)", Px(pz, kW, 3, 3));
}

void LayeredClears() {
    DkImage c = Image(DkImageType_2DArray, DkImageFormat_RGBA8_Unorm, kW, kH, 3), v = Image(DkImageType_3D, DkImageFormat_RGBA8_Unorm, kW, kH, 5);
    DkImageView all, one, vol;
    dkImageViewDefaults(&all, &c);
    one = all;
    one.layerOffset = 1;
    one.layerCount = 1;
    dkImageViewDefaults(&vol, &v);
    Do("clears of layers", [&] {
        dkCmdBufBindRenderTarget(cmd, &all, nullptr);
        const DkScissor sc{0, 0, kW, kH};
        dkCmdBufSetScissors(cmd, 0, &sc, 1);
        dkCmdBufClearColorFloat(cmd, 0, DkColorMask_RGBA, 1, 0, 0, 1); // deko3d clears every layer of the view
        dkCmdBufBindRenderTarget(cmd, &one, nullptr);
        dkCmdBufClearColorFloat(cmd, 0, DkColorMask_RGBA, 0, 1, 0, 1);
        dkCmdBufBindRenderTarget(cmd, &vol, nullptr);
        dkCmdBufClearColorFloat(cmd, 0, DkColorMask_RGBA, 0, 0, 1, 1);
    });
    for (u32 l = 0; l < 3; ++l) {
        auto p = ReadBack("layer read back", c, kW, kH, 4, l);
        const u32 want = l == 1 ? 0xFF00FF00 : 0xFF0000FF;
        CHECK(Px(p, kW, 0, 0) == want && Px(p, kW, kW - 1, kH - 1) == want, "layer %u: %08X", l, Px(p, kW, 0, 0));
    }
    for (u32 l = 0; l < 5; ++l) {
        auto p = ReadBack("slice read back", v, kW, kH, 4, l);
        CHECK(Px(p, kW, 0, 0) == 0xFFFF0000 && Px(p, kW, kW - 1, kH - 1) == 0xFFFF0000, "slice %u: %08X", l, Px(p, kW, 0, 0));
    }
}

void Draws(const DkShader& vs, const DkShader& ps) {
    DkImage c = Image(DkImageType_2D, DkImageFormat_RGBA8_Unorm, kW, kH);
    const std::vector<Vtx> tri = {{{-1, 1, 0.5f, 1}, {1, 0, 0, 1}}, {{1, 1, 0.5f, 1}, {1, 0, 0, 1}}, {{-1, -1, 0.5f, 1}, {1, 0, 0, 1}}};
    const u32 at = PutVertices(tri);
    Do("a triangle", [&] {
        Bind(c, kW, kH);
        dkCmdBufClearColorFloat(cmd, 0, DkColorMask_RGBA, 0, 0, 0, 1);
        State(vs, ps, at, sizeof(Vtx) * 3);
        dkCmdBufDraw(cmd, DkPrimitive_Triangles, 3, 1, 0, 0);
    });
    auto p = ReadBack("triangle read back", c, kW, kH, 4);
    // deko3d's clip space has y up: the triangle covers the top left half
    CHECK(Px(p, kW, 0, 0) == 0xFF0000FF && Px(p, kW, 60, 0) == 0xFF0000FF && Px(p, kW, 0, 44) == 0xFF0000FF, "triangle inside: %08X", Px(p, kW, 0, 0));
    CHECK(Px(p, kW, 63, 47) == 0xFF000000 && Px(p, kW, 40, 30) == 0xFF000000, "triangle outside: %08X", Px(p, kW, 63, 47));
}

void Layered(const DkShader& vs_layer, const DkShader& vs_viewport, const DkShader& ps) {
    DkImage c = Image(DkImageType_2DArray, DkImageFormat_RGBA8_Unorm, kW, kH, 4), z = Image(DkImageType_2DArray, DkImageFormat_ZF32, kW, kH, 4);
    DkImageView cv, dv;
    dkImageViewDefaults(&cv, &c);
    dkImageViewDefaults(&dv, &z);
    const u32 at = PutVertices(Full(0, 1, 1, 1));
    Do("a layered draw", [&] {
        dkCmdBufBindRenderTarget(cmd, &cv, &dv);
        const DkViewport vp{0, 0, kW, kH, 0, 1};
        const DkScissor sc{0, 0, kW, kH};
        dkCmdBufSetViewports(cmd, 0, &vp, 1);
        dkCmdBufSetScissors(cmd, 0, &sc, 1);
        dkCmdBufClearColorFloat(cmd, 0, DkColorMask_RGBA, 0.2f, 0, 0, 1);
        dkCmdBufClearDepthStencil(cmd, true, 1.0f, 0, 0);
        State(vs_layer, ps, at, sizeof(Vtx) * 3);
        DkDepthStencilState ds;
        dkDepthStencilStateDefaults(&ds);
        dkCmdBufBindDepthStencilState(cmd, &ds);
        dkCmdBufDraw(cmd, DkPrimitive_Triangles, 3, 2, 0, 1); // instances 1 and 2: gl_InstanceIndex still starts at 0
    });
    for (u32 l = 0; l < 4; ++l) {
        auto p = ReadBack("layer read back", c, kW, kH, 4, l);
        auto d = ReadBack("depth layer read back", z, kW, kH, 4, l);
        const u32 want = l < 2 ? 0xFFFFFF00 : 0xFF000033, wantz = std::bit_cast<u32>(l < 2 ? 0.5f : 1.0f);
        CHECK(Px(p, kW, 9, 9) == want && Px(p, kW, 63, 0) == want, "layered draw, layer %u: %08X", l, Px(p, kW, 9, 9));
        CHECK(Px(d, kW, 9, 9) == wantz, "layered draw, depth layer %u: %08X", l, Px(d, kW, 9, 9));
    }
    DkImage two = Image(DkImageType_2D, DkImageFormat_RGBA8_Unorm, kW, kH);
    Do("a draw to two viewports", [&] {
        Bind(two, kW, kH);
        dkCmdBufClearColorFloat(cmd, 0, DkColorMask_RGBA, 0, 0, 0, 1);
        const DkViewport vp[3] = {{0, 0, 16, 16, 0, 1}, {32, 8, 16, 16, 0, 1}, {0, 32, 8, 8, 0, 1}};
        const DkScissor sc[3] = {{0, 0, 16, 16}, {32, 8, 8, 16}, {0, 32, 8, 8}};
        dkCmdBufSetViewports(cmd, 0, vp, 3);
        dkCmdBufSetScissors(cmd, 0, sc, 3);
        State(vs_viewport, ps, at, sizeof(Vtx) * 3);
        dkCmdBufDraw(cmd, DkPrimitive_Triangles, 3, 2, 0, 0);
    });
    auto p = ReadBack("viewports read back", two, kW, kH, 4);
    CHECK(Px(p, kW, 15, 15) == 0xFFFFFF00 && Px(p, kW, 16, 15) == 0xFF000000, "viewport 0");
    CHECK(Px(p, kW, 32, 8) == 0xFFFFFF00 && Px(p, kW, 39, 23) == 0xFFFFFF00 && Px(p, kW, 40, 8) == 0xFF000000, "viewport 1 with its scissor: %08X %08X %08X", Px(p, kW, 32, 8), Px(p, kW, 39, 23), Px(p, kW, 40, 8));
    CHECK(Px(p, kW, 2, 34) == 0xFF000000, "viewport 2 is not drawn to");
}

void Points(const DkShader& vs, const DkShader& ps) {
    DkImage c = Image(DkImageType_2D, DkImageFormat_RGBA8_Unorm, kW, kH);
    const u32 at = PutVertices({{{0, 0, 0.5f, 1}, {1, 1, 1, 1}}}); // the target's centre: (32, 24)
    Do("a point", [&] {
        Bind(c, kW, kH);
        dkCmdBufClearColorFloat(cmd, 0, DkColorMask_RGBA, 0, 0, 0, 1);
        State(vs, ps, at, sizeof(Vtx));
        dkCmdBufSetPointSize(cmd, 16.0f);
        dkCmdBufDraw(cmd, DkPrimitive_Points, 1, 1, 0, 0);
    });
    auto p = ReadBack("point read back", c, kW, kH, 4);
    // 16 pixels from (24, 16); the coordinate at pixel k's centre is (k + 0.5) / 16. deko3d leaves the
    // origin at the bottom (ORIGIN 0), so t falls from top to bottom.
    const u32 a = Px(p, kW, 24, 16), b = Px(p, kW, 39, 31);
    CHECK(Px(p, kW, 23, 16) == 0xFF000000 && Px(p, kW, 40, 31) == 0xFF000000 && Px(p, kW, 30, 15) == 0xFF000000, "the point's edges");
    CHECK((a & 0xFF) == 8 && (a >> 8 & 0xFF) == 247, "point coordinate, top left: %08X", a);
    CHECK((b & 0xFF) == 247 && (b >> 8 & 0xFF) == 8, "point coordinate, bottom right: %08X", b);
}

// Counters, reports and variables: an 8 x 8 scissored triangle (64 samples), then a full one after a clear.
void Reports(const DkShader& vs, const DkShader& ps) {
    DkImage c = Image(DkImageType_2D, DkImageFormat_RGBA8_Unorm, kW, kH);
    data_top = (data_top + 0xFF) & ~0xFFu;
    const u32 at = data_top;
    data_top += 0x200;
    const DkGpuAddr gpu = dkMemBlockGetGpuAddr(data_mem) + at;
    auto* r = reinterpret_cast<u64*>(static_cast<u8*>(dkMemBlockGetCpuAddr(data_mem)) + at);
    std::memset(r, 0xEE, 0x200);
    DkVariable var;
    DkMemBlock var_mem = Block(0x1000, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuUncached);
    dkVariableInitialize(&var, var_mem, 0);
    dkVariableSignal(&var, DkVarOp_Set, 40);
    const u32 v = PutVertices(Full(1, 0, 0, 1));
    Do("counters", [&] {
        Bind(c, kW, kH);
        State(vs, ps, v, 3 * sizeof(Vtx));
        const DkCounter kinds[] = {DkCounter_SamplesPassed, DkCounter_InputVertices, DkCounter_InputPrimitives, DkCounter_VertexShaderInvocations, DkCounter_FragmentShaderInvocations,
                                   DkCounter_ClipperInputPrimitives, DkCounter_ClipperOutputPrimitives};
        dkCmdBufReportCounter(cmd, DkCounter_Timestamp, gpu);
        for (DkCounter k : kinds) dkCmdBufResetCounter(cmd, k);
        const DkScissor sc{8, 8, 8, 8};
        dkCmdBufSetScissors(cmd, 0, &sc, 1);
        dkCmdBufDraw(cmd, DkPrimitive_Triangles, 3, 1, 0, 0);
        u32 n = 1;
        for (DkCounter k : kinds) dkCmdBufReportCounter(cmd, k, gpu + 16 * n++);
        dkCmdBufDraw(cmd, DkPrimitive_Triangles, 3, 2, 0, 0);
        dkCmdBufReportCounter(cmd, DkCounter_SamplesPassed, gpu + 16 * n++);
        dkCmdBufResetCounter(cmd, DkCounter_SamplesPassed);
        dkCmdBufReportCounter(cmd, DkCounter_SamplesPassed, gpu + 16 * n++);
        dkCmdBufReportCounter(cmd, DkCounter_ZcullStats, gpu + 16 * n++);
        dkCmdBufReportValue(cmd, 0x1234, gpu + 16 * n++);
        dkCmdBufReportCounter(cmd, DkCounter_Timestamp, gpu + 16 * n++);
        dkCmdBufSignalVariable(cmd, &var, DkVarOp_Add, 2, DkPipelinePos_Bottom);
    });
    CHECK(r[0] == 0 && r[1] != 0, "a timestamp: %llu %llu", (unsigned long long)r[0], (unsigned long long)r[1]);
    // (pixel programs may also run for helper pixels, and clipping may cut the triangle into several)
    const u64 want[7] = {64, 3, 1, 3, 64, 1, 1};
    const char* names[7] = {"samples passed", "input vertices", "input primitives", "vertex invocations", "pixel invocations", "clipper input", "clipper output"};
    for (u32 k = 0; k < 7; ++k)
        CHECK(k == 4 || k == 6 ? r[2 + 2 * k] >= want[k] : r[2 + 2 * k] == want[k], "counter %s: %llu (%llu)", names[k], (unsigned long long)r[2 + 2 * k], (unsigned long long)want[k]);
    CHECK(r[16] == 192 && r[18] == 0, "samples of three draws: %llu; after a clear: %llu", (unsigned long long)r[16], (unsigned long long)r[18]);
    CHECK(r[20] == 0 && r[21] == 0, "zcull statistics");
    CHECK(r[22] == 0x1234 && r[25] > r[1], "a reported value, and the time goes on");
    CHECK(dkVariableRead(&var) == 42, "a variable, 40 + 2: %u", dkVariableRead(&var));
    dkMemBlockDestroy(var_mem);
}

} // namespace

int main() {
    std::string why;
    auto device = nexus::gpu::vk::Device::Create({}, why);
    if (!device) { std::printf("skipped: no Vulkan device: %s\n", why.c_str()); return 77; }
    {
        nexus::gpu::vk::VulkanRenderer renderer(*device);
        nexus::gpu::Gpu gpu;
        gpu.renderer = &renderer;
        u64 t = 0;
        gpu.clock_ns = [&t] { return t += 1000; };
        host_nv::Start(gpu, size_t{192} << 20);
        DkDeviceMaker dm;
        dkDeviceMakerDefaults(&dm);
        dm.cbAlloc = [](void*, size_t align, size_t size, void** out) { *out = host_nv::Allocate(size, align); return *out ? DkResult_Success : DkResult_OutOfMemory; };
        dm.cbFree = [](void*, void*) {};
        dm.cbDebug = [](void*, const char* where, DkResult r, const char* message) {
            std::printf("deko3d %s in %s: %s\n", r == DkResult_Success ? "warning" : "error", where, message);
            if (r != DkResult_Success) { std::printf("  (during: %s)\n", doing); std::fflush(stdout); std::_Exit(1); }
        };
        dev = dkDeviceCreate(&dm);
        DkQueueMaker qm;
        dkQueueMakerDefaults(&qm, dev);
        qm.flags = DkQueueFlags_Graphics | DkQueueFlags_Compute;
        queue = dkQueueCreate(&qm);
        {
            cmd_mem = Block(1 << 20, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
            image_mem = Block(48 << 20, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image);
            code_mem = Block(1 << 20, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code);
            data_mem = Block(16 << 20, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
            DkCmdBufMaker cm;
            dkCmdBufMakerDefaults(&cm, dev);
            cmd = dkCmdBufCreate(&cm);
            const DkShader vs = Shader(shader_programs::Vertex(), 0), ps = Shader(PixelColour(), 1);
            const DkShader vs_layer = Shader(VertexSelect(0x64), 0), vs_viewport = Shader(VertexSelect(0x68), 0), ps_point = Shader(PixelPointCoord(), 1);
            Clears();
            LayeredClears();
            Draws(vs, ps);
            Layered(vs_layer, vs_viewport, ps);
            Points(vs, ps_point);
            Reports(vs, ps);
            dkCmdBufDestroy(cmd);
            for (DkMemBlock b : {cmd_mem, image_mem, code_mem, data_mem}) dkMemBlockDestroy(b);
        }
        dkQueueDestroy(queue);
        dkDeviceDestroy(dev);
        host_nv::Stop();
    }
    std::printf("deko3d host test: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
