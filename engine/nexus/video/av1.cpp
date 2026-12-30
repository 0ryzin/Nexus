// SPDX-License-Identifier: GPL-3.0-or-later
// See av1.h. The names of syntax elements and the steps are those of the AV1 specification; how they are kept is NEXUS's own: a block's
// facts are written once and every 4x4 place points to them; the motion field keeps the vector it was projected from and works
// out the others where they are asked for; the filters after the reconstruction run beside the next picture.
#include "video/av1.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <climits>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <thread>

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#define NEXUS_AV1_SSE2 1
#endif

#include "common/host_cpu.h"
#include "video/av1_dsp.h"

namespace nexus::video {
inline namespace av1_parts {
using namespace av1;
namespace {
#include "video/av1_tables.inc"
} // namespace

enum { KEY_FRAME, INTER_FRAME, INTRA_ONLY_FRAME, SWITCH_FRAME };
enum { NONE = -1, INTRA_FRAME = 0, LAST_FRAME, LAST2_FRAME, LAST3_FRAME, GOLDEN_FRAME, BWDREF_FRAME, ALTREF2_FRAME, ALTREF_FRAME };
enum { BLOCK_4X4, BLOCK_4X8, BLOCK_8X4, BLOCK_8X8, BLOCK_8X16, BLOCK_16X8, BLOCK_16X16, BLOCK_16X32, BLOCK_32X16, BLOCK_32X32, BLOCK_32X64, BLOCK_64X32, BLOCK_64X64, BLOCK_64X128, BLOCK_128X64, BLOCK_128X128 };
enum { DC_PRED, V_PRED, H_PRED, D45_PRED, D135_PRED, D113_PRED, D157_PRED, D203_PRED, D67_PRED, SMOOTH_PRED, SMOOTH_V_PRED, SMOOTH_H_PRED, PAETH_PRED, UV_CFL_PRED,
       NEARESTMV, NEARMV, GLOBALMV, NEWMV, NEAREST_NEARESTMV, NEAR_NEARMV, NEAREST_NEWMV, NEW_NEARESTMV, NEAR_NEWMV, NEW_NEARMV, GLOBAL_GLOBALMV, NEW_NEWMV };
enum { TX_4X4, TX_8X8, TX_16X16, TX_32X32, TX_64X64, TX_4X8, TX_8X4, TX_8X16, TX_16X8, TX_16X32, TX_32X16, TX_32X64, TX_64X32, TX_4X16, TX_16X4, TX_8X32, TX_32X8, TX_16X64, TX_64X16 };
enum { DCT_DCT, ADST_DCT, DCT_ADST, ADST_ADST, FLIPADST_DCT, DCT_FLIPADST, FLIPADST_FLIPADST, ADST_FLIPADST, FLIPADST_ADST, IDTX, V_DCT, H_DCT, V_ADST, H_ADST, V_FLIPADST, H_FLIPADST };
enum { IDENTITY, TRANSLATION, ROTZOOM, AFFINE };
enum { SIMPLE, OBMC, LOCALWARP };
enum { COMPOUND_WEDGE, COMPOUND_DIFFWTD, COMPOUND_AVERAGE, COMPOUND_INTRA, COMPOUND_DISTANCE };
enum { SEG_ALT_Q = 0, SEG_ALT_LF = 1, SEG_REF_FRAME = 5, SEG_SKIP = 6, SEG_GLOBALMV = 7 };
enum { PARTITION_NONE, PARTITION_HORZ, PARTITION_VERT, PARTITION_SPLIT, PARTITION_HORZ_A, PARTITION_HORZ_B, PARTITION_VERT_A, PARTITION_VERT_B, PARTITION_HORZ_4, PARTITION_VERT_4 };
constexpr u8 kSmooth4[4] = {255, 149, 85, 64}, kSmooth8[8] = {255, 197, 146, 105, 73, 50, 37, 32};
constexpr const u8* kSmooth[7] = {nullptr, nullptr, kSmooth4, kSmooth8, Sm_Weights_Tx_16x16, Sm_Weights_Tx_32x32, Sm_Weights_Tx_64x64};
// the transform for columns and for rows of each type: 0 DCT, 1 ADST, 2 flipped, 3 identity
constexpr u8 kColumnKind[16] = {0, 1, 0, 1, 2, 0, 2, 1, 2, 3, 0, 3, 1, 3, 2, 3}, kRowKind[16] = {0, 0, 1, 1, 0, 2, 2, 2, 1, 3, 3, 0, 3, 1, 3, 2};

struct Damaged : std::runtime_error { using std::runtime_error::runtime_error; };
[[noreturn]] void Bad(const char* why) { throw Damaged(why); }
int Clip3(int lo, int hi, int v) { return v < lo ? lo : v > hi ? hi : v; }
int FloorLog2(u32 v) { return 31 - std::countl_zero(v); }
int CeilLog2(int v) { return v < 2 ? 0 : FloorLog2(static_cast<u32>(v - 1)) + 1; }
i64 Round2S(i64 v, int n) { return !n ? v : v >= 0 ? (v + (i64{1} << (n - 1))) >> n : -((-v + (i64{1} << (n - 1))) >> n); }

struct Mv { i16 y = 0, x = 0; bool operator==(const Mv&) const = default; };

// ---- the header's bits ----
struct Bits {
    const u8* p; size_t n, at = 0; // in bits
    u32 F(int c) { u32 v = 0; while (c--) { v = v << 1 | (at / 8 < n ? p[at / 8] >> (7 - at % 8) & 1 : 0); ++at; } return v; }
    bool B() { return F(1); }
    int Su(int c) { const int v = static_cast<int>(F(c)), s = 1 << (c - 1); return v & s ? v - 2 * s : v; }
    u32 Ns(u32 k) { const int w = FloorLog2(k) + 1; const u32 m = (1u << w) - k, v = F(w - 1); return v < m ? v : (v << 1) - m + F(1); }
    u32 Uvlc() { int z = 0; while (z < 32 && !B()) { ++z; if (at / 8 >= n) return 0; } return z >= 32 ? ~0u : F(z) + (1u << z) - 1; }
    void Align() { at = (at + 7) & ~size_t{7}; }
    bool Past() const { return at > n * 8; }
};

// ---- the chances of the symbols: every table, its shape, its start ----
#define AV1_CDFS(X, C) \
    X(y_mode, Default_Y_Mode_Cdf) X(intra_y, Default_Intra_Frame_Y_Mode_Cdf) X(uv_no_cfl, Default_Uv_Mode_Cfl_Not_Allowed_Cdf) X(uv_cfl, Default_Uv_Mode_Cfl_Allowed_Cdf) \
    X(angle, Default_Angle_Delta_Cdf) X(part8, Default_Partition_W8_Cdf) X(part16, Default_Partition_W16_Cdf) X(part32, Default_Partition_W32_Cdf) \
    X(part64, Default_Partition_W64_Cdf) X(part128, Default_Partition_W128_Cdf) X(seg_id, Default_Segment_Id_Cdf) X(seg_pred, Default_Segment_Id_Predicted_Cdf) \
    X(tx8, Default_Tx_8x8_Cdf) X(tx16, Default_Tx_16x16_Cdf) X(tx32, Default_Tx_32x32_Cdf) X(tx64, Default_Tx_64x64_Cdf) X(txfm_split, Default_Txfm_Split_Cdf) \
    X(filter_intra, Default_Filter_Intra_Cdf) X(interp, Default_Interp_Filter_Cdf) X(motion_mode, Default_Motion_Mode_Cdf) X(new_mv, Default_New_Mv_Cdf) \
    X(zero_mv, Default_Zero_Mv_Cdf) X(ref_mv, Default_Ref_Mv_Cdf) X(comp_mode_kind, Default_Compound_Mode_Cdf) X(drl, Default_Drl_Mode_Cdf) X(is_inter, Default_Is_Inter_Cdf) \
    X(comp_mode, Default_Comp_Mode_Cdf) X(skip_mode, Default_Skip_Mode_Cdf) X(skip, Default_Skip_Cdf) X(comp_ref, Default_Comp_Ref_Cdf) X(comp_bwd, Default_Comp_Bwd_Ref_Cdf) \
    X(single_ref, Default_Single_Ref_Cdf) X(pal_y, Default_Palette_Y_Mode_Cdf) X(pal_uv, Default_Palette_Uv_Mode_Cdf) X(pal_y_size, Default_Palette_Y_Size_Cdf) \
    X(pal_uv_size, Default_Palette_Uv_Size_Cdf) X(pal2y, Default_Palette_Size_2_Y_Color_Cdf) X(pal3y, Default_Palette_Size_3_Y_Color_Cdf) X(pal4y, Default_Palette_Size_4_Y_Color_Cdf) \
    X(pal5y, Default_Palette_Size_5_Y_Color_Cdf) X(pal6y, Default_Palette_Size_6_Y_Color_Cdf) X(pal7y, Default_Palette_Size_7_Y_Color_Cdf) X(pal8y, Default_Palette_Size_8_Y_Color_Cdf) \
    X(pal2uv, Default_Palette_Size_2_Uv_Color_Cdf) X(pal3uv, Default_Palette_Size_3_Uv_Color_Cdf) X(pal4uv, Default_Palette_Size_4_Uv_Color_Cdf) X(pal5uv, Default_Palette_Size_5_Uv_Color_Cdf) \
    X(pal6uv, Default_Palette_Size_6_Uv_Color_Cdf) X(pal7uv, Default_Palette_Size_7_Uv_Color_Cdf) X(pal8uv, Default_Palette_Size_8_Uv_Color_Cdf) \
    X(intra_tx1, Default_Intra_Tx_Type_Set1_Cdf) X(intra_tx2, Default_Intra_Tx_Type_Set2_Cdf) X(inter_tx1, Default_Inter_Tx_Type_Set1_Cdf) X(inter_tx3, Default_Inter_Tx_Type_Set3_Cdf) \
    X(obmc, Default_Use_Obmc_Cdf) X(inter_intra, Default_Inter_Intra_Cdf) X(comp_ref_type, Default_Comp_Ref_Type_Cdf) X(uni_comp, Default_Uni_Comp_Ref_Cdf) \
    X(wedge_ii, Default_Wedge_Inter_Intra_Cdf) X(comp_group, Default_Comp_Group_Idx_Cdf) X(compound_idx, Default_Compound_Idx_Cdf) X(compound_type, Default_Compound_Type_Cdf) \
    X(ii_mode, Default_Inter_Intra_Mode_Cdf) X(wedge_index, Default_Wedge_Index_Cdf) X(cfl_alpha, Default_Cfl_Alpha_Cdf) \
    C(txb_skip, Default_Txb_Skip_Cdf) C(eob16, Default_Eob_Pt_16_Cdf) C(eob32, Default_Eob_Pt_32_Cdf) C(eob64, Default_Eob_Pt_64_Cdf) C(eob128, Default_Eob_Pt_128_Cdf) \
    C(eob256, Default_Eob_Pt_256_Cdf) C(eob512, Default_Eob_Pt_512_Cdf) C(eob1024, Default_Eob_Pt_1024_Cdf) C(eob_extra, Default_Eob_Extra_Cdf) C(dc_sign, Default_Dc_Sign_Cdf) \
    C(base_eob, Default_Coeff_Base_Eob_Cdf) C(base, Default_Coeff_Base_Cdf) C(br, Default_Coeff_Br_Cdf)
// those of one row
#define AV1_CDFS1(X) \
    X(filter_mode, Default_Filter_Intra_Mode_Cdf) X(intrabc, Default_Intrabc_Cdf) X(delta_q, Default_Delta_Q_Cdf) X(delta_lf, Default_Delta_Lf_Cdf) X(inter_tx2, Default_Inter_Tx_Type_Set2_Cdf) \
    X(cfl_sign, Default_Cfl_Sign_Cdf) X(wiener, Default_Use_Wiener_Cdf) X(sgrproj, Default_Use_Sgrproj_Cdf) X(restoration, Default_Restoration_Type_Cdf)
template <class T> void Zero(T* a, size_t n) { // the counts, which come last in each row
    if constexpr (std::is_array_v<T>) for (size_t i = 0; i < n; ++i) Zero(a[i], std::extent_v<T>);
    else a[n - 1] = 0;
}
struct Cdfs {
    template <class T> struct Plain { using type = std::remove_const_t<T>; };
    template <class T, size_t n> struct Plain<T[n]> { using type = typename Plain<T>::type[n]; };
    template <class T, size_t n> struct Plain<const T[n]> { using type = typename Plain<T>::type[n]; };
#define X(name, from) typename Plain<std::remove_const_t<decltype(from)>>::type name;
#define C(name, from) typename Plain<std::remove_reference_t<decltype(from[0])>>::type name;
    AV1_CDFS(X, C)
    AV1_CDFS1(X)
#undef X
#undef C
    u16 delta_lf_multi[4][5];
    struct MvCdfs { u16 joint[5], cls[2][12], class0_fr[2][2][5], fr[2][5], sign[2][3], class0_bit[2][3], class0_hp[2][3], hp[2][3], bits[2][10][3]; } mv[2];

    void InitModes() {
#define X(name, from) std::memcpy(&name, &from, sizeof name);
#define C(name, from)
        AV1_CDFS(X, C)
        AV1_CDFS1(X)
#undef X
#undef C
        for (auto& d : delta_lf_multi) std::memcpy(d, Default_Delta_Lf_Cdf, sizeof d);
        for (MvCdfs& m : mv) {
            std::memcpy(m.joint, Default_Mv_Joint_Cdf, sizeof m.joint);
            std::memcpy(m.cls, Default_Mv_Class_Cdf, sizeof m.cls);
            std::memcpy(m.class0_fr, Default_Mv_Class0_Fr_Cdf, sizeof m.class0_fr);
            std::memcpy(m.fr, Default_Mv_Fr_Cdf, sizeof m.fr);
            for (int c = 0; c < 2; ++c) {
                std::memcpy(m.sign[c], Default_Mv_Sign_Cdf, 6);
                std::memcpy(m.class0_bit[c], Default_Mv_Class0_Bit_Cdf, 6);
                std::memcpy(m.class0_hp[c], Default_Mv_Class0_Hp_Cdf, 6);
                std::memcpy(m.hp[c], Default_Mv_Hp_Cdf, 6);
                std::memcpy(m.bits[c], Default_Mv_Bit_Cdf, sizeof m.bits[c]);
            }
        }
    }
    void InitCoefficients(int q) {
        const int i = q <= 20 ? 0 : q <= 60 ? 1 : q <= 120 ? 2 : 3;
#define X(name, from)
#define C(name, from) std::memcpy(&name, &from[i], sizeof name);
        AV1_CDFS(X, C)
#undef X
#undef C
    }
    void ClearCounts() {
#define X(name, from) Zero(name, std::extent_v<decltype(name)>);
        AV1_CDFS(X, X)
        AV1_CDFS1(X)
#undef X
        Zero(delta_lf_multi, 4);
        for (MvCdfs& m : mv) {
            Zero(m.joint, 5); Zero(m.cls, 2); Zero(m.class0_fr, 2); Zero(m.fr, 2); Zero(m.sign, 2); Zero(m.class0_bit, 2); Zero(m.class0_hp, 2); Zero(m.hp, 2); Zero(m.bits, 2);
        }
    }
};

// ---- the arithmetic decoder (section 8.2) ----
// `window`: the specification's SymbolValue in its top 16 bits, what comes after it below, turned over as it is used.
struct Symbols {
    const u8* p = nullptr; const u8* end = nullptr;
    u64 window = 0;
    u32 range = 1 << 15;
    int have = 0; // bits below the top 16
    bool adapt = true;

    void Start(const u8* d, size_t n, bool a) {
        p = d; end = d + n; adapt = a; range = 1 << 15; window = 0;
        have = -15; // (the first bit of the value is 0, then 15 bits of the stream)
        Fill();
    }
    [[gnu::always_inline]] void Fill() {
        if (end - p >= 8) { // as many whole bytes as fit, at once (what is below them is there twice, the same both times)
            u64 v;
            std::memcpy(&v, p, 8);
            if constexpr (std::endian::native == std::endian::little) v = __builtin_bswap64(v);
            const int n = (48 - have) >> 3; // bytes
            window |= (~v >> (64 - 8 * n)) << (48 - have - 8 * n);
            p += n;
            have += 8 * n;
            return;
        }
        *this = Slowly(*this); // (by value: the state's address is never taken, so it can stay in registers)
    }
    [[gnu::noinline]] static Symbols Slowly(Symbols s) { while (s.have <= 40) { const u8 b = s.p < s.end ? *s.p++ : 0; s.window |= u64{static_cast<u8>(~b)} << (40 - s.have); s.have += 8; } return s; }
    [[gnu::always_inline]] void Turn(u32 r) {
        const int k = std::countl_zero(r) - 16;
        range = r << k;
        window <<= k;
        have -= k;
    }
    int Get(u16* cdf, int n) {
        if (have < 16) Fill();
        const u32 value = static_cast<u32>(window >> 48), r = range >> 8;
        u32 prev, cur = range;
        int s = -1;
        do {
            ++s;
            prev = cur;
            cur = ((r * ((32768u - cdf[s]) >> 6)) >> 1) + 4u * static_cast<u32>(n - 1 - s);
        } while (value < cur);
        window -= u64{cur} << 48;
        Turn(prev - cur);
        if (adapt) {
            const int count = cdf[n], rate = 3 + (count > 15) + (count > 31) + (n > 3 ? 2 : n > 1 ? 1 : 0);
            for (int i = 0; i < s; ++i) cdf[i] = static_cast<u16>(cdf[i] - (cdf[i] >> rate));
            for (int i = s; i < n - 1; ++i) cdf[i] = static_cast<u16>(cdf[i] + ((32768 - cdf[i]) >> rate));
            cdf[n] = static_cast<u16>(count + 1 - (count >> 5));
        }
        return s;
    }
    // The same for four values, as nearly all of a coefficient's are, with the four steps side by side.
    [[gnu::always_inline]] int Get4(u16* cdf) {
#ifdef NEXUS_AV1_SSE2
        if (have < 16) Fill();
        const __m128i c = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(cdf)), inverse = _mm_sub_epi16(_mm_set1_epi16(-32768), c);
        // ((r * (inverse >> 6)) >> 1) + 4 * (3 - i), r being the range's high byte: as the upper half of a product of 16 bits
        const __m128i cut = _mm_add_epi16(_mm_mulhi_epu16(_mm_slli_epi16(_mm_srli_epi16(inverse, 6), 7), _mm_set1_epi16(static_cast<i16>(range & 0xFF00))), _mm_set_epi16(0, 0, 0, 0, 0, 4, 8, 12));
        const __m128i value = _mm_set1_epi16(static_cast<i16>(window >> 48));
        __m128i past = _mm_cmpeq_epi16(_mm_subs_epu16(cut, value), _mm_setzero_si128()); // where value >= cut
#if defined(__clang__) || defined(__GNUC__)
        __asm__("" : "+x"(past)); // (else the compiler makes three more steps out of the next one)
#endif
        const u32 bits = static_cast<u32>(std::countr_zero(static_cast<u32>(_mm_movemask_epi8(past)) | 0x100u)) * 8; // sixteen for each step
        const int s = static_cast<int>(bits >> 4);
        const u64 all = static_cast<u64>(_mm_cvtsi128_si64(cut));
        const u32 low = static_cast<u32>(all >> bits) & 0xFFFF, high = static_cast<u32>((all << 16 | range) >> bits) & 0xFFFF;
        window -= u64{low} << 48;
        Turn(high - low);
        if (adapt) {
            const u32 count = cdf[4]; // up to 32
            const __m128i rate = _mm_cvtsi32_si128(static_cast<int>(5 + (count >> 4)));
            const __m128i down = _mm_andnot_si128(past, _mm_srl_epi16(c, rate)), up = _mm_and_si128(past, _mm_srl_epi16(inverse, rate));
            _mm_storel_epi64(reinterpret_cast<__m128i*>(cdf), _mm_add_epi16(_mm_sub_epi16(c, down), up));
            cdf[4] = static_cast<u16>(count + 1 - (count >> 5));
        }
        return s;
#else
        return Get(cdf, 4);
#endif
    }
    // Of two values.
    [[gnu::always_inline]] int Get2(u16* cdf) {
        if (have < 16) Fill();
        const u32 value = static_cast<u32>(window >> 48), c = cdf[0], cur = (((range >> 8) * ((32768u - c) >> 6)) >> 1) + 4;
        const u32 one = value < cur, zero = one - 1; // (zero: all bits when it is not one)
        window -= u64{cur & zero} << 48;
        Turn(cur + ((range - 2 * cur) & zero));
        if (adapt) {
            const u32 count = cdf[2], rate = 4 + (count >> 4);
            cdf[0] = static_cast<u16>(one ? c - (c >> rate) : c + ((32768 - c) >> rate));
            cdf[2] = static_cast<u16>(count + 1 - (count >> 5));
        }
        return static_cast<int>(one);
    }
    // Of n values, n up to 8 or up to 16 and known: as Get4, what lies behind the last one is left alone.
#ifdef NEXUS_AV1_SSE2
    template <int n> [[gnu::always_inline]] int GetMany(u16* cdf) {
        constexpr int kParts = n > 8 ? 2 : 1;
        struct alignas(16) Lanes { u16 v[16]; };
        static constexpr auto kAdd = [] { Lanes t{}; for (int i = 0; i < n - 1; ++i) t.v[i] = static_cast<u16>(4 * (n - 1 - i)); return t; }();
        static constexpr auto kOnes = [] { Lanes t{}; for (int i = 0; i < n - 1; ++i) t.v[i] = 0xFFFF; return t; }();
        if (have < 16) Fill();
        const __m128i r = _mm_set1_epi16(static_cast<i16>(range & 0xFF00)), value = _mm_set1_epi16(static_cast<i16>(window >> 48));
        __m128i c[kParts], inverse[kParts], past[kParts];
        alignas(16) u16 at[8 + 16];
        at[7] = static_cast<u16>(range);
        u32 ends = 0;
        for (int k = 0; k < kParts; ++k) {
            const __m128i ones = _mm_load_si128(reinterpret_cast<const __m128i*>(kOnes.v + 8 * k));
            c[k] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(cdf + 8 * k));
            inverse[k] = _mm_sub_epi16(_mm_set1_epi16(-32768), c[k]);
            const __m128i cut = _mm_and_si128(_mm_add_epi16(_mm_mulhi_epu16(_mm_slli_epi16(_mm_srli_epi16(inverse[k], 6), 7), r), _mm_load_si128(reinterpret_cast<const __m128i*>(kAdd.v + 8 * k))), ones);
            past[k] = _mm_cmpeq_epi16(_mm_subs_epu16(cut, value), _mm_setzero_si128());
            _mm_store_si128(reinterpret_cast<__m128i*>(at + 8 + 8 * k), cut);
            ends |= static_cast<u32>(_mm_movemask_epi8(past[k])) << (16 * k);
        }
        const int s = std::countr_zero(ends) >> 1;
        const u32 low = at[8 + s];
        window -= u64{low} << 48;
        Turn(at[7 + s] - low);
        if (adapt) {
            const u32 count = cdf[n];
            const __m128i rate = _mm_cvtsi32_si128(static_cast<int>((n > 3 ? 5 : 4) + (count >> 4)));
            for (int k = 0; k < kParts; ++k) {
                const __m128i ones = _mm_load_si128(reinterpret_cast<const __m128i*>(kOnes.v + 8 * k));
                const __m128i down = _mm_andnot_si128(past[k], _mm_srl_epi16(c[k], rate)), up = _mm_and_si128(past[k], _mm_srl_epi16(inverse[k], rate));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(cdf + 8 * k), _mm_add_epi16(c[k], _mm_and_si128(_mm_sub_epi16(up, down), ones)));
            }
            cdf[n] = static_cast<u16>(count + 1 - (count >> 5));
        }
        return s;
    }
