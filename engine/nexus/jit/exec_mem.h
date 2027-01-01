// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS JIT executable memory. One region per arena; code is appended through Commit(). No page is ever writable and
// executable through the same address (W^X), as hardened Linux kernels and Windows (with ACG-style policies) may
// require: the region has a view to write to and one to run from, or, where the system refuses that, pages that change from
// one to the other. Reset() discards all code (the translation cache must be cleared first). Not thread-safe: the owner
// serialises Commit/Reset against execution of code on the same pages.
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
    bool Has(const void* code) const { return static_cast<const u8*>(code) >= base_ && static_cast<const u8*>(code) < base_ + capacity_; }
    size_t capacity() const { return capacity_; }
    static size_t PageSize();

private:
    bool Protect(size_t offset, size_t n, bool writable);
    bool Need(size_t n);
    u8* base_ = nullptr;  // where the code runs
    u8* write_ = nullptr; // where it is written; null: at base_, by changing the protection
    size_t capacity_ = 0, used_ = 0, committed_ = 0;
};

} // namespace nexus::jit
