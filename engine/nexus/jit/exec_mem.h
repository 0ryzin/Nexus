// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS JIT executable memory. One reserved region per arena; code is appended through Commit(),
// which makes the touched pages writable (not executable), copies the code, then makes them
// executable (not writable) again: no page is ever writable and executable at the same time (W^X),
// as hardened Linux kernels and Windows (with ACG-style policies) may require. Reset() discards all
// code (the translation cache must be cleared first). Not thread-safe: the owner serialises
// Commit/Reset against execution of code on the same pages.
#pragma once
#include <cstddef>

#include "common/types.h"

namespace nexus::jit {

class ExecArena {
public:
    explicit ExecArena(size_t capacity = 64u << 20);
    ~ExecArena();
    ExecArena(const ExecArena&) = delete;
    ExecArena& operator=(const ExecArena&) = delete;

    bool ok() const { return base_ != nullptr; }
    // Copies `n` bytes of machine code into the arena (16-byte aligned) and returns its executable
    // address, or nullptr when the arena is full (callers then Reset after clearing their cache).
    const void* Commit(const u8* code, size_t n);
    void Reset();
    size_t used() const { return used_; }
    size_t capacity() const { return capacity_; }
    static size_t PageSize();

private:
    bool Protect(size_t offset, size_t n, bool writable);
    u8* base_ = nullptr;
    size_t capacity_ = 0, used_ = 0;
};

} // namespace nexus::jit
