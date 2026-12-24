// SPDX-License-Identifier: GPL-3.0-or-later
// AES-128 (FIPS-197) and the modes the Switch's content formats use: ECB, CTR (NIST SP 800-38A,
// 128-bit big-endian counter) and XTS (IEEE 1619) with Nintendo's sector tweak (the sector number
// as a 128-bit BIG-endian value, where IEEE 1619 uses little-endian). Original NEXUS code.
#pragma once
#include <array>
#include <span>

#include "common/types.h"

namespace nexus {

using AesKey = std::array<u8, 16>;

class Aes128 {
public:
    explicit Aes128(const AesKey& key);
    void EncryptBlock(const u8* in, u8* out) const;
    void DecryptBlock(const u8* in, u8* out) const;
    void EcbEncrypt(std::span<const u8> in, u8* out) const; // whole blocks
    void EcbDecrypt(std::span<const u8> in, u8* out) const;

    const u8* round_keys() const { return rk_[0]; } // 11 of 16 bytes

private:
    u8 rk_[11][16];
};

// CTR: data[i] ^= E(counter + i/16); `iv` is the counter for the block at offset 0 of `data`, which
// may start inside a block (`offset_in_block`).
void AesCtrXor(const Aes128& aes, const std::array<u8, 16>& iv, u8* data, size_t n, size_t offset_in_block = 0);
void AesCtrXorPlain(const Aes128& aes, const std::array<u8, 16>& iv, u8* data, size_t n, size_t offset_in_block = 0); // the same without the processor's AES instructions
// Adds a block count to a 128-bit big-endian counter.
std::array<u8, 16> CtrAdd(std::array<u8, 16> ctr, u64 blocks);

// XTS-AES-128, one data unit (sector) at a time. key = data key (first 16 bytes) || tweak key.
// nintendo_tweak: the sector number is encoded big-endian (Switch NCA/NAX0 convention).
void XtsDecrypt(const Aes128& data_key, const Aes128& tweak_key, u64 sector, u8* data, size_t sector_size, bool nintendo_tweak = true);
void XtsEncrypt(const Aes128& data_key, const Aes128& tweak_key, u64 sector, u8* data, size_t sector_size, bool nintendo_tweak = true);

} // namespace nexus
