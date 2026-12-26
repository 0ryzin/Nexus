// SPDX-License-Identifier: GPL-3.0-or-later
// What a game's own software does before it gives a film to the video decoder: parameter sets, picture order,
// reference marking (ITU-T H.264 7.3.2, 8.2.1, 8.2.5), frames only. Used by film players that bring whole frames (movie.cpp) and by the decoder's tests.
#pragma once

#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "video/h264.h"

namespace nexus::video {

class H264Stream {
public:
    // Pictures in decoding order. A picture of size 0 of a second "IDR period" never comes before one of the first.
    struct Out { std::shared_ptr<video::H264Picture> picture; u32 period; i32 poc; };
    std::vector<Out> pictures;
    u32 crop_w = 0, crop_h = 0; // luma size to show
    std::function<void(const video::H264Params&, const std::vector<u8>&)> on_picture; // before each is decoded
    std::function<void(const std::shared_ptr<video::H264Picture>&)> on_decoded;

    std::string Decode(const std::vector<u8>& s) {
        std::vector<std::pair<size_t, size_t>> nals;
        for (size_t i = 0; i + 3 <= s.size(); ++i)
            if (!s[i] && !s[i + 1] && s[i + 2] == 1) { if (!nals.empty()) nals.back().second = i; nals.push_back({i + 3, s.size()}); i += 2; }
        for (auto [a, b] : nals) {
            if (a >= b) continue;
            const u32 type = s[a] & 31;
            Bits r(s, a + 1, b);
            if (type == 7) Sps(r);
            else if (type == 8) Pps(r, b);
            else if (type == 1 || type == 5) {
                if (std::string e = Slice(s, a, b, r); !e.empty()) return e;
            }
        }
        return Finish();
    }

    u32 Depth() const { return refs_ > 1 ? 2 : 0; } // pictures that may come between one and those shown before it

private:
    struct Bits {
        std::vector<u8> d;
        size_t p = 0;
        Bits(const std::vector<u8>& s, size_t a, size_t b) { for (size_t i = a; i < b; ++i) { if (s[i] == 3 && i >= a + 2 && !s[i - 1] && !s[i - 2]) continue; d.push_back(s[i]); } }
        u32 Bit() { const u32 v = p / 8 < d.size() ? d[p / 8] >> (7 - p % 8) & 1 : 0; ++p; return v; }
        u32 Get(u32 n) { u32 v = 0; while (n--) v = v << 1 | Bit(); return v; }
        u32 Ue() { u32 z = 0; while (!Bit() && z < 32) ++z; return (1u << z) - 1 + Get(z); }
        i32 Se() { const u32 k = Ue(); return k & 1 ? static_cast<i32>(k / 2 + 1) : -static_cast<i32>(k / 2); }
        bool More() const { size_t e = d.size(); while (e && !d[e - 1]) --e; if (!e) return false; u32 t = 0; while (!(d[e - 1] >> t & 1)) ++t; return p < e * 8 - t - 1; }
    };
    struct SpsInfo {
        video::H264Params p;
        bool matrix = false;
        u32 refs = 0;
        i32 offset_non_ref = 0;
        std::vector<i32> cycle;
        i32 offset_top_bottom = 0;
        u32 w = 0, h = 0;
        u8 s4[6][16], s8[2][64]; // zigzag order
    };
    struct PpsInfo { u32 sps = 0; video::H264Params p; };
    struct Ref { std::shared_ptr<video::H264Picture> picture; bool used = false, lt = false; i32 num = 0; i32 poc[2]; };