#endif
    template <size_t k> [[gnu::always_inline]] int S(u16 (&cdf)[k]) {
        if constexpr (k == 5) return Get4(cdf);
        else if constexpr (k == 3) return Get2(cdf);
#ifdef NEXUS_AV1_SSE2
        else if constexpr (k > 5 && k <= 17) return GetMany<static_cast<int>(k) - 1>(cdf);
#endif
        else return Get(cdf, static_cast<int>(k) - 1);
    }
    int Bool() { return static_cast<int>(Even()); }
    // As likely one as the other, without a branch that nobody could foretell.
    [[gnu::always_inline]] u32 Even() {
        if (have < 16) Fill();
        const u32 value = static_cast<u32>(window >> 48), cur = ((range >> 8) << 7) + 4;
        const u32 one = value < cur, zero = one - 1; // (zero: all bits when it is not one)
        window -= u64{cur & zero} << 48;
        Turn(cur + ((range - 2 * cur) & zero));
        return one;
    }
    int L(int n) { int v = 0; while (n--) v = v << 1 | Bool(); return v; }
    int Ns(int n) { const int w = FloorLog2(static_cast<u32>(n)) + 1, m = (1 << w) - n, v = L(w - 1); return v < m ? v : (v << 1) - m + L(1); }
};

// ---- what the headers say ----
struct Sequence {
    int profile = 0, bit_depth = 8, w_bits = 0, h_bits = 0, max_w = 0, max_h = 0, id_delta_bits = 0, id_bits = 0, order_bits = 0, force_screen = 2, force_integer = 2, matrix = 2, primaries = 2, transfer = 2;
    bool reduced = false, ids = false, sb128 = false, filter_intra = false, intra_edge = false, interintra = false, masked = false, warped = false, dual_filter = false, order_hint = false, jnt = false,
         ref_mvs = false, superres = false, cdef = false, restoration = false, mono = false, full_range = false, separate_uv = false, grain = false;
    int sx = 1, sy = 1;
    bool decoder_model = false, equal_interval = false;
    int removal_bits = 0, present_bits = 0, delay_bits = 0, points = 1;
    int idc[32] = {};
    bool model_op[32] = {};
};
struct Grain {
    bool apply = false, from_luma = false, overlap = false, restrict_range = false;
    int seed = 0, ny = 0, ncb = 0, ncr = 0, scaling = 8, lag = 0, ar_shift = 6, scale_shift = 0, cb_mult = 0, cb_luma = 0, cb_off = 0, cr_mult = 0, cr_luma = 0, cr_off = 0;
    u8 y[14][2] = {}, cb[10][2] = {}, cr[10][2] = {};
    i16 ay[24] = {}, acb[25] = {}, acr[25] = {};
};
struct Segments { bool on[8][8] = {}; i16 data[8][8] = {}; };
struct LoopDeltas { i8 ref[8] = {1, 0, 0, 0, -1, 0, -1, -1}, mode[2] = {}; };
struct Header {
    bool show_existing = false, show = true, showable = false, intra = true, resilient = false, no_cdf_update = false, screen = false, integer_mv = false, high_precision = false, use_ref_mvs = false,
         intrabc = false, switchable_motion = false, no_end_update = false, superres = false, reference_select = false, skip_mode = false, warped = false, reduced_tx = false;
    int type = KEY_FRAME, existing = 0, primary = 7, order = 0, refresh = 0, denom = 8, interp = 0, id = 0;
    int w = 0, h = 0, up_w = 0, render_w = 0, render_h = 0, mi_cols = 0, mi_rows = 0;
    int ref_idx[7] = {}, skip_refs[2] = {};
    int order_hints[8] = {};
    bool sign_bias[8] = {};
    int tile_cols = 1, tile_rows = 1, tile_cols_log2 = 0, tile_rows_log2 = 0, update_tile = 0, tile_size_bytes = 4;
    int col_starts[65] = {}, row_starts[65] = {};
    int base_q = 0, dc_y = 0, dc_u = 0, ac_u = 0, dc_v = 0, ac_v = 0, qm[3] = {15, 15, 15};
    bool qmatrix = false;
    bool seg_enabled = false, seg_update_map = false, seg_temporal = false, seg_pre_skip = false;
    int seg_last = 0;
    Segments seg;
    bool delta_q = false, delta_lf = false, delta_lf_multi = false;
    int delta_q_res = 0, delta_lf_res = 0;
    bool lossless[8] = {}, coded_lossless = false, all_lossless = false;
    int lf_level[4] = {}, sharpness = 0;
    bool lf_deltas = false;
    LoopDeltas deltas;
    int cdef_damping = 3, cdef_bits = 0, cdef_y[8][2] = {}, cdef_uv[8][2] = {};
    int lr_type[3] = {}, lr_size[3] = {64, 64, 64}; // type: 0 none, 1 Wiener, 2 self guided, 3 each unit says
    int tx_mode = 1; // 0: 4x4 only, 1 largest, 2 chosen
    int gm_type[8] = {};
    i32 gm[8][6] = {};
    Grain grain;
};

