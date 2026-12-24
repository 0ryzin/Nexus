// SPDX-License-Identifier: GPL-3.0-or-later
// H.264 decoding. Original NEXUS code from ITU-T H.264 (clause numbers in the comments); see h264.h.
#include "video/h264.h"
#include "video/pixels.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>

namespace nexus::video {

#include "video/h264_tables.inc"

namespace {

template <typename T> T Clip3(T lo, T hi, T v) { return v < lo ? lo : v > hi ? hi : v; }
inline u8 ClipU8(int v) { return static_cast<u8>(v & ~255 ? (v < 0 ? 0 : 255) : v); }
int Median(int a, int b, int c) { return std::max(std::min(a, b), std::min(std::max(a, b), c)); }

// ---- fixed tables of the standard that are short enough to write down ----
constexpr u8 kZigzag4[16] = {0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15};
constexpr u8 kZigzag8[64] = {0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
                             41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
                             30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};
constexpr u8 kChromaQp[52] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25,
                              26, 27, 28, 29, 29, 30, 31, 32, 32, 33, 34, 34, 35, 35, 36, 36, 37, 37, 37, 38, 38, 38, 39, 39, 39, 39};
constexpr u8 kNorm4[6][3] = {{10, 16, 13}, {11, 18, 14}, {13, 20, 16}, {14, 23, 18}, {16, 25, 20}, {18, 29, 23}};
constexpr u8 kNorm8[6][6] = {{20, 18, 32, 19, 25, 24}, {22, 19, 35, 21, 28, 26}, {26, 23, 42, 24, 33, 31}, {28, 25, 45, 26, 35, 33}, {32, 28, 51, 30, 40, 38}, {36, 32, 58, 34, 46, 43}};
constexpr u8 kCbpIntra[48] = {47, 31, 15, 0,  23, 27, 29, 30, 7,  11, 13, 14, 39, 43, 45, 46, 16, 3,  5,  10, 12, 19, 21, 26,
                              28, 35, 37, 42, 44, 1,  2,  4,  8,  17, 18, 20, 24, 6,  9,  22, 25, 32, 33, 34, 36, 40, 38, 41};
constexpr u8 kCbpInter[48] = {0,  16, 1,  2,  4,  8,  32, 3,  5,  10, 12, 15, 47, 7,  11, 13, 14, 6,  9,  31, 35, 37, 42, 44,
                              33, 34, 36, 40, 39, 43, 45, 46, 17, 18, 20, 24, 19, 21, 26, 28, 23, 27, 29, 30, 22, 25, 38, 41};
constexpr u8 kAlpha[52] = {0, 0, 0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  4,  4,  5,  6,  7,   8,   9,   10,  12,  13,
                           15, 17, 20, 22, 25, 28, 32, 36, 40, 45, 50, 56, 63, 71, 80, 90, 101, 113, 127, 144, 162, 182, 203, 226, 255, 255};
constexpr u8 kBeta[52] = {0, 0, 0, 0, 0, 0, 0, 0, 0,  0,  0,  0,  0,  0,  0,  0,  2,  2,  2,  3,  3,  3,  3,  4,  4,  4,
                          6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13, 14, 14, 15, 15, 16, 16, 17, 17, 18, 18};
constexpr u8 kTc0[52][3] = {{0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0},
                            {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 1}, {0, 0, 1}, {0, 0, 1}, {0, 0, 1}, {0, 1, 1}, {0, 1, 1}, {1, 1, 1}, {1, 1, 1}, {1, 1, 1},
                            {1, 1, 1}, {1, 1, 2}, {1, 1, 2}, {1, 1, 2}, {1, 1, 2}, {1, 2, 3}, {1, 2, 3}, {2, 2, 3}, {2, 2, 4}, {2, 3, 4}, {2, 3, 4}, {3, 3, 5}, {3, 4, 6},
                            {3, 4, 6}, {4, 5, 7}, {4, 5, 8}, {4, 6, 9}, {5, 7, 10}, {6, 8, 11}, {6, 8, 13}, {7, 10, 14}, {8, 11, 16}, {9, 12, 18}, {10, 13, 20}, {11, 15, 23}, {13, 17, 25}};
// where luma block n of a macroblock is (6.4.3)
constexpr u8 kBlkX[16] = {0, 1, 0, 1, 2, 3, 2, 3, 0, 1, 0, 1, 2, 3, 2, 3}, kBlkY[16] = {0, 0, 1, 1, 0, 0, 1, 1, 2, 2, 3, 3, 2, 2, 3, 3};
constexpr u8 kSig8[63] = {0, 1, 2,  3,  4,  5, 5, 4, 4, 3, 3,  4,  4, 4, 5,  5,  4,  4,  4, 4, 3,  3,  6, 7,  7,  7,  8,  9,  10, 9,  8, 7,
                          7, 6, 11, 12, 13, 11, 6, 7, 8, 9, 14, 10, 9, 8, 6, 11, 12, 13, 11, 6, 9, 14, 10, 9, 11, 12, 13, 11, 14, 10, 12};
constexpr u8 kLast8[63] = {0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
                           3, 3, 3, 3, 3, 3, 3, 3, 4, 4, 4, 4, 4, 4, 4, 4, 5, 5, 5, 5, 6, 6, 6, 6, 7, 7, 7, 7, 8, 8, 8};

// ---- bits ----
class BitReader {
public:
    BitReader() = default;
    BitReader(const u8* d, size_t n) : d_(d), bits_(n * 8) {}
    u32 Peek(u32 n) const { // up to 25
        u32 v = 0;
        const size_t at = pos_ >> 3;
        for (u32 k = 0; k < 4; ++k) v = v << 8 | (at + k < bits_ >> 3 ? d_[at + k] : 0u);
        return n ? v << (pos_ & 7) >> (32 - n) : 0;
    }
    void Skip(size_t n) { pos_ += n; }
    u32 Get(u32 n) {
        if (n > 24) { const u32 hi = Get(n - 16); return hi << 16 | Get(16); }
        const u32 v = Peek(n);
        pos_ += n;
        return v;
    }
    bool Bit() { return Get(1); }
    u32 Ue() { // 9.1
        u32 zeros = 0;
        while (zeros < 32 && !Bit()) if (++zeros, Over()) return 0;
        return zeros ? (zeros < 32 ? (1u << zeros) - 1 + Get(zeros) : ~0u) : 0;
    }
    i32 Se() { const u32 k = Ue(); return k & 1 ? static_cast<i32>(k / 2 + 1) : -static_cast<i32>(k / 2); }
    bool Over() const { return pos_ > bits_; }
    bool Aligned() const { return !(pos_ & 7); }
    void Align() { pos_ = (pos_ + 7) & ~size_t{7}; }
    size_t pos() const { return pos_; }
    void Seek(size_t p) { pos_ = p; }
    const u8* data() const { return d_; }
    size_t bytes() const { return bits_ >> 3; }
    // 7.2: is there more before the trailing bits?
    bool More() const {
        size_t end = bits_ >> 3;
        while (end && !d_[end - 1]) --end;
        if (!end) return false;
        u32 tail = 0;
        while (!(d_[end - 1] >> tail & 1)) ++tail;
        return pos_ < end * 8 - tail - 1;
    }

private:
    const u8* d_ = nullptr;
    size_t bits_ = 0, pos_ = 0;
};

// ---- CABAC (9.3) ----
class Cabac {
public:
    void Start(const u8* d, size_t n, size_t byte) {
        d_ = d; n_ = n; at_ = byte;
        range_ = 510;
        value_ = 0;
        bits_ = -9;
        Fill();
    }
    void Contexts(int model, int qp) {
        for (u32 i = 0; i < 460; ++i) {
            const int m = kCabacInit[i * 8 + model * 2], n = kCabacInit[i * 8 + model * 2 + 1];
            const int s = Clip3(1, 126, ((m * qp) >> 4) + n);
            state_[i] = static_cast<u8>(s <= 63 ? (63 - s) << 1 : (s - 64) << 1 | 1); // bit 0: the more probable value
        }
    }
    u32 Bin(u32 ctx) {
        u8& s = state_[ctx];
        const u32 lps = kRangeLps[(s >> 1) * 4 + (range_ >> 6 & 3)];
        range_ -= lps;
        const u64 at = u64{range_} << bits_;
        u32 v = s & 1;
        if (value_ < at) {
            s = static_cast<u8>(kNextState[(s >> 1) * 2 + 1] << 1 | v);
            if (range_ >= 256) return v;
            range_ <<= 1;
            if (--bits_ < 0) Fill();
            return v;
        }
        value_ -= at;
        range_ = lps;
        v ^= 1;
        if (s < 2) s ^= 1; // state 0: the values change places
        s = static_cast<u8>(kNextState[(s >> 1) * 2] << 1 | (s & 1));
        const int shift = __builtin_clz(range_) - 23;
        range_ <<= shift;
        bits_ -= shift;
        if (bits_ < 0) Fill();
        return v;
    }
    u32 Bypass() {
        if (--bits_ < 0) Fill();
        const u64 at = u64{range_} << bits_;
        if (value_ < at) return 0;
        value_ -= at;
        return 1;
    }
    bool End() {
        range_ -= 2;
        const u64 at = u64{range_} << bits_;
        if (value_ >= at) return true;
        if (range_ < 256) { range_ <<= 1; if (--bits_ < 0) Fill(); }
        return false;
    }
    // After End() said yes for I_PCM: where the samples start. The encoder's flush (9.3.4.5) ends with the last bit that
    // is read here already; then come zero bits up to a whole byte.
    size_t PcmByte() const { return at_ - static_cast<size_t>(bits_ / 8); }
    bool Over() const { return at_ > n_ + 16; }

private:
    void Fill() {
        while (bits_ < 32) { value_ = value_ << 8 | (at_ < n_ ? d_[at_] : 0); ++at_; bits_ += 8; }
    }
    const u8* d_ = nullptr;
    size_t n_ = 0, at_ = 0;
    u32 range_ = 0;
    int bits_ = 0; // bits of value_ below the nine that are compared with the range
    u64 value_ = 0;
    u8 state_[460] = {};
};

// ---- CAVLC tables, by the next 16 bits ----
struct Vlc {
    struct Code { u8 a, b, bits; }; // coeff_token: total coefficients, trailing ones
    std::vector<Code> token[5];
    std::vector<Code> zeros[16], zeros_dc[4], run[8];
    Vlc() {
        const auto add = [](std::vector<Code>& t, u32 width, u32 code, u32 bits, u8 a, u8 b) {
            if (!bits) return;
            t.resize(size_t{1} << width);
            for (u32 k = 0; k < 1u << (width - bits); ++k) t[(code << (width - bits)) + k] = {a, b, static_cast<u8>(bits)};
        };
        for (u32 t = 0; t < 5; ++t)
            for (u32 n = 0; n <= 16; ++n)
                for (u32 ones = 0; ones < 4; ++ones) {
                    const u8* c = kCoeffToken + ((t * 17 + n) * 4 + ones) * 2;
                    if (ones <= n) add(token[t], 16, c[0], c[1], static_cast<u8>(n), static_cast<u8>(ones));
                }
        for (u32 n = 1; n < 16; ++n) for (u32 z = 0; z < 16; ++z) add(zeros[n], 9, kTotalZeros[(n * 16 + z) * 2], kTotalZeros[(n * 16 + z) * 2 + 1], static_cast<u8>(z), 0);
        for (u32 n = 1; n < 4; ++n) for (u32 z = 0; z < 4; ++z) add(zeros_dc[n], 3, kTotalZerosDc[(n * 4 + z) * 2], kTotalZerosDc[(n * 4 + z) * 2 + 1], static_cast<u8>(z), 0);
        for (u32 n = 1; n < 8; ++n) for (u32 r = 0; r < 15; ++r) add(run[n], 11, kRunBefore[(n * 15 + r) * 2], kRunBefore[(n * 15 + r) * 2 + 1], static_cast<u8>(r), 0);
    }
};
const Vlc& Codes() { static const Vlc v; return v; }

// ---- macroblocks ----
enum : u16 {
    kI4x4 = 1, kI8x8 = 2, kI16x16 = 4, kPcm = 8, kIntra = 15,
    kSkip = 16, kDirect = 32, kInter = 64, // (skipped B macroblocks are direct too)
};
struct Slice {
    int type = 0; // 0 P, 1 B, 2 I
    int deblock = 0, alpha = 0, beta = 0;
    bool direct_spatial = false;
    u32 num_ref[2] = {0, 0};
    const H264Picture* list[2][32] = {};
    u32 luma_log2 = 0, chroma_log2 = 0;
    struct Weight { i16 w[3], o[3]; bool luma, chroma; } weight[2][32];
    int implicit[32][32]; // w1 for (ref0, ref1)
    i32 qp = 0;
    int cabac_init = 0;
};
struct Mb {
    u16 type = 0;
    u16 slice = 0xFFFF; // not decoded yet
    u8 cbp = 0;         // luma 3:0, chroma 5:4
    u8 dc = 0;          // CABAC: coded DC blocks: Y 1, Cb 2, Cr 4
    bool t8 = false;
    u8 chroma_mode = 0;
    i8 qp = 0;
    u8 nnz[24] = {};    // coefficients of the 4x4 blocks: luma in raster order, Cb, Cr
    i8 modes[16] = {};  // Intra4x4PredMode, raster order
    u8 ref_big = 0;     // CABAC: 8x8 blocks whose reference index is above 0 (list 0: 3:0, list 1: 7:4)
    u8 direct8 = 0;     // 8x8 blocks predicted as direct
};

struct MvdPair { u8 x, y; };

class Decoder {
public:
    Decoder(const H264Params& p, H264Picture& out) : p_(p), pic_(out) {}
    std::string Run(const u8* data, size_t size);

private:
    // ---- slices ----
    std::string ReadSlice(u32 nal, u32 ref_idc);
    std::string Lists(BitReader& b, Slice& s, bool reorder);
    void Weights(Slice& s);
    std::string Macroblocks();
    // ---- a macroblock ----
    Mb* Neighbour(int dx, int dy) {
        const int x = mbx_ + dx, y = mby_ + dy;
        if (x < 0 || y < 0 || x >= w_) return nullptr;
        Mb& m = mbs_[static_cast<size_t>(y * w_ + x)];
        return m.slice == slice_ ? &m : nullptr;
    }
    void Begin();
    void Skip();
    bool Decode();
    bool Pcm();
    void ReadIntraModes();
    void InterTypes(u32 type);
    bool ReadCbpAndResidual(bool has_cbp);
    void Residual();
    // ---- syntax elements, by either entropy coding ----
    u32 MbTypeI(u32 ctx, bool in_i_slice);
    int RefIdx(int list, int blk8);
    void ReadMvd(int list, int x, int y, int& dx, int& dy);
    int MvdPart(int ctx, int sum);
    int QpDelta();
    bool Block(i32* c, int cat, int index, int first, int count, const u8* scan, const u16* scale, int qp_shift, bool dc);
    int CavlcBlock(i32* level, int nc, int max, int* run_total);
    int Nc(int blk) const;
    // ---- motion ----
    void LoadCache();
    void StoreMotion();
    Mv Predict(int list, int x, int y, int w, int ref) const;
    void Fill(int list, int x, int y, int w, int h, int ref, Mv mv);
    void Direct(int mask);
    void Partition(int list, int x, int y, int w, int h, int ref, int shape);
    void InterPredict();
    void PredictBlock(int x, int y, int w, int h);
    // ---- samples ----
    void IntraLuma();
    void IntraChroma();
    void Deblock();
    u8* Luma() { return pic_.plane[0].data() + (mby_ * 16) * ls_ + mbx_ * 16; }
    u8* Chroma(int c) { return pic_.plane[1 + c].data() + (mby_ * 8) * cs_ + mbx_ * 8; }