    static constexpr u8 kZ4[16] = {0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15};
    static constexpr u8 kZ8[64] = {0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28,
                                   35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};
    // Scaling lists (7.3.2.1.1.1) with the fall-back rules; `f`: what an absent first list is.
    static void Lists(Bits& r, u32 count, u8 s4[6][16], u8 s8[2][64], const u8 f4[2][16], const u8 f8[2][64]) {
        static constexpr u8 kIntra4[16] = {6, 13, 13, 20, 20, 20, 28, 28, 28, 28, 32, 32, 32, 37, 37, 42}, kInter4[16] = {10, 14, 14, 20, 20, 20, 24, 24, 24, 24, 27, 27, 27, 30, 30, 34};
        static constexpr u8 kIntra8[64] = {6,  10, 10, 13, 11, 13, 16, 16, 16, 16, 18, 18, 18, 18, 18, 23, 23, 23, 23, 23, 23, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27,
                                           27, 27, 27, 27, 29, 29, 29, 29, 29, 29, 29, 31, 31, 31, 31, 31, 31, 33, 33, 33, 33, 33, 36, 36, 36, 36, 38, 38, 38, 40, 40, 42};
        static constexpr u8 kInter8[64] = {9,  13, 13, 15, 13, 15, 17, 17, 17, 17, 19, 19, 19, 19, 19, 21, 21, 21, 21, 21, 21, 22, 22, 22, 22, 22, 22, 22, 24, 24, 24, 24,
                                           24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27, 27, 27, 28, 28, 28, 28, 28, 30, 30, 30, 30, 32, 32, 32, 33, 33, 35};
        const auto read = [&](u8* out, u32 n, const u8* fallback, const u8* standard) {
            if (!r.Bit()) { std::copy(fallback, fallback + n, out); return; }
            i32 last = 8, next = 8;
            for (u32 j = 0; j < n; ++j) {
                if (next) { next = (last + r.Se() + 256) % 256; if (!j && !next) { std::copy(standard, standard + n, out); return; } }
                last = out[j] = static_cast<u8>(next ? next : last);
            }
        };
        for (u32 i = 0; i < 6; ++i) read(s4[i], 16, i % 3 ? s4[i - 1] : f4[i / 3], i < 3 ? kIntra4 : kInter4);
        for (u32 i = 6; i < 8; ++i) { if (i < count) read(s8[i - 6], 64, f8[i - 6], i == 6 ? kIntra8 : kInter8); else std::copy(f8[i - 6], f8[i - 6] + 64, s8[i - 6]); }
    }
    static void Defaults(u8 f4[2][16], u8 f8[2][64]) { // fall-back rule A
        static constexpr u8 a[16] = {6, 13, 13, 20, 20, 20, 28, 28, 28, 28, 32, 32, 32, 37, 37, 42}, b[16] = {10, 14, 14, 20, 20, 20, 24, 24, 24, 24, 27, 27, 27, 30, 30, 34};
        std::copy(a, a + 16, f4[0]); std::copy(b, b + 16, f4[1]);
        static constexpr u8 c[64] = {6,  10, 10, 13, 11, 13, 16, 16, 16, 16, 18, 18, 18, 18, 18, 23, 23, 23, 23, 23, 23, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27,
                                     27, 27, 27, 27, 29, 29, 29, 29, 29, 29, 29, 31, 31, 31, 31, 31, 31, 33, 33, 33, 33, 33, 36, 36, 36, 36, 38, 38, 38, 40, 40, 42};
        static constexpr u8 d[64] = {9,  13, 13, 15, 13, 15, 17, 17, 17, 17, 19, 19, 19, 19, 19, 21, 21, 21, 21, 21, 21, 22, 22, 22, 22, 22, 22, 22, 24, 24, 24, 24,
                                     24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27, 27, 27, 28, 28, 28, 28, 28, 30, 30, 30, 30, 32, 32, 32, 33, 33, 35};
        std::copy(c, c + 64, f8[0]); std::copy(d, d + 64, f8[1]);
    }

