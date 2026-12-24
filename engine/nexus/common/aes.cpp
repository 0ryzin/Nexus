// SPDX-License-Identifier: GPL-3.0-or-later
// AES-128 from FIPS-197 (S-box section 5.1.1, key expansion 5.2, inverse cipher 5.3). Original
// NEXUS code; byte-oriented (no lookup tables beyond the S-boxes).
#include "common/aes.h"

#include <cstring>

#include "common/host_cpu.h"
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#elif defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace nexus {

namespace {
constexpr u8 kSbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16};
struct InvSbox {
    u8 t[256];
    constexpr InvSbox() : t{} { for (int i = 0; i < 256; ++i) t[kSbox[i]] = static_cast<u8>(i); }
};
constexpr InvSbox kInv;
constexpr u8 Xt(u8 x) { return static_cast<u8>((x << 1) ^ ((x & 0x80) ? 0x1B : 0)); }
constexpr u8 Mul(u8 a, u8 b) {
    u8 r = 0;
    while (b) { if (b & 1) r ^= a; a = Xt(a); b >>= 1; }
    return r;
}
} // namespace

Aes128::Aes128(const AesKey& key) {
    std::memcpy(rk_[0], key.data(), 16);
    u8 rcon = 1;
    for (int r = 1; r <= 10; ++r) {
        const u8* p = rk_[r - 1];
        u8 t[4] = {kSbox[p[13]], kSbox[p[14]], kSbox[p[15]], kSbox[p[12]]}; // SubWord(RotWord(w[i-1]))
        t[0] ^= rcon;
        rcon = Xt(rcon);
        for (int i = 0; i < 4; ++i) rk_[r][i] = p[i] ^ t[i];
        for (int i = 4; i < 16; ++i) rk_[r][i] = p[i] ^ rk_[r][i - 4];
    }
}

void Aes128::EncryptBlock(const u8* in, u8* out) const {
    u8 s[16];
    for (int i = 0; i < 16; ++i) s[i] = in[i] ^ rk_[0][i];
    for (int r = 1; r <= 10; ++r) {
        u8 t[16];
        for (int c = 0; c < 4; ++c) // SubBytes + ShiftRows: column c row j takes column (c + j) % 4
            for (int j = 0; j < 4; ++j) t[4 * c + j] = kSbox[s[4 * ((c + j) & 3) + j]];
        if (r != 10) {
            for (int c = 0; c < 4; ++c) { // MixColumns
                u8* a = t + 4 * c;
                const u8 a0 = a[0], a1 = a[1], a2 = a[2], a3 = a[3], all = a0 ^ a1 ^ a2 ^ a3;
                a[0] ^= all ^ Xt(a0 ^ a1);
                a[1] ^= all ^ Xt(a1 ^ a2);
                a[2] ^= all ^ Xt(a2 ^ a3);
                a[3] ^= all ^ Xt(a3 ^ a0);
            }
        }
        for (int i = 0; i < 16; ++i) s[i] = t[i] ^ rk_[r][i];
    }
    std::memcpy(out, s, 16);
}

void Aes128::DecryptBlock(const u8* in, u8* out) const {
    u8 s[16];
    for (int i = 0; i < 16; ++i) s[i] = in[i] ^ rk_[10][i];
    for (int r = 9; r >= 0; --r) {
        u8 t[16];
        for (int c = 0; c < 4; ++c) // InvShiftRows + InvSubBytes: column c row j came from column (c - j) % 4
            for (int j = 0; j < 4; ++j) t[4 * ((c + j) & 3) + j] = kInv.t[s[4 * c + j]];
        for (int i = 0; i < 16; ++i) t[i] ^= rk_[r][i];
        if (r != 0) {
            for (int c = 0; c < 4; ++c) { // InvMixColumns
                u8* a = t + 4 * c;
                const u8 a0 = a[0], a1 = a[1], a2 = a[2], a3 = a[3];
                a[0] = Mul(a0, 14) ^ Mul(a1, 11) ^ Mul(a2, 13) ^ Mul(a3, 9);
                a[1] = Mul(a0, 9) ^ Mul(a1, 14) ^ Mul(a2, 11) ^ Mul(a3, 13);
                a[2] = Mul(a0, 13) ^ Mul(a1, 9) ^ Mul(a2, 14) ^ Mul(a3, 11);
                a[3] = Mul(a0, 11) ^ Mul(a1, 13) ^ Mul(a2, 9) ^ Mul(a3, 14);
            }
        }
        std::memcpy(s, t, 16);
    }
    std::memcpy(out, s, 16);
}

