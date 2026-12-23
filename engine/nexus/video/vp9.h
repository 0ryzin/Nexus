// SPDX-License-Identifier: GPL-3.0-or-later
// VP9 pictures (profile 0: 8 bits, 4:2:0), as the console's video decoder takes them: the game's software reads the
// frame header, keeps the reference pictures and the probabilities, and gets back how often each symbol came, from
// which it works out the next picture's probabilities. Written from the VP9 bitstream specification and checked
// against libvpx, whose tables it uses (vp9_tables.inc). Original NEXUS code.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "common/types.h"
#include "video/h264.h" // Mv

namespace nexus::video {

struct Vp9MvProbs {
    u8 joints[3], sign[2], classes[2][10], class0[2], bits[2][10], class0_fp[2][2][3], fp[2][3], class0_hp[2], hp[2];
};
struct Vp9Probs {
    u8 y_mode[4][9], uv_mode[10][9], partition[16][3], inter_mode[7][3], interp[4][2];
    u8 intra_inter[4], comp_inter[5], comp_ref[5], single_ref[5][2], skip[3];
    u8 tx8[2][1], tx16[2][2], tx32[2][3];
    u8 coef[4][2][2][6][6][3]; // by transform size, plane type, intra/inter, band, context
    Vp9MvProbs mv;
};
struct Vp9Counts {
    u32 y_mode[4][10], uv_mode[10][10], partition[16][4], inter_mode[7][4], interp[4][3];
    u32 intra_inter[4][2], comp_inter[5][2], comp_ref[5][2], single_ref[5][2][2], skip[3][2];
    u32 tx8[2][2], tx16[2][3], tx32[2][4];
    u32 coef[4][2][2][6][6][4]; // zero, one, more, end of block
    u32 eob_branch[4][2][2][6][6];
    u32 joints[4], sign[2][2], classes[2][11], class0[2][2], bits[2][10][2], class0_fp[2][2][4], fp[2][4], class0_hp[2][2], hp[2][2];
};

struct Vp9Picture {
    u32 width = 0, height = 0;
    std::vector<u8> plane[3]; // up to whole blocks of 64 (32) samples
    u32 mi_cols = 0, mi_rows = 0;
    struct Motion { Mv mv[2]; i8 ref[2] = {0, -1}; }; // by 8x8 block; ref 0: intra, 1..3: last, golden, altref
    std::vector<Motion> motion;
    std::vector<u8> segments; // by 8x8 block
    void Allocate(u32 w, u32 h);
    u32 stride(int p) const { return ((width + 63) & ~63u) >> (p ? 1 : 0); }
};

struct Vp9Params {
    u32 width = 0, height = 0;
    bool key_frame = false, intra_only = false;
    std::shared_ptr<const Vp9Picture> ref[3];       // last, golden, altref
    std::shared_ptr<const Vp9Picture> prev_motion;  // null: not used for this picture
    std::shared_ptr<const Vp9Picture> prev_segments; // null: all 0
    bool sign_bias[4] = {};
    u32 filter_level = 0, sharpness = 0;
    bool lf_deltas = false;
    i8 ref_deltas[4] = {}, mode_deltas[2] = {};
    u32 q_index = 0;
    i32 y_dc_delta = 0, uv_ac_delta = 0, uv_dc_delta = 0;
    bool lossless = false;
    u32 tx_mode = 0;        // 0..3: up to 4x4..32x32, 4: chosen by block
    bool high_precision_mv = false;
    u32 interp_filter = 0;  // 0 regular, 1 smooth, 2 sharp, 3 bilinear, 4 chosen by block
    u32 reference_mode = 0; // 0 single, 1 compound, 2 chosen by block
    u8 comp_fixed_ref = 0, comp_var_ref[2] = {};
    u32 log2_tile_cols = 0, log2_tile_rows = 0;
    bool seg_enabled = false, seg_update_map = false, seg_temporal = false, seg_absolute = false;
    u8 seg_tree[7] = {}, seg_pred[3] = {};
    bool seg_feature[8][4] = {}; // quantiser, filter level, reference, skip
    i16 seg_data[8][4] = {};
};

// Decodes the tiles in `data` (what follows both headers) into `out`, which is allocated here. Returns why it could not,
// or an empty string.
std::string DecodeVp9(const Vp9Params& p, const Vp9Probs& probs, const u8* data, size_t size, Vp9Picture& out, Vp9Counts& counts);

// The arithmetic decoder, for the headers too (a game's software reads those; here: the tests).
class Vp9Bool {
public:
    bool Start(const u8* d, size_t n) { d_ = d; end_ = d + n; value_ = 0; bits_ = -8; range_ = 255; Fill(); return n && !Read(128); }
    u32 Read(u32 p) {
        const u32 split = 1 + (((range_ - 1) * p) >> 8);
        const u64 at = u64{split} << bits_;
        u32 bit;
        if (value_ >= at) { value_ -= at; range_ -= split; bit = 1; }
        else { range_ = split; bit = 0; }
        const int shift = __builtin_clz(range_) - 24;
        range_ <<= shift;
        bits_ -= shift;
        if (bits_ < 0) Fill();
        return bit;
    }
    u32 Literal(u32 n) { u32 v = 0; while (n--) v = v << 1 | Read(128); return v; }

private:
    void Fill() { while (bits_ < 40) { value_ <<= 8; if (d_ < end_) value_ |= *d_++; bits_ += 8; } }
    const u8 *d_ = nullptr, *end_ = nullptr;
    u64 value_ = 0;
    int bits_ = 0; // of value_ below the eight that are compared with the range
    u32 range_ = 255;
};

} // namespace nexus::video
