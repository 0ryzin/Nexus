// SPDX-License-Identifier: GPL-3.0-or-later
// What a game's own software does before and after it gives a VP9 frame to the video decoder: the headers, the
// reference frames, the probabilities and their adaptation (VP9 bitstream specification). Used by film players that bring whole frames (movie.cpp) and by the decoder's tests.
#pragma once

#include <algorithm>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "video/vp9.h"

namespace nexus::video {

#include "video/vp9_defaults.inc"

class Vp9Stream {
public:
    std::vector<std::shared_ptr<const video::Vp9Picture>> shown;
    u32 decoded = 0;
    struct Frame_ { const std::shared_ptr<const video::Vp9Picture> (&kept)[8]; bool resilient, shown; };
    std::function<void(const video::Vp9Params&, const video::Vp9Probs&, const u8*, size_t, const std::shared_ptr<const video::Vp9Picture>&, const video::Vp9Counts&, const Frame_&)> on_picture; // after each

    std::string DecodeIvf(const std::vector<u8>& d) {
        const auto le = [&](size_t at) { return u32{d[at]} | u32{d[at + 1]} << 8 | u32{d[at + 2]} << 16 | u32{d[at + 3]} << 24; };
        for (size_t at = 32; at + 12 <= d.size();) {
            const size_t n = le(at);
            at += 12;
            if (at + n > d.size()) return "the file ends early";
            if (std::string e = Packet(d.data() + at, n); !e.empty()) return "picture " + std::to_string(decoded) + ": " + e;
            at += n;
        }
        return {};
    }
    std::string Packet(const u8* d, size_t n) { // one frame, or several with an index at the end
        if (!n) return {};
        const u8 last = d[n - 1];
        if ((last & 0xE0) == 0xC0) {
            const size_t count = (last & 7) + 1u, mag = (last >> 3 & 3) + 1u, index = 2 + mag * count;
            if (n >= index && d[n - index] == last) {
                const u8 *x = d + n - index + 1, *end = d + n - index;
                for (size_t k = 0; k < count; ++k) {
                    size_t size = 0;
                    for (size_t b = 0; b < mag; ++b) size |= size_t{*x++} << (8 * b);
                    if (size > static_cast<size_t>(end - d)) return "a frame index";
                    if (size) if (std::string e = Frame(d, size); !e.empty()) return e;
                    d += size;
                }
                return {};
            }
        }
        return Frame(d, n);
    }

private:
    using Probs = video::Vp9Probs;
    struct Bits {
        const u8* d; size_t n, p = 0;
        u32 Get(u32 k) { u32 v = 0; while (k--) { v = v << 1 | (p / 8 < n ? d[p / 8] >> (7 - p % 8) & 1u : 0u); ++p; } return v; }
        i32 Signed(u32 k) { const i32 v = static_cast<i32>(Get(k)); return Get(1) ? -v : v; }
    };
    static Probs Defaults() {
        Probs p;
        std::memcpy(p.y_mode, kIfY, 36); std::memcpy(p.uv_mode, kIfUv, 90); std::memcpy(p.partition, kPartition, 48);
        std::memcpy(p.inter_mode, kInterMode, 21); std::memcpy(p.interp, kInterp, 8); std::memcpy(p.intra_inter, kIntraInter, 4);
        std::memcpy(p.comp_inter, kCompInter, 5); std::memcpy(p.comp_ref, kCompRef, 5); std::memcpy(p.single_ref, kSingleRef, 10); std::memcpy(p.skip, kSkip, 3);
        static constexpr u8 t8[2] = {100, 66}, t16[4] = {20, 152, 15, 101}, t32[6] = {3, 136, 37, 5, 52, 13};
        std::memcpy(p.tx8, t8, 2); std::memcpy(p.tx16, t16, 4); std::memcpy(p.tx32, t32, 6);
        const u8* from[4] = {kCoef4, kCoef8, kCoef16, kCoef32};
        std::memset(p.coef, 0, sizeof p.coef);
        for (int t = 0; t < 4; ++t) for (int i = 0; i < 2; ++i) for (int j = 0; j < 2; ++j) for (int k = 0; k < 6; ++k) for (int l = 0; l < (k ? 6 : 3); ++l) for (int m = 0; m < 3; ++m) p.coef[t][i][j][k][l][m] = *from[t]++;
        static constexpr video::Vp9MvProbs mv = {{32, 64, 96}, {128, 128}, {{224, 144, 192, 168, 192, 176, 192, 198, 198, 245}, {216, 128, 176, 160, 176, 176, 192, 198, 198, 208}}, {216, 208},
            {{136, 140, 148, 160, 176, 192, 224, 234, 234, 240}, {136, 140, 148, 160, 176, 192, 224, 234, 234, 240}}, {{{128, 128, 64}, {96, 112, 64}}, {{128, 128, 64}, {96, 112, 64}}}, {{64, 96, 64}, {64, 96, 64}}, {160, 160}, {128, 128}};
        p.mv = mv;
        return p;
    }
    static void Update(video::Vp9Bool& b, u8& p) { // a changed probability (6.3.x diff_update_prob)
        if (!b.Read(252)) return;
        u32 v;
        if (!b.Read(128)) v = b.Literal(4);
        else if (!b.Read(128)) v = 16 + b.Literal(4);
        else if (!b.Read(128)) v = 32 + b.Literal(5);
        else { v = b.Literal(7); if (v >= 65) v = (v << 1) - 65 + b.Read(128); v += 64; }
        const int d = kInvMap[std::min(v, 254u)], m = p - 1;
        const auto near = [](int x, int c) { return x > 2 * c ? x : x & 1 ? c - ((x + 1) >> 1) : c + (x >> 1); };
        p = static_cast<u8>(m * 2 <= 255 ? 1 + near(d, m) : 255 - near(d, 254 - m));
    }
    template <typename T> static void UpdateAll(video::Vp9Bool& b, T& a) { for (size_t k = 0; k < sizeof a; ++k) Update(b, reinterpret_cast<u8*>(&a)[k]); }
    template <typename T> static void UpdateMv(video::Vp9Bool& b, T& a) { for (size_t k = 0; k < sizeof a; ++k) if (b.Read(252)) reinterpret_cast<u8*>(&a)[k] = static_cast<u8>(b.Literal(7) << 1 | 1); }

