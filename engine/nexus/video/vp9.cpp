// SPDX-License-Identifier: GPL-3.0-or-later
// VP9 decoding. Original NEXUS code; see vp9.h.
#include "video/vp9.h"
#include "video/pixels.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>

namespace nexus::video {

#include "video/vp9_tables.inc"

void Vp9Picture::Allocate(u32 w, u32 h) {
    width = w;
    height = h;
    mi_cols = (w + 7) >> 3;
    mi_rows = (h + 7) >> 3;
    const size_t aw = (w + 63) & ~63u, ah = (h + 63) & ~63u;
    plane[0].assign(aw * ah, 0);
    plane[1].assign(aw * ah / 4, 0);
    plane[2].assign(aw * ah / 4, 0);
    motion.assign(size_t{mi_cols} * mi_rows, {});
    segments.assign(size_t{mi_cols} * mi_rows, 0);
}

namespace {

template <typename T> T Clip3(T lo, T hi, T v) { return v < lo ? lo : v > hi ? hi : v; }
inline u8 ClipU8(int v) { return static_cast<u8>(v & ~255 ? (v < 0 ? 0 : 255) : v); }

// Block sizes: 4x4, 4x8, 8x4, 8x8, 8x16, 16x8 ... 64x64. Width and height in 8 samples, log2 (0 for less than 8 too).
enum { k4x4, k4x8, k8x4, k8x8, k64x64 = 12 };
constexpr u8 kWide[13] = {0, 0, 0, 0, 0, 1, 1, 1, 2, 2, 2, 3, 3}, kHigh[13] = {0, 0, 0, 0, 1, 0, 1, 2, 1, 2, 3, 2, 3};
constexpr u8 kMaxTx[13] = {0, 0, 0, 1, 1, 1, 2, 2, 2, 3, 3, 3, 3}, kMaxUvTx[13] = {0, 0, 0, 0, 0, 0, 1, 1, 1, 2, 2, 2, 3};
constexpr u8 kSizeGroup[13] = {0, 0, 0, 1, 1, 1, 2, 2, 2, 3, 3, 3, 3};
// the partition context a block leaves: bits of the sizes it is not split down to
constexpr u8 kAboveMask[13] = {15, 15, 14, 14, 14, 12, 12, 12, 8, 8, 8, 0, 0};
constexpr u8 kLeftMask[13] = {15, 14, 15, 14, 12, 14, 12, 8, 12, 8, 0, 8, 0};

enum : u8 { kDc, kV, kH, kD45, kD135, kD117, kD153, kD207, kD63, kTm, kNearest, kNear, kZero, kNew };
constexpr i8 kIntraTree[18] = {-kDc, 2, -kTm, 4, -kV, 6, 8, 12, -kH, 10, -kD135, -kD117, -kD45, 14, -kD63, 16, -kD153, -kD207};
constexpr i8 kInterTree[6] = {-2, 2, -0, 4, -1, -3}; // nearest 0, near 1, zero 2, new 3
constexpr i8 kPartitionTree[6] = {-0, 2, -1, 4, -2, -3}, kInterpTree[4] = {-0, 2, -1, -2};
constexpr i8 kSegmentTree[14] = {2, 4, 6, 8, 10, 12, 0, -1, -2, -3, -4, -5, -6, -7};
constexpr i8 kJointTree[6] = {-0, 2, -1, 4, -2, -3}, kFpTree[6] = {-0, 2, -1, 4, -2, -3};
constexpr i8 kClassTree[20] = {-0, 2, -1, 4, 6, 8, -2, -3, 10, 12, -4, -5, -6, 14, 16, 18, -7, -8, -9, -10};
// which transform each intra mode takes: 1 sine vertically, 2 horizontally
constexpr u8 kTxType[10] = {0, 1, 2, 0, 3, 1, 2, 2, 1, 3};
constexpr u8 kModeCount[14] = {9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 0, 0, 3, 1};
constexpr u8 kModeContext[19] = {2, 3, 4, 1, 3, 0, 0, 0, 0, 5, 5, 0, 5, 0, 0, 0, 0, 0, 6};

struct ModeInfo {
    u8 size = 0, mode = 0, uv_mode = 0, tx = 0, interp = 3, segment = 0;
    bool skip = false, segment_predicted = false;
    u8 sub_mode[4] = {};
    i8 ref[2] = {0, -1};
    Mv mv[2], sub_mv[4][2];
    u8 level = 0; // of the loop filter
    bool inter() const { return ref[0] > 0; }
    bool compound() const { return ref[1] > 0; }
};

class Decoder {
public:
    Decoder(const Vp9Params& p, const Vp9Probs& pr, Vp9Picture& out, Vp9Counts& n) : p_(p), pr_(pr), pic_(out), n_(n) {}
    std::string Run(const u8* data, size_t size);

private:
    int Tree(const i8* tree, const u8* probs) {
        int i = 0;
        do i = tree[i + static_cast<int>(b_.Read(probs[i >> 1]))]; while (i > 0);
        return -i;
    }
    bool Feature(int seg, int f) const { return p_.seg_enabled && p_.seg_feature[seg][f]; }
    bool Partition(int row, int col, int size); // size: 3 for 64 down to 0 for 8
    bool Block(int row, int col, int size);
    void IntraFrameMode(ModeInfo& m);
    bool InterFrameMode(ModeInfo& m);
    void SegmentCopy(bool write, u8 v);
    int ReadSegment() { return Tree(kSegmentTree, p_.seg_tree); }
    bool ReadSkip(int seg);
    int ReadTx(ModeInfo& m, bool select);
    int ReadIntraMode(const u8* probs) { return Tree(kIntraTree, probs); }
    bool References(ModeInfo& m);
    int MotionCandidates(int mode, int ref, int block, Mv out[2]) const;
    void SubMotion(const ModeInfo& m, int mode, int block, int r, Mv& best) const;
    Mv ReadMv(Mv pred);
    int ReadMvPart(int c, bool hp);
    void CountMvPart(int c, int v);
    void PredictInter(const ModeInfo& m);
    void PredictInterBlock(int plane, int x, int y, int w, int h, int bw, int bh, Mv mv, const Vp9Picture& ref, bool average, int filter);
    void PredictIntra(int plane, int x4, int y4, int tx, int mode, int w4);
    int Tokens(int plane, int x4, int y4, int tx, const u16* scan, const u16* near, bool inter, int seg);
    void Transform(int plane, int x4, int y4, int tx, int type, int eob);
    void Filter();
    void FilterPlane(int plane, int row, int col);
    int Level(const ModeInfo& m) const;