// ---- a picture and what is kept with it for those that refer to it ----
struct Buffer { // of samples, with room around for reading a little past the edges
    std::vector<u8> bytes;
    u8* at = nullptr;
    ptrdiff_t stride = 0; // in samples
};
constexpr int kPad = 16;
struct Frame {
    int w = 0, h = 0, up_w = 0, render_w = 0, render_h = 0, mi_cols = 0, mi_rows = 0, bits = 8, sx = 1, sy = 1, planes = 3, type = 0, order = 0, id = 0;
    bool showable = false;
    Buffer plane[3];
    int order_hints[8] = {};
    std::vector<Mv> mvs;     // by 8x8 place
    std::vector<i8> mv_refs; // 0: none
    std::vector<u8> segments; // by 4x4 place
    i32 gm[8][6] = {};
    LoopDeltas deltas;
    Segments seg;
    Grain grain;
    std::shared_ptr<const Cdfs> cdfs;
    int matrix = 2, primaries = 2, transfer = 2;
    bool full_range = false;
    // rows of the luma plane that are finished, for those that read from it while the filters still run
    std::atomic<int> rows{0};
    std::mutex lock;
    std::condition_variable more;
    void Finished(int n) { { std::lock_guard<std::mutex> g(lock); if (n > rows.load()) rows.store(n, std::memory_order_release); } more.notify_all(); }
    void WaitFor(int n) {
        n = std::min(n, h);
        if (rows.load(std::memory_order_acquire) >= n) return;
        std::unique_lock<std::mutex> g(lock);
        more.wait(g, [&] { return rows.load() >= n; });
    }
    int PlaneW(int p) const { return p ? (up_w + sx) >> sx : up_w; }
    int PlaneH(int p) const { return p ? (h + sy) >> sy : h; }
};
using FramePtr = std::shared_ptr<Frame>;