    static u8 Weigh(u8 pre, u32 a, u32 b, u32 sat, u32 most, bool table) {
        const u32 den = a + b;
        if (!den) return pre;
        const u32 prob = std::clamp<u32>(static_cast<u32>((u64{a} * 256 + den / 2) / den), 1, 255), count = std::min(den, sat);
        static constexpr u8 kFactor[21] = {0, 6, 12, 19, 25, 32, 38, 44, 51, 57, 64, 70, 76, 83, 89, 96, 102, 108, 115, 121, 128};
        const u32 f = table ? kFactor[count] : most * count / sat;
        return static_cast<u8>((pre * (256 - f) + prob * f + 128) >> 8);
    }
    static u8 Mode(u8 pre, const u32 c[2]) { return Weigh(pre, c[0], c[1], 20, 128, true); }
    static u32 Tree(const i8* tree, int i, const u8* pre, const u32* counts, u8* out) {
        const auto side = [&](int k) { return tree[k] > 0 ? Tree(tree, tree[k], pre, counts, out) : counts[-tree[k]]; };
        const u32 c[2] = {side(i), side(i + 1)};
        out[i >> 1] = Mode(pre[i >> 1], c);
        return c[0] + c[1];
    }
    void Adapt(Probs& p, const Probs& pre, const video::Vp9Counts& n, const video::Vp9Params& h) const {
        const bool intra = h.key_frame || h.intra_only;
        const u32 most = !intra && last_key_ ? 128 : 112;
        for (int t = 0; t < 4; ++t) for (int i = 0; i < 2; ++i) for (int j = 0; j < 2; ++j) for (int k = 0; k < 6; ++k) for (int l = 0; l < (k ? 6 : 3); ++l) {
            const u32* c = n.coef[t][i][j][k][l];
            const u8* q = pre.coef[t][i][j][k][l];
            u8* o = p.coef[t][i][j][k][l];
            o[0] = Weigh(q[0], c[3], n.eob_branch[t][i][j][k][l] - c[3], 24, most, false);
            o[1] = Weigh(q[1], c[0], c[1] + c[2], 24, most, false);
            o[2] = Weigh(q[2], c[1], c[2], 24, most, false);
        }
        if (intra) return;
        static constexpr i8 intra_tree[18] = {-0, 2, -9, 4, -1, 6, 8, 12, -2, 10, -4, -5, -3, 14, -8, 16, -6, -7}, inter_tree[6] = {-2, 2, -0, 4, -1, -3}, four[6] = {-0, 2, -1, 4, -2, -3}, three[4] = {-0, 2, -1, -2};
        static constexpr i8 classes[20] = {-0, 2, -1, 4, 6, 8, -2, -3, 10, 12, -4, -5, -6, 14, 16, 18, -7, -8, -9, -10};
        for (int i = 0; i < 4; ++i) p.intra_inter[i] = Mode(pre.intra_inter[i], n.intra_inter[i]);
        for (int i = 0; i < 5; ++i) { p.comp_inter[i] = Mode(pre.comp_inter[i], n.comp_inter[i]); p.comp_ref[i] = Mode(pre.comp_ref[i], n.comp_ref[i]); for (int j = 0; j < 2; ++j) p.single_ref[i][j] = Mode(pre.single_ref[i][j], n.single_ref[i][j]); }
        for (int i = 0; i < 7; ++i) Tree(inter_tree, 0, pre.inter_mode[i], n.inter_mode[i], p.inter_mode[i]);
        for (int i = 0; i < 4; ++i) Tree(intra_tree, 0, pre.y_mode[i], n.y_mode[i], p.y_mode[i]);
        for (int i = 0; i < 10; ++i) Tree(intra_tree, 0, pre.uv_mode[i], n.uv_mode[i], p.uv_mode[i]);
        for (int i = 0; i < 16; ++i) Tree(four, 0, pre.partition[i], n.partition[i], p.partition[i]);
        if (h.interp_filter == 4) for (int i = 0; i < 4; ++i) Tree(three, 0, pre.interp[i], n.interp[i], p.interp[i]);
        if (h.tx_mode == 4)
            for (int i = 0; i < 2; ++i) {
                p.tx8[i][0] = Mode(pre.tx8[i][0], n.tx8[i]);
                const u32* a = n.tx16[i];
                const u32 a0[2] = {a[0], a[1] + a[2]};
                p.tx16[i][0] = Mode(pre.tx16[i][0], a0); p.tx16[i][1] = Mode(pre.tx16[i][1], a + 1);
                const u32* b = n.tx32[i];
                const u32 b0[2] = {b[0], b[1] + b[2] + b[3]}, b1[2] = {b[1], b[2] + b[3]};
                p.tx32[i][0] = Mode(pre.tx32[i][0], b0); p.tx32[i][1] = Mode(pre.tx32[i][1], b1); p.tx32[i][2] = Mode(pre.tx32[i][2], b + 2);
            }
        for (int i = 0; i < 3; ++i) p.skip[i] = Mode(pre.skip[i], n.skip[i]);
        Tree(four, 0, pre.mv.joints, n.joints, p.mv.joints);
        for (int i = 0; i < 2; ++i) {
            p.mv.sign[i] = Mode(pre.mv.sign[i], n.sign[i]);
            Tree(classes, 0, pre.mv.classes[i], n.classes[i], p.mv.classes[i]);
            p.mv.class0[i] = Mode(pre.mv.class0[i], n.class0[i]);
            for (int j = 0; j < 10; ++j) p.mv.bits[i][j] = Mode(pre.mv.bits[i][j], n.bits[i][j]);
            for (int j = 0; j < 2; ++j) Tree(four, 0, pre.mv.class0_fp[i][j], n.class0_fp[i][j], p.mv.class0_fp[i][j]);
            Tree(four, 0, pre.mv.fp[i], n.fp[i], p.mv.fp[i]);
            if (h.high_precision_mv) { p.mv.class0_hp[i] = Mode(pre.mv.class0_hp[i], n.class0_hp[i]); p.mv.hp[i] = Mode(pre.mv.hp[i], n.hp[i]); }
        }
    }