    const Vp9Params& p_;
    const Vp9Probs& pr_;
    Vp9Picture& pic_;
    Vp9Counts& n_;
    Vp9Bool b_;
    int cols_ = 0, rows_ = 0;
    std::vector<ModeInfo> info_;
    std::vector<ModeInfo*> grid_;
    size_t used_ = 0;
    int tile_from_ = 0, tile_to_ = 0;
    std::vector<u8> above_coef_[3], above_partition_;
    u8 left_coef_[3][16] = {}, left_partition_[8] = {};
    // the block
    int row_ = 0, col_ = 0, bw_ = 0, bh_ = 0; // in 8x8
    ModeInfo *mi_ = nullptr, *above_ = nullptr, *left_ = nullptr;
    int to_left_ = 0, to_right_ = 0, to_top_ = 0, to_bottom_ = 0; // eighths of a sample
    u16 quant_[8][2][2] = {}; // segment, luma or chroma, DC or AC
    alignas(32) i16 coef_[1024] = {}; // all 0 between blocks
    int scale_x_[3] = {}, scale_y_[3] = {};
};

std::string Decoder::Run(const u8* data, size_t size) {
    cols_ = static_cast<int>(pic_.mi_cols);
    rows_ = static_cast<int>(pic_.mi_rows);
    const size_t count = static_cast<size_t>(cols_) * static_cast<size_t>(rows_);
    info_.resize(count);
    grid_.assign(count, nullptr);
    if (!(p_.key_frame || p_.intra_only))
        for (int r = 0; r < 3; ++r) {
            const auto& f = p_.ref[r];
            if (!f || !f->width) return "VP9: a reference picture that is not there";
            if (2 * p_.width < f->width || 2 * p_.height < f->height || p_.width > 16 * f->width || p_.height > 16 * f->height) return "VP9: a reference picture whose size does not fit";
            scale_x_[r] = static_cast<int>((f->width << 14) / p_.width);
            scale_y_[r] = static_cast<int>((f->height << 14) / p_.height);
        }
    if (p_.prev_motion && p_.prev_motion->motion.size() != count) return "VP9: motion of a picture of another size";
    if (p_.prev_segments && p_.prev_segments->segments.size() != count) return "VP9: segments of a picture of another size";
    for (int s = 0; s < 8; ++s) {
        int q = static_cast<int>(p_.q_index);
        if (Feature(s, 0)) q = Clip3(0, 255, p_.seg_data[s][0] + (p_.seg_absolute ? 0 : q));
        quant_[s][0][0] = kDcQ[Clip3(0, 255, q + p_.y_dc_delta)];
        quant_[s][0][1] = kAcQ[q];
        quant_[s][1][0] = kDcQ[Clip3(0, 255, q + p_.uv_dc_delta)];
        quant_[s][1][1] = kAcQ[Clip3(0, 255, q + p_.uv_ac_delta)];
    }
    const int tile_cols = 1 << p_.log2_tile_cols, tile_rows = 1 << p_.log2_tile_rows;
    const auto offset = [](int i, int mis, u32 log) { return std::min(((i * ((mis + 7) >> 3)) >> log) << 3, mis); };
    const size_t wide = static_cast<size_t>((cols_ + 7) & ~7);
    std::string error;
    for (int tr = 0; tr < tile_rows && error.empty(); ++tr)
        for (int tc = 0; tc < tile_cols; ++tc) {
            size_t n = size;
            if (tr != tile_rows - 1 || tc != tile_cols - 1) {
                if (size < 4) { error = "VP9: a tile that is missing"; break; }
                n = size_t{data[0]} << 24 | size_t{data[1]} << 16 | size_t{data[2]} << 8 | data[3];
                data += 4;
                size -= 4;
            }
            if (n > size || !b_.Start(data, n)) { error = "VP9: a tile that ends early"; break; }
            data += n;
            size -= n;
            if (tc == 0) { // (above: once for a row of tiles)
                above_coef_[0].assign(wide * 2, 0);
                above_coef_[1].assign(wide, 0);
                above_coef_[2].assign(wide, 0);
                above_partition_.assign(wide, 0);
            }
            tile_from_ = offset(tc, cols_, p_.log2_tile_cols);
            tile_to_ = offset(tc + 1, cols_, p_.log2_tile_cols);
            const int to = offset(tr + 1, rows_, p_.log2_tile_rows);
            for (int row = offset(tr, rows_, p_.log2_tile_rows); row < to && error.empty(); row += 8) {
                std::memset(left_coef_, 0, sizeof left_coef_);
                std::memset(left_partition_, 0, sizeof left_partition_);
                for (int col = tile_from_; col < tile_to_; col += 8)
                    if (!Partition(row, col, 3)) { error = "VP9: a damaged picture"; break; }
                // (past the end of a tile come zeros: encoders leave them out)
            }
            if (!error.empty()) break;
        }
    if (p_.filter_level) Filter();
    return error;
}

bool Decoder::Partition(int row, int col, int size) {
    if (row >= rows_ || col >= cols_) return true;
    const int half = (1 << size) >> 1;
    const bool has_rows = row + half < rows_, has_cols = col + half < cols_;
    u8 *above = &above_partition_[static_cast<size_t>(col)], *left = &left_partition_[row & 7];
    const int ctx = size * 4 + (*left >> size & 1) * 2 + (*above >> size & 1);
    const u8* probs = p_.key_frame || p_.intra_only ? kKfPartition + ctx * 3 : pr_.partition[ctx];
    int part;
    if (has_rows && has_cols) part = Tree(kPartitionTree, probs);
    else if (has_cols) part = b_.Read(probs[1]) ? 3 : 1;
    else if (has_rows) part = b_.Read(probs[2]) ? 3 : 2;
    else part = 3;
    ++n_.partition[ctx][part];
    // sizes: whole, half height, half width, a quarter
    const int whole = 3 + size * 3, block = part == 0 ? whole : part == 1 ? whole - 1 : part == 2 ? whole - 2 : whole - 3;
    if (!half) { if (!Block(row, col, block)) return false; }
    else if (part == 3) {
        for (int k = 0; k < 4; ++k) if (!Partition(row + (k >> 1) * half, col + (k & 1) * half, size - 1)) return false;
    } else {
        if (!Block(row, col, block)) return false;
        if (part == 1 && has_rows && !Block(row + half, col, block)) return false;
        if (part == 2 && has_cols && !Block(row, col + half, block)) return false;
    }
    if (!half || part != 3) {
        std::memset(above, kAboveMask[block], size_t{1} << size);
        std::memset(left, kLeftMask[block], size_t{1} << size);
    }
    return true;
}

// ---- modes ----

void Decoder::SegmentCopy(bool write, u8 v) {
    for (int y = 0; y < bh_ && row_ + y < rows_; ++y)
        for (int x = 0; x < bw_ && col_ + x < cols_; ++x) {
            const size_t at = static_cast<size_t>((row_ + y) * cols_ + col_ + x);
            pic_.segments[at] = write ? v : p_.prev_segments ? p_.prev_segments->segments[at] : u8{0};
        }
}
bool Decoder::ReadSkip(int seg) {
    if (Feature(seg, 3)) return true;
    const int ctx = (above_ && above_->skip) + (left_ && left_->skip);
    const bool v = b_.Read(pr_.skip[ctx]);
    ++n_.skip[ctx][v];
    return v;
}
int Decoder::ReadTx(ModeInfo& m, bool select) {
    const int max = kMaxTx[m.size];
    if (!select || p_.tx_mode != 4 || m.size < k8x8) return std::min<int>(max, std::min<u32>(p_.tx_mode, 3));
    int a = above_ && !above_->skip ? above_->tx : max, l = left_ && !left_->skip ? left_->tx : max;
    if (!left_) l = a;
    if (!above_) a = l;
    const int ctx = a + l > max;
    const u8* pr = max == 1 ? pr_.tx8[ctx] : max == 2 ? pr_.tx16[ctx] : pr_.tx32[ctx];
    int tx = 0;
    while (tx < max && b_.Read(pr[tx])) ++tx;
    ++(max == 1 ? n_.tx8[ctx] : max == 2 ? n_.tx16[ctx] : n_.tx32[ctx])[tx];
    return tx;
}

void Decoder::IntraFrameMode(ModeInfo& m) {
    if (p_.seg_enabled) {
        if (!p_.seg_update_map) SegmentCopy(false, 0);
        else { m.segment = static_cast<u8>(ReadSegment()); SegmentCopy(true, m.segment); }
    }
    m.skip = ReadSkip(m.segment);
    m.tx = static_cast<u8>(ReadTx(m, true));
    m.ref[0] = 0;
    m.ref[1] = -1;
    const auto mode = [&](int b) {
        const auto of = [](const ModeInfo* n, int k) { return !n || n->inter() ? int{kDc} : int{n->sub_mode[k]}; };
        const int a = b & 2 ? m.sub_mode[b - 2] : of(above_, b + 2), l = b & 1 ? m.sub_mode[b - 1] : of(left_, b + 1);
        return static_cast<u8>(ReadIntraMode(kKfYMode + (a * 10 + l) * 9));
    };
    if (m.size >= k8x8) std::memset(m.sub_mode, mode(0), 4);
    else if (m.size == k4x4) for (int b = 0; b < 4; ++b) m.sub_mode[b] = mode(b);
    else if (m.size == k4x8) { m.sub_mode[0] = m.sub_mode[2] = mode(0); m.sub_mode[1] = m.sub_mode[3] = mode(1); }
    else { m.sub_mode[0] = m.sub_mode[1] = mode(0); m.sub_mode[2] = m.sub_mode[3] = mode(2); }
    m.mode = m.sub_mode[3];
    m.uv_mode = static_cast<u8>(ReadIntraMode(kKfUvMode + m.mode * 9));
}

bool Decoder::InterFrameMode(ModeInfo& m) {
    if (p_.seg_enabled) {
        int pred = 0;
        if (p_.prev_segments) {
            pred = 7;
            for (int y = 0; y < bh_ && row_ + y < rows_; ++y) for (int x = 0; x < bw_ && col_ + x < cols_; ++x) pred = std::min<int>(pred, p_.prev_segments->segments[static_cast<size_t>((row_ + y) * cols_ + col_ + x)]);
        }
        if (!p_.seg_update_map) { SegmentCopy(false, 0); m.segment = static_cast<u8>(pred); }
        else {
            if (p_.seg_temporal) m.segment_predicted = b_.Read(p_.seg_pred[(above_ && above_->segment_predicted) + (left_ && left_->segment_predicted)]);
            m.segment = static_cast<u8>(m.segment_predicted ? pred : ReadSegment());
            SegmentCopy(true, m.segment);
        }
    }
    m.skip = ReadSkip(m.segment);
    bool inter;
    if (Feature(m.segment, 2)) inter = p_.seg_data[m.segment][2] != 0;
    else {
        const bool ai = above_ && !above_->inter(), li = left_ && !left_->inter();
        const int ctx = above_ && left_ ? (ai && li ? 3 : ai || li) : 2 * (ai || li);
        inter = b_.Read(pr_.intra_inter[ctx]);
        ++n_.intra_inter[ctx][inter];
    }
    m.tx = static_cast<u8>(ReadTx(m, !m.skip || !inter));
    if (!inter) {
        const auto mode = [&](int group) { const int v = ReadIntraMode(pr_.y_mode[group]); ++n_.y_mode[group][v]; return static_cast<u8>(v); };
        if (m.size >= k8x8) std::memset(m.sub_mode, mode(kSizeGroup[m.size]), 4);
        else if (m.size == k4x4) for (u8& s : m.sub_mode) s = mode(0);
        else if (m.size == k4x8) { m.sub_mode[0] = m.sub_mode[2] = mode(0); m.sub_mode[1] = m.sub_mode[3] = mode(0); }
        else { m.sub_mode[0] = m.sub_mode[1] = mode(0); m.sub_mode[2] = m.sub_mode[3] = mode(0); }
        m.mode = m.sub_mode[3];
        m.uv_mode = static_cast<u8>(ReadIntraMode(pr_.uv_mode[m.mode]));
        ++n_.uv_mode[m.mode][m.uv_mode];
        m.interp = 3;
        m.ref[0] = 0;
        m.ref[1] = -1;
        return true;
    }
    if (!References(m)) return false;
    const i8* near = kMvNear + m.size * 16;
    int counter = 0;
    for (int k = 0; k < 2; ++k) {
        const int r = row_ + near[k * 2], c = col_ + near[k * 2 + 1];
        if (r >= 0 && r < rows_ && c >= tile_from_ && c < tile_to_) if (const ModeInfo* n = grid_[static_cast<size_t>(r * cols_ + c)]) counter += kModeCount[n->mode];
    }
    const int ctx = kModeContext[counter];
    const auto mode = [&] { const int v = Tree(kInterTree, pr_.inter_mode[ctx]); ++n_.inter_mode[ctx][v]; return static_cast<u8>(kNearest + v); };
    if (Feature(m.segment, 3)) {
        m.mode = kZero;
        if (m.size < k8x8) return false;
    } else if (m.size >= k8x8) m.mode = mode();
    if (p_.interp_filter == 4) {
        const int l = left_ ? left_->interp : 3, a = above_ ? above_->interp : 3, c = l == a ? l : l == 3 ? a : a == 3 ? l : 3;
        m.interp = static_cast<u8>(Tree(kInterpTree, pr_.interp[c]));
        ++n_.interp[c][m.interp];
    } else m.interp = static_cast<u8>(p_.interp_filter);
    const int refs = 1 + m.compound();
    const auto lower = [&](Mv v) { // without the eighths, when they are not used here
        if (!(p_.high_precision_mv && std::abs(v.y) >> 3 < 8 && std::abs(v.x) >> 3 < 8)) {
            if (v.y & 1) v.y = static_cast<i16>(v.y + (v.y > 0 ? -1 : 1));
            if (v.x & 1) v.x = static_cast<i16>(v.x + (v.x > 0 ? -1 : 1));
        }
        return v;
    };
    Mv best[2];
    if (m.size >= k8x8) {
        if (m.mode != kZero)
            for (int r = 0; r < refs; ++r) {
                Mv c[2];
                best[r] = lower(c[MotionCandidates(m.mode, m.ref[r], -1, c) - 1]);
            }
        for (int r = 0; r < refs; ++r) m.mv[r] = m.mode == kNew ? ReadMv(best[r]) : m.mode == kZero ? Mv{} : best[r];
        for (auto& s : m.sub_mv) { s[0] = m.mv[0]; s[1] = m.mv[1]; }
        return true;
    }
    const int w = m.size == k8x4 ? 2 : 1, h = m.size == k4x8 ? 2 : 1;
    bool have_best = false;
    for (int y = 0; y < 2; y += h)
        for (int x = 0; x < 2; x += w) {
            const int b = y * 2 + x;
            m.mode = mode();
            Mv v[2];
            if (m.mode == kNearest || m.mode == kNear) for (int r = 0; r < refs; ++r) SubMotion(m, m.mode, b, r, v[r]);
            else if (m.mode == kNew) {
                if (!have_best) for (int r = 0; r < refs; ++r) { Mv c[2]; MotionCandidates(kNew, m.ref[r], -1, c); best[r] = lower(c[0]); }
                have_best = true;
                for (int r = 0; r < refs; ++r) v[r] = ReadMv(best[r]);
            }
            for (int j = 0; j < h; ++j) for (int i = 0; i < w; ++i) { m.sub_mv[b + j * 2 + i][0] = v[0]; m.sub_mv[b + j * 2 + i][1] = v[1]; }
        }
    m.mv[0] = m.sub_mv[3][0];
    m.mv[1] = m.sub_mv[3][1];
    return true;
}

bool Decoder::References(ModeInfo& m) {
    if (Feature(m.segment, 2)) { m.ref[0] = static_cast<i8>(p_.seg_data[m.segment][2]); m.ref[1] = -1; return m.ref[0] >= 1 && m.ref[0] <= 3; }
    const ModeInfo *a = above_, *l = left_, *one = a ? a : l; // (the one there is, when it is only one)
    const int fixed = p_.comp_fixed_ref, var0 = p_.comp_var_ref[0], var1 = p_.comp_var_ref[1];
    bool compound = p_.reference_mode == 1;
    if (p_.reference_mode == 2) {
        int ctx;
        if (a && l) {
            if (!a->compound() && !l->compound()) ctx = (a->ref[0] == fixed) ^ (l->ref[0] == fixed);
            else if (!a->compound()) ctx = 2 + (a->ref[0] == fixed || !a->inter());
            else if (!l->compound()) ctx = 2 + (l->ref[0] == fixed || !l->inter());
            else ctx = 4;
        } else ctx = !one ? 1 : one->compound() ? 3 : one->ref[0] == fixed;
        compound = b_.Read(pr_.comp_inter[ctx]);
        ++n_.comp_inter[ctx][compound];
    }
    if (compound) {
        const int fix = p_.sign_bias[fixed], var = !fix;
        const auto of = [&](const ModeInfo* n) { return int{n->ref[n->compound() ? var : 0]}; };
        int ctx;
        if (a && l) {
            const bool ai = !a->inter(), li = !l->inter();
            if (ai && li) ctx = 2;
            else if (ai || li) ctx = 1 + 2 * (of(ai ? l : a) != var1);
            else {
                const bool ls = !l->compound(), as = !a->compound();
                const int va = of(a), vl = of(l);
                if (va == vl && var1 == va) ctx = 0;
                else if (ls && as) ctx = (va == fixed && vl == var0) || (vl == fixed && va == var0) ? 4 : va == vl ? 3 : 1;
                else if (ls || as) {
                    const int comp = ls ? va : vl, single = as ? va : vl;
                    ctx = comp == var1 && single != var1 ? 1 : single == var1 && comp != var1 ? 2 : 4;
                } else ctx = va == vl ? 4 : 2;
            }
        } else ctx = !one || !one->inter() ? 2 : (one->compound() ? 4 : 3) * (of(one) != var1);
        const u32 bit = b_.Read(pr_.comp_ref[ctx]);
        ++n_.comp_ref[ctx][bit];
        m.ref[fix] = static_cast<i8>(fixed);
        m.ref[var] = static_cast<i8>(bit ? var1 : var0);
        return true;
    }
    const auto has = [](const ModeInfo* n, int r) { return n->ref[0] == r || n->ref[1] == r; };
    int ctx;
    // the first bit: last, or one of the others
    const auto edge1 = [&](const ModeInfo* n) { return n->compound() ? 1 + has(n, 1) : 4 * (n->ref[0] == 1); };
    if (a && l) {
        const bool ai = !a->inter(), li = !l->inter();
        if (ai && li) ctx = 2;
        else if (ai || li) ctx = edge1(ai ? l : a);
        else if (a->compound() && l->compound()) ctx = 1 + (has(a, 1) || has(l, 1));
        else if (a->compound() || l->compound()) {
            const ModeInfo *c = a->compound() ? a : l, *s = a->compound() ? l : a;
            ctx = (s->ref[0] == 1 ? 3 : 0) + has(c, 1);
        } else ctx = 2 * (a->ref[0] == 1) + 2 * (l->ref[0] == 1);
    } else ctx = !one || !one->inter() ? 2 : edge1(one);
    m.ref[1] = -1;
    const u32 first = b_.Read(pr_.single_ref[ctx][0]);
    ++n_.single_ref[ctx][0][first];
    if (!first) { m.ref[0] = 1; return true; }
    // the second: golden or altref
    if (a && l) {
        const bool ai = !a->inter(), li = !l->inter();
        if (ai && li) ctx = 2;
        else if (ai || li) {
            const ModeInfo* n = ai ? l : a;
            ctx = n->compound() ? 1 + 2 * has(n, 2) : n->ref[0] == 1 ? 3 : 4 * (n->ref[0] == 2);
        } else if (a->compound() && l->compound()) ctx = a->ref[0] == l->ref[0] && a->ref[1] == l->ref[1] ? 3 * has(a, 2) : 2;
        else if (a->compound() || l->compound()) {
            const ModeInfo *c = a->compound() ? a : l, *s = a->compound() ? l : a;
            ctx = s->ref[0] == 2 ? 3 + has(c, 2) : s->ref[0] == 3 ? has(c, 2) : 1 + 2 * has(c, 2);
        } else if (a->ref[0] == 1 && l->ref[0] == 1) ctx = 3;
        else if (a->ref[0] == 1 || l->ref[0] == 1) ctx = 4 * ((a->ref[0] == 1 ? l : a)->ref[0] == 2);
        else ctx = 2 * (a->ref[0] == 2) + 2 * (l->ref[0] == 2);
    } else ctx = !one || !one->inter() || (one->ref[0] == 1 && !one->compound()) ? 2 : (one->compound() ? 3 : 4) * has(one, 2);
    const u32 second = b_.Read(pr_.single_ref[ctx][1]);
    ++n_.single_ref[ctx][1][second];
    m.ref[0] = second ? 3 : 2;
    return true;
}

// The motion vectors of the blocks around that may predict this one's. Returns how many of `out` count (for kNear 2, else 1).
int Decoder::MotionCandidates(int mode, int ref, int block, Mv out[2]) const {
    out[0] = out[1] = {};
    int n = 0;
    const bool one = mode != kNear;
    const auto add = [&](Mv v) { // true: enough
        if (n) {
            if (v == out[0]) return false;
            out[1] = v;
            n = 2;
            return true;
        }
        out[n++] = v;
        return one;
    };
    const auto turned = [&](Mv v, int r) { return p_.sign_bias[r] != p_.sign_bias[ref] ? Mv{static_cast<i16>(-v.x), static_cast<i16>(-v.y)} : v; };
    const i8* near = kMvNear + mi_->size * 16;
    const ModeInfo* around[8];
    bool any = false;
    for (int k = 0; k < 8; ++k) {
        const int r = row_ + near[k * 2], c = col_ + near[k * 2 + 1];
        around[k] = r >= 0 && r < rows_ && c >= tile_from_ && c < tile_to_ ? grid_[static_cast<size_t>(r * cols_ + c)] : nullptr;
        any |= around[k] != nullptr;
    }
    const auto* prev = p_.prev_motion ? &p_.prev_motion->motion[static_cast<size_t>(row_ * cols_ + col_)] : nullptr;
    const auto search = [&] {
        for (int k = 0; k < 8; ++k) {
            const ModeInfo* m = around[k];
            if (!m) continue;
            const int which = m->ref[0] == ref ? 0 : m->ref[1] == ref ? 1 : -1;
            if (which < 0) continue;
            Mv v = m->mv[which];
            if (block >= 0 && k < 2 && m->size < k8x8) { // the 4x4 block that touches this one
                static constexpr u8 kSub[4][2] = {{1, 2}, {1, 3}, {3, 2}, {3, 3}};
                v = m->sub_mv[kSub[block][near[k * 2 + 1] == 0]][which];
            }
            if (add(v)) return;
        }
        if (prev) {
            if (prev->ref[0] == ref) { if (add(prev->mv[0])) return; }
            else if (prev->ref[1] == ref) { if (add(prev->mv[1])) return; }
        }
        if (any)
            for (const ModeInfo* m : around) {
                if (!m || !m->inter()) continue;
                if (m->ref[0] != ref && add(turned(m->mv[0], m->ref[0]))) return;
                if (m->compound() && m->ref[1] != ref && !(m->mv[1] == m->mv[0]) && add(turned(m->mv[1], m->ref[1]))) return;
            }
        if (prev) {
            if (prev->ref[0] != ref && prev->ref[0] > 0 && add(turned(prev->mv[0], prev->ref[0]))) return;
            if (prev->ref[1] > 0 && prev->ref[1] != ref && !(prev->mv[1] == prev->mv[0]) && add(turned(prev->mv[1], prev->ref[1]))) return;
        }
    };
    search();
    n = one ? 1 : 2;
    for (int k = 0; k < n; ++k) {
        out[k].x = static_cast<i16>(Clip3(to_left_ - 128, to_right_ + 128, int{out[k].x}));
        out[k].y = static_cast<i16>(Clip3(to_top_ - 128, to_bottom_ + 128, int{out[k].y}));
    }
    return n;
}
void Decoder::SubMotion(const ModeInfo& m, int mode, int b, int r, Mv& best) const {
    Mv c[2];
    best = {};
    if (b == 0) { best = c[MotionCandidates(mode, m.ref[r], 0, c) - 1]; return; }
    const Mv same = b == 3 ? m.sub_mv[2][r] : m.sub_mv[0][r];
    if (mode == kNearest) { best = same; return; }
    if (b == 3) {
        if (!(m.sub_mv[1][r] == same)) { best = m.sub_mv[1][r]; return; }
        if (!(m.sub_mv[0][r] == same)) { best = m.sub_mv[0][r]; return; }
    }
    MotionCandidates(mode, m.ref[r], b, c);
    best = !(c[0] == same) ? c[0] : !(c[1] == same) ? c[1] : Mv{};
}

int Decoder::ReadMvPart(int c, bool hp) {
    const Vp9MvProbs& p = pr_.mv;
    const bool negative = b_.Read(p.sign[c]);
    const int cls = Tree(kClassTree, p.classes[c]);
    int d = 0, mag = 0;
    if (!cls) d = static_cast<int>(b_.Read(p.class0[c]));
    else {
        for (int i = 0; i < cls; ++i) d |= static_cast<int>(b_.Read(p.bits[c][i])) << i;
        mag = 2 << (cls + 2);
    }
    const int fr = Tree(kFpTree, cls ? p.fp[c] : p.class0_fp[c][d]);
    const int e = hp ? static_cast<int>(b_.Read(cls ? p.hp[c] : p.class0_hp[c])) : 1;
    mag += (d << 3 | fr << 1 | e) + 1;
    // how often each came
    ++n_.sign[c][negative];
    ++n_.classes[c][cls];
    if (!cls) { ++n_.class0[c][d]; ++n_.class0_fp[c][d][fr]; ++n_.class0_hp[c][e]; }
    else { for (int i = 0; i < cls; ++i) ++n_.bits[c][i][d >> i & 1]; ++n_.fp[c][fr]; ++n_.hp[c][e]; }
    return negative ? -mag : mag;
}
Mv Decoder::ReadMv(Mv pred) {
    const bool hp = p_.high_precision_mv && std::abs(pred.y) >> 3 < 8 && std::abs(pred.x) >> 3 < 8;
    const int joint = Tree(kJointTree, pr_.mv.joints);
    ++n_.joints[joint];
    if (joint & 2) pred.y = static_cast<i16>(pred.y + ReadMvPart(0, hp));
    if (joint & 1) pred.x = static_cast<i16>(pred.x + ReadMvPart(1, hp));
    return pred;
}

// ---- a block ----

bool Decoder::Block(int row, int col, int size) {
    row_ = row;
    col_ = col;
    bw_ = 1 << kWide[size];
    bh_ = 1 << kHigh[size];
    above_ = row ? grid_[static_cast<size_t>((row - 1) * cols_ + col)] : nullptr;
    left_ = col > tile_from_ ? grid_[static_cast<size_t>(row * cols_ + col - 1)] : nullptr;
    if (used_ == info_.size()) return false;
    ModeInfo& m = info_[used_++];
    m = {};
    m.size = static_cast<u8>(size);
    mi_ = &m;
    to_left_ = -col * 64;
    to_right_ = (cols_ - bw_ - col) * 64;
    to_top_ = -row * 64;
    to_bottom_ = (rows_ - bh_ - row) * 64;
    if (p_.key_frame || p_.intra_only) IntraFrameMode(m);
    else if (!InterFrameMode(m)) return false;
    m.level = static_cast<u8>(p_.filter_level ? Level(m) : 0);
    const int xs = std::min(bw_, cols_ - col), ys = std::min(bh_, rows_ - row);
    for (int y = 0; y < ys; ++y)
        for (int x = 0; x < xs; ++x) {
            const size_t at = static_cast<size_t>((row + y) * cols_ + col + x);
            grid_[at] = &m;
            pic_.motion[at] = {{m.mv[0], m.mv[1]}, {m.ref[0], m.ref[1]}};
        }
    if (m.skip)
        for (int c = 0; c < 3; ++c) {
            const int w = c ? bw_ : bw_ * 2, h = c ? bh_ : bh_ * 2, x = c ? col : col * 2, y = c ? row & 7 : (row & 7) * 2;
            std::memset(&above_coef_[c][static_cast<size_t>(x)], 0, static_cast<size_t>(w));
            std::memset(&left_coef_[c][y], 0, static_cast<size_t>(h));
        }
    const bool inter = m.inter();
    if (inter) PredictInter(m);
    if (inter && m.skip) return true;
    bool any = false;
    static constexpr const u16* kScan[4][3] = {{kDefaultScan4, kRowScan4, kColScan4}, {kDefaultScan8, kRowScan8, kColScan8}, {kDefaultScan16, kRowScan16, kColScan16}, {kDefaultScan32, kDefaultScan32, kDefaultScan32}};
    static constexpr const u16* kNearby[4][3] = {{kDefaultNear4, kRowNear4, kColNear4}, {kDefaultNear8, kRowNear8, kColNear8}, {kDefaultNear16, kRowNear16, kColNear16}, {kDefaultNear32, kDefaultNear32, kDefaultNear32}};
    for (int c = 0; c < 3; ++c) {
        const int tx = c ? std::min<int>(m.tx, kMaxUvTx[size]) : m.tx, step = 1 << tx;
        const int w4 = c ? bw_ : bw_ * 2, xs4 = c ? xs : xs * 2, ys4 = c ? ys : ys * 2;
        for (int y = 0; y < ys4; y += step)
            for (int x = 0; x < xs4; x += step) {
                int type = 0;
                if (!inter) {
                    const int mode = c ? m.uv_mode : m.sub_mode[size < k8x8 ? y * 2 + x : 0];
                    PredictIntra(c, x, y, tx, mode, w4);
                    if (m.skip) continue;
                    if (!c && tx < 3 && !p_.lossless) type = kTxType[mode];
                }
                const int which = type == 1 ? 1 : type == 2 ? 2 : 0;
                const int eob = Tokens(c, x, y, tx, kScan[tx][which], kNearby[tx][which], inter, m.segment);
                if (!eob) continue;
                any = true;
                Transform(c, x, y, tx, type, eob);
            }
    }
    if (inter && !any && size >= k8x8) m.skip = true; // for the loop filter, and for the blocks that follow
    return true;
}

// ---- coefficients ----

int Decoder::Tokens(int plane, int x4, int y4, int tx, const u16* scan, const u16* near, bool inter, int seg) {
    const int n4 = 1 << tx;
    u8* above = &above_coef_[plane][static_cast<size_t>((plane ? col_ : col_ * 2) + x4)];
    u8* left = &left_coef_[plane][(plane ? row_ & 7 : (row_ & 7) * 2) + y4];
    int a = 0, l = 0;
    for (int i = 0; i < n4; ++i) { a |= above[i]; l |= left[i]; }
    int ctx = (a != 0) + (l != 0);
    const u16* q = quant_[seg][plane != 0];
    const auto* probs = pr_.coef[tx][plane != 0][inter];
    auto* counts = n_.coef[tx][plane != 0][inter];
    auto* branches = n_.eob_branch[tx][plane != 0][inter];
    static constexpr u8 kBands4[16] = {0, 1, 1, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 5, 5, 5};
    static constexpr u8 kBands[21] = {0, 1, 1, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4};
    u8 tokens[1024];
    const int max = 16 << (tx * 2);
    int c = 0;
    const auto next = [&] { ctx = (1 + tokens[near[c * 2]] + tokens[near[c * 2 + 1]]) >> 1; };
    const auto band = [&] { return tx ? (c < 21 ? kBands[c] : 5) : kBands4[c]; };
    const auto extra = [&](std::initializer_list<u8> p) { int v = 0; for (u8 k : p) v = v << 1 | static_cast<int>(b_.Read(k)); return v; };
    while (c < max) {
        int k = band();
        const u8* p = probs[k][ctx];
        ++branches[k][ctx];
        if (!b_.Read(p[0])) { ++counts[k][ctx][3]; break; }
        while (!b_.Read(p[1])) {
            ++counts[k][ctx][0];
            tokens[scan[c]] = 0;
            if (++c >= max) goto done;
            next();
            k = band();
            p = probs[k][ctx];
        }
        int v;
        u8 token;
        if (!b_.Read(p[2])) { ++counts[k][ctx][1]; v = 1; token = 1; }
        else {
            ++counts[k][ctx][2];
            const u8* t = kPareto + (p[2] - 1) * 8;
            if (!b_.Read(t[0])) {
                if (!b_.Read(t[1])) { v = 2; token = 2; }
                else { v = 3 + static_cast<int>(b_.Read(t[2])); token = 3; }
            } else if (!b_.Read(t[3])) {
                token = 4;
                v = b_.Read(t[4]) ? 7 + extra({165, 145}) : 5 + extra({159});
            } else {
                token = 5;
                if (!b_.Read(t[5])) v = b_.Read(t[6]) ? 19 + extra({176, 155, 140, 135}) : 11 + extra({173, 148, 140});
                else v = b_.Read(t[7]) ? 67 + extra({254, 254, 254, 252, 249, 243, 230, 196, 177, 153, 140, 133, 130, 129}) : 35 + extra({180, 157, 141, 134, 130});
            }
        }
        tokens[scan[c]] = token;
        v = (v * q[c != 0]) >> (tx == 3);
        coef_[scan[c]] = static_cast<i16>(b_.Read(128) ? -v : v);
        if (++c < max) next();
    }
done:
    // what lies outside the picture counts as empty
    const int xs = ((plane ? cols_ : cols_ * 2)) - ((plane ? col_ : col_ * 2) + x4), ys = (plane ? rows_ : rows_ * 2) - ((plane ? row_ : row_ * 2) + y4);
    for (int i = 0; i < n4; ++i) { above[i] = c > 0 && i < xs; left[i] = c > 0 && i < ys; }
    return c;
}

// ---- transforms ----

constexpr i32 kCos[33] = {16384, 16364, 16305, 16207, 16069, 15893, 15679, 15426, 15137, 14811, 14449, 14053, 13623, 13160, 12665, 12140, 11585,
                          11003, 10394, 9760, 9102, 8423, 7723, 7005, 6270, 5520, 4756, 3981, 3196, 2404, 1606, 804, 0}; // cos(k pi / 64)
inline i32 Round(i64 v) { return static_cast<i16>((v + 8192) >> 14); }
inline i32 Wrap(i32 v) { return static_cast<i16>(v); }
// (a, b) turned: a cos(x) - b cos(y), a cos(y) + b cos(x)
inline void Turn(i32& a, i32& b, int x, int y) {
    const i64 p = i64{a} * kCos[x] - i64{b} * kCos[y], q = i64{a} * kCos[y] + i64{b} * kCos[x];
    a = Round(p);
    b = Round(q);
}
inline void Sum(i32& a, i32& b) { const i32 s = Wrap(a + b), d = Wrap(a - b); a = s; b = d; } // sum, difference
inline void Half(i32& a, i32& b) { const i64 d = i64{b - a} * 11585, s = i64{a + b} * 11585; a = Round(d); b = Round(s); } // (b - a, a + b) / sqrt 2

template <int S> void Cosine4(const i16* in, i32* o) {
    const i64 a = in[0], b = in[2 * S];
    const i32 e0 = Round((a + b) * 11585), e1 = Round((a - b) * 11585);
    i32 c = in[S], d = in[3 * S];
    Turn(c, d, 24, 8);
    o[0] = Wrap(e0 + d); o[1] = Wrap(e1 + c); o[2] = Wrap(e1 - c); o[3] = Wrap(e0 - d);
}
template <int S> void Cosine8(const i16* in, i32* o) {
    i32 e[4];
    Cosine4<S * 2>(in, e);
    i32 a = in[S], b = in[5 * S], c = in[3 * S], d = in[7 * S];
    Turn(a, d, 28, 4);
    Turn(b, c, 12, 20);
    Sum(a, b); // a + b, a - b
    Sum(d, c); // c + d, d - c
    Half(b, c);
    const i32 f[4] = {d, c, b, a};
    for (int k = 0; k < 4; ++k) { o[k] = Wrap(e[k] + f[k]); o[7 - k] = Wrap(e[k] - f[k]); }
}
template <int S> void Cosine16(const i16* in, i32* o) {
    i32 e[8];
    Cosine8<S * 2>(in, e);
    i32 s8 = in[S], s15 = in[15 * S], s9 = in[9 * S], s14 = in[7 * S], s10 = in[5 * S], s13 = in[11 * S], s11 = in[13 * S], s12 = in[3 * S];
    Turn(s8, s15, 30, 2);
    Turn(s9, s14, 14, 18);
    Turn(s10, s13, 22, 10);
    Turn(s11, s12, 6, 26);
    Sum(s8, s9);
    Sum(s11, s10);
    Sum(s12, s13);
    Sum(s15, s14);
    { const i32 a = s9, b = s14; s9 = Round(-i64{a} * kCos[8] + i64{b} * kCos[24]); s14 = Round(i64{a} * kCos[24] + i64{b} * kCos[8]); }
    { const i32 a = s10, b = s13; s10 = Round(-i64{a} * kCos[24] - i64{b} * kCos[8]); s13 = Round(-i64{a} * kCos[8] + i64{b} * kCos[24]); }
    Sum(s8, s11);
    Sum(s9, s10);
    Sum(s15, s12);
    Sum(s14, s13);
    Half(s10, s13);
    Half(s11, s12);
    const i32 f[8] = {s15, s14, s13, s12, s11, s10, s9, s8};
    for (int k = 0; k < 8; ++k) { o[k] = Wrap(e[k] + f[k]); o[15 - k] = Wrap(e[k] - f[k]); }
}
template <int S> void Cosine32(const i16* in, i32* o) {
    i32 e[16], s[32];
    Cosine16<S * 2>(in, e);
    static constexpr u8 kIn[8][4] = {{1, 31, 31, 1}, {17, 15, 15, 17}, {9, 23, 23, 9}, {25, 7, 7, 25}, {5, 27, 27, 5}, {21, 11, 11, 21}, {13, 19, 19, 13}, {29, 3, 3, 29}};
    for (int k = 0; k < 8; ++k) { s[16 + k] = in[kIn[k][0] * S]; s[31 - k] = in[kIn[k][1] * S]; Turn(s[16 + k], s[31 - k], kIn[k][2], kIn[k][3]); }
    Sum(s[16], s[17]); Sum(s[19], s[18]); Sum(s[20], s[21]); Sum(s[23], s[22]);
    Sum(s[24], s[25]); Sum(s[27], s[26]); Sum(s[28], s[29]); Sum(s[31], s[30]);
    const auto turn2 = [&](int i, int j, int x, int y) { // -a cos x + b cos y, a cos y + b cos x
        const i64 a = s[i], b = s[j];
        s[i] = Round(-a * kCos[x] + b * kCos[y]);
        s[j] = Round(a * kCos[y] + b * kCos[x]);
    };
    const auto turn3 = [&](int i, int j, int x, int y) { // -a cos x - b cos y, -a cos y + b cos x
        const i64 a = s[i], b = s[j];
        s[i] = Round(-a * kCos[x] - b * kCos[y]);
        s[j] = Round(-a * kCos[y] + b * kCos[x]);
    };
    turn2(17, 30, 4, 28); turn3(18, 29, 28, 4); turn2(21, 26, 20, 12); turn3(22, 25, 12, 20);
    Sum(s[16], s[19]); Sum(s[17], s[18]); Sum(s[23], s[20]); Sum(s[22], s[21]);
    Sum(s[24], s[27]); Sum(s[25], s[26]); Sum(s[31], s[28]); Sum(s[30], s[29]);
    turn2(18, 29, 8, 24); turn2(19, 28, 8, 24); turn3(20, 27, 24, 8); turn3(21, 26, 24, 8);
    Sum(s[16], s[23]); Sum(s[17], s[22]); Sum(s[18], s[21]); Sum(s[19], s[20]);
    Sum(s[31], s[24]); Sum(s[30], s[25]); Sum(s[29], s[26]); Sum(s[28], s[27]);
    Half(s[20], s[27]); Half(s[21], s[26]); Half(s[22], s[25]); Half(s[23], s[24]);
    for (int k = 0; k < 16; ++k) { o[k] = Wrap(e[k] + s[31 - k]); o[31 - k] = Wrap(e[k] - s[31 - k]); }
}
template <int S> void Sine4(const i16* in, i32* o) {
    constexpr i64 k1 = 5283, k2 = 9929, k3 = 13377, k4 = 15212;
    const i64 a = in[0], b = in[S], c = in[2 * S], d = in[3 * S];
    const i64 s0 = k1 * a + k4 * c + k2 * d, s1 = k2 * a - k1 * c - k4 * d, s3 = k3 * b, s2 = k3 * Wrap(static_cast<i32>(a - c + d));
    o[0] = Round(s0 + s3);
    o[1] = Round(s1 + s3);
    o[2] = Round(s2);
    o[3] = Round(s0 + s1 - s3);
}
// Pairs of the sine transforms' first stage: p = a cos x + b cos y, q = a cos y - b cos x, not rounded yet.
struct Pair { i64 p, q; };
inline Pair Cross(i32 a, i32 b, int x, int y) { return {i64{a} * kCos[x] + i64{b} * kCos[y], i64{a} * kCos[y] - i64{b} * kCos[x]}; }
template <int S> void Sine8(const i16* in, i32* o) {
    const Pair a = Cross(in[7 * S], in[0], 2, 30), b = Cross(in[5 * S], in[2 * S], 10, 22), c = Cross(in[3 * S], in[4 * S], 18, 14), d = Cross(in[S], in[6 * S], 26, 6);
    const i32 x0 = Round(a.p + c.p), x1 = Round(a.q + c.q), x2 = Round(b.p + d.p), x3 = Round(b.q + d.q);
    const i32 x4 = Round(a.p - c.p), x5 = Round(a.q - c.q), x6 = Round(b.p - d.p), x7 = Round(b.q - d.q);
    const Pair e = Cross(x4, x5, 8, 24);
    const Pair f = {-i64{x6} * kCos[24] + i64{x7} * kCos[8], i64{x6} * kCos[8] + i64{x7} * kCos[24]};
    const i32 y0 = Wrap(x0 + x2), y1 = Wrap(x1 + x3), y2 = Wrap(x0 - x2), y3 = Wrap(x1 - x3);
    const i32 y4 = Round(e.p + f.p), y5 = Round(e.q + f.q), y6 = Round(e.p - f.p), y7 = Round(e.q - f.q);
    const auto half = [](i32 u) { return Round(i64{u} * 11585); };
    o[0] = y0; o[1] = Wrap(-y4); o[2] = half(y6 + y7); o[3] = Wrap(-half(y2 + y3));
    o[4] = half(y2 - y3); o[5] = Wrap(-half(y6 - y7)); o[6] = y5; o[7] = Wrap(-y1);
}
template <int S> void Sine16(const i16* in, i32* o) {
    static constexpr u8 kIn[8][4] = {{15, 0, 1, 31}, {13, 2, 5, 27}, {11, 4, 9, 23}, {9, 6, 13, 19}, {7, 8, 17, 15}, {5, 10, 21, 11}, {3, 12, 25, 7}, {1, 14, 29, 3}};
    Pair s[8];
    for (int k = 0; k < 8; ++k) s[k] = Cross(in[kIn[k][0] * S], in[kIn[k][1] * S], kIn[k][2], kIn[k][3]);
    i32 x[16];
    for (int k = 0; k < 4; ++k) {
        x[k * 2] = Round(s[k].p + s[k + 4].p); x[k * 2 + 1] = Round(s[k].q + s[k + 4].q);
        x[k * 2 + 8] = Round(s[k].p - s[k + 4].p); x[k * 2 + 9] = Round(s[k].q - s[k + 4].q);
    }
    const auto back = [](i32 a, i32 b, int c, int d) { return Pair{-i64{a} * kCos[c] + i64{b} * kCos[d], i64{a} * kCos[d] + i64{b} * kCos[c]}; };
    const Pair p8 = Cross(x[8], x[9], 4, 28), p10 = Cross(x[10], x[11], 20, 12), p12 = back(x[12], x[13], 28, 4), p14 = back(x[14], x[15], 12, 20);
    for (int k = 0; k < 4; ++k) { const i32 a = x[k], b = x[k + 4]; x[k] = Wrap(a + b); x[k + 4] = Wrap(a - b); }
    x[8] = Round(p8.p + p12.p); x[9] = Round(p8.q + p12.q); x[10] = Round(p10.p + p14.p); x[11] = Round(p10.q + p14.q);
    x[12] = Round(p8.p - p12.p); x[13] = Round(p8.q - p12.q); x[14] = Round(p10.p - p14.p); x[15] = Round(p10.q - p14.q);
    for (int g = 0; g < 16; g += 8) {
        const Pair p4 = Cross(x[g + 4], x[g + 5], 8, 24), p6 = back(x[g + 6], x[g + 7], 24, 8);
        for (int k = 0; k < 2; ++k) { const i32 a = x[g + k], b = x[g + k + 2]; x[g + k] = Wrap(a + b); x[g + k + 2] = Wrap(a - b); }
        x[g + 4] = Round(p4.p + p6.p); x[g + 5] = Round(p4.q + p6.q); x[g + 6] = Round(p4.p - p6.p); x[g + 7] = Round(p4.q - p6.q);
    }
    const auto half = [](i64 u) { return Round(u * 11585); };
    o[0] = x[0]; o[1] = Wrap(-x[8]); o[2] = x[12]; o[3] = Wrap(-x[4]);
    o[4] = half(i64{x[6]} + x[7]); o[5] = half(-(i64{x[14]} + x[15])); o[6] = half(i64{x[10]} + x[11]); o[7] = half(-(i64{x[2]} + x[3]));
    o[8] = half(i64{x[2]} - x[3]); o[9] = half(i64{x[11]} - x[10]); o[10] = half(i64{x[14]} - x[15]); o[11] = half(i64{x[7]} - x[6]);
    o[12] = x[5]; o[13] = Wrap(-x[13]); o[14] = x[9]; o[15] = Wrap(-x[1]);
}

template <int N> void Add(i16* c, u8* d, size_t st, int type, int shift, int rows) {
    // rows first (only the first `rows` have coefficients), then columns
    i16 t[N * N];
    i32 o[N];
    for (int y = 0; y < N; ++y) {
        if (y >= rows) { std::memset(t + y * N, 0, sizeof(i16) * N); continue; }
        const i16* x = c + y * N;
        if constexpr (N == 4) type & 2 ? Sine4<1>(x, o) : Cosine4<1>(x, o);
        else if constexpr (N == 8) type & 2 ? Sine8<1>(x, o) : Cosine8<1>(x, o);
        else if constexpr (N == 16) type & 2 ? Sine16<1>(x, o) : Cosine16<1>(x, o);
        else Cosine32<1>(x, o);
        for (int k = 0; k < N; ++k) t[y * N + k] = static_cast<i16>(o[k]);
    }
    for (int x = 0; x < N; ++x) {
        const i16* v = t + x;
        if constexpr (N == 4) type & 1 ? Sine4<N>(v, o) : Cosine4<N>(v, o);
        else if constexpr (N == 8) type & 1 ? Sine8<N>(v, o) : Cosine8<N>(v, o);
        else if constexpr (N == 16) type & 1 ? Sine16<N>(v, o) : Cosine16<N>(v, o);
        else Cosine32<N>(v, o);
        for (int y = 0; y < N; ++y) { u8& p = d[static_cast<size_t>(y) * st + static_cast<size_t>(x)]; p = ClipU8(p + ((o[y] + (1 << (shift - 1))) >> shift)); }
    }
}
void Walsh(const i16* c, u8* d, size_t st) { // lossless
    i32 t[16];
    const auto pass = [](i32 a, i32 b1, i32 c1, i32 d1, i32* o, int s) { // in: 0, 3, 1, 2
        a += c1;
        d1 -= b1;
        const i32 e = (a - d1) >> 1;
        b1 = e - b1;
        c1 = e - c1;
        a -= b1;
        d1 += c1;
        o[0] = Wrap(a); o[s] = Wrap(b1); o[2 * s] = Wrap(c1); o[3 * s] = Wrap(d1);
    };
    for (int y = 0; y < 4; ++y) pass(c[y * 4] >> 2, c[y * 4 + 3] >> 2, c[y * 4 + 1] >> 2, c[y * 4 + 2] >> 2, t + y * 4, 1);
    for (int x = 0; x < 4; ++x) {
        i32 o[4];
        pass(t[x], t[12 + x], t[4 + x], t[8 + x], o, 1);
        for (int y = 0; y < 4; ++y) { u8& p = d[static_cast<size_t>(y) * st + static_cast<size_t>(x)]; p = ClipU8(p + o[y]); }
    }
}
void Decoder::Transform(int plane, int x4, int y4, int tx, int type, int eob) {
    const size_t st = pic_.stride(plane);
    u8* d = pic_.plane[plane].data() + static_cast<size_t>((plane ? row_ * 4 : row_ * 8) + y4 * 4) * st + static_cast<size_t>((plane ? col_ * 4 : col_ * 8) + x4 * 4);
    const int n = 4 << tx;
    if (p_.lossless) Walsh(coef_, d, st);
    else if (eob == 1 && !type) { // only the mean
        const int v = Round(i64{Round(i64{coef_[0]} * 11585)} * 11585), shift = tx == 0 ? 4 : tx == 1 ? 5 : 6, add = (v + (1 << (shift - 1))) >> shift;
        for (int y = 0; y < n; ++y) for (int x = 0; x < n; ++x) { u8& p = d[static_cast<size_t>(y) * st + static_cast<size_t>(x)]; p = ClipU8(p + add); }
        coef_[0] = 0;
        return;
    } else {
        // the last row with a coefficient
        int rows = n;
        if (tx >= 2) { while (rows > 1) { const i16* r = coef_ + (rows - 1) * n; bool any = false; for (int k = 0; k < n; ++k) any |= r[k] != 0; if (any) break; --rows; } }
        if (tx == 0) Add<4>(coef_, d, st, type, 4, 4);
        else if (tx == 1) Add<8>(coef_, d, st, type, 5, 8);
        else if (tx == 2) Add<16>(coef_, d, st, type, 6, rows);
        else Add<32>(coef_, d, st, type, 6, rows);
    }
    std::memset(coef_, 0, sizeof(i16) * static_cast<size_t>(n * n));
}

// ---- intra prediction ----

void Decoder::PredictIntra(int plane, int x4, int y4, int tx, int mode, int w4) {
    const size_t st = pic_.stride(plane);
    const int n = 4 << tx, sh = plane ? 2 : 3;
    const int x0 = (col_ << sh) + x4 * 4, y0 = (row_ << sh) + y4 * 4;
    const int width = cols_ << sh, height = rows_ << sh; // (up to whole blocks of 8)
    u8* d = pic_.plane[plane].data() + static_cast<size_t>(y0) * st + static_cast<size_t>(x0);
    const bool top = y4 || above_, left = x4 || left_, right = x4 + (1 << tx) < w4;
    u8 buffer[16 + 64], l[32];
    u8* a = buffer + 16;
    if (left) {
        const int have = std::min(n, height - y0);
        for (int k = 0; k < have; ++k) l[k] = d[static_cast<size_t>(k) * st - 1];
        for (int k = std::max(have, 0); k < n; ++k) l[k] = l[have - 1];
    } else std::memset(l, 129, sizeof l);
    if (top) {
        const u8* t = d - st;
        // (the samples to the right of the block above count for blocks of 4 only)
        const int want = tx == 0 && right ? 2 * n : n, have = std::min(want, width - x0);
        std::memcpy(a, t, static_cast<size_t>(have));
        std::memset(a + have, a[have - 1], static_cast<size_t>(2 * n - have));
        a[-1] = left ? t[-1] : 129;
    } else { std::memset(a, 127, static_cast<size_t>(2 * n)); a[-1] = 127; }
    const auto put = [&](int x, int y, int v) { d[static_cast<size_t>(y) * st + static_cast<size_t>(x)] = static_cast<u8>(v); };
    const auto avg2 = [](int p, int q) { return (p + q + 1) >> 1; };
    const auto avg3 = [](int p, int q, int r) { return (p + 2 * q + r + 2) >> 2; };
    switch (mode) {
    case kDc: {
        int sum = 0;
        if (top) for (int k = 0; k < n; ++k) sum += a[k];
        if (left) for (int k = 0; k < n; ++k) sum += l[k];
        const int v = top && left ? (sum + n) >> (tx + 3) : top || left ? (sum + n / 2) >> (tx + 2) : 128;
        for (int y = 0; y < n; ++y) std::memset(d + static_cast<size_t>(y) * st, v, static_cast<size_t>(n));
        return;
    }
    case kV: for (int y = 0; y < n; ++y) std::memcpy(d + static_cast<size_t>(y) * st, a, static_cast<size_t>(n)); return;
    case kH: for (int y = 0; y < n; ++y) std::memset(d + static_cast<size_t>(y) * st, l[y], static_cast<size_t>(n)); return;
    case kTm: for (int y = 0; y < n; ++y) for (int x = 0; x < n; ++x) put(x, y, ClipU8(l[y] + a[x] - a[-1])); return;
    case kD45:
        for (int y = 0; y < n; ++y) for (int x = 0; x < n; ++x) { const int k = x + y; put(x, y, k + 2 < 2 * n ? avg3(a[k], a[k + 1], a[k + 2]) : a[2 * n - 1]); }
        return;
    case kD63:
        if (tx == 0) {
            for (int y = 0; y < n; ++y) for (int x = 0; x < n; ++x) { const int k = x + (y >> 1); put(x, y, y & 1 ? avg3(a[k], a[k + 1], a[k + 2]) : avg2(a[k], a[k + 1])); }
            return;
        }
        for (int y = 0; y < n; ++y) // (past the block's width: its last sample)
            for (int x = 0; x < n; ++x) {
                const int k = x + (y >> 1);
                put(x, y, y >= 2 && x >= n - 1 - (y >> 1) ? a[n - 1] : y & 1 ? avg3(a[k], a[k + 1], a[k + 2]) : avg2(a[k], a[k + 1]));
            }
        return;
    case kD207:
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x) {
                const int k = y + (x >> 1), p = l[std::min(k, n - 1)], q = l[std::min(k + 1, n - 1)], r = l[std::min(k + 2, n - 1)];
                put(x, y, x & 1 ? avg3(p, q, r) : avg2(p, q));
            }
        return;
    default: break;
    }
    // from the edge that runs up the left side, around the corner and along the top: e[0] the corner
    u8 edge[65];
    u8* e = edge + 32;
    for (int k = 0; k < n; ++k) { e[-1 - k] = l[k]; e[1 + k] = a[k]; }
    e[0] = a[-1];
    const auto f3 = [&](int k) { return avg3(e[k - 1], e[k], e[k + 1]); };
    if (mode == kD135) { for (int y = 0; y < n; ++y) for (int x = 0; x < n; ++x) put(x, y, f3(x - y)); return; }
    if (mode == kD117) {
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x) {
                const int k = x - (y >> 1);
                put(x, y, k >= 0 ? (y & 1 ? f3(k) : avg2(e[k], e[k + 1])) : f3(2 * x - y + 1));
            }
        return;
    }
    for (int y = 0; y < n; ++y) // kD153
        for (int x = 0; x < n; ++x) {
            const int k = y - (x >> 1);
            put(x, y, k >= 0 ? (x & 1 ? f3(-k) : avg2(e[-k], e[-k - 1])) : f3(x - 2 * y - 1));
        }
}

