// SPDX-License-Identifier: GPL-3.0-or-later
// NVDEC: one picture for each EXECUTE. Original NEXUS code; see host1x.h.
//
// Decoded pictures are written to the program's surfaces, and kept here too: a later picture refers to them by the
// surface's address and needs their motion, which the console keeps in buffers of its own in a form that is not
// published. A reference that is not kept (it cannot be, unless the program wrote it itself) is read from its surface.
#include <algorithm>
#include <cstring>

#include "video/host1x.h"

namespace nexus::video {

namespace {
// Bits of a structure's words, as the headers name them.
struct Raw {
    std::vector<u8> d;
    u8 B(size_t at) const { return d[at]; }
    i8 S(size_t at) const { return static_cast<i8>(d[at]); }
    u16 H(size_t at) const { return static_cast<u16>(d[at] | d[at + 1] << 8); }
    u32 W(size_t at) const { return u32{H(at)} | u32{H(at + 2)} << 16; }
    i32 I(size_t at) const { return static_cast<i32>(W(at)); }
};
i32 Signed(u32 v, u32 bits) { return static_cast<i32>(v << (32 - bits)) >> (32 - bits); }

template <typename P> // NV12 to three planes, and back
void Split(const std::vector<u8>& uv, u32 w, u32 h, P& p, size_t su) {
    for (u32 y = 0; y < h; ++y) for (u32 x = 0; x < w; ++x) { p.plane[1][y * su + x] = uv[(size_t{y} * w + x) * 2]; p.plane[2][y * su + x] = uv[(size_t{y} * w + x) * 2 + 1]; }
}
template <typename P>
bool Store(const IoSpace& io, const P& p, size_t sy, size_t suv, u32 w, u32 h, u64 luma, u64 chroma, PlaneLayout ly, PlaneLayout lc) {
    std::vector<u8> rows(size_t{w} * h);
    for (u32 y = 0; y < h; ++y) std::memcpy(&rows[size_t{y} * w], &p.plane[0][y * sy], w);
    if (!WritePlane(io, luma, ly, w, h, rows.data())) return false;
    const u32 cw = (w + 1) / 2, ch = (h + 1) / 2;
    rows.resize(size_t{cw} * 2 * ch);
    for (u32 y = 0; y < ch; ++y) {
        const u8 *u = &p.plane[1][y * suv], *v = &p.plane[2][y * suv];
        u8* o = &rows[size_t{y} * cw * 2];
        for (u32 x = 0; x < cw; ++x) { o[2 * x] = u[x]; o[2 * x + 1] = v[x]; }
    }
    return WritePlane(io, chroma, lc, cw * 2, ch, rows.data());
}
constexpr u32 kLuma = 0x430, kChroma = 0x474; // SET_PICTURE_LUMA_OFFSET0.., SET_PICTURE_CHROMA_OFFSET0..
} // namespace

Nvdec::Kept& Nvdec::Keep(u64 luma) {
    Kept& k = pictures_[luma];
    k.used = ++clock_;
    while (pictures_.size() > 48) { // (16 references and what waits to be shown)
        auto old = std::min_element(pictures_.begin(), pictures_.end(), [](const auto& a, const auto& b) { return a.second.used < b.second.used; });
        pictures_.erase(old);
    }
    return pictures_[luma];
}

void Nvdec::Status(u32 blocks, bool failed) { // nvdec_status_s
    if (!Reg(0x424)) return;
    u8 s[0x38] = {};
    const u32 ok = failed ? 0 : blocks, bad = failed ? blocks : 0, error = failed;
    std::memcpy(s, &ok, 4);
    std::memcpy(s + 4, &bad, 4);
    std::memcpy(s + 12, &error, 4);
    io_.Write(Address(0x424), s, sizeof s);
}

void Nvdec::Execute() {
    static constexpr const char* kNames[] = {"?", "MPEG-1/2", "VC-1", "H.264", "MPEG-4", "VP8", "?", "H.265", "?", "VP9"};
    const u32 app = Reg(0x200);
    std::string e;
    if (app == 3) e = H264();
    else if (app == 9) e = Vp9();
    else { e = std::string("films in ") + (app < 10 ? kNames[app] : "?"); Status(1, true); }
    if (!e.empty()) Report("NVDEC: " + e);
}

std::string Nvdec::H264() {
    Raw r;
    r.d.resize(0x2FC);
    if (!io_.Read(Address(0x404), r.d.data(), r.d.size())) return "the picture's parameters are in unmapped memory";
    H264Params p;
    p.mb_width = r.W(0x64);
    p.mb_height = r.W(0x68);
    p.log2_max_poc_lsb = r.W(0x58) + 4;
    p.delta_pic_order_always_zero = r.W(0x5C);
    p.frame_mbs_only = r.W(0x60);
    const u32 tiles = r.W(0x6C);
    p.cabac = r.W(0x70);
    p.pic_order_present = r.W(0x74);
    p.num_ref_idx_default[0] = r.W(0x78) + 1;
    p.num_ref_idx_default[1] = r.W(0x7C) + 1;
    p.deblocking_control_present = r.W(0x80);
    p.redundant_pic_cnt_present = r.W(0x84);
    p.transform_8x8_mode = r.W(0x88);
    const u32 f = r.W(0xB0), g = r.W(0xB4);
    p.direct_8x8_inference = f >> 1 & 1;
    p.weighted_pred = f >> 2 & 1;
    p.constrained_intra_pred = f >> 3 & 1;
    p.log2_max_frame_num = (f >> 8 & 15) + 4;
    p.poc_type = f >> 14 & 3;
    p.pic_init_qp = 26 + Signed(f >> 16 & 63, 6);
    p.chroma_qp_offset[0] = Signed(f >> 22 & 31, 5);
    p.chroma_qp_offset[1] = Signed(f >> 27 & 31, 5);
    p.weighted_bipred_idc = g & 3;
    p.frame_num = g >> 14 & 0xFFFF;
    p.poc[0] = r.I(0xB8);
    p.poc[1] = r.I(0xBC);
    const u32 blocks = p.mb_width * p.mb_height;
    if (!blocks || blocks > 0x8000 || p.mb_width > 512 || p.mb_height > 512) { Status(1, true); return "H.264: a picture of " + std::to_string(p.mb_width) + "x" + std::to_string(p.mb_height) + " macroblocks"; }
    const auto refuse = [&](const char* what) { Status(blocks, true); return std::string("H.264: ") + what; };
    if (f & 1) return refuse("macroblock-adaptive interlaced pictures");
    if (f >> 5 & 1) return refuse("interlaced (field) pictures");
    if ((f >> 12 & 3) != 1) return refuse("a chroma format other than 4:2:0");
    if (g >> 31) return refuse("NV24 surfaces");
    if (r.W(0x2D0) >> 1 & 1) return refuse("lossless pictures");
    if ((tiles & 3) == 2) return refuse("surfaces of 16x16 tiles");
    if (p.log2_max_frame_num > 16 || p.log2_max_poc_lsb > 16 || p.num_ref_idx_default[0] > 32 || p.num_ref_idx_default[1] > 32) return refuse("damaged parameters");
    PlaneLayout ly{true, (tiles >> 2 & 7) + 1, r.W(0x8C)}, lc{true, (tiles >> 2 & 7) + 1, r.W(0x90)};
    const u32 w = p.mb_width * 16, h = p.mb_height * 16;
    if (ly.pitch < w || lc.pitch < w || ly.pitch > 0x4000 || lc.pitch > 0x4000) return refuse("a surface narrower than its picture");
    std::memcpy(p.scaling4, &r.d[0x1C0], 96);
    std::memcpy(p.scaling8, &r.d[0x220], 128);
    const u64 luma_offset = u64{r.W(0x9C)} << 8, chroma_offset = u64{r.W(0xA8)} << 8;
    for (u32 i = 0; i < 16; ++i) {
        const u32 e = r.W(0xC0 + i * 16), index = e & 0x7F;
        if (!(e >> 12 & 3) || (e >> 15 & 1) || index > 16) continue;
        auto& d = p.dpb[i];
        d.long_term = e >> 14 & 1;
        d.poc[0] = r.I(0xC4 + i * 16);
        d.poc[1] = r.I(0xC8 + i * 16);
        d.frame_idx = static_cast<i32>(r.W(0xCC + i * 16) & 0xFFFF);
        const u64 at = Address(kLuma + index * 4);
        Kept& k = Keep(at);
        if (!k.h264 || k.h264->mb_width != p.mb_width || k.h264->mb_height != p.mb_height) {
            auto pic = std::make_shared<H264Picture>();
            pic->Allocate(p.mb_width, p.mb_height);
            std::vector<u8> uv(size_t{w} * h / 2);
            if (ReadPlane(io_, at + luma_offset, ly, w, h, pic->plane[0].data()) && ReadPlane(io_, Address(kChroma + index * 4) + chroma_offset, lc, w, h / 2, uv.data())) Split(uv, w / 2, h / 2, *pic, w / 2);
            k.h264 = pic;
        }
        d.picture = k.h264;
    }
    std::vector<u8> stream(std::min<u32>(r.W(0x48), 32u << 20));
    if (stream.empty() || !io_.Read(Address(0x408), stream.data(), stream.size())) return refuse("the stream is in unmapped memory");
    const u32 index = g >> 2 & 0x7F;
    if (index > 16) return refuse("damaged parameters");
    auto pic = std::make_shared<H264Picture>();
    const std::string error = DecodeH264(p, stream.data(), stream.size(), *pic);
    const u64 luma = Address(kLuma + index * 4);
    Kept& k = Keep(luma);
    k.vp9.reset();
    k.h264 = pic;
    if (!Store(io_, *pic, w, w / 2, w, h, luma + luma_offset, Address(kChroma + index * 4) + chroma_offset, ly, lc)) return refuse("the picture's surface is in unmapped memory");
    Status(blocks, !error.empty());
    return error;
}

std::string Nvdec::Vp9() {
    Raw r, t;
    r.d.resize(0x100);
    t.d.resize(0xEA0);
    if (!io_.Read(Address(0x404), r.d.data(), r.d.size()) || !io_.Read(Address(0x5C0), t.d.data(), t.d.size())) return "the picture's parameters are in unmapped memory";
    Vp9Params p;
    p.width = r.H(0x60);
    p.height = r.H(0x62);
    const u32 blocks = ((p.width + 7) / 8) * ((p.height + 7) / 8);
    const auto refuse = [&](const char* what) { Status(std::max(blocks, 1u), true); return std::string("VP9: ") + what; };
    if (!p.width || !p.height || p.width > 4096 || p.height > 4096) return refuse("the picture's size");
    const u32 tiles = r.B(0x40);
    if ((tiles & 3) == 2) return refuse("surfaces of 16x16 tiles");
    const u32 height_log2 = (tiles >> 2 & 7) + 1, flags = r.B(0x68);
    p.key_frame = flags & 1;
    p.intra_only = flags >> 5 & 1;
    const bool after_key = flags >> 1 & 1, resized = flags >> 2 & 1, resilient = flags >> 3 & 1, after_shown = flags >> 4 & 1, intra = p.key_frame || p.intra_only;
    for (int i = 1; i < 4; ++i) p.sign_bias[i] = r.B(0x6C + i);
    p.filter_level = r.B(0x70) & 63;
    p.sharpness = r.B(0x71) & 7;
    p.q_index = r.B(0x72);
    p.y_dc_delta = r.S(0x73);
    p.uv_ac_delta = r.S(0x74);
    p.uv_dc_delta = r.S(0x75);
    p.lossless = r.B(0x76);
    p.tx_mode = std::min<u32>(r.B(0x77), 4);
    p.high_precision_mv = r.B(0x78);
    static constexpr u8 kFilter[5] = {1, 0, 2, 3, 4}; // (smooth, regular, sharp ..., as the stream has them)
    p.interp_filter = kFilter[std::min<u32>(r.B(0x79), 4)];
    p.reference_mode = std::min<u32>(r.B(0x7A), 2);
    if (p.sign_bias[1] == p.sign_bias[2]) { p.comp_fixed_ref = 3; p.comp_var_ref[0] = 1; p.comp_var_ref[1] = 2; }
    else if (p.sign_bias[1] == p.sign_bias[3]) { p.comp_fixed_ref = 2; p.comp_var_ref[0] = 1; p.comp_var_ref[1] = 3; }
    else { p.comp_fixed_ref = 1; p.comp_var_ref[0] = 2; p.comp_var_ref[1] = 3; }
    p.log2_tile_cols = std::min<u32>(r.B(0x7E), 6);
    p.log2_tile_rows = std::min<u32>(r.B(0x7F), 2);
    p.seg_enabled = r.B(0x80);
    p.seg_update_map = p.seg_enabled && r.B(0x81);
    p.seg_temporal = r.B(0x82);
    p.seg_absolute = r.B(0x83);
    for (int s = 0; s < 8; ++s) for (int k = 0; k < 4; ++k) { p.seg_feature[s][k] = r.B(0x84 + static_cast<size_t>(s * 4 + k)); p.seg_data[s][k] = static_cast<i16>(r.H(0xA4 + static_cast<size_t>(s * 8 + k * 2))); }
    p.lf_deltas = r.B(0xE4);
    for (int i = 0; i < 4; ++i) p.ref_deltas[i] = r.S(0xE5 + static_cast<size_t>(i));
    for (int i = 0; i < 2; ++i) p.mode_deltas[i] = r.S(0xE9 + static_cast<size_t>(i));

    // nvdec_vp9EntropyProbs_t
    Vp9Probs q{};
    const u8* u = t.d.data();
    std::memcpy(p.seg_tree, u + 0x387, 7);
    std::memcpy(p.seg_pred, u + 0x38E, 3);
    const u8* a = u + 0x400;
    const auto bytes = [&](size_t at, void* to, size_t n) { std::memcpy(to, a + at, n); };
    for (size_t i = 0; i < 7; ++i) bytes(i * 4, q.inter_mode[i], 3);
    bytes(0x1C, q.intra_inter, 4);
    for (size_t i = 0; i < 10; ++i) { bytes(0x20 + i * 8, q.uv_mode[i], 8); q.uv_mode[i][8] = a[0x120 + i]; }
    bytes(0x70, q.tx8, 2);
    bytes(0x72, q.tx16, 4);
    bytes(0x76, q.tx32, 6);
    for (size_t i = 0; i < 4; ++i) { q.y_mode[i][8] = a[0x7C + i]; bytes(0x80 + i * 8, q.y_mode[i], 8); }
    for (size_t i = 0; i < 16; ++i) bytes(0xE0 + i * 4, q.partition[i], 3); // (those of key frames come before)
    bytes(0x12A, q.interp, 8);
    bytes(0x132, q.comp_inter, 5);
    bytes(0x137, q.skip, 3);
    size_t at = 0x13B;
    const auto next = [&](void* to, size_t n) { bytes(at, to, n); at += n; };
    next(q.mv.joints, 3);
    next(q.mv.sign, 2);
    next(q.mv.class0, 2);
    next(q.mv.fp, 6);
    next(q.mv.class0_hp, 2);
    next(q.mv.hp, 2);
    next(q.mv.classes, 20);
    next(q.mv.class0_fp, 12);
    next(q.mv.bits, 20);
    next(q.single_ref, 10);
    next(q.comp_ref, 5);
    for (size_t x = 0; x < 4; ++x) for (size_t i = 0; i < 2; ++i) for (size_t j = 0; j < 2; ++j) for (size_t k = 0; k < 6; ++k) for (size_t l = 0; l < 6; ++l) bytes(0x1A0 + (((x * 2 + i) * 2 + j) * 6 + k) * 24 + l * 4, q.coef[x][i][j][k][l], 3);

    if (!intra)
        for (u32 i = 0; i < 3; ++i) {
            const u32 w = r.H(0x48 + i * 8), h = r.H(0x4A + i * 8);
            Kept& k = Keep(Address(kLuma + i * 4));
            if (!k.vp9 || k.vp9->width != w || k.vp9->height != h) {
                if (!w || !h || w > 4096 || h > 4096) return refuse("the size of a reference picture");
                auto pic = std::make_shared<Vp9Picture>();
                pic->Allocate(w, h);
                const u32 cw = (w + 1) / 2, ch = (h + 1) / 2;
                std::vector<u8> y(size_t{w} * h), uv(size_t{cw} * 2 * ch);
                if (ReadPlane(io_, Address(kLuma + i * 4), {true, height_log2, r.H(0x4C + i * 8)}, w, h, y.data()) && ReadPlane(io_, Address(kChroma + i * 4), {true, height_log2, r.H(0x4E + i * 8)}, cw * 2, ch, uv.data())) {
                    for (u32 n = 0; n < h; ++n) std::memcpy(&pic->plane[0][size_t{n} * pic->stride(0)], &y[size_t{n} * w], w);
                    Split(uv, cw, ch, *pic, pic->stride(1));
                }
                k.vp9 = pic;
            }
            p.ref[i] = k.vp9;
        }
    const auto kept = [&](std::map<u64, std::shared_ptr<const Vp9Picture>>& m, u32 reg) -> std::shared_ptr<const Vp9Picture> {
        const auto it = m.find(Address(reg));
        return it != m.end() && it->second && it->second->width == p.width && it->second->height == p.height ? it->second : nullptr;
    };
    if (!resilient && !resized && !after_key && after_shown) p.prev_motion = kept(motion_, 0x5D8);
    if (!intra && !resilient) p.prev_segments = kept(segments_, 0x5C8);

    std::vector<u8> stream(std::min<u32>(r.W(0x30), 32u << 20));
    if (stream.empty() || !io_.Read(Address(0x408), stream.data(), stream.size())) return refuse("the stream is in unmapped memory");
    auto pic = std::make_shared<Vp9Picture>();
    auto n = std::make_unique<Vp9Counts>();
    const std::string error = DecodeVp9(p, q, stream.data(), stream.size(), *pic, *n);
    Keep(Address(kLuma + 12)) = {nullptr, pic, clock_};
    if (motion_.size() > 8) motion_.clear();
    if (segments_.size() > 8) segments_.clear();
    motion_[Address(0x5D4)] = pic;
    if (p.seg_update_map) segments_[Address(0x5CC)] = pic;

    if (Reg(0x5C4)) { // nvdec_vp9EntropyCounts_t
        std::vector<u32> c;
        c.reserve(0x33D0 / 4);
        const auto put = [&](const auto& x) { const u32* v = reinterpret_cast<const u32*>(&x); c.insert(c.end(), v, v + sizeof x / 4); };
        for (const auto& m : n->inter_mode) { // by the branches of its tree: zero, nearest, near or new
            const u32 rest = m[0] + m[1] + m[3];
            c.insert(c.end(), {m[2], rest, m[0], m[1] + m[3], m[1], m[3]});
        }
        put(n->y_mode); put(n->uv_mode); put(n->partition); put(n->interp); put(n->intra_inter); put(n->comp_inter); put(n->single_ref); put(n->comp_ref);
        put(n->tx32); put(n->tx16); put(n->tx8); put(n->skip);
        put(n->joints); put(n->sign); put(n->classes); put(n->class0); put(n->bits); put(n->class0_fp); put(n->fp); put(n->class0_hp); put(n->hp);
        put(n->coef);
        put(n->eob_branch);
        io_.Write(Address(0x5C4), c.data(), c.size() * 4);
    }
    if (!Store(io_, *pic, pic->stride(0), pic->stride(1), p.width, p.height, Address(kLuma + 12), Address(kChroma + 12), {true, height_log2, r.H(0x64)}, {true, height_log2, r.H(0x66)})) return refuse("the picture's surface is in unmapped memory");
    Status(blocks, !error.empty());
    return error;
}

} // namespace nexus::video