// ---- threads ----
class Pool {
public:
    explicit Pool(int n) { for (int i = 0; i < n; ++i) threads_.emplace_back([this] { Run(); }); }
    ~Pool() { { std::lock_guard<std::mutex> g(m_); end_ = true; } wake_.notify_all(); for (auto& t : threads_) t.join(); }
    int size() const { return static_cast<int>(threads_.size()); }
    void Do(std::function<void()> f) {
        if (threads_.empty()) { f(); return; }
        { std::lock_guard<std::mutex> g(m_); jobs_.push_back(std::move(f)); }
        wake_.notify_one();
    }
    // f(0..n-1), on the calling thread and others; back when all are done.
    void Each(int n, const std::function<void(int)>& f) {
        struct Work { std::atomic<int> next{0}, done{0}; int n; const std::function<void(int)>* f; std::mutex m; std::condition_variable cv; };
        auto w = std::make_shared<Work>();
        w->n = n;
        w->f = &f;
        const auto go = [w] { for (int i; (i = w->next++) < w->n;) { (*w->f)(i); if (++w->done == w->n) { std::lock_guard<std::mutex> g(w->m); w->cv.notify_all(); } } };
        for (int i = 0; i < std::min(n - 1, size()); ++i) Do(go);
        go();
        std::unique_lock<std::mutex> g(w->m);
        w->cv.wait(g, [&] { return w->done.load() == n; });
    }

private:
    void Run() {
        for (;;) {
            std::function<void()> f;
            {
                std::unique_lock<std::mutex> g(m_);
                wake_.wait(g, [&] { return end_ || !jobs_.empty(); });
                if (jobs_.empty()) return;
                f = std::move(jobs_.front());
                jobs_.pop_front();
            }
            f();
        }
    }
    std::mutex m_;
    std::condition_variable wake_;
    std::deque<std::function<void()>> jobs_;
    bool end_ = false;
    std::vector<std::thread> threads_;
};