    const H264Params& p_;
    H264Picture& pic_;
    std::vector<u8> rbsp_;
    BitReader b_;
    Cabac c_;
    std::vector<Slice> slices_;
    std::vector<Mb> mbs_;
    std::vector<MvdPair> mvd_[2]; // by 4x4 block of the picture (CABAC)
    u16 slice_ = 0;
    Slice* s_ = nullptr;
    int w_ = 0, h_ = 0, mbx_ = 0, mby_ = 0;
    size_t ls_ = 0, cs_ = 0;
    Mb* m_ = nullptr;
    const Mb *left_ = nullptr, *top_ = nullptr;
    i32 qp_ = 0;
    bool last_qp_delta_ = false;
    std::string error_;
    u16 scale4_[6][6][16];
    u32 scale8_[2][6][64];
    // motion of the macroblock and its neighbours: rows of 8, block (x, y) at (y + 1) * 8 + x + 1
    static constexpr int At(int x, int y) { return (y + 1) * 8 + x + 1; }
    i8 ref_[2][40];
    Mv mv_[2][40];
    MvdPair mvdc_[2][40];
    u8 sub_[4];                 // shape of each 8x8 block: 0 8x8, 1 8x4, 2 4x8, 3 4x4
    Mv direct_mv_[2][16];
    i8 direct_ref_[2][4];
    bool direct_small_ = false; // direct motion by 4x4 blocks
    bool parts_small_ = false;  // some block of the macroblock is smaller than 8x8
    int mb_shape_ = 0;          // 0 16x16, 1 16x8, 2 8x16, 3 8x8
    i32 coef_[24][16];
    i32 coef8_[4][64];
    i32 dc_[3][16];
    u32 has_ = 0;               // 4x4 blocks (0..23), or 8x8 blocks (0, 4, 8, 12), with coefficients
};

} // namespace

H264Params::H264Params() {
    std::memset(scaling4, 16, sizeof scaling4);
    std::memset(scaling8, 16, sizeof scaling8);
}

void H264Picture::Allocate(u32 w, u32 h) {
    mb_width = w;
    mb_height = h;
    const size_t mbs = size_t{w} * h;
    plane[0].assign(mbs * 256, 0);
    plane[1].assign(mbs * 64, 128);
    plane[2].assign(mbs * 64, 128);
    for (int l = 0; l < 2; ++l) {
        mv[l].assign(mbs * 16, Mv{});
        ref[l].assign(mbs * 4, -1);
        ref_picture[l].assign(mbs * 4, nullptr);
    }
}

std::string DecodeH264(const H264Params& p, const u8* data, size_t size, H264Picture& out) {
    if (!p.mb_width || !p.mb_height || p.mb_width > 256 || p.mb_height > 256) return "H.264: a picture of " + std::to_string(p.mb_width) + "x" + std::to_string(p.mb_height) + " macroblocks";
    out.Allocate(p.mb_width, p.mb_height);
    out.poc = std::min(p.poc[0], p.poc[1]);
    return Decoder(p, out).Run(data, size);
}