    std::string Frame(const u8* d, size_t n) {
        Bits b{d, n};
        if (b.Get(2) != 2) return "not a VP9 frame";
        if (b.Get(2)) return "not profile 0";
        if (b.Get(1)) { const u32 k = b.Get(3); if (!ref_[k]) return "a frame to show that is not there"; shown.push_back(ref_[k]); return {}; }
        video::Vp9Params p;
        p.key_frame = !b.Get(1);
        const bool show = b.Get(1), resilient = b.Get(1);
        u32 refresh = 0xFF, reset = 0;
        const auto size = [&] { p.width = b.Get(16) + 1; p.height = b.Get(16) + 1; };
        const auto render = [&] { if (b.Get(1)) b.Get(32); };
        if (p.key_frame) {
            if (b.Get(24) != 0x498342) return "the sync code";
            if (b.Get(3) == 7) return "RGB";
            b.Get(1);
            size();
            render();
        } else {
            p.intra_only = show ? false : b.Get(1);
            reset = resilient ? 0 : b.Get(2);
            if (p.intra_only) {
                if (b.Get(24) != 0x498342) return "the sync code";
                refresh = b.Get(8);
                size();
                render();
            } else {
                refresh = b.Get(8);
                for (int k = 0; k < 3; ++k) { p.ref[k] = ref_[b.Get(3)]; p.sign_bias[k + 1] = b.Get(1); if (!p.ref[k]) return "a reference frame that is not there"; }
                bool found = false;
                for (int k = 0; k < 3 && !found; ++k) if ((found = b.Get(1))) { p.width = p.ref[k]->width; p.height = p.ref[k]->height; }
                if (!found) size();
                render();
                p.high_precision_mv = b.Get(1);
                static constexpr u8 filters[4] = {1, 0, 2, 3};
                p.interp_filter = b.Get(1) ? 4 : filters[b.Get(2)];
            }
        }
        const bool intra = p.key_frame || p.intra_only;
        const bool keep = resilient ? false : b.Get(1), parallel = resilient ? true : b.Get(1);
        u32 context = b.Get(2);
        if (intra || resilient) {
            std::memset(feature_, 0, sizeof feature_);
            std::memset(feature_data_, 0, sizeof feature_data_);
            absolute_ = false;
            segments_ = nullptr;
            static constexpr i8 r[4] = {1, 0, -1, -1};
            std::memcpy(ref_deltas_, r, 4);
            mode_deltas_[0] = mode_deltas_[1] = 0;
            if (p.key_frame || resilient || reset == 3) for (auto& c : contexts_) c = Defaults();
            else if (reset == 2) contexts_[context] = Defaults();
            context = 0;
        }
        Probs pr = contexts_[context];
        if (intra || resilient) pr = Defaults();
        p.filter_level = b.Get(6);
        p.sharpness = b.Get(3);
        p.lf_deltas = b.Get(1);
        if (p.lf_deltas && b.Get(1)) {
            for (i8& v : ref_deltas_) if (b.Get(1)) v = static_cast<i8>(b.Signed(6));
            for (i8& v : mode_deltas_) if (b.Get(1)) v = static_cast<i8>(b.Signed(6));
        }
        std::memcpy(p.ref_deltas, ref_deltas_, 4);
        std::memcpy(p.mode_deltas, mode_deltas_, 2);
        p.q_index = b.Get(8);
        const auto delta = [&] { return b.Get(1) ? b.Signed(4) : 0; };
        p.y_dc_delta = delta();
        p.uv_dc_delta = delta();
        p.uv_ac_delta = delta();
        p.lossless = !p.q_index && !p.y_dc_delta && !p.uv_dc_delta && !p.uv_ac_delta;
        if ((p.seg_enabled = b.Get(1))) {
            if ((p.seg_update_map = b.Get(1))) {
                for (u8& v : p.seg_tree) v = static_cast<u8>(b.Get(1) ? b.Get(8) : 255);
                p.seg_temporal = b.Get(1);
                for (u8& v : p.seg_pred) v = static_cast<u8>(p.seg_temporal && b.Get(1) ? b.Get(8) : 255);
            }
            if (b.Get(1)) {
                absolute_ = b.Get(1);
                static constexpr u8 bits[4] = {8, 6, 2, 0};
                for (int s = 0; s < 8; ++s)
                    for (int f = 0; f < 4; ++f) {
                        feature_[s][f] = b.Get(1);
                        feature_data_[s][f] = 0;
                        if (feature_[s][f]) feature_data_[s][f] = static_cast<i16>(f < 2 ? b.Signed(bits[f]) : static_cast<i32>(b.Get(bits[f])));
                    }
            }
        }
        p.seg_absolute = absolute_;
        std::memcpy(p.seg_feature, feature_, sizeof feature_);
        std::memcpy(p.seg_data, feature_data_, sizeof feature_data_);
        const u32 sb = (((p.width + 7) >> 3) + 7) >> 3;
        u32 least = 0, most = 1;
        while ((64u << least) < sb) ++least;
        while ((sb >> most) >= 4) ++most;
        --most;
        p.log2_tile_cols = least;
        while (p.log2_tile_cols < most && b.Get(1)) ++p.log2_tile_cols;
        p.log2_tile_rows = b.Get(1);
        if (p.log2_tile_rows) p.log2_tile_rows += b.Get(1);
        const size_t header = b.Get(16), at = (b.p + 7) / 8;
        if (!header || at + header > n) return "the compressed header";

        video::Vp9Bool c;
        if (!c.Start(d + at, header)) return "the compressed header";
        if (!p.lossless) { p.tx_mode = c.Literal(2); if (p.tx_mode == 3) p.tx_mode += c.Literal(1); }
        if (p.tx_mode == 4) { UpdateAll(c, pr.tx8); UpdateAll(c, pr.tx16); UpdateAll(c, pr.tx32); }
        for (u32 t = 0; t <= std::min(p.tx_mode, 3u); ++t)
            if (c.Literal(1)) for (int i = 0; i < 2; ++i) for (int j = 0; j < 2; ++j) for (int k = 0; k < 6; ++k) for (int l = 0; l < (k ? 6 : 3); ++l) for (int m = 0; m < 3; ++m) Update(c, pr.coef[t][i][j][k][l][m]);
        UpdateAll(c, pr.skip);
        if (!intra) {
            UpdateAll(c, pr.inter_mode);
            if (p.interp_filter == 4) UpdateAll(c, pr.interp);
            UpdateAll(c, pr.intra_inter);
            if (p.sign_bias[1] != p.sign_bias[2] || p.sign_bias[1] != p.sign_bias[3]) p.reference_mode = c.Literal(1) ? 1 + c.Literal(1) : 0;
            if (p.sign_bias[1] == p.sign_bias[2]) { p.comp_fixed_ref = 3; p.comp_var_ref[0] = 1; p.comp_var_ref[1] = 2; }
            else if (p.sign_bias[1] == p.sign_bias[3]) { p.comp_fixed_ref = 2; p.comp_var_ref[0] = 1; p.comp_var_ref[1] = 3; }
            else { p.comp_fixed_ref = 1; p.comp_var_ref[0] = 2; p.comp_var_ref[1] = 3; }
            if (p.reference_mode == 2) UpdateAll(c, pr.comp_inter);
            if (p.reference_mode != 1) UpdateAll(c, pr.single_ref);
            if (p.reference_mode != 0) UpdateAll(c, pr.comp_ref);
            UpdateAll(c, pr.y_mode);
            UpdateAll(c, pr.partition);
            UpdateMv(c, pr.mv.joints);
            for (int i = 0; i < 2; ++i) { UpdateMv(c, pr.mv.sign[i]); UpdateMv(c, pr.mv.classes[i]); UpdateMv(c, pr.mv.class0[i]); UpdateMv(c, pr.mv.bits[i]); }
            for (int i = 0; i < 2; ++i) { UpdateMv(c, pr.mv.class0_fp[i]); UpdateMv(c, pr.mv.fp[i]); }
            if (p.high_precision_mv) for (int i = 0; i < 2; ++i) { UpdateMv(c, pr.mv.class0_hp[i]); UpdateMv(c, pr.mv.hp[i]); }
        }
        const bool same = last_ && last_->width == p.width && last_->height == p.height;
        if (!resilient && same && last_shown_ && !last_intra_only_) p.prev_motion = last_;
        if (segments_ && segments_->width == p.width && segments_->height == p.height) p.prev_segments = segments_;
        auto pic = std::make_shared<video::Vp9Picture>();
        auto counts = std::make_unique<video::Vp9Counts>();
        if (std::string e = video::DecodeVp9(p, pr, d + at + header, n - at - header, *pic, *counts); !e.empty()) return e;
        if (on_picture) on_picture(p, pr, d + at + header, n - at - header, pic, *counts, Frame_{ref_, resilient, show});
        ++decoded;
        if (!resilient && !parallel) Adapt(pr, contexts_[context], *counts, p);
        if (keep) contexts_[context] = pr;
        if (p.seg_enabled) segments_ = pic;
        last_ = pic;
        last_shown_ = show;
        last_intra_only_ = p.intra_only;
        last_key_ = p.key_frame;
        for (u32 k = 0; k < 8; ++k) if (refresh >> k & 1) ref_[k] = pic;
        if (show) shown.push_back(pic);
        return {};
    }

    std::shared_ptr<const video::Vp9Picture> ref_[8], last_, segments_;
    Probs contexts_[4] = {Defaults(), Defaults(), Defaults(), Defaults()};
    bool last_shown_ = false, last_intra_only_ = false, last_key_ = false, absolute_ = false;
    bool feature_[8][4] = {};
    i16 feature_data_[8][4] = {};
    i8 ref_deltas_[4] = {1, 0, -1, -1}, mode_deltas_[2] = {};
};

} // namespace nexus::video