// ---- inter prediction ----

namespace {
// A row of `w` samples through one filter; false: not in this width (the plain loop does it).
inline bool TapsRow(const u8* s, ptrdiff_t step, const i16* f, u8* o, int w, bool average) {
    if (!pixels::kFast || (w != 4 && w % 8)) return false;
    if (w == 4) { pixels::Taps<4>(s, step, f, o, average); return true; }
    for (int i = 0; i < w; i += 8) pixels::Taps<8>(s + i, step, f, o + i, average);
    return true;
}
} // namespace

void Decoder::PredictInterBlock(int plane, int x, int y, int w, int h, int bw, int bh, Mv mv, const Vp9Picture& ref, bool average, int filter) {
    const int ss = plane ? 1 : 0, sh = plane ? 2 : 3;
    const int width = static_cast<int>((ref.width + static_cast<u32>(ss)) >> ss), height = static_cast<int>((ref.height + static_cast<u32>(ss)) >> ss);
    const size_t rs = ref.stride(plane), st = pic_.stride(plane);
    const int bx = (col_ << sh) + x, by = (row_ << sh) + y;
    u8* d = pic_.plane[plane].data() + static_cast<size_t>(by) * st + static_cast<size_t>(bx);
    int mx = mv.x * (2 >> ss), my = mv.y * (2 >> ss); // sixteenths
    int x0, y0, fx, fy, xs = 16, ys = 16;
    if (ref.width == p_.width && ref.height == p_.height) {
        x0 = bx + (mx >> 4); y0 = by + (my >> 4);
        fx = mx & 15; fy = my & 15;
    } else {
        const int r = &ref == p_.ref[0].get() ? 0 : &ref == p_.ref[1].get() ? 1 : 2;
        const auto sx = [&](i64 v) { return static_cast<int>(v * scale_x_[r] >> 14); };
        const auto sy = [&](i64 v) { return static_cast<int>(v * scale_y_[r] >> 14); };
        const int left = (4 + bw) << 4, up = (4 + bh) << 4;
        mx = Clip3(to_left_ * (2 >> ss) - left, to_right_ * (2 >> ss) + left - 16, mx);
        my = Clip3(to_top_ * (2 >> ss) - up, to_bottom_ * (2 >> ss) + up - 16, my);
        const int px = sx(mx) + (sx(i64{col_ * 8 + x} << 4) & 15), py = sy(my) + (sy(i64{row_ * 8 + y} << 4) & 15);
        x0 = sx(bx) + (px >> 4); y0 = sy(by) + (py >> 4);
        fx = px & 15; fy = py & 15;
        xs = sx(16); ys = sy(16);
    }
    // the samples needed: three before, four after
    const int need_w = ((fx + (w - 1) * xs) >> 4) + 8, need_h = ((fy + (h - 1) * ys) >> 4) + 8;
    const u8* s;
    size_t ss_ = rs;
    alignas(16) u8 window[(64 * 2 + 16) * (64 * 2 + 16)];
    if (x0 - 3 >= 0 && y0 - 3 >= 0 && x0 - 3 + need_w <= width && y0 - 3 + need_h <= height) s = ref.plane[plane].data() + static_cast<size_t>(y0) * rs + static_cast<size_t>(x0);
    else {
        ss_ = 144;
        for (int j = 0; j < need_h; ++j) {
            const u8* row = ref.plane[plane].data() + static_cast<size_t>(Clip3(0, height - 1, y0 - 3 + j)) * rs;
            u8* o = window + j * 144;
            const int first = x0 - 3, before = Clip3(0, need_w, -first), inside = Clip3(0, need_w - before, width - std::max(first, 0));
            std::memset(o, row[0], static_cast<size_t>(before));
            if (inside > 0) std::memcpy(o + before, row + first + before, static_cast<size_t>(inside));
            std::memset(o + before + std::max(inside, 0), row[width - 1], static_cast<size_t>(need_w - before - std::max(inside, 0)));
        }
        s = window + 3 * 144 + 3;
    }
    const i16* k = kFilters + filter * 128;
    const auto store = [&](u8* o, int v) { *o = static_cast<u8>(average ? (*o + v + 1) >> 1 : v); };
    if (xs == 16 && ys == 16 && !fy) {
        if (!fx) {
            for (int j = 0; j < h; ++j, s += ss_, d += st) {
                if (!average) std::memcpy(d, s, static_cast<size_t>(w));
                else for (int i = 0; i < w; ++i) d[i] = static_cast<u8>((d[i] + s[i] + 1) >> 1);
            }
            return;
        }
        const i16* f = k + fx * 8;
        for (int j = 0; j < h; ++j, s += ss_, d += st)
            if (!TapsRow(s - 3, 1, f, d, w, average)) for (int i = 0; i < w; ++i) store(d + i, ClipU8((s[i - 3] * f[0] + s[i - 2] * f[1] + s[i - 1] * f[2] + s[i] * f[3] + s[i + 1] * f[4] + s[i + 2] * f[5] + s[i + 3] * f[6] + s[i + 4] * f[7] + 64) >> 7));
        return;
    }
    alignas(16) u8 mid[(64 * 2 + 16) * 64];
    const u8* m = s - 3 * ss_;
    size_t ms = ss_;
    if (fx || xs != 16) {
        for (int j = 0; j < need_h; ++j) {
            const u8* r = s + (static_cast<ptrdiff_t>(j) - 3) * static_cast<ptrdiff_t>(ss_);
            u8* o = mid + j * 64;
            if (xs == 16) {
                const i16* f = k + fx * 8;
                if (!TapsRow(r - 3, 1, f, o, w, false)) for (int i = 0; i < w; ++i) o[i] = ClipU8((r[i - 3] * f[0] + r[i - 2] * f[1] + r[i - 1] * f[2] + r[i] * f[3] + r[i + 1] * f[4] + r[i + 2] * f[5] + r[i + 3] * f[6] + r[i + 4] * f[7] + 64) >> 7);
            } else
                for (int i = 0, at = fx; i < w; ++i, at += xs) {
                    const u8* q = r + (at >> 4) - 3;
                    const i16* f = k + (at & 15) * 8;
                    int v = 64;
                    for (int t = 0; t < 8; ++t) v += q[t] * f[t];
                    o[i] = ClipU8(v >> 7);
                }
        }
        m = mid;
        ms = 64;
    }
    for (int j = 0, at = fy; j < h; ++j, at += ys, d += st) {
        const u8* q = m + static_cast<size_t>(at >> 4) * ms;
        const i16* f = k + (at & 15) * 8;
        if (!TapsRow(q, static_cast<ptrdiff_t>(ms), f, d, w, average)) for (int i = 0; i < w; ++i) store(d + i, ClipU8((q[i] * f[0] + q[ms + i] * f[1] + q[2 * ms + i] * f[2] + q[3 * ms + i] * f[3] + q[4 * ms + i] * f[4] + q[5 * ms + i] * f[5] + q[6 * ms + i] * f[6] + q[7 * ms + i] * f[7] + 64) >> 7));
    }
}