// ---- a block ----
struct Block {
    u8 size = 0, y_mode = 0, uv_mode = 0, skip = 0, skip_mode = 0, is_inter = 0, intrabc = 0, segment = 0, comp_group = 0, compound_idx = 0, tx_size = 0, pal[2] = {}, interp[2] = {}, motion_mode = 0;
    i8 ref[2] = {0, -1};
    i8 delta_lf[4] = {};
    Mv mv[2];
    u16 colors[2][8];
};
struct Projected { Mv mv; i8 offset = 0; }; // the motion field: the vector and how many pictures it spans (0: nothing there)

struct Progress { // how far something has come, for those that wait for it; Stop lets them go
    std::atomic<int> at{0};
    std::mutex lock;
    std::condition_variable more;
    void Set(int n) { { std::lock_guard<std::mutex> g(lock); if (n > at.load()) at.store(n, std::memory_order_release); } more.notify_all(); }
    void Wait(int n) {
        if (at.load(std::memory_order_acquire) >= n) return;
        std::unique_lock<std::mutex> g(lock);
        more.wait(g, [&] { return at.load() >= n; });
    }
    void Reset() { at = 0; }
};

// A picture is read by one thread and put together by others. What reading finds out about a row of superblocks goes on a tape; whoever puts
// the row together plays it back: the blocks in their order, and for each transform its kind and the coefficients that are not zero.
struct Step { // a block
    Block *b, *above, *left;
    i32 local[6];
    u32 maps[2]; // of its palettes: where the places' colours are
    int r, c;
    u16 colors_v[8];
    i16 cfl[2];
    i8 angle[2];
    u8 size, interintra_mode, wedge_index, wedge_sign, mask_type, compound_type, filter_mode;
    bool chroma, avail_u[2], avail_l[2], lossless, interintra, use_filter_intra, local_ok;
};
struct Tape {
    std::vector<Step> steps;
    std::vector<u32> ends;  // of each superblock, in steps
    std::vector<u8> maps;
    std::unique_ptr<u32[]> data; // for each transform: a word (0: nothing), then the coefficients
    size_t used = 0, room = 0, at = 0;
    void Clear() { steps.clear(); ends.clear(); maps.clear(); used = at = 0; }
    u32* Room(size_t n) {
        if (used + n > room) {
            const size_t more = std::max(used + n, room * 2 + 16384);
            auto d = std::make_unique_for_overwrite<u32[]>(more);
            if (used) std::memcpy(d.get(), data.get(), used * 4);
            data = std::move(d);
            room = more;
        }
        return data.get() + used;
    }
};
constexpr u32 kDcOnly = 1u << 27; // a transform's word: how many (11 bits), kind (4), last row and column with something + 1 (6 each)

