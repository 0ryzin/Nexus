// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS texture descriptors: TIC/TSC decoding at open-gpu-doc's bit positions, and the layout of
// texture levels and layers (envytools' rules), checked against hand-worked examples.
#include <cstdio>

#include "gpu/texture.h"
#include "tic_tsc.h"

using namespace nexus;
using namespace nexus::gpu;

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } while (0)

int main() {
    { // header fields
        auto t = tic_tsc::BlockLinear(0x08, 2, 0x123456600ull, 300, 200, 5, 4, 7, 9);
        t.Set(150, 150, 1).Set(227, 224, 2);
        const TextureHeader h = DecodeTic(t.w);
        CHECK(h.components == 0x08 && h.r_type == 2 && h.a_type == 2, "components and types");
        CHECK(h.source[0] == 2 && h.source[1] == 3 && h.source[2] == 4 && h.source[3] == 5, "sources");
        CHECK(h.version == TicVersion::BlockLinear && h.address == 0x123456600ull, "block-linear address %llx", (unsigned long long)h.address);
        CHECK(h.width == 300 && h.height == 200 && h.depth == 9 && h.type == TicType::D2Array, "size and type");
        CHECK(h.block_height_log2 == 4 && h.max_mip_level == 7 && h.srgb && h.normalized_coords, "block height, levels, sRGB, normalised");
        CHECK(h.view_min_mip == 2 && h.view_max_mip == 7, "view levels");
        const auto p = tic_tsc::Pitch(0x0f, 7, 0x12345660ull, 10, 20, 0x140);
        const TextureHeader q = DecodeTic(p.w);
        CHECK(q.version == TicVersion::Pitch && q.address == 0x12345660ull && q.pitch == 0x140 && q.r_type == 7, "pitch header");
    }
    { // sampler fields
        auto s = tic_tsc::Sampler(2, 1, 3, 3, 0x480);
        s.Set(9, 9, 1).Set(12, 10, 6).Set(22, 20, 4).Set(56, 44, 0x1F80).Set(75, 64, 0x120);
        s.w[4] = 0x3F800000; s.w[7] = 0x3F000000;
        const SamplerState t = DecodeTsc(s.w);
        CHECK(t.address_u == 3 && t.address_v == 3 && t.address_p == 3, "address modes");
        CHECK(t.depth_compare && t.compare_func == 6 && t.max_anisotropy == 4, "compare, anisotropy");
        CHECK(t.mag_filter == 2 && t.min_filter == 1 && t.mip_filter == 3, "filters");
        CHECK(t.mip_lod_bias == 0x1F80 && t.min_lod_clamp == 0x120 && t.max_lod_clamp == 0x480, "level fields");
        CHECK(t.border[0] == 1.0f && t.border[3] == 0.5f, "border colour");
    }
    { // a 64x64 A8B8G8R8 2D texture, block height 16 GOBs, three levels (worked by hand from envytools' rules):
      // level 0: 256 bytes x 64 rows, blocks auto-sized to 8 GOBs (64 rows): 4 blocks of 4096 bytes = 16384
      // level 1: 128 x 32 rows: 4 GOBs (32 rows), 2 blocks of 2048 = 4096, at 16384
      // level 2: 64 x 16 rows: 2 GOBs, 1 block of 1024, at 20480; 21504 bytes, a layer 24576 (4096-aligned)
        const auto t = tic_tsc::BlockLinear(0x08, 2, 0x10000, 64, 64, 5, 4, 2, 3);
        TextureLayout l;
        std::string why;
        CHECK(LayoutTexture(DecodeTic(t.w), TextureComponents(0x08), l, why), "layout: %s", why.c_str());
        CHECK(l.levels == 3 && l.layers == 3, "levels and layers");
        if (l.level.size() == 3) {
            CHECK(l.level[0].offset == 0 && l.level[0].bytes == 16384 && l.level[0].bl.block_height_log2 == 3, "level 0");
            CHECK(l.level[1].offset == 16384 && l.level[1].bytes == 4096 && l.level[1].bl.block_height_log2 == 2 && l.level[1].width == 32, "level 1");
            CHECK(l.level[2].offset == 20480 && l.level[2].bytes == 1024 && l.level[2].bl.block_height_log2 == 1 && l.level[2].height == 16, "level 2");
        }
        CHECK(l.layer_stride == 24576 && l.total_bytes == 2 * 24576 + 21504, "layer stride %llu, total %llu", (unsigned long long)l.layer_stride, (unsigned long long)l.total_bytes);
    }
    { // more levels than a 4x8 texture has: four count (8, 4, 2, 1), in the place that all of them take
        TextureLayout l, right;
        std::string why;
        CHECK(LayoutTexture(DecodeTic(tic_tsc::BlockLinear(0x08, 2, 0x10000, 4, 8, 1, 0, 9).w), TextureComponents(0x08), l, why) && l.levels == 4 && l.level.size() == 4, "too many levels: %u %s", l.levels, why.c_str());
        CHECK(LayoutTexture(DecodeTic(tic_tsc::BlockLinear(0x08, 2, 0x10000, 4, 8, 1, 0, 3).w), TextureComponents(0x08), right, why) && right.levels == 4 && l.level[3].offset == right.level[3].offset, "its own levels");
    }
    { // DXT1 130x66: 33 x 17 blocks of 8 bytes (264 bytes a row: 5 GOBs wide), block height 2 GOBs kept (17 rows > 8)
        const auto t = tic_tsc::BlockLinear(0x24, 2, 0x10000, 130, 66, 1, 1);
        TextureLayout l;
        std::string why;
        CHECK(LayoutTexture(DecodeTic(t.w), TextureComponents(0x24), l, why), "DXT1 layout: %s", why.c_str());
        if (!l.level.empty()) {
            const TextureLevel& v = l.level[0];
            CHECK(v.width_el == 33 && v.height_el == 17 && v.bl.width_bytes == 264 && v.bl.block_height_log2 == 1, "DXT1 elements");
            CHECK(v.bytes == 5ull * 2 * 1024, "DXT1 size: 5 x 2 blocks of 1024 bytes (%llu)", (unsigned long long)v.bytes);
            CHECK(v.Offset(32, 16, 0) == v.bl.Offset(256, 16), "DXT1 element offset");
        }
    }
    { // refused: pitch with levels, cube arrays, block width
        TextureLayout l;
        std::string why;
        auto p = tic_tsc::Pitch(0x08, 2, 0x1000, 16, 16, 64);
        p.Set(127, 124, 1);
        CHECK(!LayoutTexture(DecodeTic(p.w), TextureComponents(0x08), l, why) && why.find("pitch") != std::string::npos, "pitch with levels refused: %s", why.c_str());
        auto c = tic_tsc::BlockLinear(0x08, 2, 0x10000, 16, 16, 8, 0, 0, 3);
        CHECK(LayoutTexture(DecodeTic(c.w), TextureComponents(0x08), l, why) && l.layers == 18, "cube array of three cubes: 18 layers (%u)", l.layers);
        const TextureHeader bh = DecodeTic(tic_tsc::Buffer(0x0f, 4, 0x1234567890ull + 4, 0x12345).w);
        CHECK(bh.version == TicVersion::OneDBuffer && bh.type == TicType::D1Buffer && bh.address == 0x1234567894ull && bh.width == 0x12345,
              "texture buffer header: byte address and 32-bit width (%llx, %x)", (unsigned long long)bh.address, bh.width);
        CHECK(!LayoutTexture(bh, TextureComponents(0x0f), l, why), "a texture buffer has no image layout");
        auto w = tic_tsc::BlockLinear(0x08, 2, 0x10000, 16, 16);
        w.Set(98, 96, 1);
        CHECK(!LayoutTexture(DecodeTic(w.w), TextureComponents(0x08), l, why) && why.find("block width") != std::string::npos, "block width refused");
    }
    CHECK(AutoBlockHeight(5, 9) == 1 && AutoBlockHeight(5, 8) == 0 && AutoBlockHeight(5, 300) == 5 && AutoBlockDepth(3, 3) == 2, "auto-sizing");
    std::printf("texture: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