void Decoder::PredictInter(const ModeInfo& m) {
    for (int r = 0; r < 1 + m.compound(); ++r) {
        const Vp9Picture& ref = *p_.ref[m.ref[r] - 1];
        for (int c = 0; c < 3; ++c) {
            const int w = (bw_ * 8) >> (c != 0), h = (bh_ * 8) >> (c != 0);
            if (m.size >= k8x8) { PredictInterBlock(c, 0, 0, w, h, w, h, m.mv[r], ref, r, m.interp); continue; }
            if (!c) { for (int b = 0; b < 4; ++b) PredictInterBlock(0, (b & 1) * 4, (b >> 1) * 4, 4, 4, 8, 8, m.sub_mv[b][r], ref, r, m.interp); continue; }
            const auto mean = [&](i16 Mv::*f) { const int v = m.sub_mv[0][r].*f + m.sub_mv[1][r].*f + m.sub_mv[2][r].*f + m.sub_mv[3][r].*f; return static_cast<i16>((v < 0 ? v - 2 : v + 2) / 4); };
            PredictInterBlock(c, 0, 0, 4, 4, 4, 4, {mean(&Mv::x), mean(&Mv::y)}, ref, r, m.interp);
        }
    }
}

// ---- the loop filter ----

int Decoder::Level(const ModeInfo& m) const {
    int v = static_cast<int>(p_.filter_level);
    if (Feature(m.segment, 1)) v = Clip3(0, 63, p_.seg_data[m.segment][1] + (p_.seg_absolute ? 0 : v));
    if (!p_.lf_deltas) return v;
    const int scale = 1 << (v >> 5);
    v += p_.ref_deltas[m.ref[0]] * scale;
    if (m.inter()) v += p_.mode_deltas[m.mode != kZero] * scale;
    return Clip3(0, 63, v);
}

