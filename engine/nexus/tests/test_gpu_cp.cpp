// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS GPU command processor: pushbuffers built here (formats from clb06f.h) run through
// gpu::Gpu on a GPU address space over guest memory; the checks read the memory the GPU wrote.
// Covers the pushbuffer formats, host semaphores and syncpoints (including a channel waiting on
// another), inline-to-memory (pitch and block-linear), copies (pitch, block-linear, remap), constant
// buffer loads, report semaphores, macros, and the gaps for what needs the renderer.
#include <functional>
#include <cmath>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <vector>

#include "gpu/block_linear.h"
#include "gpu/gpu.h"
#include "gpu/pixel.h"
#include "gpu/surface_copy.h"

using namespace nexus;
using namespace nexus::gpu;

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } while (0)

namespace {

constexpr u64 kCpu = 0x10000000, kSize = 0x100000; // guest memory
constexpr u64 kGpu = 0x100000000;                     // where it is mapped on the GPU

struct Rig {
    std::shared_ptr<FlatMemory> mem = std::make_shared<FlatMemory>(kCpu, kSize);
    Gpu gpu;
    Channel ch, ch2;
    u64 pb = kGpu;          // next pushbuffer word
    u64 pb_start = kGpu;
    std::vector<GpfifoEntry> entries;
    Rig() {
        auto as = std::make_shared<AddressSpace>();
        as->Configure(0x20000, 0x1000000, 0x100000000, 1ull << 40);
        as->Reserve(kSize, 0x20000, 0, true, kGpu);
        as->Map(mem, kCpu, kSize, 0x20000, 0, true, kGpu);
        for (Channel* c : {&ch, &ch2}) {
            c->address_space = as;
            c->classes = {0xB197, 0xB0B5, 0xA140, 0x902D, 0xB1C0};
            gpu.AddChannel(c);
        }
        gpu.clock_ns = [] { return u64{0x1122334455667788}; };
        gpu.syncpoints.Allocate(); // id 1
    }
    void W(u32 w) { mem->Write(kCpu + (pb - kGpu), &w, 4); pb += 4; }
    // headers (NVB06F_DMA_*): SEC_OP 31:29, COUNT 28:16, SUBCHANNEL 15:13, ADDRESS 11:0 (dwords)
    void Inc(u32 sub, u32 method, std::initializer_list<u32> d) { W((1u << 29) | (u32(d.size()) << 16) | (sub << 13) | (method / 4)); for (u32 v : d) W(v); }
    void NonInc(u32 sub, u32 method, std::initializer_list<u32> d) { W((3u << 29) | (u32(d.size()) << 16) | (sub << 13) | (method / 4)); for (u32 v : d) W(v); }
    void OneInc(u32 sub, u32 method, std::initializer_list<u32> d) { W((5u << 29) | (u32(d.size()) << 16) | (sub << 13) | (method / 4)); for (u32 v : d) W(v); }
    void Imm(u32 sub, u32 method, u32 v) { W((4u << 29) | (v << 16) | (sub << 13) | (method / 4)); }
    // closes the words written since the last entry into a GPFIFO entry
    void Entry() {
        const u32 n = static_cast<u32>((pb - pb_start) / 4);
        GpfifoEntry e;
        e.raw = (pb_start & 0xFFFFFFFC) | (((pb_start >> 32) & 0xFF) << 32) | (u64{n} << 42);
        entries.push_back(e);
        pb_start = pb;
    }
    bool Submit(Channel& c, std::string& gap, bool fence = false) {
        Entry();
        auto e = std::move(entries);
        entries.clear();
        return gpu.Submit(c, e, fence, gap);
    }
    u32 R32(u64 gpu_addr) { u32 v = 0; mem->Read(kCpu + (gpu_addr - kGpu), &v, 4, Access::Read); return v; }
    u8 R8(u64 gpu_addr) { u8 v = 0; mem->Read(kCpu + (gpu_addr - kGpu), &v, 1, Access::Read); return v; }
    void Put(u64 gpu_addr, const void* p, size_t n) { mem->Write(kCpu + (gpu_addr - kGpu), p, n); }
};

constexpr u64 kData = kGpu + 0x40000; // results go here

void GobLayout() {
    // the TRM's formula against ChromiumOS minigbm's pixel-index form (4-byte pixels):
    //   x = ((k >> 3) & 8) | ((k >> 1) & 4) | (k & 3),  y = (k >> 7 << 3) | ((k >> 3) & 6) | ((k >> 2) & 1)
    bool ok = true;
    for (u32 k = 0; k < 128; ++k) {
        const u32 x = ((k >> 3) & 8) | ((k >> 1) & 4) | (k & 3), y = ((k >> 7) << 3) | ((k >> 3) & 6) | ((k >> 2) & 1);
        ok &= GobOffset(x * 4, y) == k * 4;
    }
    CHECK(ok, "GOB byte order: Tegra TRM formula equals minigbm's");
    BlockLinear s;
    s.width_bytes = 128; s.height = 32; s.block_height_log2 = 1;
    CHECK(s.Offset(70, 9) == 1024 + 512 + 22, "block-linear offset (two GOBs wide, two-GOB blocks), worked by hand: %llu", (unsigned long long)s.Offset(70, 9));
    std::vector<bool> seen(s.size());
    bool bij = true;
    for (u32 y = 0; y < 32; ++y)
        for (u32 x = 0; x < 128; ++x) { const u64 o = s.Offset(x, y); bij &= o < seen.size() && !seen[o]; if (o < seen.size()) seen[o] = true; }
    CHECK(bij, "block-linear offsets of a 128x32 surface are a permutation");
}

void HostMethods() {
    Rig r;
    std::string gap;
    // host semaphore release (4 bytes, then 16 bytes with the timestamp), syncpoint increment
    r.Inc(0, 0x010, {0x01, static_cast<u32>(kData), 0xCAFE});
    r.Inc(0, 0x01C, {2u | (1u << 24)});
    r.Inc(0, 0x010, {0x01, static_cast<u32>(kData + 0x10), 0xBEEF});
    r.Inc(0, 0x01C, {2u});
    r.Inc(0, 0x070, {0, (1u << 8) | 1u}); // SYNCPOINTA, SYNCPOINTB incr syncpoint 1
    r.W(0);                                // a NOP word
    r.Imm(0, 0x050, 0x123);                // SET_REFERENCE by immediate data
    CHECK(r.Submit(r.ch, gap), "host methods run (%s)", gap.c_str());
    CHECK(r.R32(kData) == 0xCAFE, "4-byte semaphore release");
    CHECK(r.R32(kData + 0x10) == 0xBEEF && r.R32(kData + 0x14) == 0 && r.R32(kData + 0x18) == 0x55667788 && r.R32(kData + 0x1C) == 0x11223344,
          "16-byte semaphore release: payload, 0, timestamp");
    CHECK(r.gpu.syncpoints.Value(1) == 1 && r.ch.reference == 0x123, "SYNCPOINTB increment, SET_REFERENCE");
    // reductions: ADD, unsigned MIN
    r.Put(kData + 0x20, "\x05\x00\x00\x00", 4);
    r.Inc(0, 0x010, {0x01, static_cast<u32>(kData + 0x20), 7});
    r.Inc(0, 0x01C, {16u | (5u << 27) | (1u << 31)});
    CHECK(r.Submit(r.ch, gap) && r.R32(kData + 0x20) == 12, "semaphore reduction ADD");

    // one channel waits on a semaphore another releases; and a syncpoint wait
    r.Put(kData + 0x40, "\0\0\0\0", 4);
    r.Inc(0, 0x010, {0x01, static_cast<u32>(kData + 0x40), 5});
    r.Inc(0, 0x01C, {1u});                     // ACQUIRE == 5
    r.Inc(0, 0x010, {0x01, static_cast<u32>(kData + 0x44), 0x77});
    r.Inc(0, 0x01C, {2u | (1u << 24)});        // then release 0x77
    CHECK(r.Submit(r.ch, gap) && r.R32(kData + 0x44) == 0 && r.gpu.Pending(r.ch), "acquire not satisfied: the channel waits");
    r.Inc(0, 0x010, {0x01, static_cast<u32>(kData + 0x40), 5});
    r.Inc(0, 0x01C, {2u | (1u << 24)});        // the other channel releases 5
    CHECK(r.Submit(r.ch2, gap) && r.R32(kData + 0x44) == 0x77 && !r.gpu.Pending(r.ch), "the other channel's release lets it continue");
    r.Inc(0, 0x070, {3, 1u << 8});             // wait for syncpoint 1 >= 3
    r.Inc(0, 0x010, {0x01, static_cast<u32>(kData + 0x48), 0x99});
    r.Inc(0, 0x01C, {2u | (1u << 24)});
    CHECK(r.Submit(r.ch, gap) && r.R32(kData + 0x48) == 0, "syncpoint wait blocks");
    r.gpu.syncpoints.Increment(1);
    r.gpu.syncpoints.Increment(1);
    CHECK(r.gpu.Run(gap) && r.R32(kData + 0x48) == 0x99, "and continues once the syncpoint is there");
    // the driver's appended increment (fence_get)
    const u32 before = r.gpu.syncpoints.Value(1);
    r.ch.syncpoint = 1;
    r.W(0);
    CHECK(r.Submit(r.ch, gap, true) && r.gpu.syncpoints.Value(1) == before + 1, "submission fence increments the channel syncpoint");
    // control entry (length 0, opcode NOP), END_PB_SEGMENT ends a segment early
    r.entries.push_back(GpfifoEntry{});
    r.Inc(0, 0x010, {0x01, static_cast<u32>(kData + 0x4C), 0x55});
    r.Inc(0, 0x01C, {2u | (1u << 24)});
    r.W(7u << 29);
    r.Inc(0, 0x010, {0x01, static_cast<u32>(kData + 0x4C), 0x66}); // not reached
    r.Inc(0, 0x01C, {2u | (1u << 24)});
    CHECK(r.Submit(r.ch, gap) && r.R32(kData + 0x4C) == 0x55, "control NOP entry; END_PB_SEGMENT ends the segment");

    // a list that ends inside a method's data: the next one goes on with it
    r.W((1u << 29) | (3u << 16) | (0x010 / 4));
    r.W(0x01); r.W(static_cast<u32>(kData + 0x5C));
    r.Entry();
    r.W(0x57);
    r.Inc(0, 0x01C, {2u | (1u << 24)});
    CHECK(r.Submit(r.ch, gap) && r.R32(kData + 0x5C) == 0x57, "a method's data over two lists: %s", gap.c_str());

    // a word that is no command: the rest of its list is left out and told, the lists after it go on
    r.Inc(0, 0x010, {0x01, static_cast<u32>(kData + 0x54), 0x31});
    r.Inc(0, 0x01C, {2u | (1u << 24)});
    r.W(0x2000000);
    r.Inc(0, 0x010, {0x01, static_cast<u32>(kData + 0x54), 0x32});
    r.Inc(0, 0x01C, {2u | (1u << 24)});
    r.Entry();
    r.Inc(0, 0x010, {0x01, static_cast<u32>(kData + 0x50), 0x33});
    r.Inc(0, 0x01C, {2u | (1u << 24)});
    CHECK(r.Submit(r.ch, gap) && r.R32(kData + 0x54) == 0x31 && r.R32(kData + 0x50) == 0x33, "a damaged list: what is before it and the next list (%s)", gap.c_str());

    // errors and gaps stop the channel with a reason
    Rig e;
    e.Inc(1, 0x200, {1});
    CHECK(!e.Submit(e.ch, gap) && gap.find("no object bound") != std::string::npos, "method on an unbound subchannel: channel error");
    Rig e2;
    e2.ch.classes = {};
    e2.Inc(0, 0x000, {0xB0B5});
    CHECK(!e2.Submit(e2.ch, gap) && gap.find("allocated none") != std::string::npos, "SET_OBJECT without a graphics context: channel error");
    Rig e5;
    e5.ch.classes = {0xB197};
    for (u32 k = 0; const u32 cls : {0xB197u, 0xB1C0u, 0xA140u, 0x902Du, 0xB0B5u}) e5.Inc(k++, 0x000, {cls});
    CHECK(e5.Submit(e5.ch, gap), "with the 3D class allocated, every class can be bound (as libnx and Mesa do): %s", gap.c_str());
    Rig e3;
    e3.Entry();
    e3.entries.back().raw = (u64{0x2000} | (0x02ull << 32)) | (u64{4} << 42); // 4 words at an unmapped address
    CHECK(!e3.gpu.Submit(e3.ch, e3.entries, false, gap) && gap.find("unmapped GPU address") != std::string::npos, "pushbuffer at an unmapped address: channel error");
}

void InlineAndCopy() {
    Rig r;
    std::string gap;
    r.Inc(0, 0x000, {0xB197});
    r.Inc(1, 0x000, {0xB0B5});
    // inline to memory, pitch: two rows of six bytes, pitch 0x100
    const u64 dst = kData + 0x1000;
    r.Inc(0, 0x180, {6, 2, u32(dst >> 32), u32(dst), 0x100});
    r.Inc(0, 0x1B0, {1});
    r.NonInc(0, 0x1B4, {0x44332211, 0x88776655, 0xCCBBAA99});
    CHECK(r.Submit(r.ch, gap), "inline-to-memory (%s)", gap.c_str());
    CHECK(r.R32(dst) == 0x44332211 && (r.R32(dst + 4) & 0xFFFF) == 0x6655 && r.R8(dst + 6) == 0 && r.R8(dst + 0x100) == 0x77 && r.R8(dst + 0x105) == 0xCC,
          "inline data in two pitch rows");
    // inline to memory, block linear: 8 bytes x 3 rows at (70, 9) of a 128 x 32 surface, two-GOB blocks
    const u64 bl = kData + 0x4000;
    r.Inc(0, 0x180, {8, 3, u32(bl >> 32), u32(bl), 0});
    r.Inc(0, 0x194, {0x10, 128, 32, 1, 0, 70, 9}); // block size (height 2 GOBs), width, height, depth, layer, origin x, y
    r.Inc(0, 0x1DC, {u32((kData + 0x80) >> 32), u32(kData + 0x80), 0xD00D});
    r.Inc(0, 0x1B0, {0x20 | (1u << 12)});
    r.NonInc(0, 0x1B4, {0x03020100, 0x07060504, 0x13121110, 0x17161514, 0x23222120, 0x27262524});
    CHECK(r.Submit(r.ch, gap), "inline-to-memory block linear (%s)", gap.c_str());
    BlockLinear s;
    s.width_bytes = 128; s.height = 32; s.block_height_log2 = 1;
    bool ok = true;
    for (u32 y = 0; y < 3; ++y)
        for (u32 x = 0; x < 8; ++x) ok &= r.R8(bl + s.Offset(70 + x, 9 + y)) == ((y << 4) | x);
    CHECK(ok && r.R8(bl + 1558) == 0x00, "block-linear inline data at the right bytes");
    CHECK(r.R32(kData + 0x80) == 0xD00D, "inline-to-memory semaphore release");

    // copy engine: pitch to pitch, three lines
    const u64 src = kData + 0x8000, out = kData + 0x9000;
    std::vector<u8> pat(0x300);
    for (size_t i = 0; i < pat.size(); ++i) pat[i] = static_cast<u8>(i * 7 + 3);
    r.Put(src, pat.data(), pat.size());
    r.Inc(1, 0x400, {u32(src >> 32), u32(src), u32(out >> 32), u32(out), 0x100, 0x80, 20, 3});
    r.Inc(1, 0x240, {u32((kData + 0x84) >> 32), u32(kData + 0x84), 0x5150});
    r.Inc(1, 0x300, {1 | (1u << 3) | (1u << 7) | (1u << 8) | (1u << 9)}); // pitch to pitch, multi-line, one-word semaphore
    CHECK(r.Submit(r.ch, gap), "copy (%s)", gap.c_str());
    ok = true;
    for (u32 y = 0; y < 3; ++y)
        for (u32 x = 0; x < 20; ++x) ok &= r.R8(out + y * 0x80 + x) == pat[y * 0x100 + x];
    CHECK(ok && r.R8(out + 20) == 0 && r.R32(kData + 0x84) == 0x5150, "pitch copy lines and semaphore");
    // pitch -> block linear -> pitch gives the original back, and the block-linear bytes are where
    // the layout says
    const u64 tiled = kData + 0x10000, back = kData + 0x20000;
    r.Inc(1, 0x400, {u32(src >> 32), u32(src), u32(tiled >> 32), u32(tiled), 0x100, 0, 64, 3});
    r.Inc(1, 0x70C, {0x1010, 128, 32, 1, 0, (4u << 16) | 32});   // dst: one-GOB blocks... height 2 GOBs, Fermi GOBs; origin (32, 4)
    r.Inc(1, 0x300, {1 | (1u << 7) | (1u << 9)});                // src pitch, dst block linear
    r.Inc(1, 0x400, {u32(tiled >> 32), u32(tiled), u32(back >> 32), u32(back), 0, 0x40, 64, 3});
    r.Inc(1, 0x728, {0x1010, 128, 32, 1, 0, (4u << 16) | 32});
    r.Inc(1, 0x300, {1 | (1u << 8) | (1u << 9)});                // src block linear, dst pitch
    CHECK(r.Submit(r.ch, gap), "block-linear copies (%s)", gap.c_str());
    ok = true;
    for (u32 y = 0; y < 3; ++y)
        for (u32 x = 0; x < 64; ++x) {
            ok &= r.R8(back + y * 0x40 + x) == pat[y * 0x100 + x];
            ok &= r.R8(tiled + s.Offset(32 + x, 4 + y)) == pat[y * 0x100 + x];
        }
    CHECK(ok, "pitch -> block linear -> pitch round trip, tiled bytes at the layout's offsets");
    // remap: fill 16 words with CONST_A; then write only component 1 of 2-component elements
    const u64 fill = kData + 0x30000;
    r.Inc(1, 0x700, {0xA5A5A5A5, 0x0B0B0B0B, 4u | (3u << 16)});     // CONST_A, CONST_B, dst x = CONST_A, 4-byte components, 1 src, 1 dst
    r.Inc(1, 0x408, {u32(fill >> 32), u32(fill)});
    r.Inc(1, 0x418, {16});
    r.Inc(1, 0x300, {1 | (1u << 7) | (1u << 8) | (1u << 10)});
    r.Inc(1, 0x704, {0x0B0B0B0B, 6u | (5u << 4) | (3u << 16) | (1u << 24)}); // dst x not written, dst y = CONST_B, 2 dst components
    r.Inc(1, 0x418, {4});
    r.Inc(1, 0x300, {1 | (1u << 7) | (1u << 8) | (1u << 10)});
    CHECK(r.Submit(r.ch, gap), "remap copies (%s)", gap.c_str());
    CHECK(r.R32(fill) == 0xA5A5A5A5 && r.R32(fill + 4) == 0x0B0B0B0B && r.R32(fill + 8) == 0xA5A5A5A5 && r.R32(fill + 60) == 0xA5A5A5A5 &&
              r.R32(fill + 64) == 0, "remap: constant fill, then NO_WRITE keeps x and CONST_B fills y");
}

// MME instruction: op 2:0, result mode 6:4, exit 7, rd 10:8, ra 13:11, rb 16:14, imm 31:14
u32 Mi(u32 op, u32 mode, u32 rd, u32 ra, u32 imm, bool exit = false) { return op | (mode << 4) | (exit ? 0x80 : 0) | (rd << 8) | (ra << 11) | (imm << 14); }

void ThreeD() {
    Rig r;
    std::string gap;
    r.Inc(0, 0x000, {0xB197});
    // constant buffer load: 0x100-byte buffer, three words at offset 8
    const u64 cb = kData + 0x2000;
    r.Inc(0, 0x2380, {0x100, u32(cb >> 32), u32(cb), 8});
    r.NonInc(0, 0x2390, {0x11111111, 0x22222222, 0x33333333});
    // report semaphore: release one word
    r.Inc(0, 0x1B00, {u32((kData + 0x90) >> 32), u32(kData + 0x90), 0xFEED, 1u << 28});
    // INCREMENT_SYNC_POINT 1
    r.Inc(0, 0x2C8, {1});
    CHECK(r.Submit(r.ch, gap), "3D methods (%s)", gap.c_str());
    CHECK(r.R32(cb + 8) == 0x11111111 && r.R32(cb + 16) == 0x33333333 && r.R32(cb + 20) == 0, "LOAD_CONSTANT_BUFFER writes at the offset");
    CHECK(r.R32(kData + 0x90) == 0xFEED && r.gpu.syncpoints.Value(1) == 1, "report semaphore release, INCREMENT_SYNC_POINT");

    // a macro: maddr = SET_REPORT_SEMAPHORE_A (increment 1); send 1, r1 (address low), param, 1 << 28
    const u32 prog[] = {
        Mi(1, 2, 0, 0, (0x1B00 / 4) | (1u << 12)), // maddr
        Mi(1, 4, 0, 0, 1),                          // send 1 (address bits 39:32)
        Mi(1, 4, 0, 1, 0),                          // send r1
        Mi(1, 0, 2, 0, 0),                          // r2 = next parameter
        Mi(1, 4, 0, 2, 0),                          // send r2
        Mi(1, 1, 3, 0, 1),                          // r3 = 1
        3u | (4u << 4) | (0u << 11) | (3u << 14) | (1u << 22) | (28u << 27) | 0x80, // send (r3 >> r0 & 1) << 28, exit
        0x00000011,                                 // delay slot: nop
    };
    r.Inc(0, 0x114, {0});
    r.NonInc(0, 0x118, {prog[0], prog[1], prog[2], prog[3], prog[4], prog[5], prog[6], prog[7]});
    r.Inc(0, 0x11C, {3});
    r.NonInc(0, 0x120, {0}); // macro 3 starts at word 0
    r.OneInc(0, 0x3800 + 3 * 8, {u32(kData + 0xA0), 0xABCD});
    CHECK(r.Submit(r.ch, gap), "macro (%s)", gap.c_str());
    CHECK(r.R32(kData + 0xA0) == 0xABCD, "macro sent a report semaphore release with its parameter");
    // a macro with a loop: r1 = count; r2 += 3 while r1 != 0 (branch with a delay slot); store r2
    const u32 loop[] = {
        Mi(1, 1, 2, 0, 0),                          // r2 = 0
        Mi(1, 1, 1, 1, static_cast<u32>(-1) & 0x3FFFF), // L: r1 = r1 - 1
        7u | (1u << 4) | (1u << 11) | ((static_cast<u32>(-1) & 0x3FFFF) << 14), // branz r1, L (delay slot follows)
        Mi(1, 1, 2, 2, 3),                          // delay slot: r2 += 3
        Mi(1, 2, 0, 0, (0x1B00 / 4) | (1u << 12)),
        Mi(1, 4, 0, 0, 1),
        Mi(1, 0, 4, 0, 0),                          // r4 = address parameter
        Mi(1, 4, 0, 4, 0),
        Mi(1, 4, 0, 2, 0),                          // payload r2
        Mi(1, 1, 3, 0, 1),
        3u | (4u << 4) | (3u << 14) | (1u << 22) | (28u << 27) | 0x80,
        0x00000011,
    };
    r.Inc(0, 0x114, {0x40});
    for (u32 w : loop) r.Inc(0, 0x118, {w});
    r.Inc(0, 0x11C, {4});
    r.Inc(0, 0x120, {0x40});
    r.OneInc(0, 0x3800 + 4 * 8, {5, u32(kData + 0xA4)});
    CHECK(r.Submit(r.ch, gap) && r.R32(kData + 0xA4) == 15, "macro loop with delay slots: 5 x 3 = %u (%s)", r.R32(kData + 0xA4), gap.c_str());
    // deko3d's FillRegisters loop: the exit bit on the instruction in the branch's delay slot counts only
    // once the branch falls through. Three words from kData + 0x2040 through LOAD_CONSTANT_BUFFER.
    const u32 fill[] = {
        Mi(1, 2, 0, 0, 0x2390 / 4),                  // maddr = LOAD_CONSTANT_BUFFER(0) (no increment)
        Mi(1, 1, 1, 1, static_cast<u32>(-1) & 0x3FFFF), // L: r1 = r1 - 1
        7u | (1u << 4) | (1u << 11) | ((static_cast<u32>(-1) & 0x3FFFF) << 14), // branz r1, L
        Mi(1, 4, 0, 1, 0x70, true),                  // delay slot: send r1 + 0x70, exit
        0x00000011,
    };
    r.Inc(0, 0x114, {0x80});
    for (u32 w : fill) r.Inc(0, 0x118, {w});
    r.Inc(0, 0x11C, {5});
    r.Inc(0, 0x120, {0x80});
    r.Inc(0, 0x238C, {0x40});
    r.OneInc(0, 0x3800 + 5 * 8, {3});
    CHECK(r.Submit(r.ch, gap) && r.R32(cb + 0x40) == 0x72 && r.R32(cb + 0x44) == 0x71 && r.R32(cb + 0x48) == 0x70 && r.R32(cb + 0x4C) == 0,
          "macro loop with the exit bit in the delay slot: %X %X %X (%s)", r.R32(cb + 0x40), r.R32(cb + 0x44), r.R32(cb + 0x48), gap.c_str());

    // the macro shadow RAM's modes: tracked, passed through, replayed. The register read back is SET_REPORT_SEMAPHORE_C.
    const u64 sem = kData + 0xB0;
    auto release = [&](u32 k) { r.Inc(0, 0x1B00, {u32((sem + 4 * k) >> 32), u32(sem + 4 * k)}); r.Inc(0, 0x1B0C, {1u << 28}); };
    r.Inc(0, 0x1B08, {0x1111});  // tracked
    r.Inc(0, 0x124, {2});        // METHOD_PASSTHROUGH
    r.Inc(0, 0x1B08, {0x2222});
    r.Inc(0, 0x124, {0});
    release(0);
    r.Inc(0, 0x124, {3});        // METHOD_REPLAY
    r.Inc(0, 0x1B08, {0x3333});
    r.Inc(0, 0x124, {1});        // METHOD_TRACK_WITH_FILTER
    release(1);
    r.Inc(0, 0x1B08, {0x4444});
    release(2);
    CHECK(r.Submit(r.ch, gap) && r.R32(sem) == 0x2222 && r.R32(sem + 4) == 0x1111 && r.R32(sem + 8) == 0x4444,
          "shadow RAM modes: passthrough %X, replay %X, track %X (%s)", r.R32(sem), r.R32(sem + 4), r.R32(sem + 8), gap.c_str());
    // the graphics firmware's register write: known registers complete (scratch 0 becomes 1: a macro reads it)
    r.Inc(0, 0x3400, {0, 1, 1});
    r.Inc(0, 0x2310, {0x418800});
    CHECK(r.Submit(r.ch, gap), "SET_FALCON04 with a known hardware register (%s)", gap.c_str());
    // MEM_OP_B, which deko3d sends at every flush: L2 maintenance
    r.Inc(0, 0x2C, {0x10u << 27});
    CHECK(r.Submit(r.ch, gap), "MEM_OP_B (%s)", gap.c_str());

    // a macro left with parameters it did not read is a channel error
    r.OneInc(0, 0x3800 + 3 * 8, {u32(kData + 0xA8), 1, 2});
    CHECK(!r.Submit(r.ch, gap) && gap.find("parameters unused") != std::string::npos, "unused macro parameters: channel error");

    // a draw with no shader program configured stops with a gap that says so (draws with programs:
    // test_gpu_draw)
    Rig d;
    d.Inc(0, 0x000, {0xB197});
    d.Inc(0, 0x1618, {4}); // BEGIN
    d.Inc(0, 0xD78, {3});  // DRAW_VERTEX_ARRAY
    d.Inc(0, 0x1614, {0}); // END
    CHECK(!d.Submit(d.ch, gap) && gap.find("vertex program at 0x0: unmapped") != std::string::npos, "draw without programs: gap (%s)", gap.c_str()); // (the stage starts enabled)
    Rig k;
    k.Inc(0, 0x000, {0xB1C0});
    k.Inc(0, 0x2BC, {1}); // SEND_SIGNALING_PCAS_B (launch)
    CHECK(!k.Submit(k.ch, gap) && gap.find("compute") != std::string::npos, "compute launch: gap");
}

void TwoD() {
    // FERMI_TWOD_A surface copy: an 8x4 area of a 64x16 block-linear A8B8G8R8 surface (two-GOB blocks)
    // at (5, 3) to (10, 2) of a 32x8 pitch surface, clipped to x < 15 (cl902d.h methods)
    Rig r;
    std::string gap;
    r.Inc(2, 0x000, {0x902D});
    const u64 src = kData + 0x8000, dst = kData + 0xA000;
    BlockLinear sb;
    sb.width_bytes = 64 * 4; sb.height = 16; sb.block_height_log2 = 1;
    for (u32 y = 0; y < 16; ++y)
        for (u32 x = 0; x < 64; ++x) { const u32 v = (y << 8) | x | 0xAB000000u; r.Put(src + sb.Offset(x * 4, y), &v, 4); }
    std::vector<u32> before(32 * 8, 0x11111111);
    r.Put(dst, before.data(), before.size() * 4);
    r.Inc(2, 0x200, {0xD5, 1, 0, 1, 0, 32 * 4, 32, 8, u32(dst >> 32), u32(dst)});     // DST: format, pitch layout, block, depth, layer, pitch, w, h, address
    r.Inc(2, 0x230, {0xD5, 0, 0x10, 1});                                               // SRC: format, block linear, two-GOB blocks, depth
    r.Inc(2, 0x244, {0, 64, 16, u32(src >> 32), u32(src)});                            // SRC: pitch, w, h, address
    r.Inc(2, 0x280, {0, 0, 15, 8, 1});                                                 // clip: x0, y0, width 15, height 8, enabled
    r.Inc(2, 0x2AC, {3});                                                              // SRCCOPY
    r.Inc(2, 0x88C, {0});                                                              // point sampling
    r.Inc(2, 0x8B0, {10, 2, 8, 4, 0, 1, 0, 1, 0, 5, 0});                               // dst x0 y0 w h, du/dx, dv/dy, src x0 (frac, int), y0 frac
    r.Inc(2, 0x8DC, {3});                                                              // SRC_Y0_INT: starts the copy
    CHECK(r.Submit(r.ch, gap), "2D copy: %s", gap.c_str());
    bool ok = true;
    for (u32 y = 0; y < 8; ++y)
        for (u32 x = 0; x < 32; ++x) {
            const bool in = x >= 10 && x < 15 && y >= 2 && y < 6;
            const u32 want = in ? (((3 + y - 2) << 8) | (5 + x - 10) | 0xAB000000u) : 0x11111111u;
            ok &= r.R32(dst + (y * 32 + x) * 4) == want;
        }
    CHECK(ok, "2D copy: block-linear source pixels at the clipped destination, the rest untouched");
    // pitch surfaces, the corner origin (as deko3d's blits program it: DU_DX = source / destination size,
    // SRC_X0 = source start + DU_DX / 2), point sampling
    auto copy = [&](u32 sfmt, u32 sbpp, u32 sw, u32 sh, u32 dfmt, u32 dbpp, u32 dw, u32 dh, u64 dudx, u64 dvdy, u64 sx0, u64 sy0, u32 mode,
                    const std::function<void(Rig&, u64)>& fill, std::vector<u8>& out) {
        Rig q;
        q.Inc(2, 0x000, {0x902D});
        const u64 s0 = kData + 0x8000, d0 = kData + 0xA000;
        fill(q, s0);
        std::vector<u8> zero(dw * dh * dbpp, 0);
        q.Put(d0, zero.data(), zero.size());
        q.Inc(2, 0x200, {dfmt, 1, 0, 1, 0, dw * dbpp, dw, dh, u32(d0 >> 32), u32(d0)});
        q.Inc(2, 0x230, {sfmt, 1, 0, 1});
        q.Inc(2, 0x244, {sw * sbpp, sw, sh, u32(s0 >> 32), u32(s0)});
        q.Inc(2, 0x290, {0});
        q.Inc(2, 0x2AC, {3});
        q.Inc(2, 0x88C, {mode});
        q.Inc(2, 0x8B0, {0, 0, dw, dh, u32(dudx), u32(dudx >> 32), u32(dvdy), u32(dvdy >> 32), u32(sx0), u32(sx0 >> 32), u32(sy0)});
        q.Inc(2, 0x8DC, {u32(sy0 >> 32)});
        const bool ok = q.Submit(q.ch, gap);
        out.resize(dw * dh * dbpp);
        for (u32 i = 0; i < out.size(); i += 4) { const u32 v = q.R32(d0 + i); std::memcpy(&out[i], &v, std::min<size_t>(4, out.size() - i)); }
        return ok;
    };
    auto rgba_pattern = [](Rig& q, u64 at) { for (u32 i = 0; i < 64; ++i) { const u32 v = 0xA0000000u | (i << 8) | i; q.Put(at + i * 4, &v, 4); } }; // 8 x 8, pixel i
    std::vector<u8> out;
    constexpr u64 one = u64{1} << 32;
    { // 2x down: 8x8 -> 4x4, samples at 1, 3, 5, 7
        const bool ok = copy(0xD5, 4, 8, 8, 0xD5, 4, 4, 4, 2 * one, 2 * one, one, one, 1, rgba_pattern, out);
        int bad = 0;
        for (u32 y = 0; y < 4; ++y)
            for (u32 x = 0; x < 4; ++x) { u32 v; std::memcpy(&v, &out[(y * 4 + x) * 4], 4); const u32 i = (2 * y + 1) * 8 + 2 * x + 1; bad += v != (0xA0000000u | (i << 8) | i); }
        CHECK(ok && bad == 0, "2D copy scaled down 2x (corner origin, point): %s (%d differ)", gap.c_str(), bad);
    }
    { // 2x up: 8x8 (top-left 4x4 used) -> 8x8, samples at 0.25 + 0.5 i
        const bool ok = copy(0xD5, 4, 8, 8, 0xD5, 4, 8, 8, one / 2, one / 2, one / 4, one / 4, 1, rgba_pattern, out);
        int bad = 0;
        for (u32 y = 0; y < 8; ++y)
            for (u32 x = 0; x < 8; ++x) { u32 v; std::memcpy(&v, &out[(y * 8 + x) * 4], 4); const u32 i = (y / 2) * 8 + x / 2; bad += v != (0xA0000000u | (i << 8) | i); }
        CHECK(ok && bad == 0, "2D copy scaled up 2x (corner origin, point): %s (%d differ)", gap.c_str(), bad);
    }
    { // A8R8G8B8 -> A8B8G8R8: R and B swapped
        auto fill = [](Rig& q, u64 at) { for (u32 i = 0; i < 64; ++i) { const u32 v = 0x80000000u | (0x11u << 16) | (0x22u << 8) | i; q.Put(at + i * 4, &v, 4); } };
        const bool ok = copy(0xCF, 4, 8, 8, 0xD5, 4, 8, 8, one, one, 0, 0, 0, fill, out);
        int bad = 0;
        for (u32 i = 0; i < 64; ++i) { u32 v; std::memcpy(&v, &out[i * 4], 4); bad += v != (0x80000000u | (i << 16) | (0x22u << 8) | 0x11u); }
        CHECK(ok && bad == 0, "2D copy A8R8G8B8 to A8B8G8R8: %s (%d differ)", gap.c_str(), bad);
    }
    { // RGBA16F -> RGBA32F, exact (1.0, -2.5, the smallest subnormal, infinity)
        auto fill = [](Rig& q, u64 at) { const u16 h[4] = {0x3C00, 0xC100, 0x0001, 0x7C00}; for (u32 i = 0; i < 4; ++i) q.Put(at + i * 8, h, 8); };
        const bool ok = copy(0xCA, 8, 4, 1, 0xC0, 16, 4, 1, one, one, 0, 0, 0, fill, out);
        float f[4];
        std::memcpy(f, out.data(), 16);
        CHECK(ok && f[0] == 1.0f && f[1] == -2.5f && f[2] == std::ldexp(1.0f, -24) && std::isinf(f[3]), "2D copy half floats to floats: %s (%g %g %g %g)", gap.c_str(), f[0], f[1], f[2], f[3]);
    }
    { // A8B8G8R8 to R5G6B5: red in the high bits
        const bool ok = copy(0xD5, 4, 8, 8, 0xE8, 2, 8, 8, one, one, 0, 0, 0, [](Rig& q, u64 at) { for (u32 i = 0; i < 64; ++i) { const u32 v = 0x4080FFu + i; q.Put(at + i * 4, &v, 4); } }, out);
        u16 v = 0;
        std::memcpy(&v, out.data(), 2);
        CHECK(ok && v == (31u << 11 | 32u << 5 | 8u), "2D copy A8B8G8R8 to R5G6B5: %s (%04x)", gap.c_str(), v);
    }
    { // mirrored: a negative step from the last texel
        const bool ok = copy(0xD5, 4, 8, 8, 0xD5, 4, 8, 8, u64(-i64(one)), one, 7 * one + one / 2, one / 2, 1, rgba_pattern, out);
        CHECK(ok && out[0] == 7 && out[7 * 4] == 0 && out[8 * 4] == 15, "2D copy mirrored: %s (%u %u)", gap.c_str(), out[0], out[28]);
    }
    { // past the source's edge: its last texel
        const bool ok = copy(0xD5, 4, 8, 8, 0xD5, 4, 8, 8, one, one, 4 * one, 0, 1, rgba_pattern, out);
        CHECK(ok && out[3 * 4] == 7 && out[7 * 4] == 7, "2D copy past the edge: %s (%u)", gap.c_str(), out[28]);
    }
    CHECK(!copy(0xE4, 4, 8, 8, 0xE5, 4, 8, 8, one, one, 0, 0, 0, rgba_pattern, out) && gap.find("integers") != std::string::npos, "2D copy of integers to floats refused: %s", gap.c_str());
    { // every value of the small formats survives decoding and encoding
        int bad = 0;
        for (const u32 f : {0xE8u, 0xE9u, 0xEAu, 0xF2u, 0xEEu, 0xEFu, 0xF3u}) {
            const PixelLayout l = PixelLayoutOf(f);
            for (u32 v = 0; v < 65536; ++v) {
                if (f == 0xF2 && (v & 0x7C00) == 0x7C00 && (v & 0x3FF)) continue; // NaNs keep their kind only
                if (f == 0xEF && v == 0x8000) continue;                           // -32768 and -32767 are both -1
                const u16 h = static_cast<u16>(v);
                u16 back = 0;
                float p[4];
                DecodePixel(l, reinterpret_cast<const u8*>(&h), p);
                EncodePixel(l, p, reinterpret_cast<u8*>(&back));
                bad += back != (f == 0xF3 ? h & 0xFF : h);
            }
        }
        for (const u32 f : {0xD1u, 0xDFu, 0xE0u, 0xD6u, 0xD0u})
            for (u32 k = 0; k < 200000; ++k) {
                const u32 v = k * 2654435761u;
                if (f == 0xE0 && ((v >> 6 & 31) == 31 || (v >> 17 & 31) == 31 || v >> 27 == 31)) continue;
                const PixelLayout l = PixelLayoutOf(f);
                u32 back = 0;
                float p[4];
                DecodePixel(l, reinterpret_cast<const u8*>(&v), p);
                EncodePixel(l, p, reinterpret_cast<u8*>(&back));
                bad += back != v;
            }
        CHECK(bad == 0, "pixel formats: %d values changed", bad);
    }
    { // rectangles of block-linear surfaces: against the layout byte by byte
        int bad = 0;
        u32 seed = 12345;
        const auto rnd = [&](u32 n) { seed = seed * 1664525 + 1013904223; return (seed >> 8) % n; };
        for (int t = 0; t < 200; ++t) {
            Rig q;
            const BlockLinear bl{1 + rnd(200), 1 + rnd(60), 1 + rnd(3), rnd(3), rnd(2)};
            if (bl.size() > 0x10000) continue;
            SurfaceRect r{rnd(bl.width_bytes), rnd(bl.height), rnd(bl.depth), 0, 0};
            r.bytes = 1 + rnd(bl.width_bytes - r.x);
            r.rows = 1 + rnd(bl.height - r.y);
            std::vector<u8> mem(bl.size()), rows(u64{r.bytes} * r.rows), want(mem);
            for (u8& b : mem) b = u8(rnd(256));
            q.Put(kData, mem.data(), mem.size());
            AddressSpace& as = *q.ch.address_space;
            bad += !ReadRect(as, kData, bl, r, rows.data());
            for (u32 y = 0; y < r.rows; ++y) for (u32 x = 0; x < r.bytes; ++x) bad += rows[u64{y} * r.bytes + x] != mem[bl.Offset(r.x + x, r.y + y, r.z)];
            want = mem;
            for (u32 y = 0; y < r.rows; ++y) for (u32 x = 0; x < r.bytes; ++x) want[bl.Offset(r.x + x, r.y + y, r.z)] = rows[u64{y} * r.bytes + x] = u8(rnd(256));
            bad += !WriteRect(as, kData, bl, r, rows.data());
            std::vector<u8> got(mem.size());
            as.Read(kData, got.data(), got.size());
            bad += got != want;
        }
        CHECK(bad == 0, "rectangles of block-linear surfaces: %d differences", bad);
    }
    // bilinear (SAMPLE_MODE 0x11: corner origin, FILTER BILINEAR). (a) 2x down as deko3d programs it:
    // each destination pixel lies midway between four source texels, so it is their average
    { auto even = [](Rig& q, u64 at) { for (u32 i = 0; i < 64; ++i) { const u32 v = 0xA0000000u | ((2 * i) << 8) | (2 * i); q.Put(at + i * 4, &v, 4); } };
      const bool ok = copy(0xD5, 4, 8, 8, 0xD5, 4, 4, 4, 2 * one, 2 * one, one, one, 0x11, even, out);
      int bad = 0;
      for (u32 y = 0; y < 4; ++y)
          for (u32 x = 0; x < 4; ++x) {
              u32 v; std::memcpy(&v, &out[(y * 4 + x) * 4], 4);
              const u32 base = (2 * y) * 8 + 2 * x, want = 2 * base + 9; // (b + b+1 + b+8 + b+9) / 4, doubled
              bad += v != (0xA0000000u | (want << 8) | want);
          }
      CHECK(ok && bad == 0, "2D copy 2x down, bilinear: %s (%d differ)", gap.c_str(), bad); }
    // (b) 2x up of a 2x1 source (0, 200): positions 0.25, 0.75, 1.25, 1.75 give 0, 50, 150, 200 (edges clamped)
    { auto two = [](Rig& q, u64 at) { const u32 v[2] = {0xFF000000u, 0xFF0000C8u}; q.Put(at, v, 8); };
      const bool ok = copy(0xD5, 4, 2, 1, 0xD5, 4, 4, 1, one / 2, one, one / 4, one / 2, 0x11, two, out);
      const u8 want[4] = {0, 50, 150, 200};
      int bad = 0;
      for (u32 x = 0; x < 4; ++x) bad += out[x * 4] != want[x] || out[x * 4 + 3] != 0xFF;
      CHECK(ok && bad == 0, "2D copy 2x up, bilinear with clamped edges: %s (%u %u %u %u)", gap.c_str(), out[0], out[4], out[8], out[12]); }
    // (c) RGBA16F: midway between 1.0 and 2.0 is 1.5
    { auto halves = [](Rig& q, u64 at) { const u16 h[8] = {0x3C00, 0x3C00, 0x3C00, 0x3C00, 0x4000, 0x4000, 0x4000, 0x4000}; q.Put(at, h, 16); };
      const bool ok = copy(0xCA, 8, 2, 1, 0xCA, 8, 1, 1, 2 * one, one, one, one / 2, 0x11, halves, out);
      u16 h; std::memcpy(&h, out.data(), 2);
      CHECK(ok && h == 0x3E00, "2D copy RGBA16F, bilinear: 1.5 (%s, %04x)", gap.c_str(), h); }
// (d) the centre origin (deko3d's resolve of 4x surfaces: SRC_X0 = 0.5, a step of 2): the average of
    // texels 0 and 1, 2 and 3; and point sampling takes the nearest texel
    { auto four = [](Rig& q, u64 at) { const u32 v[4] = {0xFF000000u, 0xFF000064u, 0xFF0000C8u, 0xFF0000F0u}; q.Put(at, v, 16); };
      const bool ok = copy(0xD5, 4, 4, 1, 0xD5, 4, 2, 1, 2 * one, one, one / 2, 0, 0x10, four, out);
      CHECK(ok && out[0] == 50 && out[4] == 220, "2D copy, bilinear with the centre origin: %s (%u %u)", gap.c_str(), out[0], out[4]);
      const bool ok2 = copy(0xD5, 4, 4, 1, 0xD5, 4, 2, 1, 2 * one, one, one / 4 * 3, 0, 0, four, out);
      CHECK(ok2 && out[0] == 100 && out[4] == 240, "2D copy, point sampling with the centre origin: %s (%u %u)", gap.c_str(), out[0], out[4]); }
}

// One line between block-linear and pitch memory: each GOB comes out row by row, and goes back the same way.
void CopyBetweenKinds() {
    Rig r;
    std::string gap;
    const u64 tex = kGpu + kSize, out = kData + 0x9000;
    r.ch.address_space->Reserve(0x20000, 0x20000, 0, true, tex);
    CHECK(r.ch.address_space->Map(r.mem, kCpu + 0x80000, 0x20000, 0x20000, 0xFE, true, tex) == tex, "a mapping of a block-linear kind");
    std::vector<u8> pat(0x400);
    for (size_t i = 0; i < pat.size(); ++i) pat[i] = static_cast<u8>(i * 7 + (i >> 8) * 31 + 3);
    r.Put(kGpu + 0x80000, pat.data(), pat.size());
    r.Inc(1, 0x000, {0xB0B5});
    r.Inc(1, 0x400, {u32(tex >> 32), u32(tex), u32(out >> 32), u32(out), 0, 0, 1000, 1});
    r.Inc(1, 0x300, {1 | 1 << 7 | 1 << 8});
    r.Inc(1, 0x400, {u32(out >> 32), u32(out), u32(tex >> 32), u32(tex + 0x1000), 0, 0, 1000, 1});
    r.Inc(1, 0x300, {1 | 1 << 7 | 1 << 8});
    r.Inc(1, 0x400, {u32(tex >> 32), u32(tex), u32(tex >> 32), u32(tex + 0x2000), 0, 0, 1000, 1}); // (the same kind: as it is)
    r.Inc(1, 0x300, {1 | 1 << 7 | 1 << 8});
    CHECK(r.Submit(r.ch, gap), "copies between kinds: %s", gap.c_str());
    int bad = 0, back_bad = 0, same_bad = 0;
    for (u32 k = 0; k < 1000; ++k) {
        const u32 at = (k & ~511u) + GobOffset(k & 63, k >> 6 & 7);
        bad += r.R8(out + k) != pat[at];
        back_bad += r.R8(kGpu + 0x81000 + at) != pat[at];
        same_bad += r.R8(kGpu + 0x82000 + k) != pat[k];
    }
    CHECK(!bad && !back_bad && !same_bad, "GOBs row by row (%d wrong), back (%d), and within one kind (%d)", bad, back_bad, same_bad);
}

// What NEXUS cannot carry out stops the channel, or is left out (told, and the rest carried out) when the host says so.
void Refusals() {
    for (int going = 0; going < 2; ++going) {
        Rig r;
        std::vector<std::string> told;
        r.gpu.on_refusal = [&](const std::string& s) { told.push_back(s); return going == 1; };
        r.Inc(3, 0, {0x902D});
        r.Inc(3, 0x2AC, {5});                 // 2D: OPERATION, one that is not supported ...
        r.Inc(3, 0x8C0, {0, 1, 0, 1});
        r.Inc(3, 0x8DC, {0});                 // ... and the copy
        r.Inc(0, 0x10, {u32(kData >> 32), u32(kData), 0x600D, 2 | 1 << 24}); // after it: a semaphore release
        std::string gap;
        const bool ok = r.Submit(r.ch, gap);
        const u32 after = r.R32(kData);
        CHECK(told.size() == 1 && told[0].find("2D operation 5") != std::string::npos, "one refusal told (%zu, %s)", told.size(), told.empty() ? "" : told[0].c_str());
        if (going) CHECK(ok && after == 0x600D && r.ch.error.empty(), "left out, the rest carried out: %s, %x", gap.c_str(), after);
        else CHECK(!ok && after == 0 && gap.find("2D operation 5") != std::string::npos && !r.ch.error.empty(), "the channel stops there: %s, %x", gap.c_str(), after);
    }
}

// Registers that no source describes are kept and told, once each.
void Unknown() {
    Rig r;
    std::vector<std::string> told;
    r.gpu.on_unknown = [&](const std::string& s) { told.push_back(s); };
    r.Inc(0, 0, {0xB197});
    r.Inc(0, 0x0260, {5});
    r.Inc(0, 0x0260, {6});
    r.Inc(0, 0x3404, {1, 1});
    r.Inc(0, 0x2310, {0x400000});
    r.Inc(0, 0x2310, {0x400000});
    r.Inc(0, 0x0270, {0});
    std::string gap;
    CHECK(r.Submit(r.ch, gap), "unknown registers: %s", gap.c_str());
    CHECK(told.size() == 2 && told[0].find("3D method 0x260") != std::string::npos && told[1].find("hardware register 0x400000") != std::string::npos, "each told once (%zu)", told.size());
}

} // namespace

int main() {
    GobLayout();
    HostMethods();
    InlineAndCopy();
    ThreeD();
    TwoD();
    CopyBetweenKinds();
    Refusals();
    Unknown();
    std::printf("gpu command processor: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