    void Sps(Bits& r) {
        SpsInfo s;
        const u32 profile = r.Get(8);
        r.Get(16);
        const u32 id = r.Ue();
        std::fill(&s.s4[0][0], &s.s4[0][0] + 96, u8{16});
        std::fill(&s.s8[0][0], &s.s8[0][0] + 128, u8{16});
        if (profile == 100 || profile == 110 || profile == 122 || profile == 244) {
            const u32 chroma = r.Ue();
            if (chroma == 3) r.Bit();
            r.Ue(); r.Ue(); r.Bit();
            if ((s.matrix = r.Bit())) { u8 f4[2][16], f8[2][64]; Defaults(f4, f8); Lists(r, 8, s.s4, s.s8, f4, f8); }
        }
        auto& p = s.p;
        p.log2_max_frame_num = r.Ue() + 4;
        p.poc_type = r.Ue();
        if (p.poc_type == 0) p.log2_max_poc_lsb = r.Ue() + 4;
        else if (p.poc_type == 1) {
            p.delta_pic_order_always_zero = r.Bit();
            s.offset_non_ref = r.Se();
            s.offset_top_bottom = r.Se();
            for (u32 n = r.Ue(); n; --n) s.cycle.push_back(r.Se());
        }
        s.refs = r.Ue();
        r.Bit();
        p.mb_width = r.Ue() + 1;
        p.mb_height = r.Ue() + 1;
        p.frame_mbs_only = r.Bit();
        if (!p.frame_mbs_only) { r.Bit(); p.mb_height *= 2; }
        p.direct_8x8_inference = r.Bit();
        s.w = p.mb_width * 16; s.h = p.mb_height * 16;
        if (r.Bit()) { const u32 a = r.Ue(), b = r.Ue(), c = r.Ue(), d = r.Ue(); s.w -= 2 * (a + b); s.h -= 2 * (c + d); }
        sps_[id] = s;
    }
    void Pps(Bits& r, size_t) {
        const u32 id = r.Ue();
        PpsInfo q;
        q.sps = r.Ue();
        const SpsInfo& s = sps_[q.sps];
        auto& p = q.p;
        p = s.p;
        p.cabac = r.Bit();
        p.pic_order_present = r.Bit();
        r.Ue();
        p.num_ref_idx_default[0] = r.Ue() + 1;
        p.num_ref_idx_default[1] = r.Ue() + 1;
        p.weighted_pred = r.Bit();
        p.weighted_bipred_idc = r.Get(2);
        p.pic_init_qp = 26 + r.Se();
        r.Se();
        p.chroma_qp_offset[0] = p.chroma_qp_offset[1] = r.Se();
        p.deblocking_control_present = r.Bit();
        p.constrained_intra_pred = r.Bit();
        p.redundant_pic_cnt_present = r.Bit();
        u8 s4[6][16], s8[2][64];
        std::copy(&s.s4[0][0], &s.s4[0][0] + 96, &s4[0][0]);
        std::copy(&s.s8[0][0], &s.s8[0][0] + 128, &s8[0][0]);
        if (r.More()) {
            p.transform_8x8_mode = r.Bit();
            if (r.Bit()) {
                u8 f4[2][16], f8[2][64];
                Defaults(f4, f8);
                if (s.matrix) { for (int i = 0; i < 2; ++i) { std::copy(s.s4[i * 3], s.s4[i * 3] + 16, f4[i]); std::copy(s.s8[i], s.s8[i] + 64, f8[i]); } }
                Lists(r, 6 + 2 * p.transform_8x8_mode, s4, s8, f4, f8);
            }
            p.chroma_qp_offset[1] = r.Se();
        }
        for (int l = 0; l < 6; ++l) for (int i = 0; i < 16; ++i) p.scaling4[l][kZ4[i]] = s4[l][i];
        for (int l = 0; l < 2; ++l) for (int i = 0; i < 64; ++i) p.scaling8[l][kZ8[i]] = s8[l][i];
        pps_[id] = q;
    }