void Aes128::EcbEncrypt(std::span<const u8> in, u8* out) const { for (size_t i = 0; i + 16 <= in.size(); i += 16) EncryptBlock(in.data() + i, out + i); }
void Aes128::EcbDecrypt(std::span<const u8> in, u8* out) const { for (size_t i = 0; i + 16 <= in.size(); i += 16) DecryptBlock(in.data() + i, out + i); }

namespace {
inline u64 BigEndian(u64 v) { return __builtin_bswap64(v); } // (of a little-endian host, and back)
} // namespace

std::array<u8, 16> CtrAdd(std::array<u8, 16> ctr, u64 blocks) {
    unsigned carry = 0;
    for (int i = 15; i >= 0; --i) {
        const unsigned v = ctr[i] + static_cast<unsigned>(blocks & 0xFF) + carry;
        ctr[i] = static_cast<u8>(v);
        carry = v >> 8;
        blocks >>= 8;
    }
    return ctr;
}

void AesCtrXorPlain(const Aes128& aes, const std::array<u8, 16>& iv, u8* data, size_t n, size_t offset_in_block) {
    std::array<u8, 16> ctr = iv;
    u8 ks[16];
    size_t i = 0, k = offset_in_block;
    aes.EncryptBlock(ctr.data(), ks);
    while (i < n) {
        data[i++] ^= ks[k++];
        if (k == 16 && i < n) {
            ctr = CtrAdd(ctr, 1);
            aes.EncryptBlock(ctr.data(), ks);
            k = 0;
        }
    }
}

// Whole blocks with the processor's AES instructions, eight at a time (each takes a few cycles to come out, and one
// can go in every cycle). The counter is two words, the low one adding to the high one.
#if defined(__x86_64__) || defined(_M_X64)
#if defined(__GNUC__) || defined(__clang__)
__attribute__((target("aes,sse4.1")))
#endif
static void CtrBlocks(const u8* rk, u64 hi, u64 lo, u8* data, size_t blocks) {
    __m128i k[11];
    for (int r = 0; r < 11; ++r) k[r] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(rk + 16 * r));
    while (blocks) {
        const size_t n = blocks < 8 ? blocks : 8;
        __m128i s[8];
        for (size_t i = 0; i < n; ++i) {
            s[i] = _mm_xor_si128(_mm_set_epi64x(static_cast<long long>(BigEndian(lo)), static_cast<long long>(BigEndian(hi))), k[0]);
            if (!++lo) ++hi;
        }
        for (int r = 1; r < 10; ++r) for (size_t i = 0; i < n; ++i) s[i] = _mm_aesenc_si128(s[i], k[r]);
        for (size_t i = 0; i < n; ++i) {
            __m128i* const d = reinterpret_cast<__m128i*>(data + 16 * i);
            _mm_storeu_si128(d, _mm_xor_si128(_mm_loadu_si128(d), _mm_aesenclast_si128(s[i], k[10])));
        }
        data += 16 * n;
        blocks -= n;
    }
}
#elif defined(__aarch64__)
#if defined(__clang__)
__attribute__((target("aes")))
#else
__attribute__((target("+crypto")))
#endif
static void CtrBlocks(const u8* rk, u64 hi, u64 lo, u8* data, size_t blocks) {
    uint8x16_t k[11];
    for (int r = 0; r < 11; ++r) k[r] = vld1q_u8(rk + 16 * r);
    while (blocks) {
        const size_t n = blocks < 8 ? blocks : 8;
        uint8x16_t s[8];
        for (size_t i = 0; i < n; ++i) {
            const u64 c[2] = {BigEndian(hi), BigEndian(lo)};
            s[i] = vreinterpretq_u8_u64(vld1q_u64(c));
            if (!++lo) ++hi;
        }
        for (int r = 0; r < 9; ++r) for (size_t i = 0; i < n; ++i) s[i] = vaesmcq_u8(vaeseq_u8(s[i], k[r]));
        for (size_t i = 0; i < n; ++i) vst1q_u8(data + 16 * i, veorq_u8(vld1q_u8(data + 16 * i), veorq_u8(vaeseq_u8(s[i], k[9]), k[10])));
        data += 16 * n;
        blocks -= n;
    }
}
#endif