namespace {

std::string Decoder::Run(const u8* d, size_t size) {
    w_ = static_cast<int>(p_.mb_width);
    h_ = static_cast<int>(p_.mb_height);
    ls_ = p_.mb_width * 16;
    cs_ = p_.mb_width * 8;
    mbs_.assign(static_cast<size_t>(w_ * h_), Mb{});
    if (p_.cabac) for (auto& m : mvd_) m.assign(static_cast<size_t>(w_ * h_) * 16, {0, 0});
    // 8.5.9: LevelScale4x4 and LevelScale8x8
    for (int q = 0; q < 6; ++q) {
        for (int i = 0; i < 16; ++i) {
            const int x = i & 3, y = i >> 2, n = x % 2 == 0 && y % 2 == 0 ? 0 : x % 2 && y % 2 ? 1 : 2;
            for (int l = 0; l < 6; ++l) scale4_[l][q][i] = static_cast<u16>(p_.scaling4[l][i] * kNorm4[q][n]);
        }
        for (int i = 0; i < 64; ++i) {
            const int x = i & 7, y = i >> 3;
            const int n = x % 4 == 0 && y % 4 == 0 ? 0 : x % 2 && y % 2 ? 1 : x % 4 == 2 && y % 4 == 2 ? 2 : (x % 4 == 0 && y % 2) || (x % 2 && y % 4 == 0) ? 3 : (x % 4 == 0 && y % 4 == 2) || (x % 4 == 2 && y % 4 == 0) ? 4 : 5;
            for (int l = 0; l < 2; ++l) scale8_[l][q][i] = static_cast<u32>(p_.scaling8[l][i] * kNorm8[q][n]);
        }
    }
    // the NAL units (annex B)
    size_t at = 0;
    const auto start = [&](size_t from) { // of the next start code, or the end
        for (size_t k = from; k + 3 <= size; ++k) if (!d[k] && !d[k + 1] && d[k + 2] == 1) return k;
        return size;
    };
    slices_.reserve(64);
    std::string error;
    bool any = false;
    for (at = start(0); at < size;) {
        const size_t from = at + 3, to = start(from);
        at = to;
        if (from >= size) break;
        const u32 type = d[from] & 31, ref_idc = d[from] >> 5 & 3;
        if (type >= 2 && type <= 4) return "H.264: data partitioning";
        if (type != 1 && type != 5) continue;
        rbsp_.clear();
        for (size_t k = from + 1; k < to; ++k) { // 7.4.1: without the emulation prevention bytes
            if (d[k] == 3 && k >= from + 3 && !d[k - 1] && !d[k - 2]) continue;
            rbsp_.push_back(d[k]);
        }
        any = true;
        if (std::string e = ReadSlice(type, ref_idc); !e.empty() && error.empty()) error = e;
        if (slices_.size() >= 0xFFFE) break;
    }
    if (!any) return "H.264: no slices";
    Deblock();
    return error;
}

std::string Decoder::ReadSlice(u32 nal, u32 ref_idc) {
    b_ = BitReader(rbsp_.data(), rbsp_.size());
    BitReader& b = b_;
    const u32 first = b.Ue(), type = b.Ue() % 5;
    b.Ue(); // the picture parameter set
    if (type > 2) return "H.264: SP and SI slices";
    if (first >= mbs_.size()) return "H.264: a slice outside the picture";
    slices_.emplace_back();
    Slice& s = slices_.back();
    s.type = static_cast<int>(type);
    b.Get(p_.log2_max_frame_num);
    if (!p_.frame_mbs_only && b.Bit()) return "H.264: field pictures";
    if (nal == 5) b.Ue();
    if (p_.poc_type == 0) {
        b.Get(p_.log2_max_poc_lsb);
        if (p_.pic_order_present) b.Se();
    } else if (p_.poc_type == 1 && !p_.delta_pic_order_always_zero) {
        b.Se();
        if (p_.pic_order_present) b.Se();
    }
    if (p_.redundant_pic_cnt_present && b.Ue()) { slices_.pop_back(); return {}; } // a second copy of a slice
    if (type == 1) s.direct_spatial = b.Bit();
    if (type != 2) {
        s.num_ref[0] = p_.num_ref_idx_default[0];
        s.num_ref[1] = type == 1 ? p_.num_ref_idx_default[1] : 0;
        if (b.Bit()) {
            s.num_ref[0] = b.Ue() + 1;
            if (type == 1) s.num_ref[1] = b.Ue() + 1;
        }
        if (s.num_ref[0] > 16 || s.num_ref[1] > 16) return "H.264: too many references";
        if (std::string e = Lists(b, s, true); !e.empty()) return e;
        Weights(s);
        if ((p_.weighted_pred && type == 0) || (p_.weighted_bipred_idc == 1 && type == 1)) { // 7.3.3.2
            s.luma_log2 = b.Ue();
            s.chroma_log2 = b.Ue();
            if (s.luma_log2 > 7 || s.chroma_log2 > 7) return "H.264: weights";
            for (u32 l = 0; l < (type == 1 ? 2u : 1u); ++l)
                for (u32 i = 0; i < s.num_ref[l]; ++i) {
                    Slice::Weight& w = s.weight[l][i];
                    w = {{static_cast<i16>(1 << s.luma_log2), static_cast<i16>(1 << s.chroma_log2), static_cast<i16>(1 << s.chroma_log2)}, {0, 0, 0}, false, false};
                    if ((w.luma = b.Bit())) { w.w[0] = static_cast<i16>(b.Se()); w.o[0] = static_cast<i16>(b.Se()); }
                    if ((w.chroma = b.Bit())) for (int c = 1; c < 3; ++c) { w.w[c] = static_cast<i16>(b.Se()); w.o[c] = static_cast<i16>(b.Se()); }
                }
        }
    }
    if (ref_idc) { // 7.3.3.3: for the game's software
        if (nal == 5) b.Get(2);
        else if (b.Bit())
            for (u32 op; (op = b.Ue()) != 0;) {
                if (b.Over() || op > 6) return "H.264: reference marking";
                if (op != 5) b.Ue();
                if (op == 3) b.Ue();
            }
    }
    if (p_.cabac && type != 2) s.cabac_init = static_cast<int>(b.Ue()) + 1;
    if (s.cabac_init > 3) return "H.264: cabac_init_idc";
    s.qp = p_.pic_init_qp + b.Se();
    if (s.qp < 0 || s.qp > 51) return "H.264: a quantiser outside 0..51";
    if (p_.deblocking_control_present) {
        s.deblock = static_cast<int>(b.Ue());
        if (s.deblock != 1) { s.alpha = b.Se() * 2; s.beta = b.Se() * 2; }
        if (s.deblock > 2 || s.alpha < -12 || s.alpha > 12 || s.beta < -12 || s.beta > 12) return "H.264: deblocking parameters";
    }
    if (b.Over()) return "H.264: a slice header that ends early";
    slice_ = static_cast<u16>(slices_.size() - 1);
    s_ = &s;
    mbx_ = static_cast<int>(first) % w_;
    mby_ = static_cast<int>(first) / w_;
    qp_ = s.qp;
    last_qp_delta_ = false;
    if (p_.cabac) {
        b.Align();
        c_.Start(rbsp_.data(), rbsp_.size(), b.pos() >> 3);
        c_.Contexts(s.cabac_init, s.qp);
    }
    return Macroblocks();
}

// 8.2.4: the reference lists of a frame.
std::string Decoder::Lists(BitReader& b, Slice& s, bool reorder) {
    const i32 max_num = 1 << p_.log2_max_frame_num, cur = static_cast<i32>(p_.frame_num), poc = std::min(p_.poc[0], p_.poc[1]);
    struct Entry { const H264Params::Reference* r; i32 num, poc; };
    std::vector<Entry> shorts, longs;
    for (const auto& r : p_.dpb) {
        if (!r.picture) continue;
        r.picture->long_term = r.long_term;
        r.picture->poc = std::min(r.poc[0], r.poc[1]);
        const Entry e{&r, r.long_term ? r.frame_idx : r.frame_idx > cur ? r.frame_idx - max_num : r.frame_idx, r.picture->poc};
        (r.long_term ? longs : shorts).push_back(e);
    }
    std::sort(longs.begin(), longs.end(), [](const Entry& a, const Entry& c) { return a.num < c.num; });
    std::vector<Entry> list[2];
    if (s.type == 0) {
        std::sort(shorts.begin(), shorts.end(), [](const Entry& a, const Entry& c) { return a.num > c.num; });
        list[0] = shorts;
    } else {
        std::vector<Entry> before, after;
        for (const Entry& e : shorts) (e.poc < poc ? before : after).push_back(e);
        std::sort(before.begin(), before.end(), [](const Entry& a, const Entry& c) { return a.poc > c.poc; });
        std::sort(after.begin(), after.end(), [](const Entry& a, const Entry& c) { return a.poc < c.poc; });
        list[0] = before;
        list[0].insert(list[0].end(), after.begin(), after.end());
        list[1] = after;
        list[1].insert(list[1].end(), before.begin(), before.end());
    }
    for (int l = 0; l < (s.type == 1 ? 2 : 1); ++l) list[l].insert(list[l].end(), longs.begin(), longs.end());
    if (s.type == 1 && list[1].size() > 1) {
        bool same = true;
        for (size_t k = 0; k < list[1].size(); ++k) same &= list[0][k].r == list[1][k].r;
        if (same) std::swap(list[1][0], list[1][1]);
    }
    for (int l = 0; l < (s.type == 1 ? 2 : 1); ++l) {
        const H264Picture* out[33] = {};
        for (size_t k = 0; k < std::min<size_t>(list[l].size(), s.num_ref[l]); ++k) out[k] = list[l][k].r->picture.get();
        if (reorder && b.Bit()) { // 8.2.4.3
            i32 pred = cur;
            u32 index = 0;
            for (u32 op; (op = b.Ue()) != 3;) {
                if (op > 3 || b.Over() || index >= s.num_ref[l]) return "H.264: reference list changes";
                const u32 v = b.Ue();
                const H264Picture* pick = nullptr;
                if (op < 2) {
                    const i32 d = static_cast<i32>(v) + 1;
                    pred += op ? d : -d;
                    if (pred < 0) pred += max_num;
                    if (pred >= max_num) pred -= max_num;
                    const i32 num = pred > cur ? pred - max_num : pred;
                    for (const Entry& e : shorts) if (e.num == num) pick = e.r->picture.get();
                } else for (const Entry& e : longs) if (e.num == static_cast<i32>(v)) pick = e.r->picture.get();
                if (!pick) return "H.264: a reference picture that is not there";
                for (u32 k = s.num_ref[l]; k > index; --k) out[k] = out[k - 1];
                out[index++] = pick;
                u32 n = index;
                for (u32 k = index; k <= s.num_ref[l]; ++k) if (out[k] != pick) out[n++] = out[k];
            }
        }
        const H264Picture* any = nullptr;
        for (u32 k = 0; k < s.num_ref[l]; ++k) if (out[k]) any = any ? any : out[k];
        if (!any) return "H.264: a slice that needs reference pictures, of which there are none";
        for (u32 k = 0; k < s.num_ref[l]; ++k) {
            s.list[l][k] = out[k] ? out[k] : any; // (a lost reference: another picture)
            if (s.list[l][k]->mb_width != p_.mb_width || s.list[l][k]->mb_height != p_.mb_height) return "H.264: a reference picture of another size";
        }
    }
    return {};
}

int ScaleFactor(int cur, int poc0, int poc1) { // DistScaleFactor, 8.4.1.2.3
    const int tb = Clip3(-128, 127, cur - poc0), td = Clip3(-128, 127, poc1 - poc0);
    const int tx = (16384 + std::abs(td / 2)) / td;
    return Clip3(-1024, 1023, (tb * tx + 32) >> 6);
}
void Decoder::Weights(Slice& s) { // the implicit ones, 8.4.2.3.1
    if (s.type != 1) return;
    for (u32 a = 0; a < s.num_ref[0]; ++a)
        for (u32 c = 0; c < s.num_ref[1]; ++c) {
            const H264Picture &r0 = *s.list[0][a], &r1 = *s.list[1][c];
            int w = 32;
            if (r0.poc != r1.poc && !r0.long_term && !r1.long_term) {
                const int f = ScaleFactor(pic_.poc, r0.poc, r1.poc) >> 2;
                if (f >= -64 && f <= 128) w = f;
            }
            s.implicit[a][c] = w;
        }
}

std::string Decoder::Macroblocks() {
    Slice& s = *s_;
    u32 run = 0;
    bool counted = false;
    for (;;) {
        if (mby_ >= h_) return "H.264: more macroblocks than the picture has";
        Begin();
        bool skip = false;
        if (s.type != 2) {
            if (p_.cabac) {
                const u32 inc = (left_ && !(left_->type & kSkip)) + (top_ && !(top_->type & kSkip));
                skip = c_.Bin((s.type == 0 ? 11 : 24) + inc);
            } else {
                if (!counted) { run = b_.Ue(); counted = true; if (run > mbs_.size()) return "H.264: a skip run"; }
                if (run) { --run; skip = true; }
                else counted = false;
            }
        }
        if (skip) Skip();
        else if (!Decode()) return error_.empty() ? "H.264: a damaged macroblock" : error_;
        bool end;
        if (p_.cabac) {
            end = c_.End();
            if (c_.Over()) return "H.264: a slice that ends early";
        } else {
            end = !(run && counted) && !b_.More();
            if (skip && !run) { counted = false; if (!end) { // the macroblock after a run is not skipped: no new count is read
                if (++mbx_ == w_) { mbx_ = 0; ++mby_; }
                if (mby_ >= h_) return "H.264: more macroblocks than the picture has";
                Begin();
                if (!Decode()) return error_.empty() ? "H.264: a damaged macroblock" : error_;
                end = !b_.More();
            } }
            if (b_.Over()) return "H.264: a slice that ends early";
        }
        if (++mbx_ == w_) { mbx_ = 0; ++mby_; }
        if (end) return {};
    }
}

void Decoder::Begin() {
    m_ = &mbs_[static_cast<size_t>(mby_ * w_ + mbx_)];
    left_ = Neighbour(-1, 0);
    top_ = Neighbour(0, -1);
    *m_ = Mb{};
    m_->slice = slice_;
    has_ = 0;
}

// ---- motion ----

// The neighbours' motion around the macroblock (6.4.11.7). Reference -2: not available, -1: another list or intra.
void Decoder::LoadCache() {
    const size_t stride = static_cast<size_t>(w_) * 4, at = static_cast<size_t>(mby_) * 4 * stride + static_cast<size_t>(mbx_) * 4;
    const size_t stride8 = static_cast<size_t>(w_) * 2, at8 = static_cast<size_t>(mby_) * 2 * stride8 + static_cast<size_t>(mbx_) * 2;
    const Mb *tr = Neighbour(1, -1), *tl = Neighbour(-1, -1);
    for (int l = 0; l < (s_->type == 1 ? 2 : 1); ++l) {
        std::fill(std::begin(ref_[l]), std::end(ref_[l]), i8{-2});
        std::memset(mvdc_[l], 0, sizeof mvdc_[l]);
        std::fill(std::begin(mv_[l]), std::end(mv_[l]), Mv{});
        const Mv* mv = pic_.mv[l].data();
        const i8* ref = pic_.ref[l].data();
        if (top_)
            for (int x = 0; x < 4; ++x) {
                ref_[l][At(x, -1)] = ref[at8 - stride8 + static_cast<size_t>(x / 2)];
                mv_[l][At(x, -1)] = mv[at - stride + static_cast<size_t>(x)];
                if (p_.cabac) mvdc_[l][At(x, -1)] = mvd_[l][at - stride + static_cast<size_t>(x)];
            }
        if (left_)
            for (int y = 0; y < 4; ++y) {
                ref_[l][At(-1, y)] = ref[at8 + static_cast<size_t>(y / 2) * stride8 - 1];
                mv_[l][At(-1, y)] = mv[at + static_cast<size_t>(y) * stride - 1];
                if (p_.cabac) mvdc_[l][At(-1, y)] = mvd_[l][at + static_cast<size_t>(y) * stride - 1];
            }
        if (tr) { ref_[l][At(4, -1)] = ref[at8 - stride8 + 2]; mv_[l][At(4, -1)] = mv[at - stride + 4]; }
        if (tl) { ref_[l][At(-1, -1)] = ref[at8 - stride8 - 1]; mv_[l][At(-1, -1)] = mv[at - stride - 1]; }
    }
}
void Decoder::StoreMotion() {
    const size_t stride = static_cast<size_t>(w_) * 4, at = static_cast<size_t>(mby_) * 4 * stride + static_cast<size_t>(mbx_) * 4;
    const size_t stride8 = static_cast<size_t>(w_) * 2, at8 = static_cast<size_t>(mby_) * 2 * stride8 + static_cast<size_t>(mbx_) * 2;
    for (int l = 0; l < (s_->type == 1 ? 2 : 1); ++l) {
        for (int y = 0; y < 4; ++y) {
            std::memcpy(&pic_.mv[l][at + static_cast<size_t>(y) * stride], &mv_[l][At(0, y)], 4 * sizeof(Mv));
            if (p_.cabac) std::memcpy(&mvd_[l][at + static_cast<size_t>(y) * stride], &mvdc_[l][At(0, y)], 4 * sizeof(MvdPair));
        }
        for (int k = 0; k < 4; ++k) {
            const i8 r = ref_[l][At((k & 1) * 2, k & 2)];
            const size_t i = at8 + static_cast<size_t>(k >> 1) * stride8 + static_cast<size_t>(k & 1);
            pic_.ref[l][i] = r;
            pic_.ref_picture[l][i] = r >= 0 ? s_->list[l][r] : nullptr;
        }
    }
}
Mv Decoder::Predict(int l, int x, int y, int w, int ref) const { // 8.4.1.3
    const int a = At(x - 1, y), b = At(x, y - 1);
    int c = At(x + w, y - 1);
    if (ref_[l][c] == -2) c = At(x - 1, y - 1);
    if (ref_[l][b] == -2 && ref_[l][c] == -2 && ref_[l][a] != -2) return mv_[l][a];
    const int n = (ref_[l][a] == ref) + (ref_[l][b] == ref) + (ref_[l][c] == ref);
    if (n == 1) return mv_[l][ref_[l][a] == ref ? a : ref_[l][b] == ref ? b : c];
    return {static_cast<i16>(Median(mv_[l][a].x, mv_[l][b].x, mv_[l][c].x)), static_cast<i16>(Median(mv_[l][a].y, mv_[l][b].y, mv_[l][c].y))};
}
void Decoder::Fill(int l, int x, int y, int w, int h, int ref, Mv mv) {
    for (int j = y; j < y + h; ++j) for (int i = x; i < x + w; ++i) { ref_[l][At(i, j)] = static_cast<i8>(ref); mv_[l][At(i, j)] = mv; }
}

// 8.4.1.2: the motion of direct blocks (mask: which 8x8 blocks), into direct_mv_ and direct_ref_.
void Decoder::Direct(int mask) {
    const Slice& s = *s_;
    const H264Picture& col = *s.list[1][0];
    const size_t stride = static_cast<size_t>(w_) * 4, at = static_cast<size_t>(mby_) * 4 * stride + static_cast<size_t>(mbx_) * 4;
    const size_t stride8 = static_cast<size_t>(w_) * 2, at8 = static_cast<size_t>(mby_) * 2 * stride8 + static_cast<size_t>(mbx_) * 2;
    direct_small_ = !p_.direct_8x8_inference;
    int ref[2] = {0, 0};
    Mv pred[2];
    if (s.direct_spatial) {
        for (int l = 0; l < 2; ++l) {
            int c = At(4, -1);
            if (ref_[l][c] == -2) c = At(-1, -1);
            const auto least = [](int a, int b2) { return a >= 0 && b2 >= 0 ? std::min(a, b2) : std::max(a, b2); };
            ref[l] = least(ref_[l][At(-1, 0)], least(ref_[l][At(0, -1)], ref_[l][c]));
            if (ref[l] >= 0) pred[l] = Predict(l, 0, 0, 4, ref[l]);
            else ref[l] = -1;
        }
        if (ref[0] < 0 && ref[1] < 0) ref[0] = ref[1] = 0;
    }
    for (int k = 0; k < 4; ++k) {
        if (!(mask >> k & 1)) continue;
        const size_t i8at = at8 + static_cast<size_t>(k >> 1) * stride8 + static_cast<size_t>(k & 1);
        const int from = col.ref[0][i8at] >= 0 ? 0 : 1;
        const int col_ref = col.ref[from][i8at];
        const H264Picture* col_pic = col.ref_picture[from][i8at];
        int ref0 = 0;
        if (!s.direct_spatial) {
            if (col_ref >= 0) for (u32 r = 0; r < s.num_ref[0]; ++r) if (s.list[0][r] == col_pic) { ref0 = static_cast<int>(r); break; }
            direct_ref_[0][k] = static_cast<i8>(ref0);
            direct_ref_[1][k] = 0;
        } else {
            direct_ref_[0][k] = static_cast<i8>(ref[0]);
            direct_ref_[1][k] = static_cast<i8>(ref[1]);
        }
        for (int j = 0; j < 4; ++j) {
            const int x = (k & 1) * 2 + (j & 1), y = (k & 2) + (j >> 1);
            const int cx = p_.direct_8x8_inference ? (k & 1) * 3 : x, cy = p_.direct_8x8_inference ? (k >> 1) * 3 : y;
            const Mv mv = col_ref >= 0 ? col.mv[from][at + static_cast<size_t>(cy) * stride + static_cast<size_t>(cx)] : Mv{};
            Mv& m0 = direct_mv_[0][y * 4 + x];
            Mv& m1 = direct_mv_[1][y * 4 + x];
            if (s.direct_spatial) {
                const bool still = !col.long_term && col_ref == 0 && mv.x >= -1 && mv.x <= 1 && mv.y >= -1 && mv.y <= 1;
                m0 = ref[0] < 0 || (ref[0] == 0 && still) ? Mv{} : pred[0];
                m1 = ref[1] < 0 || (ref[1] == 0 && still) ? Mv{} : pred[1];
                continue;
            }
            const H264Picture& r0 = *s.list[0][ref0];
            if (r0.long_term || r0.poc == col.poc) { m0 = mv; m1 = {}; continue; }
            const int f = ScaleFactor(pic_.poc, r0.poc, col.poc);
            m0 = {static_cast<i16>((f * mv.x + 128) >> 8), static_cast<i16>((f * mv.y + 128) >> 8)};
            m1 = {static_cast<i16>(m0.x - mv.x), static_cast<i16>(m0.y - mv.y)};
        }
    }
}

void Decoder::Skip() {
    m_->type = kSkip | kInter;
    m_->qp = static_cast<i8>(qp_);
    last_qp_delta_ = false;
    LoadCache();
    sub_[0] = sub_[1] = sub_[2] = sub_[3] = 0;
    parts_small_ = false;
    if (s_->type == 0) {
        const int a = At(-1, 0), b = At(0, -1);
        Mv mv;
        if (ref_[0][a] != -2 && ref_[0][b] != -2 && !(ref_[0][a] == 0 && mv_[0][a] == Mv{}) && !(ref_[0][b] == 0 && mv_[0][b] == Mv{})) mv = Predict(0, 0, 0, 4, 0);
        Fill(0, 0, 0, 4, 4, 0, mv);
        mb_shape_ = 0;
    } else {
        m_->type |= kDirect;
        m_->direct8 = 15;
        Direct(15);
        mb_shape_ = 3;
        for (int l = 0; l < 2; ++l) for (int i = 0; i < 16; ++i) Fill(l, i & 3, i >> 2, 1, 1, direct_ref_[l][(i >> 3) * 2 + (i >> 1 & 1)], direct_mv_[l][i]);
        if (direct_small_) { sub_[0] = sub_[1] = sub_[2] = sub_[3] = 3; parts_small_ = true; }
    }
    StoreMotion();
    InterPredict();
}

// ---- syntax elements ----

u32 Decoder::MbTypeI(u32 ctx, bool in_i) { // 0 I_NxN, 1..24 I_16x16, 25 I_PCM
    if (!p_.cabac) return 0;
    if (in_i) {
        const u32 inc = (left_ && !(left_->type & (kI4x4 | kI8x8))) + (top_ && !(top_->type & (kI4x4 | kI8x8)));
        if (!c_.Bin(ctx + inc)) return 0;
        ctx += 2; // the next one is ctx + 3 (after End)
    } else if (!c_.Bin(ctx)) return 0;
    if (c_.End()) return 25;
    u32 t = 1 + 12 * c_.Bin(ctx + 1);
    if (c_.Bin(ctx + 2)) t += 4 + 4 * c_.Bin(ctx + 2 + in_i);
    t += 2 * c_.Bin(ctx + 3 + in_i);
    t += c_.Bin(ctx + 3 + 2 * in_i);
    return t;
}
int Decoder::RefIdx(int l, int k) {
    const u32 n = s_->num_ref[l];
    if (n < 2) return 0;
    if (!p_.cabac) return n == 2 ? !b_.Bit() : static_cast<int>(b_.Ue());
    // 9.3.3.1.1.6: the neighbours' indices above 0
    const auto big = [&](const Mb* m, int blk) { return m && (m->ref_big >> (l * 4 + blk) & 1); };
    const bool a = k & 1 ? big(m_, k - 1) : big(left_, k + 1), b = k & 2 ? big(m_, k - 2) : big(top_, k + 2);
    u32 ctx = a + 2u * b;
    int v = 0;
    while (c_.Bin(54 + ctx)) { ctx = ctx < 4 ? 4 : 5; if (++v >= 32) return 32; }
    if (v) m_->ref_big |= static_cast<u8>(1 << (l * 4 + k));
    return v;
}
int Decoder::MvdPart(int ctx, int sum) { // 9.3.2.3: UEG3, uCoff 9
    if (!c_.Bin(static_cast<u32>(ctx + (sum > 2) + (sum > 32)))) return 0;
    int v = 1, k = 3;
    while (v < 9 && c_.Bin(static_cast<u32>(ctx + k))) { ++v; if (k < 6) ++k; }
    if (v >= 9) {
        int e = 3;
        while (c_.Bypass()) { v += 1 << e; if (++e > 24) return 0; }
        while (e--) v += static_cast<int>(c_.Bypass()) << e;
    }
    return c_.Bypass() ? -v : v;
}
void Decoder::ReadMvd(int l, int x, int y, int& dx, int& dy) {
    if (!p_.cabac) { dx = b_.Se(); dy = b_.Se(); return; }
    const MvdPair a = mvdc_[l][At(x - 1, y)], b = mvdc_[l][At(x, y - 1)];
    dx = MvdPart(40, a.x + b.x);
    dy = MvdPart(47, a.y + b.y);
}
int Decoder::QpDelta() {
    if (!p_.cabac) return b_.Se();
    if (!c_.Bin(60 + last_qp_delta_)) return 0;
    int v = 1;
    if (c_.Bin(62)) { ++v; while (c_.Bin(63)) if (++v > 104) return 0; }
    return v & 1 ? (v + 1) >> 1 : -(v >> 1);
}

// ---- a macroblock (7.3.5) ----

bool Decoder::Decode() {
    const Slice& s = *s_;
    u32 type;
    if (s.type == 2) type = p_.cabac ? MbTypeI(3, true) : b_.Ue();
    else if (!p_.cabac) type = b_.Ue();
    else if (s.type == 0) {
        if (!c_.Bin(14)) type = !c_.Bin(15) ? 3 * c_.Bin(16) : 2 - c_.Bin(17);
        else type = 5 + MbTypeI(17, false);
    } else {
        const u32 inc = (left_ && !(left_->type & (kSkip | kDirect))) + (top_ && !(top_->type & (kSkip | kDirect)));
        if (!c_.Bin(27 + inc)) type = 0;
        else if (!c_.Bin(30)) type = 1 + c_.Bin(32);
        else {
            u32 v = c_.Bin(31) << 3;
            v |= c_.Bin(32) << 2;
            v |= c_.Bin(32) << 1;
            v |= c_.Bin(32);
            if (v < 8) type = v + 3;
            else if (v == 13) type = 23 + MbTypeI(32, false);
            else if (v == 14) type = 11;
            else if (v == 15) type = 22;
            else type = (v << 1 | c_.Bin(32)) - 4;
        }
    }
    const u32 intra = s.type == 2 ? 0 : s.type == 0 ? 5 : 23;
    m_->qp = static_cast<i8>(qp_);
    if (type >= intra) {
        type -= intra;
        if (type > 25) return false;
        // (an intra macroblock among predicted ones: its motion is "no reference")
        if (s.type != 2) {
            LoadCache();
            for (int l = 0; l < (s.type == 1 ? 2 : 1); ++l) Fill(l, 0, 0, 4, 4, -1, {});
            StoreMotion();
        }
        if (type == 25) return Pcm();
        std::fill(std::begin(m_->modes), std::end(m_->modes), i8{2});
        if (type == 0) {
            m_->type = kI4x4;
            if (p_.transform_8x8_mode) {
                const bool t8 = p_.cabac ? c_.Bin(399u + (left_ && left_->t8) + (top_ && top_->t8)) : b_.Bit();
                if (t8) { m_->type = kI8x8; m_->t8 = true; }
            }
            ReadIntraModes();
        } else {
            m_->type = kI16x16;
            m_->modes[0] = static_cast<i8>((type - 1) & 3);
            m_->cbp = static_cast<u8>((type >= 13 ? 15 : 0) | ((type - 1) / 4 % 3) << 4);
        }
        if (p_.cabac) {
            const u32 inc = (left_ && (left_->type & kIntra) && left_->chroma_mode) + (top_ && (top_->type & kIntra) && top_->chroma_mode);
            m_->chroma_mode = 0;
            if (c_.Bin(64 + inc)) m_->chroma_mode = static_cast<u8>(!c_.Bin(67) ? 1 : 2 + c_.Bin(67));
        } else {
            const u32 v = b_.Ue();
            if (v > 3) return false;
            m_->chroma_mode = static_cast<u8>(v);
        }
        if (!ReadCbpAndResidual(m_->type != kI16x16)) return false;
        const Mb kept = *m_;
        if (m_->type == kI16x16) { std::fill(std::begin(m_->modes), std::end(m_->modes), i8{2}); m_->modes[0] = kept.modes[0]; }
        IntraLuma();
        IntraChroma();
        if (m_->type == kI16x16) m_->modes[0] = 2; // for its neighbours' predicted modes
        return error_.empty();
    }
    m_->type = kInter;
    LoadCache();
    InterTypes(type);
    if (!error_.empty()) return false;
    StoreMotion();
    if (!ReadCbpAndResidual(true)) return false;
    InterPredict();
    Residual();
    return error_.empty();
}

bool Decoder::Pcm() {
    m_->type = kPcm;
    size_t at;
    if (p_.cabac) at = c_.PcmByte();
    else { b_.Align(); at = b_.pos() >> 3; }
    if (at + 384 > rbsp_.size()) return false;
    const u8* d = rbsp_.data() + at;
    for (int y = 0; y < 16; ++y) std::memcpy(Luma() + static_cast<size_t>(y) * ls_, d + y * 16, 16);
    for (int c = 0; c < 2; ++c) for (int y = 0; y < 8; ++y) std::memcpy(Chroma(c) + static_cast<size_t>(y) * cs_, d + 256 + c * 64 + y * 8, 8);
    std::fill(std::begin(m_->nnz), std::end(m_->nnz), u8{16});
    std::fill(std::begin(m_->modes), std::end(m_->modes), i8{2});
    m_->cbp = 0x2F;
    m_->dc = 7;
    m_->qp = 0;
    last_qp_delta_ = false;
    if (p_.cabac) c_.Start(rbsp_.data(), rbsp_.size(), at + 384);
    else b_.Seek((at + 384) * 8);
    return true;
}

void Decoder::ReadIntraModes() { // 8.3.1.1, 8.3.2.1
    const auto mode_of = [&](const Mb* m, int blk) -> int { // -1: not available for this
        if (!m) return -1;
        if (!(m->type & kIntra)) return p_.constrained_intra_pred ? -1 : 2;
        return m->type & (kI4x4 | kI8x8) ? m->modes[blk] : 2;
    };
    const bool eight = m_->type == kI8x8;
    for (int n = 0; n < (eight ? 4 : 16); ++n) {
        const int x = eight ? (n & 1) * 2 : kBlkX[n], y = eight ? (n & 2) : kBlkY[n];
        // (an 8x8 block beside 4x4 ones takes the mode of block 1 of its left neighbour's 8x8 block, 2 of the upper one's)
        const int a = x ? m_->modes[y * 4 + x - 1] : mode_of(left_, (eight && left_ && (left_->type & kI4x4) ? y : y) * 4 + 3);
        const int b = y ? m_->modes[(y - 1) * 4 + x] : mode_of(top_, 12 + x);
        const int pred = a < 0 || b < 0 ? 2 : std::min(a, b);
        int mode = pred;
        if (!(p_.cabac ? c_.Bin(68) : b_.Bit())) {
            int r = 0;
            if (p_.cabac) { r = static_cast<int>(c_.Bin(69)); r |= static_cast<int>(c_.Bin(69)) << 1; r |= static_cast<int>(c_.Bin(69)) << 2; }
            else r = static_cast<int>(b_.Get(3));
            mode = r + (r >= pred);
        }
        const int size = eight ? 2 : 1;
        for (int j = 0; j < size; ++j) for (int i = 0; i < size; ++i) m_->modes[(y + j) * 4 + x + i] = static_cast<i8>(mode);
    }
}

void Decoder::Partition(int l, int x, int y, int w, int h, int ref, int shape) {
    Mv p;
    // 8.4.1.3: 16x8 and 8x16 look at one neighbour first
    int one = -1;
    if (shape == 1) one = y ? At(-1, y) : At(0, -1);
    else if (shape == 2) { one = x ? At(4, -1) : At(-1, 0); if (x && ref_[l][one] == -2) one = At(1, -1); }
    if (one >= 0 && ref_[l][one] == ref) p = mv_[l][one];
    else p = Predict(l, x, y, w, ref);
    int dx = 0, dy = 0;
    ReadMvd(l, x, y, dx, dy);
    Fill(l, x, y, w, h, ref, {static_cast<i16>(p.x + dx), static_cast<i16>(p.y + dy)});
    if (p_.cabac) {
        const MvdPair d{static_cast<u8>(std::min(std::abs(dx), 127)), static_cast<u8>(std::min(std::abs(dy), 127))};
        for (int j = y; j < y + h; ++j) for (int i = x; i < x + w; ++i) mvdc_[l][At(i, j)] = d;
    }
}

void Decoder::InterTypes(u32 type) {
    const Slice& s = *s_;
    const int lists = s.type == 1 ? 2 : 1;
    parts_small_ = false;
    sub_[0] = sub_[1] = sub_[2] = sub_[3] = 0;
    if (s.type == 1 && type == 0) { // B_Direct_16x16
        m_->type |= kDirect;
        m_->direct8 = 15;
        mb_shape_ = 3;
        Direct(15);
        for (int l = 0; l < 2; ++l) for (int i = 0; i < 16; ++i) Fill(l, i & 3, i >> 2, 1, 1, direct_ref_[l][(i >> 3) * 2 + (i >> 1 & 1)], direct_mv_[l][i]);
        if (direct_small_) { sub_[0] = sub_[1] = sub_[2] = sub_[3] = 3; parts_small_ = true; }
        return;
    }
    if ((s.type == 0 && type >= 3) || (s.type == 1 && type == 22)) { // 8x8 blocks
        mb_shape_ = 3;
        int uses[4];
        for (int k = 0; k < 4; ++k) {
            u32 t;
            if (s.type == 0) {
                t = p_.cabac ? (c_.Bin(21) ? 0u : !c_.Bin(22) ? 1u : 3u - c_.Bin(23)) : b_.Ue();
                if (t > 3) { error_ = "H.264: a macroblock type"; return; }
                uses[k] = 1;
                sub_[k] = static_cast<u8>(t);
            } else {
                if (!p_.cabac) t = b_.Ue();
                else if (!c_.Bin(36)) t = 0;
                else if (!c_.Bin(37)) t = 1 + c_.Bin(39);
                else {
                    t = 3;
                    if (c_.Bin(38)) { if (c_.Bin(39)) t = 11 + c_.Bin(39); else t = 7; }
                    if (t < 11) { t += 2 * c_.Bin(39); t += c_.Bin(39); }
                }
                if (t > 12) { error_ = "H.264: a macroblock type"; return; }
                static constexpr u8 kUses[13] = {0, 1, 2, 3, 1, 1, 2, 2, 3, 3, 1, 2, 3}, kShape[13] = {0, 0, 0, 0, 1, 2, 1, 2, 1, 2, 3, 3, 3};
                uses[k] = kUses[t];
                sub_[k] = kShape[t];
                if (!t) m_->direct8 |= static_cast<u8>(1 << k);
            }
            parts_small_ |= sub_[k] != 0;
        }
        if (m_->direct8) { Direct(m_->direct8); if (direct_small_) { parts_small_ = true; for (int k = 0; k < 4; ++k) if (m_->direct8 >> k & 1) sub_[k] = 3; } }
        int ref[2][4];
        for (int l = 0; l < lists; ++l)
            for (int k = 0; k < 4; ++k) {
                ref[l][k] = -1;
                if (m_->direct8 >> k & 1) continue;
                if (uses[k] >> l & 1) ref[l][k] = s.type == 0 && !p_.cabac && type == 4 ? 0 : RefIdx(l, k);
                if (ref[l][k] >= static_cast<int>(s.num_ref[l])) { error_ = "H.264: a reference index"; return; }
            }
        for (int l = 0; l < lists; ++l)
            for (int k = 0; k < 4; ++k) {
                const int x = (k & 1) * 2, y = k & 2;
                if (m_->direct8 >> k & 1) {
                    for (int j = 0; j < 4; ++j) Fill(l, x + (j & 1), y + (j >> 1), 1, 1, direct_ref_[l][k], direct_mv_[l][(y + (j >> 1)) * 4 + x + (j & 1)]);
                    continue;
                }
                if (ref[l][k] < 0) { Fill(l, x, y, 2, 2, -1, {}); continue; }
                const int w = sub_[k] & 2 ? 1 : 2, h = sub_[k] & 1 ? 1 : 2; // 0 8x8, 1 8x4, 2 4x8, 3 4x4
                for (int j = 0; j < 2; j += h) for (int i = 0; i < 2; i += w) Partition(l, x + i, y + j, w, h, ref[l][k], 0);
            }
        return;
    }
    // one or two partitions: which lists each uses
    int uses[2] = {1, 1};
    if (s.type == 0) mb_shape_ = static_cast<int>(type);
    else if (type <= 3) { mb_shape_ = 0; uses[0] = static_cast<int>(type); }
    else {
        static constexpr u8 kUses[18][2] = {{1, 1}, {1, 1}, {2, 2}, {2, 2}, {1, 2}, {1, 2}, {2, 1}, {2, 1}, {1, 3}, {1, 3}, {2, 3}, {2, 3}, {3, 1}, {3, 1}, {3, 2}, {3, 2}, {3, 3}, {3, 3}};
        if (type > 21) { error_ = "H.264: a macroblock type"; return; }
        mb_shape_ = type & 1 ? 2 : 1;
        uses[0] = kUses[type - 4][0];
        uses[1] = kUses[type - 4][1];
    }
    const int parts = mb_shape_ ? 2 : 1;
    int ref[2][2];
    for (int l = 0; l < lists; ++l)
        for (int k = 0; k < parts; ++k) {
            const int blk = mb_shape_ == 1 ? k * 2 : k;
            ref[l][k] = uses[k] >> l & 1 ? RefIdx(l, blk) : -1;
            if (ref[l][k] >= static_cast<int>(s.num_ref[l])) { error_ = "H.264: a reference index"; return; }
            if (p_.cabac && (m_->ref_big >> (l * 4 + blk) & 1)) // for the other 8x8 blocks of the partition
                m_->ref_big |= static_cast<u8>((mb_shape_ == 0 ? 15 : mb_shape_ == 1 ? 3 << blk : 5 << blk) << (l * 4));
        }
    for (int l = 0; l < lists; ++l)
        for (int k = 0; k < parts; ++k) {
            const int x = mb_shape_ == 2 ? k * 2 : 0, y = mb_shape_ == 1 ? k * 2 : 0, w = mb_shape_ == 2 ? 2 : 4, h = mb_shape_ == 1 ? 2 : 4;
            if (ref[l][k] < 0) Fill(l, x, y, w, h, -1, {});
            else Partition(l, x, y, w, h, ref[l][k], mb_shape_);
        }
}

// ---- coefficients ----

int Decoder::Nc(int blk) const { // 9.2.1: from the blocks to the left and above
    int a = -1, b = -1;
    if (blk < 16) {
        a = blk & 3 ? m_->nnz[blk - 1] : left_ ? left_->nnz[blk + 3] : -1;
        b = blk >> 2 ? m_->nnz[blk - 4] : top_ ? top_->nnz[blk + 12] : -1;
    } else {
        a = blk & 1 ? m_->nnz[blk - 1] : left_ ? left_->nnz[blk + 1] : -1;
        b = blk & 2 ? m_->nnz[blk - 2] : top_ ? top_->nnz[blk + 2] : -1;
    }
    if (a >= 0 && b >= 0) return (a + b + 1) >> 1;
    return a >= 0 ? a : b >= 0 ? b : 0;
}

// 9.2: levels with the last one first; *runs: zeros before each, by the same order. Returns how many, -1 when damaged.
int Decoder::CavlcBlock(i32* level, int nc, int max, int* runs) {
    const Vlc& v = Codes();
    const Vlc::Code t = v.token[nc < 0 ? 4 : nc < 2 ? 0 : nc < 4 ? 1 : nc < 8 ? 2 : 3][b_.Peek(16)];
    if (!t.bits || t.a > max) return -1;
    b_.Skip(t.bits);
    const int total = t.a, ones = t.b;
    if (!total) return 0;
    int suffix_length = total > 10 && ones < 3 ? 1 : 0;
    for (int i = 0; i < total; ++i) {
        if (i < ones) { level[i] = b_.Bit() ? -1 : 1; continue; }
        int prefix = 0;
        while (!b_.Bit()) if (++prefix > 25 || b_.Over()) return -1;
        int code = std::min(15, prefix) << suffix_length;
        const int size = prefix == 14 && !suffix_length ? 4 : prefix >= 15 ? prefix - 3 : suffix_length;
        if (size) code += static_cast<int>(b_.Get(static_cast<u32>(size)));
        if (prefix >= 15 && !suffix_length) code += 15;
        if (prefix >= 16) code += (1 << (prefix - 3)) - 4096;
        if (i == ones && ones < 3) code += 2;
        level[i] = code & 1 ? (-code - 1) >> 1 : (code + 2) >> 1;
        if (!suffix_length) suffix_length = 1;
        if (std::abs(level[i]) > 3 << (suffix_length - 1) && suffix_length < 6) ++suffix_length;
    }
    int zeros = 0;
    if (total < max) {
        // (blocks of 15 coefficients use the tables of 16)
        const Vlc::Code z = max == 4 ? v.zeros_dc[total][b_.Peek(3)] : v.zeros[total][b_.Peek(9)];
        if (!z.bits) return -1;
        b_.Skip(z.bits);
        zeros = z.a;
    }
    if (total + zeros > max) return -1;
    *runs = zeros;
    return total;
}

// One block of coefficients: into c, by scan position first..first + count - 1, scaled (scale null: as they are, for
// DC). cat: ctxBlockCat (table 9-42); index: the 4x4 block (0..23), for dc 0 Y, 1 Cb, 2 Cr. Returns false when damaged.
bool Decoder::Block(i32* c, int cat, int index, int first, int count, const u8* scan, const u16* scale, int qp, bool dc) {
    const auto put = [&](int pos, int v) {
        const int at = scan[first + pos];
        if (!scale) c[at] = v;
        else c[at] = qp >= 24 ? (v * scale[at]) << (qp / 6 - 4) : (v * scale[at] + (1 << (3 - qp / 6))) >> (4 - qp / 6);
    };
    if (!p_.cabac) {
        i32 level[16];
        int zeros = 0;
        const int n = CavlcBlock(level, cat == 3 ? -1 : Nc(dc ? 0 : index), count, &zeros);
        if (n < 0) return false;
        if (!dc) m_->nnz[index] = static_cast<u8>(n);
        if (!n) return true;
        if (dc) m_->dc |= static_cast<u8>(1 << index);
        int at = n + zeros - 1;
        const Vlc& v = Codes();
        for (int i = 0; i < n; ++i) {
            put(at, level[i]);
            if (i == n - 1) break;
            int run = 0;
            if (zeros) {
                const Vlc::Code r = v.run[std::min(zeros, 7)][b_.Peek(11)];
                if (!r.bits || r.a > zeros) return false;
                b_.Skip(r.bits);
                run = r.a;
                zeros -= run;
            }
            at -= run + 1;
        }
        return true;
    }
    // coded_block_flag (9.3.3.1.1.9)
    const auto coded = [&](const Mb* m, int blk) -> u32 {
        if (!m) return (m_->type & kIntra) != 0;
        return dc ? m->dc >> index & 1 : m->nnz[blk] != 0;
    };
    u32 a, b;
    if (dc) { a = coded(left_, 0); b = coded(top_, 0); }
    else if (index < 16) { a = index & 3 ? m_->nnz[index - 1] != 0 : coded(left_, index + 3); b = index >> 2 ? m_->nnz[index - 4] != 0 : coded(top_, index + 12); }
    else { a = index & 1 ? m_->nnz[index - 1] != 0 : coded(left_, index + 1); b = index & 2 ? m_->nnz[index - 2] != 0 : coded(top_, index + 2); }
    static constexpr u8 kSig[5] = {0, 15, 29, 44, 47}, kAbs[5] = {0, 10, 20, 30, 39};
    if (!c_.Bin(static_cast<u32>(85 + cat * 4) + a + 2 * b)) return true;
    int pos[16], n = 0;
    const u32 sig = 105u + kSig[cat], last = 166u + kSig[cat];
    int i = 0;
    for (; i < count - 1; ++i) {
        if (!c_.Bin(sig + static_cast<u32>(i))) continue;
        pos[n++] = i;
        if (c_.Bin(last + static_cast<u32>(i))) break;
    }
    if (i == count - 1) pos[n++] = i;
    const u32 abs = 227u + kAbs[cat];
    u32 ones = 1, big = 0;
    for (int k = n - 1; k >= 0; --k) {
        int v = 1;
        if (c_.Bin(abs + (big ? 0 : std::min(4u, ones)))) {
            const u32 ctx = abs + 5 + std::min(4u - (cat == 3), big);
            v = 2;
            while (v < 15 && c_.Bin(ctx)) ++v;
            if (v == 15) {
                int e = 0;
                while (c_.Bypass()) { v += 1 << e; if (++e > 24) return false; }
                while (e--) v += static_cast<int>(c_.Bypass()) << e;
            }
            ++big;
        } else ++ones;
        put(pos[k], c_.Bypass() ? -v : v);
    }
    if (dc) m_->dc |= static_cast<u8>(1 << index);
    else m_->nnz[index] = static_cast<u8>(n);
    return true;
}

bool Decoder::ReadCbpAndResidual(bool has_cbp) {
    if (has_cbp) {
        if (!p_.cabac) {
            const u32 v = b_.Ue();
            if (v > 47) return false;
            m_->cbp = m_->type & kIntra ? kCbpIntra[v] : kCbpInter[v];
        } else { // 9.3.3.1.1.4
            const u32 l = left_ ? left_->cbp : 0x0Fu, t = top_ ? top_->cbp : 0x0Fu;
            u32 v = 0;
            v |= c_.Bin(73 + !(l & 2) + 2 * !(t & 4));
            v |= c_.Bin(73 + !(v & 1) + 2 * !(t & 8)) << 1;
            v |= c_.Bin(73 + !(l & 8) + 2 * !(v & 1)) << 2;
            v |= c_.Bin(73 + !(v & 4) + 2 * !(v & 2)) << 3;
            const u32 lc = left_ ? left_->cbp >> 4 : 0, tc = top_ ? top_->cbp >> 4 : 0;
            if (c_.Bin(77 + (lc != 0) + 2 * (tc != 0))) v |= c_.Bin(81 + (lc == 2) + 2 * (tc == 2)) ? 0x20 : 0x10;
            m_->cbp = static_cast<u8>(v);
        }
        if (!(m_->type & kIntra) && (m_->cbp & 15) && p_.transform_8x8_mode && (m_->type & kDirect ? p_.direct_8x8_inference : true)) {
            bool may = true;
            for (int k = 0; k < 4 && mb_shape_ == 3 && !(m_->type & kDirect); ++k) may &= m_->direct8 >> k & 1 ? p_.direct_8x8_inference : !sub_[k];
            if (may) m_->t8 = p_.cabac ? c_.Bin(399u + (left_ && left_->t8) + (top_ && top_->t8)) : b_.Bit();
        }
    }
    const bool sixteen = m_->type == kI16x16;
    if (!m_->cbp && !sixteen) { last_qp_delta_ = false; return true; }
    const int delta = QpDelta();
    last_qp_delta_ = delta != 0;
    if (delta < -26 || delta > 25) return false;
    qp_ = (qp_ + delta + 52) % 52;
    m_->qp = static_cast<i8>(qp_);
    const int inter = m_->type & kIntra ? 0 : 3;
    const u16* s4 = scale4_[inter][qp_ % 6];
    if (sixteen) {
        std::memset(dc_[0], 0, sizeof dc_[0]);
        if (!Block(dc_[0], 0, 0, 0, 16, kZigzag4, nullptr, 0, true)) return false;
    }
    for (int k = 0; k < 4; ++k) {
        if (!(m_->cbp >> k & 1)) continue;
        if (m_->t8) {
            i32* c = coef8_[k];
            std::memset(c, 0, sizeof coef8_[k]);
            const int first = (k & 2) * 4 + (k & 1) * 2;
            const u32* sc = scale8_[inter ? 1 : 0][qp_ % 6];
            const auto put = [&](int pos, int v) {
                const int at = kZigzag8[pos];
                c[at] = qp_ >= 36 ? (v * static_cast<i32>(sc[at])) << (qp_ / 6 - 6) : (v * static_cast<i32>(sc[at]) + (1 << (5 - qp_ / 6))) >> (6 - qp_ / 6);
            };
            if (p_.cabac) {
                int pos[64], n = 0, i = 0;
                for (; i < 63; ++i) {
                    if (!c_.Bin(402u + kSig8[i])) continue;
                    pos[n++] = i;
                    if (c_.Bin(417u + kLast8[i])) break;
                }
                if (i == 63) pos[n++] = 63;
                u32 ones = 1, big = 0;
                for (int j = n - 1; j >= 0; --j) {
                    int v = 1;
                    if (c_.Bin(426 + (big ? 0 : std::min(4u, ones)))) {
                        const u32 ctx = 431 + std::min(4u, big);
                        v = 2;
                        while (v < 15 && c_.Bin(ctx)) ++v;
                        if (v == 15) {
                            int e = 0;
                            while (c_.Bypass()) { v += 1 << e; if (++e > 24) return false; }
                            while (e--) v += static_cast<int>(c_.Bypass()) << e;
                        }
                        ++big;
                    } else ++ones;
                    put(pos[j], c_.Bypass() ? -v : v);
                }
                for (int j : {0, 1, 4, 5}) m_->nnz[first + j] = static_cast<u8>(std::min(n, 16));
                has_ |= 1u << (k * 4);
            } else {
                static constexpr u8 kOrder[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
                for (int j = 0; j < 4; ++j) { // four interleaved blocks (7.3.5.3.2)
                    i32 part[16] = {};
                    if (!Block(part, 2, first + (j & 1) + (j >> 1) * 4, 0, 16, kOrder, nullptr, 0, false)) return false;
                    if (!m_->nnz[first + (j & 1) + (j >> 1) * 4]) continue;
                    has_ |= 1u << (k * 4);
                    for (int i = 0; i < 16; ++i) if (part[i]) put(i * 4 + j, part[i]);
                }
            }
            continue;
        }
        for (int j = 0; j < 4; ++j) {
            const int n = k * 4 + j, at = kBlkY[n] * 4 + kBlkX[n];
            std::memset(coef_[n], 0, sizeof coef_[n]);
            if (!Block(coef_[n], sixteen ? 1 : 2, at, sixteen, 16 - sixteen, kZigzag4, s4, qp_, false)) return false;
            if (m_->nnz[at]) has_ |= 1u << n;
        }
    }
    if (sixteen && (m_->dc & 1)) { // 8.5.10
        i32* d = dc_[0];
        for (int pass = 0; pass < 2; ++pass)
            for (int i = 0; i < 4; ++i) {
                i32* x = pass ? d + i : d + i * 4;
                const int st = pass ? 4 : 1;
                const i32 a = x[0] + x[st], b = x[0] - x[st], e = x[2 * st] - x[3 * st], f = x[2 * st] + x[3 * st];
                x[0] = a + f; x[st] = a - f; x[2 * st] = b - e; x[3 * st] = b + e;
            }
        const int q = qp_ / 6, w = s4[0];
        for (int n = 0; n < 16; ++n) {
            const i32 f = d[kBlkY[n] * 4 + kBlkX[n]];
            if (!(has_ >> n & 1)) std::memset(coef_[n], 0, sizeof coef_[n]);
            coef_[n][0] = q >= 6 ? (f * w) << (q - 6) : (f * w + (1 << (5 - q))) >> (6 - q);
            if (coef_[n][0]) has_ |= 1u << n;
        }
    }
    if (m_->cbp >> 4) {
        static constexpr u8 kDc[4] = {0, 1, 2, 3};
        for (int c = 0; c < 2; ++c) {
            std::memset(dc_[1 + c], 0, sizeof dc_[1 + c]);
            if (!Block(dc_[1 + c], 3, 1 + c, 0, 4, kDc, nullptr, 0, true)) return false;
        }
        for (int c = 0; c < 2; ++c) {
            const int qc = kChromaQp[Clip3(0, 51, qp_ + p_.chroma_qp_offset[c])];
            const u16* sc = scale4_[inter + 1 + c][qc % 6];
            for (int j = 0; j < 4; ++j) {
                const int n = 16 + c * 4 + j;
                std::memset(coef_[n], 0, sizeof coef_[n]);
                if (m_->cbp & 0x20) {
                    if (!Block(coef_[n], 4, n, 1, 15, kZigzag4, sc, qc, false)) return false;
                    if (m_->nnz[n]) has_ |= 1u << n;
                }
            }
            if (m_->dc >> (1 + c) & 1) { // 8.5.11
                const i32* d = dc_[1 + c];
                const i32 a = d[0] + d[1], b = d[0] - d[1], e = d[2] + d[3], f = d[2] - d[3];
                const i32 v[4] = {a + e, b + f, a - e, b - f};
                for (int j = 0; j < 4; ++j) {
                    coef_[16 + c * 4 + j][0] = ((v[j] * sc[0]) << (qc / 6)) >> 5;
                    if (v[j]) has_ |= 1u << (16 + c * 4 + j);
                }
            }
        }
    }
    return true;
}

// ---- transforms (8.5.12, 8.5.13), added to the prediction ----

void Add4x4(const i32* c, u8* d, size_t st) {
    i32 t[16];
    for (int i = 0; i < 4; ++i) {
        const i32 *x = c + i * 4, e = x[0] + x[2], f = x[0] - x[2], g = (x[1] >> 1) - x[3], h = x[1] + (x[3] >> 1);
        t[i * 4] = e + h; t[i * 4 + 1] = f + g; t[i * 4 + 2] = f - g; t[i * 4 + 3] = e - h;
    }
    for (int i = 0; i < 4; ++i) {
        const i32 e = t[i] + t[8 + i], f = t[i] - t[8 + i], g = (t[4 + i] >> 1) - t[12 + i], h = t[4 + i] + (t[12 + i] >> 1);
        d[static_cast<size_t>(i)] = ClipU8(d[static_cast<size_t>(i)] + ((e + h + 32) >> 6));
        d[st + static_cast<size_t>(i)] = ClipU8(d[st + static_cast<size_t>(i)] + ((f + g + 32) >> 6));
        d[2 * st + static_cast<size_t>(i)] = ClipU8(d[2 * st + static_cast<size_t>(i)] + ((f - g + 32) >> 6));
        d[3 * st + static_cast<size_t>(i)] = ClipU8(d[3 * st + static_cast<size_t>(i)] + ((e - h + 32) >> 6));
    }
}
inline void Row8(const i32* x, int s, i32* o) {
    const i32 a0 = x[0] + x[4 * s], a2 = x[0] - x[4 * s], a4 = (x[2 * s] >> 1) - x[6 * s], a6 = x[2 * s] + (x[6 * s] >> 1);
    const i32 b0 = a0 + a6, b2 = a2 + a4, b4 = a2 - a4, b6 = a0 - a6;
    const i32 a1 = x[5 * s] - x[3 * s] - x[7 * s] - (x[7 * s] >> 1), a3 = x[s] + x[7 * s] - x[3 * s] - (x[3 * s] >> 1);
    const i32 a5 = x[7 * s] - x[s] + x[5 * s] + (x[5 * s] >> 1), a7 = x[3 * s] + x[5 * s] + x[s] + (x[s] >> 1);
    const i32 b1 = a1 + (a7 >> 2), b3 = a3 + (a5 >> 2), b5 = (a3 >> 2) - a5, b7 = a7 - (a1 >> 2);
    o[0] = b0 + b7; o[1] = b2 + b5; o[2] = b4 + b3; o[3] = b6 + b1; o[4] = b6 - b1; o[5] = b4 - b3; o[6] = b2 - b5; o[7] = b0 - b7;
}
void Add8x8(const i32* c, u8* d, size_t st) {
    i32 t[64], o[8];
    for (int i = 0; i < 8; ++i) Row8(c + i * 8, 1, t + i * 8);
    for (int i = 0; i < 8; ++i) {
        Row8(t + i, 8, o);
        for (int j = 0; j < 8; ++j) { u8& p = d[static_cast<size_t>(j) * st + static_cast<size_t>(i)]; p = ClipU8(p + ((o[j] + 32) >> 6)); }
    }
}

void Decoder::Residual() { // of predicted macroblocks
    if (!has_) return;
    if (m_->t8) { for (int k = 0; k < 4; ++k) if (has_ >> (k * 4) & 1) Add8x8(coef8_[k], Luma() + static_cast<size_t>(k >> 1) * 8 * ls_ + static_cast<size_t>(k & 1) * 8, ls_); }
    else for (int n = 0; n < 16; ++n) if (has_ >> n & 1) Add4x4(coef_[n], Luma() + static_cast<size_t>(kBlkY[n]) * 4 * ls_ + static_cast<size_t>(kBlkX[n]) * 4, ls_);
    for (int n = 16; n < 24; ++n) if (has_ >> n & 1) Add4x4(coef_[n], Chroma((n - 16) >> 2) + static_cast<size_t>(n >> 1 & 1) * 4 * cs_ + static_cast<size_t>(n & 1) * 4, cs_);
}

// ---- intra prediction (8.3) ----

void FillBlock(u8* d, size_t st, int w, int h, int v) { for (int y = 0; y < h; ++y) std::memset(d + static_cast<size_t>(y) * st, v, static_cast<size_t>(w)); }

// Directional modes for a block of n x n from its edge: e[0] the corner, e[1..2n] above and above right, e[-1..-n] left.
void Directional(int mode, const int* e, int n, u8* d, size_t st) {
    const auto put = [&](int x, int y, int v) { d[static_cast<size_t>(y) * st + static_cast<size_t>(x)] = static_cast<u8>(v); };
    const auto f3 = [&](int k) { return (e[k - 1] + 2 * e[k] + e[k + 1] + 2) >> 2; }; // around k along the edge
    const auto f2 = [&](int a, int b) { return (e[a] + e[b] + 1) >> 1; };
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) switch (mode) {
            case 3: // diagonal down left
                put(x, y, x == n - 1 && y == n - 1 ? (e[2 * n - 1] + 3 * e[2 * n] + 2) >> 2 : f3(x + y + 2));
                break;
            case 4: put(x, y, f3(x - y)); break; // diagonal down right
            case 5: { // vertical right
                const int z = 2 * x - y;
                put(x, y, z >= 0 ? (z & 1 ? f3(x - (y >> 1)) : f2(x - (y >> 1), x - (y >> 1) + 1)) : z == -1 ? f3(0) : f3(2 * x - y + 1));
                break;
            }
            case 6: { // horizontal down
                const int z = 2 * y - x;
                put(x, y, z >= 0 ? (z & 1 ? f3(-(y - (x >> 1))) : f2(-(y - (x >> 1)), -(y - (x >> 1)) - 1)) : z == -1 ? f3(0) : f3(-(2 * y - x + 1)));
                break;
            }
            case 7: // vertical left
                put(x, y, y & 1 ? f3(x + (y >> 1) + 2) : f2(x + (y >> 1) + 1, x + (y >> 1) + 2));
                break;
            default: { // 8: horizontal up
                const int z = x + 2 * y, last = 2 * n - 3, k = y + (x >> 1) + 1;
                put(x, y, z > last ? e[-n] : z == last ? (e[-n + 1] + 3 * e[-n] + 2) >> 2 : z & 1 ? f3(-k - 1) : f2(-k, -k - 1));
                break;
            }
            }
}

void Decoder::IntraLuma() {
    const auto usable = [&](const Mb* m) { return m && (!p_.constrained_intra_pred || (m->type & kIntra)); };
    const bool left = usable(left_), top = usable(top_), corner = usable(Neighbour(-1, -1)), right = usable(Neighbour(1, -1));
    u8* const d = Luma();
    const size_t st = ls_;
    if (m_->type == kI16x16) {
        const int mode = m_->modes[0];
        if ((mode == 0 && !top) || (mode == 1 && !left) || (mode == 3 && !(top && left && corner))) { error_ = "H.264: intra prediction from samples that are not there"; return; }
        if (mode == 0) for (int y = 0; y < 16; ++y) std::memcpy(d + static_cast<size_t>(y) * st, d - st, 16);
        else if (mode == 1) for (int y = 0; y < 16; ++y) std::memset(d + static_cast<size_t>(y) * st, d[static_cast<size_t>(y) * st - 1], 16);
        else if (mode == 2) {
            int sum = 0;
            if (top) for (int x = 0; x < 16; ++x) sum += (d - st)[x];
            if (left) for (int y = 0; y < 16; ++y) sum += d[static_cast<size_t>(y) * st - 1];
            FillBlock(d, st, 16, 16, top && left ? (sum + 16) >> 5 : top || left ? (sum + 8) >> 4 : 128);
        } else {
            int h = 0, v = 0;
            const u8* t = d - st;
            const auto l = [&](int y) { return static_cast<int>(y < 0 ? t[-1] : d[static_cast<size_t>(y) * st - 1]); };
            for (int k = 1; k <= 8; ++k) { h += k * (t[7 + k] - t[7 - k]); v += k * (l(7 + k) - l(7 - k)); }
            const int b = (5 * h + 32) >> 6, c = (5 * v + 32) >> 6, a = 16 * (l(15) + t[15]);
            for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) d[static_cast<size_t>(y) * st + static_cast<size_t>(x)] = ClipU8((a + b * (x - 7) + c * (y - 7) + 16) >> 5);
        }
        for (int n = 0; n < 16; ++n) if (has_ >> n & 1) Add4x4(coef_[n], d + static_cast<size_t>(kBlkY[n]) * 4 * st + static_cast<size_t>(kBlkX[n]) * 4, st);
        return;
    }
    const bool eight = m_->t8;
    const int size = eight ? 8 : 4;
    for (int n = 0; n < (eight ? 4 : 16); ++n) {
        const int bx = eight ? n & 1 : kBlkX[n], by = eight ? n >> 1 : kBlkY[n], cells = eight ? 2 : 4;
        u8* const o = d + static_cast<size_t>(by * size) * st + static_cast<size_t>(bx * size);
        const int mode = m_->modes[eight ? by * 8 + bx * 2 : by * 4 + bx];
        const bool l = bx || left, t = by || top, c = bx && by ? true : bx ? top : by ? left : corner;
        // above right: inside the macroblock only what is decoded already
        bool r;
        if (by == 0) r = bx == cells - 1 ? right : top;
        else if (eight) r = n == 2; // (block 1 is there for block 2)
        else r = bx != 3 && !(n == 3 || n == 11 || n == 7 || n == 13 || n == 15 || n == 5);
        if (!by && !t) r = false;
        int raw[40];
        int* e = raw + 12; // e[-8..16]
        if (t) for (int k = 0; k < size; ++k) e[1 + k] = (o - st)[k];
        if (t) for (int k = 0; k < size; ++k) e[1 + size + k] = r ? (o - st)[size + k] : (o - st)[size - 1];
        if (l) for (int k = 0; k < size; ++k) e[-1 - k] = o[static_cast<size_t>(k) * st - 1];
        if (c) e[0] = *(o - st - 1);
        const bool needs_all = mode >= 4 && mode <= 6;
        if ((mode == 0 && !t) || (mode == 1 && !l) || ((mode == 3 || mode == 7) && !t) || (needs_all && !(t && l && c)) || (mode == 8 && !l)) { error_ = "H.264: intra prediction from samples that are not there"; return; }
        if (eight) { // 8.3.2.2.1: the edge is filtered first
            int f[40];
            int* g = f + 12;
            if (t) {
                g[1] = c ? (e[0] + 2 * e[1] + e[2] + 2) >> 2 : (3 * e[1] + e[2] + 2) >> 2;
                for (int k = 2; k < 16; ++k) g[k] = (e[k - 1] + 2 * e[k] + e[k + 1] + 2) >> 2;
                g[16] = (e[15] + 3 * e[16] + 2) >> 2;
            }
            if (c) g[0] = t && l ? (e[1] + 2 * e[0] + e[-1] + 2) >> 2 : t ? (3 * e[0] + e[1] + 2) >> 2 : l ? (3 * e[0] + e[-1] + 2) >> 2 : e[0];
            if (l) {
                g[-1] = c ? (e[0] + 2 * e[-1] + e[-2] + 2) >> 2 : (3 * e[-1] + e[-2] + 2) >> 2;
                for (int k = 2; k < 8; ++k) g[-k] = (e[-k + 1] + 2 * e[-k] + e[-k - 1] + 2) >> 2;
                g[-8] = (e[-7] + 3 * e[-8] + 2) >> 2;
            }
            std::memcpy(raw, f, sizeof raw);
        }
        if (mode == 0) for (int y = 0; y < size; ++y) for (int x = 0; x < size; ++x) o[static_cast<size_t>(y) * st + static_cast<size_t>(x)] = static_cast<u8>(e[1 + x]);
        else if (mode == 1) for (int y = 0; y < size; ++y) std::memset(o + static_cast<size_t>(y) * st, e[-1 - y], static_cast<size_t>(size));
        else if (mode == 2) {
            int sum = 0;
            if (t) for (int k = 0; k < size; ++k) sum += e[1 + k];
            if (l) for (int k = 0; k < size; ++k) sum += e[-1 - k];
            const int log = eight ? 3 : 2;
            FillBlock(o, st, size, size, t && l ? (sum + size) >> (log + 1) : t || l ? (sum + size / 2) >> log : 128);
        } else Directional(mode, e, size, o, st);
        if (eight) { if (has_ >> (n * 4) & 1) Add8x8(coef8_[n], o, st); }
        else if (has_ >> n & 1) Add4x4(coef_[n], o, st);
    }
}