struct Job { // a picture being made
    Sequence s;
    Header h;
    FramePtr f;                   // where the filtered picture goes
    std::array<FramePtr, 7> refs; // LAST..ALTREF
    Buffer cur[3], cdef[3];       // before and after CDEF (cur is f's own when nothing comes after deblocking)
    std::vector<Block*> blocks;   // by 4x4 place
    std::vector<u8> tx[3];        // the transform of each 4x4 place of each plane, for deblocking
    std::vector<u8> inter_tx, tx_types, segments;
    std::vector<i8> cdef_idx;     // by 64x64
    std::vector<Projected> field; // by 8x8
    std::vector<Lr> units[3];
    int unit_rows[3] = {}, unit_cols[3] = {};
    std::shared_ptr<const std::vector<u8>> none;
    std::shared_ptr<Cdfs> cdfs, saved;
    const u8* prev_segments = nullptr;
    std::vector<std::deque<Block>> arena; // by tile
    int stride4 = 0;
    bool cur_is_final = false;
    bool cdef_is_final = false;   // nothing comes after CDEF: that buffer is f's own
    std::atomic<bool> bad{false};
    // Rows of 4x4 places that are read and put together, by tile and of the whole picture; rows of 64 lines that are deblocked and that CDEF has done.
    std::mutex rows_lock;
    std::vector<int> tile_rows;
    Progress parsed, deblocked, cdefed;
    bool started = false; // the filters are on their way
    std::vector<std::unique_ptr<Progress>> built; // by tile and row of superblocks: how many of them are together
    int rows_most = 0;                            // of superblocks, of any tile
    std::mutex tapes_lock;
    std::vector<std::unique_ptr<Tape>> tapes; // not in use
    std::unique_ptr<Tape> NewTape() {
        std::lock_guard<std::mutex> g(tapes_lock);
        if (tapes.empty()) return std::make_unique<Tape>();
        auto t = std::move(tapes.back());
        tapes.pop_back();
        t->Clear();
        return t;
    }
    void Done(std::unique_ptr<Tape> t) { std::lock_guard<std::mutex> g(tapes_lock); if (tapes.size() < 40) tapes.push_back(std::move(t)); }
    Progress& Built(int tile, int row) { return *built[static_cast<size_t>(tile * rows_most + row)]; }
    void TileAt(int number, int row) {
        int n = 0;
        {
            std::lock_guard<std::mutex> g(rows_lock);
            int& so_far = tile_rows[static_cast<size_t>(number)];
            so_far = std::max(so_far, row);
            for (int r = 0; r < h.tile_rows; ++r) {
                int least = h.row_starts[r + 1];
                for (int c = 0; c < h.tile_cols; ++c) least = std::min(least, std::max(tile_rows[static_cast<size_t>(r * h.tile_cols + c)], h.row_starts[r]));
                n = least;
                if (least < h.row_starts[r + 1]) break;
            }
        }
        parsed.Set(std::min(n, h.mi_rows));
    }
    void Stop() { bad = true; parsed.Set(INT_MAX); deblocked.Set(INT_MAX); cdefed.Set(INT_MAX); for (auto& b : built) b->Set(INT_MAX); f->Finished(INT_MAX); }
};
using JobPtr = std::shared_ptr<Job>;