void AesCtrXor(const Aes128& aes, const std::array<u8, 16>& iv, u8* data, size_t n, size_t offset_in_block) {
#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__)
    if (n >= 64 && HostHasAes()) {
        const size_t head = offset_in_block ? 16 - offset_in_block : 0, blocks = (n - head) / 16, tail = n - head - blocks * 16;
        if (head) AesCtrXorPlain(aes, iv, data, head, offset_in_block);
        const std::array<u8, 16> first = CtrAdd(iv, head ? 1 : 0);
        u64 hi, lo;
        std::memcpy(&hi, first.data(), 8);
        std::memcpy(&lo, first.data() + 8, 8);
        CtrBlocks(aes.round_keys(), BigEndian(hi), BigEndian(lo), data + head, blocks);
        if (tail) AesCtrXorPlain(aes, CtrAdd(first, blocks), data + head + blocks * 16, tail);
        return;
    }
#endif
    AesCtrXorPlain(aes, iv, data, n, offset_in_block);
}

namespace {
void XtsTweak(const Aes128& tweak_key, u64 sector, bool nintendo, u8 t[16]) {
    u8 in[16] = {};
    for (int i = 0; i < 8; ++i) {
        if (nintendo) in[15 - i] = static_cast<u8>(sector >> (8 * i));
        else in[i] = static_cast<u8>(sector >> (8 * i));
    }
    tweak_key.EncryptBlock(in, t);
}
void XtsNext(u8 t[16]) { // multiply by x in GF(2^128), little-endian byte order (IEEE 1619)
    u8 carry = 0;
    for (int i = 0; i < 16; ++i) {
        const u8 c = t[i] >> 7;
        t[i] = static_cast<u8>((t[i] << 1) | carry);
        carry = c;
    }
    if (carry) t[0] ^= 0x87;
}
template <bool kDecrypt>
void Xts(const Aes128& dk, const Aes128& tk, u64 sector, u8* data, size_t size, bool nintendo) {
    u8 t[16];
    XtsTweak(tk, sector, nintendo, t);
    for (size_t off = 0; off + 16 <= size; off += 16) {
        u8 b[16];
        for (int i = 0; i < 16; ++i) b[i] = data[off + i] ^ t[i];
        if constexpr (kDecrypt) dk.DecryptBlock(b, b); else dk.EncryptBlock(b, b);
        for (int i = 0; i < 16; ++i) data[off + i] = b[i] ^ t[i];
        XtsNext(t);
    }
}
} // namespace

void XtsDecrypt(const Aes128& dk, const Aes128& tk, u64 sector, u8* data, size_t size, bool nintendo) { Xts<true>(dk, tk, sector, data, size, nintendo); }
void XtsEncrypt(const Aes128& dk, const Aes128& tk, u64 sector, u8* data, size_t size, bool nintendo) { Xts<false>(dk, tk, sector, data, size, nintendo); }

} // namespace nexus