void Decoder::IntraChroma() {
    const auto usable = [&](const Mb* m) { return m && (!p_.constrained_intra_pred || (m->type & kIntra)); };
    const bool left = usable(left_), top = usable(top_), corner = usable(Neighbour(-1, -1));
    const int mode = m_->chroma_mode; // 0 DC, 1 horizontal, 2 vertical, 3 plane
    if ((mode == 1 && !left) || (mode == 2 && !top) || (mode == 3 && !(left && top && corner))) { error_ = "H.264: intra prediction from samples that are not there"; return; }
    for (int c = 0; c < 2; ++c) {
        u8* const d = Chroma(c);
        const size_t st = cs_;
        const auto l = [&](int y) { return static_cast<int>(y < 0 ? *(d - st - 1) : d[static_cast<size_t>(y) * st - 1]); };
        const u8* t = d - st;
        if (mode == 0) {
            for (int k = 0; k < 4; ++k) {
                const int bx = k & 1, by = k >> 1;
                int st4 = 0, sl4 = 0;
                if (top) for (int x = 0; x < 4; ++x) st4 += t[bx * 4 + x];
                if (left) for (int y = 0; y < 4; ++y) sl4 += l(by * 4 + y);
                int v;
                if (bx == by) v = top && left ? (st4 + sl4 + 4) >> 3 : left ? (sl4 + 2) >> 2 : top ? (st4 + 2) >> 2 : 128;
                else if (bx) v = top ? (st4 + 2) >> 2 : left ? (sl4 + 2) >> 2 : 128;
                else v = left ? (sl4 + 2) >> 2 : top ? (st4 + 2) >> 2 : 128;
                FillBlock(d + static_cast<size_t>(by * 4) * st + static_cast<size_t>(bx * 4), st, 4, 4, v);
            }
        } else if (mode == 1) for (int y = 0; y < 8; ++y) std::memset(d + static_cast<size_t>(y) * st, l(y), 8);
        else if (mode == 2) for (int y = 0; y < 8; ++y) std::memcpy(d + static_cast<size_t>(y) * st, t, 8);
        else {
            int h = 0, v = 0;
            for (int k = 1; k <= 4; ++k) { h += k * (t[3 + k] - t[3 - k]); v += k * (l(3 + k) - l(3 - k)); }
            const int b = (34 * h + 32) >> 6, e = (34 * v + 32) >> 6, a = 16 * (l(7) + t[7]);
            for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) d[static_cast<size_t>(y) * st + static_cast<size_t>(x)] = ClipU8((a + b * (x - 3) + e * (y - 3) + 16) >> 5);
        }
        for (int j = 0; j < 4; ++j) if (has_ >> (16 + c * 4 + j) & 1) Add4x4(coef_[16 + c * 4 + j], d + static_cast<size_t>(j >> 1) * 4 * st + static_cast<size_t>(j & 1) * 4, st);
    }
}