inline i32 ClipI8(i32 v) { return Clip3(-128, 127, v); }
// One line across an edge, q0 at p[0]. size: 4, 8 or 16 (how far it may smooth).
inline void FilterLine(u8* p, ptrdiff_t s, int size, int limit, int blimit, int thresh) {
    const int p3 = p[-4 * s], p2 = p[-3 * s], p1 = p[-2 * s], p0 = p[-s], q0 = p[0], q1 = p[s], q2 = p[2 * s], q3 = p[3 * s];
    const auto far = [](int a, int b, int l) { return std::abs(a - b) > l; };
    if (far(p3, p2, limit) || far(p2, p1, limit) || far(p1, p0, limit) || far(q1, q0, limit) || far(q2, q1, limit) || far(q3, q2, limit) || std::abs(p0 - q0) * 2 + std::abs(p1 - q1) / 2 > blimit) return;
    if (size > 4 && !(far(p1, p0, 1) || far(q1, q0, 1) || far(p2, p0, 1) || far(q2, q0, 1) || far(p3, p0, 1) || far(q3, q0, 1))) {
        if (size == 16) {
            const int p4 = p[-5 * s], p5 = p[-6 * s], p6 = p[-7 * s], p7 = p[-8 * s], q4 = p[4 * s], q5 = p[5 * s], q6 = p[6 * s], q7 = p[7 * s];
            if (!(far(p4, p0, 1) || far(p5, p0, 1) || far(p6, p0, 1) || far(p7, p0, 1) || far(q4, q0, 1) || far(q5, q0, 1) || far(q6, q0, 1) || far(q7, q0, 1))) {
                const int v[16] = {p7, p6, p5, p4, p3, p2, p1, p0, q0, q1, q2, q3, q4, q5, q6, q7};
                // each of the fourteen in the middle: the mean of fifteen around it, itself twice, edges repeated
                int sum = p7 * 7 + p6 * 2 + p5 + p4 + p3 + p2 + p1 + p0 + q0;
                for (int k = 1; k < 15; ++k) {
                    p[(k - 8) * s] = static_cast<u8>((sum + 8) >> 4);
                    sum += v[std::min(k + 8, 15)] - v[std::max(k - 7, 0)] + v[std::min(k + 1, 15)] - v[k];
                }
                return;
            }
        }
        p[-3 * s] = static_cast<u8>((3 * p3 + 2 * p2 + p1 + p0 + q0 + 4) >> 3);
        p[-2 * s] = static_cast<u8>((2 * p3 + p2 + 2 * p1 + p0 + q0 + q1 + 4) >> 3);
        p[-s] = static_cast<u8>((p3 + p2 + p1 + 2 * p0 + q0 + q1 + q2 + 4) >> 3);
        p[0] = static_cast<u8>((p2 + p1 + p0 + 2 * q0 + q1 + q2 + q3 + 4) >> 3);
        p[s] = static_cast<u8>((p1 + p0 + q0 + 2 * q1 + q2 + 2 * q3 + 4) >> 3);
        p[2 * s] = static_cast<u8>((p0 + q0 + q1 + 2 * q2 + 3 * q3 + 4) >> 3);
        return;
    }
    const bool hev = far(p1, p0, thresh) || far(q1, q0, thresh);
    const i32 a = p1 - 128, b = p0 - 128, c = q0 - 128, d = q1 - 128;
    const i32 f = ClipI8((hev ? ClipI8(a - d) : 0) + 3 * (c - b));
    const i32 f1 = ClipI8(f + 4) >> 3, f2 = ClipI8(f + 3) >> 3;
    p[0] = static_cast<u8>(ClipI8(c - f1) + 128);
    p[-s] = static_cast<u8>(ClipI8(b + f2) + 128);
    if (hev) return;
    const i32 g = (f1 + 1) >> 1;
    p[s] = static_cast<u8>(ClipI8(d - g) + 128);
    p[-2 * s] = static_cast<u8>(ClipI8(a + g) + 128);
}