int Dist(const Sequence& s, int a, int b) {
    if (!s.order_hint) return 0;
    const int m = 1 << (s.order_bits - 1), d = a - b;
    return (d & (m - 1)) - (d & m);
}

// ---- the wedges (section 7.11.3.11), made once ----
struct Wedges {
    // by block size, sign and index: 32 x 32 at most, a stride of 32
    std::vector<u8> all = std::vector<u8>(size_t{22} * 2 * 16 * 32 * 32);
    u8* At(int size, int sign, int index) { return &all[((static_cast<size_t>(size) * 2 + static_cast<size_t>(sign)) * 16 + static_cast<size_t>(index)) * 1024]; }
    Wedges() {
        static u8 m[6][64][64];
        enum { HORIZONTAL, VERTICAL, O27, O63, O117, O153 };
        for (int j = 0; j < 64; ++j)
            for (int i = 0, shift = 16; i < 64; i += 2) {
                m[O63][i][j] = Wedge_Master_Oblique_Even[Clip3(0, 63, j - shift)];
                --shift;
                m[O63][i + 1][j] = Wedge_Master_Oblique_Odd[Clip3(0, 63, j - shift)];
                m[VERTICAL][i][j] = m[VERTICAL][i + 1][j] = Wedge_Master_Vertical[j];
            }
        for (int i = 0; i < 64; ++i)
            for (int j = 0; j < 64; ++j) {
                const u8 k = m[O63][i][j];
                m[O27][j][i] = k;
                m[O117][i][63 - j] = m[O153][63 - j][i] = static_cast<u8>(64 - k);
                m[HORIZONTAL][j][i] = m[VERTICAL][i][j];
            }
        for (int size = BLOCK_8X8; size < 22; ++size) {
            if (!Wedge_Bits[size]) continue;
            const int w = 4 * Num_4x4_Blocks_Wide[size], h = 4 * Num_4x4_Blocks_High[size], shape = h > w ? 0 : h < w ? 1 : 2;
            for (int k = 0; k < 16; ++k) {
                const u8* const c = Wedge_Codebook[shape][k];
                const int xo = 32 - ((c[1] * w) >> 3), yo = 32 - ((c[2] * h) >> 3);
                int sum = 0;
                for (int i = 0; i < w; ++i) sum += m[c[0]][yo][xo + i];
                for (int i = 1; i < h; ++i) sum += m[c[0]][yo + i][xo];
                const int flip = (sum + (w + h - 1) / 2) / (w + h - 1) < 32;
                for (int i = 0; i < h; ++i)
                    for (int j = 0; j < w; ++j) {
                        const u8 v = m[c[0]][yo + i][xo + j];
                        At(size, flip, k)[i * 32 + j] = v;
                        At(size, !flip, k)[i * 32 + j] = static_cast<u8>(64 - v);
                    }
            }
        }
    }
    static Wedges& Of() { static Wedges w; return w; }
};