// ---- inter prediction (8.4.2) ----

struct View { const u8* p; size_t stride; int w, h; };
// The samples around (x, y): in place, or copied with the picture's edges repeated.
const u8* Window(const View& v, int x, int y, int w, int h, u8* tmp, size_t& stride) {
    if (x >= 0 && y >= 0 && x + w <= v.w && y + h <= v.h) { stride = v.stride; return v.p + static_cast<size_t>(y) * v.stride + static_cast<size_t>(x); }
    for (int j = 0; j < h; ++j) {
        const u8* row = v.p + static_cast<size_t>(Clip3(0, v.h - 1, y + j)) * v.stride;
        for (int i = 0; i < w; ++i) tmp[j * 32 + i] = row[Clip3(0, v.w - 1, x + i)];
    }
    stride = 32;
    return tmp;
}
inline int Tap(int a, int b, int c, int d, int e, int f) { return a - 5 * b + 20 * c + 20 * d - 5 * e + f; }

void HalfH(const u8* s, size_t ss, u8* d, int w, int h) { // d: 16 bytes a row
    if (pixels::kFast) { for (int y = 0; y < h; ++y, s += ss, d += 16) pixels::Parts(w, [&]<int n>(int x) { pixels::HalfRow<n>(s + x, 1, d + x); }); return; }
    for (int y = 0; y < h; ++y, s += ss, d += 16) for (int x = 0; x < w; ++x) d[x] = ClipU8((Tap(s[x - 2], s[x - 1], s[x], s[x + 1], s[x + 2], s[x + 3]) + 16) >> 5);
}
void HalfV(const u8* s, size_t ss, u8* d, int w, int h) {
    const ptrdiff_t t = static_cast<ptrdiff_t>(ss);
    if (pixels::kFast) { for (int y = 0; y < h; ++y, s += ss, d += 16) pixels::Parts(w, [&]<int n>(int x) { pixels::HalfRow<n>(s + x, t, d + x); }); return; }
    for (int y = 0; y < h; ++y, s += ss, d += 16) for (int x = 0; x < w; ++x) d[x] = ClipU8((Tap(s[x - 2 * t], s[x - t], s[x], s[x + t], s[x + 2 * t], s[x + 3 * t]) + 16) >> 5);
}
void HalfHV(const u8* s, size_t ss, u8* d, int w, int h) {
    i16 t[21][16];
    const u8* r = s - 2 * ss;
    if (pixels::kFast) {
        for (int y = 0; y < h + 5; ++y, r += ss) pixels::Parts(w, [&]<int n>(int x) { pixels::SixRow<n>(r + x, &t[y][x]); });
        for (int y = 0; y < h; ++y, d += 16) pixels::Parts(w, [&]<int n>(int x) { pixels::MiddleRow<n>(&t[y][x], d + x); });
        return;
    }
    for (int y = 0; y < h + 5; ++y, r += ss) for (int x = 0; x < w; ++x) t[y][x] = static_cast<i16>(Tap(r[x - 2], r[x - 1], r[x], r[x + 1], r[x + 2], r[x + 3]));
    for (int y = 0; y < h; ++y, d += 16) for (int x = 0; x < w; ++x) d[x] = ClipU8((Tap(t[y][x], t[y + 1][x], t[y + 2][x], t[y + 3][x], t[y + 4][x], t[y + 5][x]) + 512) >> 10);
}
void LumaBlock(const View& v, int x, int y, Mv mv, int w, int h, u8* d) { // 8.4.2.2.1
    const int fx = mv.x & 3, fy = mv.y & 3;
    x += mv.x >> 2;
    y += mv.y >> 2;
    u8 tmp[32 * 24];
    size_t ss;
    const u8* s;
    if (!fx && !fy) {
        s = Window(v, x, y, w, h, tmp, ss);
        for (int j = 0; j < h; ++j) std::memcpy(d + j * 16, s + static_cast<size_t>(j) * ss, static_cast<size_t>(w));
        return;
    }
    s = Window(v, x - 2, y - 2, w + 5, h + 5, tmp, ss) + 2 * ss + 2;
    u8 a[256], b[256];
    const auto average = [&](const u8* q, size_t qs, const u8* r) {
        if (pixels::kFast) { for (int j = 0; j < h; ++j) pixels::Parts(w, [&]<int n>(int i) { pixels::MeanRow<n>(q + static_cast<size_t>(j) * qs + i, r + j * 16 + i, d + j * 16 + i); }); return; }
        for (int j = 0; j < h; ++j) for (int i = 0; i < w; ++i) d[j * 16 + i] = static_cast<u8>((q[static_cast<size_t>(j) * qs + static_cast<size_t>(i)] + r[j * 16 + i] + 1) >> 1);
    };
    if (!fy) {
        if (fx == 2) return HalfH(s, ss, d, w, h);
        HalfH(s, ss, a, w, h);
        return average(s + (fx == 3), ss, a);
    }
    if (!fx) {
        if (fy == 2) return HalfV(s, ss, d, w, h);
        HalfV(s, ss, a, w, h);
        return average(fy == 3 ? s + ss : s, ss, a);
    }
    if (fx == 2 && fy == 2) return HalfHV(s, ss, d, w, h);
    if (fx == 2) { HalfHV(s, ss, a, w, h); HalfH(fy == 3 ? s + ss : s, ss, b, w, h); return average(b, 16, a); }
    if (fy == 2) { HalfHV(s, ss, a, w, h); HalfV(s + (fx == 3), ss, b, w, h); return average(b, 16, a); }
    HalfH(fy == 3 ? s + ss : s, ss, a, w, h);
    HalfV(s + (fx == 3), ss, b, w, h);
    average(b, 16, a);
}
void ChromaBlock(const View& v, int x, int y, Mv mv, int w, int h, u8* d) { // 8.4.2.2.2; d: 16 bytes a row
    const int fx = mv.x & 7, fy = mv.y & 7;
    u8 tmp[32 * 10];
    size_t ss;
    const u8* s = Window(v, x + (mv.x >> 3), y + (mv.y >> 3), w + 1, h + 1, tmp, ss);
    if (pixels::kFast) {
        for (int j = 0; j < h; ++j, s += ss) pixels::Parts(w, [&]<int n>(int i) { pixels::ChromaRow<n>(s + i, static_cast<ptrdiff_t>(ss), (8 - fx) * (8 - fy), fx * (8 - fy), (8 - fx) * fy, fx * fy, d + j * 16 + i); });
        return;
    }
    for (int j = 0; j < h; ++j, s += ss)
        for (int i = 0; i < w; ++i) d[j * 16 + i] = static_cast<u8>(((8 - fx) * (8 - fy) * s[i] + fx * (8 - fy) * s[i + 1] + (8 - fx) * fy * s[ss + static_cast<size_t>(i)] + fx * fy * s[ss + static_cast<size_t>(i) + 1] + 32) >> 6);
}

