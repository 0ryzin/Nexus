// SPDX-License-Identifier: GPL-3.0-or-later
// The other side of video/nvdec.cpp for its tests: what a program's driver writes for one picture (nvdec_h264_pic_s,
// nvdec_vp9_pic_s and nvdec_vp9EntropyProbs_t of open-gpu-doc's nvdec_drv.h, by offsets).
#pragma once

#include <cstring>
#include <vector>

#include "video/h264.h"
#include "video/vp9.h"

namespace nexus::test {

struct Bytes {
    std::vector<u8> d;
    explicit Bytes(size_t n) : d(n) {}
    void W(size_t at, u32 v) { std::memcpy(&d[at], &v, 4); }
    void H(size_t at, u32 v) { const u16 h = static_cast<u16>(v); std::memcpy(&d[at], &h, 2); }
    void B(size_t at, i32 v) { d[at] = static_cast<u8>(v); }
    void Copy(size_t at, const void* p, size_t n) { std::memcpy(&d[at], p, n); }
};

// `index`: which surface each reference picture is in, by entry of the picture buffer.
inline Bytes H264Setup(const video::H264Params& p, u32 stream, u32 pitch, u32 current, const u32 (&index)[16]) {
    Bytes b(0x2FC);
    b.W(0x48, stream);
    b.W(0x4C, 1);
    b.W(0x58, p.log2_max_poc_lsb - 4);
    b.W(0x5C, p.delta_pic_order_always_zero);
    b.W(0x60, p.frame_mbs_only);
    b.W(0x64, p.mb_width);
    b.W(0x68, p.mb_height);
    b.W(0x70, p.cabac);
    b.W(0x74, p.pic_order_present);
    b.W(0x78, p.num_ref_idx_default[0] - 1);
    b.W(0x7C, p.num_ref_idx_default[1] - 1);
    b.W(0x80, p.deblocking_control_present);
    b.W(0x84, p.redundant_pic_cnt_present);
    b.W(0x88, p.transform_8x8_mode);
    b.W(0x8C, pitch);
    b.W(0x90, pitch);
    b.W(0xB0, u32{p.direct_8x8_inference} << 1 | u32{p.weighted_pred} << 2 | u32{p.constrained_intra_pred} << 3 | (p.log2_max_frame_num - 4) << 8 | 1u << 12 | p.poc_type << 14 |
                  (static_cast<u32>(p.pic_init_qp - 26) & 63) << 16 | (static_cast<u32>(p.chroma_qp_offset[0]) & 31) << 22 | (static_cast<u32>(p.chroma_qp_offset[1]) & 31) << 27);
    b.W(0xB4, p.weighted_bipred_idc | current << 2 | current << 9 | p.frame_num << 14);
    b.W(0xB8, static_cast<u32>(p.poc[0]));
    b.W(0xBC, static_cast<u32>(p.poc[1]));
    for (size_t i = 0; i < 16; ++i) {
        const auto& d = p.dpb[i];
        if (!d.picture) continue;
        b.W(0xC0 + i * 16, index[i] | index[i] << 7 | 3u << 12 | u32{d.long_term} << 14);
        b.W(0xC4 + i * 16, static_cast<u32>(d.poc[0]));
        b.W(0xC8 + i * 16, static_cast<u32>(d.poc[1]));
        b.W(0xCC + i * 16, static_cast<u32>(d.frame_idx));
    }
    b.Copy(0x1C0, p.scaling4, 96);
    b.Copy(0x220, p.scaling8, 128);
    return b;
}

inline Bytes Vp9Setup(const video::Vp9Params& p, u32 stream, bool after_key, bool after_shown, bool resilient) {
    Bytes b(0x100);
    b.W(0x30, stream);
    const auto pitch = [](u32 w) { return (w + 63) & ~63u; };
    for (size_t i = 0; i < 3; ++i)
        if (p.ref[i]) { b.H(0x48 + i * 8, p.ref[i]->width); b.H(0x4A + i * 8, p.ref[i]->height); b.H(0x4C + i * 8, pitch(p.ref[i]->width)); b.H(0x4E + i * 8, pitch(p.ref[i]->width)); }
    b.H(0x60, p.width);
    b.H(0x62, p.height);
    b.H(0x64, pitch(p.width));
    b.H(0x66, pitch(p.width));
    const bool resized = p.ref[0] && !p.prev_motion && !after_key && after_shown && !resilient;
    b.B(0x68, p.key_frame | after_key << 1 | resized << 2 | resilient << 3 | after_shown << 4 | p.intra_only << 5);
    for (size_t i = 0; i < 4; ++i) b.B(0x6C + i, p.sign_bias[i]);
    b.B(0x70, static_cast<i32>(p.filter_level));
    b.B(0x71, static_cast<i32>(p.sharpness));
    b.B(0x72, static_cast<i32>(p.q_index));
    b.B(0x73, p.y_dc_delta);
    b.B(0x74, p.uv_ac_delta);
    b.B(0x75, p.uv_dc_delta);
    b.B(0x76, p.lossless);
    b.B(0x77, static_cast<i32>(p.tx_mode));
    b.B(0x78, p.high_precision_mv);
    static constexpr u8 kFilter[5] = {1, 0, 2, 3, 4};
    b.B(0x79, kFilter[p.interp_filter]);
    b.B(0x7A, static_cast<i32>(p.reference_mode));
    b.B(0x7B, p.comp_fixed_ref);
    b.B(0x7C, p.comp_var_ref[0]);
    b.B(0x7D, p.comp_var_ref[1]);
    b.B(0x7E, static_cast<i32>(p.log2_tile_cols));
    b.B(0x7F, static_cast<i32>(p.log2_tile_rows));
    b.B(0x80, p.seg_enabled);
    b.B(0x81, p.seg_update_map);
    b.B(0x82, p.seg_temporal);
    b.B(0x83, p.seg_absolute);
    for (size_t s = 0; s < 8; ++s) for (size_t f = 0; f < 4; ++f) { b.B(0x84 + s * 4 + f, p.seg_feature[s][f]); b.H(0xA4 + s * 8 + f * 2, static_cast<u16>(p.seg_data[s][f])); }
    b.B(0xE4, p.lf_deltas);
    for (size_t i = 0; i < 4; ++i) b.B(0xE5 + i, p.ref_deltas[i]);
    for (size_t i = 0; i < 2; ++i) b.B(0xE9 + i, p.mode_deltas[i]);
    return b;
}
inline Bytes Vp9ProbTable(const video::Vp9Params& p, const video::Vp9Probs& q) {
    Bytes b(0xEA0);
    b.Copy(0x387, p.seg_tree, 7);
    b.Copy(0x38E, p.seg_pred, 3);
    const size_t a = 0x400;
    for (size_t i = 0; i < 7; ++i) b.Copy(a + i * 4, q.inter_mode[i], 3);
    b.Copy(a + 0x1C, q.intra_inter, 4);
    for (size_t i = 0; i < 10; ++i) { b.Copy(a + 0x20 + i * 8, q.uv_mode[i], 8); b.B(a + 0x120 + i, q.uv_mode[i][8]); }
    b.Copy(a + 0x70, q.tx8, 2);
    b.Copy(a + 0x72, q.tx16, 4);
    b.Copy(a + 0x76, q.tx32, 6);
    for (size_t i = 0; i < 4; ++i) { b.B(a + 0x7C + i, q.y_mode[i][8]); b.Copy(a + 0x80 + i * 8, q.y_mode[i], 8); }
    for (size_t i = 0; i < 16; ++i) b.Copy(a + 0xE0 + i * 4, q.partition[i], 3);
    b.Copy(a + 0x12A, q.interp, 8);
    b.Copy(a + 0x132, q.comp_inter, 5);
    b.Copy(a + 0x137, q.skip, 3);
    b.Copy(a + 0x13B, q.mv.joints, 3);
    b.Copy(a + 0x13E, q.mv.sign, 2);
    b.Copy(a + 0x140, q.mv.class0, 2);
    b.Copy(a + 0x142, q.mv.fp, 6);
    b.Copy(a + 0x148, q.mv.class0_hp, 2);
    b.Copy(a + 0x14A, q.mv.hp, 2);
    b.Copy(a + 0x14C, q.mv.classes, 20);
    b.Copy(a + 0x160, q.mv.class0_fp, 12);
    b.Copy(a + 0x16C, q.mv.bits, 20);
    b.Copy(a + 0x180, q.single_ref, 10);
    b.Copy(a + 0x18A, q.comp_ref, 5);
    for (size_t t = 0; t < 4; ++t) for (size_t i = 0; i < 2; ++i) for (size_t j = 0; j < 2; ++j) for (size_t k = 0; k < 6; ++k) for (size_t l = 0; l < 6; ++l) b.Copy(a + 0x1A0 + (((t * 2 + i) * 2 + j) * 6 + k) * 24 + l * 4, q.coef[t][i][j][k][l], 3);
    return b;
}

} // namespace nexus::test