void Decoder::FilterPlane(int plane, int row, int col) { // one block of 64x64
    const int ss = plane ? 1 : 0, step = 1 << ss;
    const ptrdiff_t st = static_cast<ptrdiff_t>(pic_.stride(plane));
    u8* base = pic_.plane[plane].data() + static_cast<ptrdiff_t>((row * 8) >> ss) * st + ((col * 8) >> ss);
    // for each 8x8 block of the plane: how far the filter at its left, its upper and its inner edges reaches (0: none)
    u8 vertical[8][8] = {}, horizontal[8][8] = {}, level[8][8] = {};
    bool inner[8][8] = {};
    const int rows = std::min(8, rows_ - row), cols = std::min(8, cols_ - col);
    for (int r = 0; r < rows; r += step)
        for (int c = 0; c < cols; c += step) {
            const ModeInfo* m = grid_[static_cast<size_t>((row + r) * cols_ + col + c)];
            if (!m || !m->level) continue;
            const int y = r >> ss, x = c >> ss;
            level[y][x] = m->level;
            const bool skip = m->skip && m->inter();
            const bool skip_left = skip && (c & ((1 << kWide[m->size]) - 1)), skip_top = skip && (r & ((1 << kHigh[m->size]) - 1));
            const int tx = plane ? std::min<int>(m->tx, kMaxUvTx[m->size]) : m->tx;
            const bool last_col = ss && col + c == cols_ - 1, last_row = ss && row + r == rows_ - 1;
            if (tx >= 2) {
                const int every = tx == 3 ? 3 : 1;
                if (!skip_left && !(x & every)) vertical[y][x] = last_col ? 8 : 16;
                if (!skip_top && !(y & every)) horizontal[y][x] = last_row ? 8 : 16;
            } else {
                if (!skip_left) vertical[y][x] = tx == 1 || !(x & 3) ? 8 : 4;
                if (!skip_top) horizontal[y][x] = tx == 1 || !(y & 3) ? 8 : 4;
                inner[y][x] = !skip && tx == 0 && !last_col;
            }
        }
    const auto edge = [&](u8* p, ptrdiff_t across, ptrdiff_t along, int size, int lvl) {
        const int sharp = static_cast<int>(p_.sharpness);
        int limit = lvl >> ((sharp > 0) + (sharp > 4));
        if (sharp > 0) limit = std::min(limit, 9 - sharp);
        limit = std::max(limit, 1);
        if (pixels::kFast) { pixels::Edge(p, across, along, size, limit, 2 * (lvl + 2) + limit, lvl >> 4); return; }
        for (int k = 0; k < 8; ++k) FilterLine(p + k * along, across, size, limit, 2 * (lvl + 2) + limit, lvl >> 4);
    };
    const int ys = (rows + ss) >> ss, xs = (cols + ss) >> ss;
    for (int y = 0; y < ys; ++y)
        for (int x = 0; x < xs; ++x) {
            u8* p = base + y * 8 * st + x * 8;
            if (vertical[y][x] && (col || x)) edge(p, 1, st, vertical[y][x], level[y][x]);
            if (inner[y][x]) edge(p + 4, 1, st, 4, level[y][x]);
        }
    for (int y = 0; y < ys; ++y) {
        const bool last_row = ss && row + y * 2 == rows_ - 1;
        for (int x = 0; x < xs; ++x) {
            u8* p = base + y * 8 * st + x * 8;
            if (horizontal[y][x] && (row || y)) edge(p, st, 1, horizontal[y][x], level[y][x]);
            if (inner[y][x] && !last_row) edge(p + 4 * st, st, 1, 4, level[y][x]);
        }
    }
}
void Decoder::Filter() {
    for (int row = 0; row < rows_; row += 8) for (int col = 0; col < cols_; col += 8) for (int c = 0; c < 3; ++c) FilterPlane(c, row, col);
}

} // namespace

std::string DecodeVp9(const Vp9Params& p, const Vp9Probs& probs, const u8* data, size_t size, Vp9Picture& out, Vp9Counts& counts) {
    counts = {};
    if (!p.width || !p.height || p.width > 8192 || p.height > 8192) return "VP9: a picture of " + std::to_string(p.width) + "x" + std::to_string(p.height);
    out.Allocate(p.width, p.height);
    auto d = std::make_unique<Decoder>(p, probs, out, counts);
    return d->Run(data, size);
}

} // namespace nexus::video