void Decoder::PredictBlock(int x, int y, int w, int h) { // in 4x4 blocks
    const Slice& s = *s_;
    const int at = At(x, y), ref[2] = {ref_[0][at], s.type == 1 ? ref_[1][at] : -1};
    u8 p[2][3][256];
    for (int l = 0; l < 2; ++l) {
        if (ref[l] < 0) continue;
        const H264Picture& r = *s.list[l][ref[l]];
        const Mv mv = mv_[l][at];
        LumaBlock({r.plane[0].data(), ls_, w_ * 16, h_ * 16}, mbx_ * 16 + x * 4, mby_ * 16 + y * 4, mv, w * 4, h * 4, p[l][0]);
        for (int c = 0; c < 2; ++c) ChromaBlock({r.plane[1 + c].data(), cs_, w_ * 8, h_ * 8}, mbx_ * 8 + x * 2, mby_ * 8 + y * 2, mv, w * 2, h * 2, p[l][1 + c]);
    }
    const bool both = ref[0] >= 0 && ref[1] >= 0;
    const int mode = s.type == 0 ? p_.weighted_pred : static_cast<int>(p_.weighted_bipred_idc);
    for (int c = 0; c < 3; ++c) {
        const int scale = c ? 2 : 4, pw = w * scale, ph = h * scale;
        const size_t st = c ? cs_ : ls_;
        u8* d = (c ? Chroma(c - 1) : Luma()) + static_cast<size_t>(y * scale) * st + static_cast<size_t>(x * scale);
        if (both) {
            const u8 *a = p[0][c], *b = p[1][c];
            if (!mode || (mode == 2 && s.implicit[ref[0]][ref[1]] == 32)) {
                if (pixels::kFast) for (int j = 0; j < ph; ++j, d += st, a += 16, b += 16) pixels::Parts(pw, [&]<int n>(int i) { pixels::MeanRow<n>(a + i, b + i, d + i); });
                else for (int j = 0; j < ph; ++j, d += st, a += 16, b += 16) for (int i = 0; i < pw; ++i) d[i] = static_cast<u8>((a[i] + b[i] + 1) >> 1);
                continue;
            }
            int w0, w1, o = 0, log = 5;
            if (mode == 2) { w1 = s.implicit[ref[0]][ref[1]]; w0 = 64 - w1; }
            else {
                const Slice::Weight &q = s.weight[0][ref[0]], &r = s.weight[1][ref[1]];
                w0 = q.w[c]; w1 = r.w[c]; o = (q.o[c] + r.o[c] + 1) >> 1;
                log = static_cast<int>(c ? s.chroma_log2 : s.luma_log2);
            }
            for (int j = 0; j < ph; ++j, d += st, a += 16, b += 16) for (int i = 0; i < pw; ++i) d[i] = ClipU8(((a[i] * w0 + b[i] * w1 + (1 << log)) >> (log + 1)) + o);
            continue;
        }
        const int l = ref[0] >= 0 ? 0 : 1;
        const u8* a = p[l][c];
        const Slice::Weight* q = mode == 1 ? &s.weight[l][ref[l]] : nullptr;
        if (!q || !(c ? q->chroma : q->luma)) { for (int j = 0; j < ph; ++j, d += st, a += 16) std::memcpy(d, a, static_cast<size_t>(pw)); continue; }
        const int log = static_cast<int>(c ? s.chroma_log2 : s.luma_log2), ww = q->w[c], o = q->o[c];
        for (int j = 0; j < ph; ++j, d += st, a += 16) for (int i = 0; i < pw; ++i) d[i] = ClipU8((log ? (a[i] * ww + (1 << (log - 1))) >> log : a[i] * ww) + o);
    }
}

