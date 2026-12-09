// SPDX-License-Identifier: GPL-3.0-or-later
// SHA-256 (FIPS 180-4). Original NEXUS code. Used by the loaders (NSO segment hashes, NCA/PFS0
// hash tables).
#pragma once
#include <array>
#include <span>

#include "common/types.h"

namespace nexus {

class Sha256 {
public:
    Sha256();
    void Update(std::span<const u8> data);
    std::array<u8, 32> Final();
    static std::array<u8, 32> Hash(std::span<const u8> data) { Sha256 s; s.Update(data); return s.Final(); }

private:
    void Block(const u8* p);
    u32 h_[8];
    u8 buf_[64];
    size_t used_ = 0;
    u64 total_ = 0;
};

} // namespace nexus
