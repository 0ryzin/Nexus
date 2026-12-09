// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS AArch64 Cryptography Extension (AES, SHA-1, SHA-256, 64-bit PMULL), present on the Switch's
// Cortex-A57 (its Linux feature list reports aes pmull sha1 sha2). Original NEXUS code written from
// the Arm Architecture Reference Manual pseudocode (AESSubBytes/ShiftRows/MixColumns, SHA1/SHA256
// hash and schedule functions) and FIPS-197 for the AES S-box definition.
//
// Registers are 16-byte little-endian arrays: byte k is bits 8k+7..8k of the V register.
#pragma once
#include "common/types.h"

namespace nexus::cpu::crypto {

// AESE/AESD: d = SubBytes(ShiftRows(d ^ n)) (or the inverses). AESMC/AESIMC: d = (Inv)MixColumns(n).
void Aese(u8 d[16], const u8 n[16]);
void Aesd(u8 d[16], const u8 n[16]);
void Aesmc(u8 d[16], const u8 n[16]);
void Aesimc(u8 d[16], const u8 n[16]);

// SHA-1: op 0 SHA1C (choose), 1 SHA1P (parity), 2 SHA1M (majority). d = hash state ABCD,
// e = n<31:0>, w = m.
void Sha1Hash(int op, u8 d[16], const u8 n[16], const u8 m[16]);
void Sha1H(u8 d[16], const u8 n[16]);
void Sha1Su0(u8 d[16], const u8 n[16], const u8 m[16]);
void Sha1Su1(u8 d[16], const u8 n[16]);

// SHA-256: SHA256H (part1 = true) and SHA256H2 (false); schedule updates.
void Sha256H(u8 d[16], const u8 n[16], const u8 m[16], bool part1);
void Sha256Su0(u8 d[16], const u8 n[16]);
void Sha256Su1(u8 d[16], const u8 n[16], const u8 m[16]);

// PMULL/PMULL2 .1Q: carry-less product of two 64-bit polynomials into 128 bits.
void Pmull64(u8 d[16], u64 a, u64 b);

} // namespace nexus::cpu::crypto