void Decoder::InterPredict() {
    switch (mb_shape_) {
    case 0: return PredictBlock(0, 0, 4, 4);
    case 1: PredictBlock(0, 0, 4, 2); return PredictBlock(0, 2, 4, 2);
    case 2: PredictBlock(0, 0, 2, 4); return PredictBlock(2, 0, 2, 4);
    default:
        for (int k = 0; k < 4; ++k) {
            const int x = (k & 1) * 2, y = k & 2, w = sub_[k] & 2 ? 1 : 2, h = sub_[k] & 1 ? 1 : 2;
            for (int j = 0; j < 2; j += h) for (int i = 0; i < 2; i += w) PredictBlock(x + i, y + j, w, h);
        }
    }
}

// ---- the deblocking filter (8.7) ----

// One line of samples across an edge; q0 at p[0], p0 at p[-s].
inline void FilterLuma(u8* p, ptrdiff_t s, int bs, int alpha, int beta, int tc0) {
    const int p0 = p[-s], p1 = p[-2 * s], q0 = p[0], q1 = p[s];
    if (std::abs(p0 - q0) >= alpha || std::abs(p1 - p0) >= beta || std::abs(q1 - q0) >= beta) return;
    const int p2 = p[-3 * s], q2 = p[2 * s];
    const bool ap = std::abs(p2 - p0) < beta, aq = std::abs(q2 - q0) < beta;
    if (bs < 4) {
        const int tc = tc0 + ap + aq, delta = Clip3(-tc, tc, (((q0 - p0) * 4) + (p1 - q1) + 4) >> 3);
        p[-s] = ClipU8(p0 + delta);
        p[0] = ClipU8(q0 - delta);
        if (ap) p[-2 * s] = static_cast<u8>(p1 + Clip3(-tc0, tc0, (p2 + ((p0 + q0 + 1) >> 1) - 2 * p1) >> 1));
        if (aq) p[s] = static_cast<u8>(q1 + Clip3(-tc0, tc0, (q2 + ((p0 + q0 + 1) >> 1) - 2 * q1) >> 1));
        return;
    }
    const bool strong = std::abs(p0 - q0) < (alpha >> 2) + 2;
    if (ap && strong) {
        const int p3 = p[-4 * s];
        p[-s] = static_cast<u8>((p2 + 2 * p1 + 2 * p0 + 2 * q0 + q1 + 4) >> 3);
        p[-2 * s] = static_cast<u8>((p2 + p1 + p0 + q0 + 2) >> 2);
        p[-3 * s] = static_cast<u8>((2 * p3 + 3 * p2 + p1 + p0 + q0 + 4) >> 3);
    } else p[-s] = static_cast<u8>((2 * p1 + p0 + q1 + 2) >> 2);
    if (aq && strong) {
        const int q3 = p[3 * s];
        p[0] = static_cast<u8>((p1 + 2 * p0 + 2 * q0 + 2 * q1 + q2 + 4) >> 3);
        p[s] = static_cast<u8>((p0 + q0 + q1 + q2 + 2) >> 2);
        p[2 * s] = static_cast<u8>((2 * q3 + 3 * q2 + q1 + q0 + p0 + 4) >> 3);
    } else p[0] = static_cast<u8>((2 * q1 + q0 + p1 + 2) >> 2);
}
inline void FilterChroma(u8* p, ptrdiff_t s, int bs, int alpha, int beta, int tc0) {
    const int p0 = p[-s], p1 = p[-2 * s], q0 = p[0], q1 = p[s];
    if (std::abs(p0 - q0) >= alpha || std::abs(p1 - p0) >= beta || std::abs(q1 - q0) >= beta) return;
    if (bs < 4) {
        const int tc = tc0 + 1, delta = Clip3(-tc, tc, (((q0 - p0) * 4) + (p1 - q1) + 4) >> 3);
        p[-s] = ClipU8(p0 + delta);
        p[0] = ClipU8(q0 - delta);
    } else {
        p[-s] = static_cast<u8>((2 * p1 + p0 + q1 + 2) >> 2);
        p[0] = static_cast<u8>((2 * q1 + q0 + p1 + 2) >> 2);
    }
}

