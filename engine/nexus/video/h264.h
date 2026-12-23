// SPDX-License-Identifier: GPL-3.0-or-later
// H.264 pictures (Baseline, Main and High profile: 8 bits, 4:2:0, frames), as the console's video decoder takes them:
// the game's software reads the stream's parameter sets and keeps the reference pictures, and hands over the
// parameters, the references and the slices of one picture. Written from ITU-T H.264. Original NEXUS code (the
// numbers of the entropy coding tables: h264_tables.inc).
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "common/types.h"

namespace nexus::video {

struct Mv {
    i16 x = 0, y = 0;
    bool operator==(const Mv&) const = default;
};

// A decoded picture, and what later pictures need of its motion.
struct H264Picture {
    u32 mb_width = 0, mb_height = 0;
    std::vector<u8> plane[3]; // Y, Cb, Cr: 16 (8) bytes a macroblock, no padding
    i32 poc = 0;              // of the frame: the smaller of its fields'
    bool long_term = false;   // as the picture being decoded sees it
    // by 4x4 block in raster order; reference index and identity by 8x8 block (index -1: not used, or intra)
    std::vector<Mv> mv[2];
    std::vector<i8> ref[2];
    std::vector<const H264Picture*> ref_picture[2];
    void Allocate(u32 mbw, u32 mbh);
    u32 stride(int p) const { return p ? mb_width * 8 : mb_width * 16; }
};

struct H264Params {
    u32 mb_width = 0, mb_height = 0;
    u32 log2_max_frame_num = 4, log2_max_poc_lsb = 4;
    u32 poc_type = 0;
    bool delta_pic_order_always_zero = false, frame_mbs_only = true, direct_8x8_inference = false;
    bool cabac = false, pic_order_present = false, weighted_pred = false, deblocking_control_present = false;
    bool constrained_intra_pred = false, redundant_pic_cnt_present = false, transform_8x8_mode = false;
    u32 weighted_bipred_idc = 0;
    u32 num_ref_idx_default[2] = {1, 1};
    i32 pic_init_qp = 26, chroma_qp_offset[2] = {0, 0};
    u8 scaling4[6][16], scaling8[2][64]; // raster order; all 16 when the stream has none
    // the picture
    u32 frame_num = 0;
    i32 poc[2] = {0, 0};
    struct Reference {
        std::shared_ptr<H264Picture> picture; // null: not in use
        bool long_term = false;
        i32 frame_idx = 0; // frame_num, or the long-term index
        i32 poc[2] = {0, 0};
    } dpb[16];
    H264Params();
};

// Decodes the slices in `data` (NAL units with start codes) into `out`, which is allocated here. Returns why it could
// not, or an empty string; a damaged stream leaves what was decoded until then.
std::string DecodeH264(const H264Params& p, const u8* data, size_t size, H264Picture& out);

} // namespace nexus::video