int SubSize(int size, int sx, int sy) { return Subsampled_Size[size][sx][sy]; }
int FindTx(int w, int h) { for (int t = 0; t < 19; ++t) if (Tx_Width[t] == w && Tx_Height[t] == h) return t; return 0; }
struct Scans {
    const void* p[19][3] = {}; // by transform: default, rows (for V_*), columns (for H_*)
    std::vector<u16> own[19][3];
    template <size_t n, class T> void Put(int tx, int kind, const T (&t)[n]) { own[tx][kind].assign(t, t + n); }
    Scans() {
#define N(tx, name) Put(tx, 0, Default_Scan_##name)
#define A(tx, name) N(tx, name); Put(tx, 1, Mrow_Scan_##name); Put(tx, 2, Mcol_Scan_##name)
        A(TX_4X4, 4x4); A(TX_4X8, 4x8); A(TX_8X4, 8x4); A(TX_8X8, 8x8); A(TX_8X16, 8x16); A(TX_16X8, 16x8); A(TX_16X16, 16x16); A(TX_4X16, 4x16); A(TX_16X4, 16x4);
        N(TX_16X32, 16x32); N(TX_32X16, 32x16); N(TX_32X32, 32x32); N(TX_8X32, 8x32); N(TX_32X8, 32x8);
        N(TX_16X64, 16x32); N(TX_64X16, 32x16); N(TX_64X64, 32x32); N(TX_32X64, 32x32); N(TX_64X32, 32x32);
#undef N
#undef A
    }
    static const Scans& Of() { static const Scans s; return s; }
};
// All that reading a coefficient's level asks of its place, in the order of the scan: a word each. The place (10 bits), where its level is
// kept among the others (11; a row has four more than the transform), the context's part that the place gives (6), and that of the
// further levels in sevens (2). And for each number of coefficients the last row and column that is reached.
// n bytes, a power of two up to 16 (more: any number); and rows of them.
[[gnu::always_inline]] inline void Same(u8* p, int v, int n) {
    const u64 all = 0x0101010101010101ull * static_cast<u8>(v);
    switch (n) {
    case 1: *p = static_cast<u8>(v); break;
    case 2: std::memcpy(p, &all, 2); break;
    case 4: std::memcpy(p, &all, 4); break;
    case 8: std::memcpy(p, &all, 8); break;
    case 16: std::memcpy(p, &all, 8); std::memcpy(p + 8, &all, 8); break;
    default: std::memset(p, v, static_cast<size_t>(n));
    }
}
[[gnu::always_inline]] inline void Same(u8* p, ptrdiff_t stride, int v, int n, int rows) { for (int i = 0; i < rows; ++i) Same(p + i * stride, v, n); }

struct Places {
    struct One { std::vector<u32> at; std::vector<u8> rows, columns; std::vector<u16> reach; }; // (reach: the furthest place of the levels up to here)
    One of[19][3]; // by transform and class: 0 both ways, 1 rows, 2 columns
    Places() {
        const Scans& scans = Scans::Of();
        for (int tx = 0; tx < 19; ++tx)
            for (int cls = 0; cls < 3; ++cls) {
                const std::vector<u16>& scan = scans.own[tx][cls == 2 ? 1 : cls == 1 ? 2 : 0];
                const int bwl = Tx_Width_Log2[Adjusted_Tx_Size[tx]], width = 1 << bwl;
                One& o = of[tx][cls];
                int rows = 0, columns = 0, reach = 0;
                for (const u16 pos : scan) {
                    const int row = pos >> bwl, col = pos & (width - 1);
                    const u32 off = static_cast<u32>(cls == 0 ? Coeff_Base_Ctx_Offset[tx][std::min(row, 4)][std::min(col, 4)] : 26 + 5 * std::min(cls == 1 ? col : row, 2));
                    const u32 more = !pos ? 0 : (cls == 0 ? row < 2 && col < 2 : cls == 1 ? !col : !row) ? 1 : 2;
                    o.at.push_back(pos | static_cast<u32>(row * (width + 4) + col) << 10 | off << 21 | more << 27);
                    o.rows.push_back(static_cast<u8>(rows = std::max(rows, row)));
                    o.reach.push_back(static_cast<u16>(reach = std::max(reach, row * (width + 4) + col)));
                    o.columns.push_back(static_cast<u8>(columns = std::max(columns, col)));
                }
            }
    }
    static const Places& Of() { static const Places p; return p; }
};

// The inverse division of section 7.11.3.7.
void Divisor(i64 d, int& shift, int& factor) {
    const u64 a = static_cast<u64>(d < 0 ? -d : d);
    const int n = 63 - std::countl_zero(a);
    const i64 e = static_cast<i64>(a - (u64{1} << n));
    const i64 f = n > 8 ? (e + (i64{1} << (n - 8 - 1))) >> (n - 8) : e << (8 - n);
    shift = n + 14;
    factor = d < 0 ? -static_cast<int>(Div_Lut[f]) : Div_Lut[f];
}
struct Shear { int alpha = 0, beta = 0, gamma = 0, delta = 0; bool valid = false; };
Shear ShearOf(const i32* p) {
    Shear r;
    if (p[2] <= 0) return r;
    const auto keep = [](i64 v) { return static_cast<int>(std::clamp<i64>(v, -32768, 32767)); };
    const auto reduce = [](int v) { return static_cast<int>(Round2S(v, 6)) * 64; };
    int shift, factor;
    Divisor(p[2], shift, factor);
    r.alpha = reduce(keep(i64{p[2]} - 65536));
    r.beta = reduce(keep(p[3]));
    r.gamma = reduce(keep(Round2S((i64{p[4]} * 65536) * factor, shift)));
    r.delta = reduce(keep(i64{p[5]} - Round2S(i64{p[3]} * p[4] * factor, shift) - 65536));
    r.valid = 4 * std::abs(r.alpha) + 7 * std::abs(r.beta) < 65536 && 4 * std::abs(r.gamma) + 4 * std::abs(r.delta) < 65536;
    return r;
}

#include "video/av1_tile.inc"
#include "video/av1_filters.inc"
} // namespace av1_parts

#include "video/av1_headers.inc"

} // namespace nexus::video