void Decoder::Deblock() {
    const size_t stride4 = static_cast<size_t>(w_) * 4, stride8 = static_cast<size_t>(w_) * 2;
    for (mby_ = 0; mby_ < h_; ++mby_)
        for (mbx_ = 0; mbx_ < w_; ++mbx_) {
            const Mb& q = mbs_[static_cast<size_t>(mby_ * w_ + mbx_)];
            if (q.slice == 0xFFFF) continue;
            const Slice& s = slices_[q.slice];
            if (s.deblock == 1) continue;
            for (int dir = 0; dir < 2; ++dir) { // vertical edges, then horizontal ones
                const Mb* other = nullptr;
                if (dir ? mby_ > 0 : mbx_ > 0) {
                    other = &q - (dir ? w_ : 1);
                    if (other->slice == 0xFFFF || (s.deblock == 2 && other->slice != q.slice)) other = nullptr;
                }
                for (int edge = 0; edge < 4; ++edge) {
                    const Mb* p = edge ? &q : other;
                    if (!p) continue;
                    const bool luma = !(edge & 1) || !q.t8;
                    if (!luma) continue; // (chroma has edges 0 and 2)
                    int bs[4];
                    if ((p->type | q.type) & kIntra) bs[0] = bs[1] = bs[2] = bs[3] = edge ? 3 : 4;
                    else {
                        for (int k = 0; k < 4; ++k) {
                            const int qx = dir ? k : edge, qy = dir ? edge : k;
                            const int px = dir ? k : (edge + 3) & 3, py = dir ? (edge + 3) & 3 : k;
                            const auto coded = [](const Mb& m, int x, int y) {
                                if (!m.t8) return m.nnz[y * 4 + x] != 0;
                                const int f = (y & 2) * 4 + (x & 2);
                                return (m.nnz[f] | m.nnz[f + 1] | m.nnz[f + 4] | m.nnz[f + 5]) != 0;
                            };
                            if (coded(q, qx, qy) || coded(*p, px, py)) { bs[k] = 2; continue; }
                            const size_t qa = (static_cast<size_t>(mby_) * 4 + static_cast<size_t>(qy)) * stride4 + static_cast<size_t>(mbx_) * 4 + static_cast<size_t>(qx);
                            const size_t pa = qa - (dir ? stride4 : 1);
                            const auto eighth = [&](size_t a) { return a / stride4 / 2 * stride8 + a % stride4 / 2; };
                            const size_t q8 = eighth(qa), p8 = eighth(pa);
                            const H264Picture *q0 = pic_.ref_picture[0][q8], *q1 = pic_.ref_picture[1][q8], *p0 = pic_.ref_picture[0][p8], *p1 = pic_.ref_picture[1][p8];
                            const auto far = [](Mv a, Mv b) { return std::abs(a.x - b.x) >= 4 || std::abs(a.y - b.y) >= 4; };
                            const Mv &qm0 = pic_.mv[0][qa], &qm1 = pic_.mv[1][qa], &pm0 = pic_.mv[0][pa], &pm1 = pic_.mv[1][pa];
                            const auto apart = [&](Mv a, Mv b, const H264Picture* r) { return r && far(a, b); };
                            if (!((q0 == p0 && q1 == p1) || (q0 == p1 && q1 == p0))) bs[k] = 1;
                            else if (q0 != q1) bs[k] = q0 == p0 ? apart(qm0, pm0, q0) || apart(qm1, pm1, q1) : apart(qm0, pm1, q0) || apart(qm1, pm0, q1);
                            else bs[k] = (far(qm0, pm0) || far(qm1, pm1)) && (far(qm0, pm1) || far(qm1, pm0));
                        }
                        if (!(bs[0] | bs[1] | bs[2] | bs[3])) continue;
                    }
                    const auto run = [&](int plane, int qpp, int qpq) {
                        const int qp = (qpp + qpq + 1) >> 1, a = Clip3(0, 51, qp + s.alpha), b = Clip3(0, 51, qp + s.beta);
                        const int alpha = kAlpha[a], beta = kBeta[b];
                        if (!alpha || !beta) return;
                        const ptrdiff_t st = static_cast<ptrdiff_t>(plane ? cs_ : ls_), across = dir ? st : 1, along = dir ? 1 : st;
                        u8* d = (plane ? Chroma(plane - 1) : Luma()) + (plane ? edge * 2 : edge * 4) * across;
                        const int lines = plane ? 2 : 4;
                        for (int k = 0; k < 4; ++k) {
                            if (!bs[k]) { d += lines * along; continue; }
                            const int tc0 = bs[k] < 4 ? kTc0[a][bs[k] - 1] : 0;
                            for (int j = 0; j < lines; ++j, d += along) plane ? FilterChroma(d, across, bs[k], alpha, beta, tc0) : FilterLuma(d, across, bs[k], alpha, beta, tc0);
                        }
                    };
                    run(0, p->qp, q.qp);
                    if (edge & 1) continue;
                    for (int c = 0; c < 2; ++c) run(1 + c, kChromaQp[Clip3(0, 51, p->qp + p_.chroma_qp_offset[c])], kChromaQp[Clip3(0, 51, q.qp + p_.chroma_qp_offset[c])]);
                }
            }
        }
}

} // namespace

} // namespace nexus::video