    std::string Slice(const std::vector<u8>& s, size_t a, size_t b, Bits& r) {
        const u32 ref_idc = s[a] >> 5 & 3;
        const bool idr = (s[a] & 31) == 5;
        const u32 first = r.Ue(), type = r.Ue() % 5;
        const PpsInfo& q = pps_[r.Ue()];
        if (first == 0) {
            if (std::string e = Finish(); !e.empty()) return e;
            const SpsInfo& sp = sps_[q.sps];
            crop_w = sp.w; crop_h = sp.h;
            cur_ = q.p;
            idr_ = idr;
            ref_idc_ = ref_idc;
            mmco_.clear();
            refs_ = sp.refs;
            cur_.frame_num = r.Get(cur_.log2_max_frame_num);
            if (!cur_.frame_mbs_only && r.Bit()) return "field pictures";
            if (idr) { r.Ue(); for (auto& d : dpb_) d = {}; if (any_) ++period_; }
            Order(r, sp);
            if (cur_.redundant_pic_cnt_present) r.Ue();
            if (type == 1) r.Bit();
            if (type != 2) {
                u32 n[2] = {cur_.num_ref_idx_default[0], type == 1 ? cur_.num_ref_idx_default[1] : 0};
                if (r.Bit()) { n[0] = r.Ue() + 1; if (type == 1) n[1] = r.Ue() + 1; }
                for (u32 l = 0; l < (type == 1 ? 2u : 1u); ++l) if (r.Bit()) while (r.Ue() != 3) r.Ue();
                if ((cur_.weighted_pred && type == 0) || (cur_.weighted_bipred_idc == 1 && type == 1)) {
                    r.Ue(); r.Ue();
                    for (u32 l = 0; l < (type == 1 ? 2u : 1u); ++l) for (u32 i = 0; i < n[l]; ++i) { if (r.Bit()) { r.Se(); r.Se(); } if (r.Bit()) { r.Se(); r.Se(); r.Se(); r.Se(); } }
                }
            }
            if (ref_idc) {
                if (idr) { r.Bit(); idr_lt_ = r.Bit(); }
                else if (r.Bit())
                    for (u32 op; (op = r.Ue()) != 0;) { Mark m{op, 0, 0}; if (op != 5) m.a = r.Ue(); if (op == 3) m.b = r.Ue(); mmco_.push_back(m); }
            }
        }
        data_.insert(data_.end(), {0, 0, 1});
        data_.insert(data_.end(), s.begin() + static_cast<ptrdiff_t>(a), s.begin() + static_cast<ptrdiff_t>(b));
        return {};
    }
    void Order(Bits& r, const SpsInfo& sp) { // 8.2.1
        const i32 max_num = 1 << cur_.log2_max_frame_num, num = static_cast<i32>(cur_.frame_num);
        if (cur_.poc_type == 0) {
            const i32 lsb = static_cast<i32>(r.Get(cur_.log2_max_poc_lsb)), max = 1 << cur_.log2_max_poc_lsb;
            if (idr_) prev_msb_ = prev_lsb_ = 0;
            const i32 msb = lsb < prev_lsb_ && prev_lsb_ - lsb >= max / 2 ? prev_msb_ + max : lsb > prev_lsb_ && lsb - prev_lsb_ > max / 2 ? prev_msb_ - max : prev_msb_;
            cur_.poc[0] = msb + lsb;
            cur_.poc[1] = cur_.poc[0] + (cur_.pic_order_present ? r.Se() : 0);
            if (ref_idc_) { prev_msb_ = msb; prev_lsb_ = lsb; }
            return;
        }
        i32 d0 = 0, d1 = 0;
        if (cur_.poc_type == 1 && !cur_.delta_pic_order_always_zero) { d0 = r.Se(); if (cur_.pic_order_present) d1 = r.Se(); }
        offset_ = idr_ ? 0 : prev_num_ > num ? offset_ + max_num : offset_;
        prev_num_ = num;
        if (cur_.poc_type == 2) { cur_.poc[0] = cur_.poc[1] = idr_ ? 0 : 2 * (offset_ + num) - !ref_idc_; return; }
        const i32 n = static_cast<i32>(sp.cycle.size());
        i32 abs = n ? offset_ + num : 0, expected = 0;
        if (!ref_idc_ && abs > 0) --abs;
        if (abs > 0) {
            i32 sum = 0;
            for (i32 v : sp.cycle) sum += v;
            expected = (abs - 1) / n * sum;
            for (i32 i = 0; i <= (abs - 1) % n; ++i) expected += sp.cycle[static_cast<size_t>(i)];
        }
        if (!ref_idc_) expected += sp.offset_non_ref;
        cur_.poc[0] = expected + d0;
        cur_.poc[1] = cur_.poc[0] + sp.offset_top_bottom + d1;
    }
    std::string Finish() {
        if (data_.empty()) return {};
        for (size_t i = 0; i < 16; ++i) { auto& d = cur_.dpb[i]; d = {}; if (dpb_[i].used) { d.picture = dpb_[i].picture; d.long_term = dpb_[i].lt; d.frame_idx = dpb_[i].num; d.poc[0] = dpb_[i].poc[0]; d.poc[1] = dpb_[i].poc[1]; } }
        if (on_picture) on_picture(cur_, data_);
        auto pic = std::make_shared<video::H264Picture>();
        const std::string e = video::DecodeH264(cur_, data_.data(), data_.size(), *pic);
        data_.clear();
        if (!e.empty()) return "picture " + std::to_string(pictures.size()) + ": " + e;
        if (on_decoded) on_decoded(pic);
        any_ = true;
        pictures.push_back({pic, period_, std::min(cur_.poc[0], cur_.poc[1])});
        if (!ref_idc_) return {};
        // 8.2.5
        const i32 max_num = 1 << cur_.log2_max_frame_num, num = static_cast<i32>(cur_.frame_num);
        const auto pic_num = [&](const Ref& d) { return d.num > num ? d.num - max_num : d.num; };
        bool lt = false;
        i32 lt_index = 0;
        if (idr_) lt = idr_lt_;
        else if (mmco_.empty()) {
            u32 used = 0;
            Ref* oldest = nullptr;
            for (auto& d : dpb_) if (d.used) { ++used; if (!d.lt && (!oldest || pic_num(d) < pic_num(*oldest))) oldest = &d; }
            if (used >= std::max(refs_, 1u) && oldest) *oldest = {};
        }
        for (const Mark& m : mmco_) {
            const i32 target = num - static_cast<i32>(m.a) - 1;
            for (auto& d : dpb_) {
                if (!d.used) continue;
                if (m.op == 1 && !d.lt && pic_num(d) == target) d = {};
                else if (m.op == 2 && d.lt && d.num == static_cast<i32>(m.a)) d = {};
                else if (m.op == 3 && d.lt && d.num == static_cast<i32>(m.b)) d = {};
                else if (m.op == 4 && d.lt && d.num >= static_cast<i32>(m.a)) d = {};
                else if (m.op == 5) d = {};
                else if (m.op == 6 && d.lt && d.num == static_cast<i32>(m.a)) d = {};
            }
            if (m.op == 3) for (auto& d : dpb_) if (d.used && !d.lt && pic_num(d) == target) { d.lt = true; d.num = static_cast<i32>(m.b); }
            if (m.op == 5) { cur_.frame_num = 0; const i32 low = std::min(cur_.poc[0], cur_.poc[1]); cur_.poc[0] -= low; cur_.poc[1] -= low; prev_msb_ = 0; prev_lsb_ = cur_.poc[0]; offset_ = 0; prev_num_ = 0; ++period_; }
            if (m.op == 6) { lt = true; lt_index = static_cast<i32>(m.a); }
        }
        for (auto& d : dpb_) if (!d.used) { d = {pic, true, lt, lt ? lt_index : static_cast<i32>(cur_.frame_num), {cur_.poc[0], cur_.poc[1]}}; break; }
        return {};
    }

    struct Mark { u32 op, a, b; };
    std::map<u32, SpsInfo> sps_;
    std::map<u32, PpsInfo> pps_;
    video::H264Params cur_;
    std::vector<u8> data_;
    std::vector<Mark> mmco_;
    Ref dpb_[16];
    bool idr_ = false, idr_lt_ = false, any_ = false;
    u32 ref_idc_ = 0, period_ = 0, refs_ = 0;
    i32 prev_msb_ = 0, prev_lsb_ = 0, offset_ = 0, prev_num_ = 0;
};

} // namespace nexus::video
