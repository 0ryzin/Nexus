// SPDX-License-Identifier: GPL-3.0-or-later
// The interface between the NEXUS CPU and guest memory. The CPU never sees host pointers: every
// access goes through GuestMemory, so the memory manager (page tables, permissions, the Horizon
// kernel's address-space rules) can be developed and tested independently of the CPU.
#pragma once
#include <cstring>
#include <vector>

#include "common/types.h"

namespace nexus {

enum class Access : u8 { Read, Write, Execute };

// Why an access failed. The CPU turns these into the architectural data/instruction abort that the
// kernel layer handles; the memory implementation only reports what happened.
enum class MemFault : u8 { None, Unmapped, Permission, Alignment }; // Alignment: raised by the CPU, not by memory

class GuestMemory {
public:
    virtual ~GuestMemory() = default;
    // Copy n bytes between guest address addr and host buffer. All-or-nothing: on failure nothing is
    // written to the guest and `fault` says why.
    virtual MemFault Read(u64 addr, void* dst, size_t n, Access kind = Access::Read) = 0;
    virtual MemFault Write(u64 addr, const void* src, size_t n) = 0;
    // Optional fast path for a recompiler: the host address of the 4 KiB guest page at `page` (page
    // aligned) if it is mapped with read (and, if `write`, write) permission and backed by one host
    // allocation, else nullptr. The pointer stays valid until the page is unmapped or reprotected;
    // implementations that can remap report that through their own notification mechanism.
    virtual u8* HostPage(u64 page, bool write) { (void)page; (void)write; return nullptr; }

    template <typename T>
    MemFault ReadValue(u64 addr, T& out, Access kind = Access::Read) {
        return Read(addr, &out, sizeof(T), kind);
    }
    template <typename T>
    MemFault WriteValue(u64 addr, T v) {
        return Write(addr, &v, sizeof(T));
    }
};

// One contiguous readable/writable/executable region at a base address. Used by the CPU tests and
// as the simplest possible memory for tools; the real memory manager implements GuestMemory too.
class FlatMemory final : public GuestMemory {
public:
    FlatMemory(u64 base, size_t size) : base_(base), bytes_(size, 0) {}
    MemFault Read(u64 addr, void* dst, size_t n, Access) override {
        if (!InRange(addr, n)) return MemFault::Unmapped;
        std::memcpy(dst, bytes_.data() + (addr - base_), n);
        return MemFault::None;
    }
    u8* HostPage(u64 page, bool) override { return InRange(page, 0x1000) ? bytes_.data() + (page - base_) : nullptr; }
    MemFault Write(u64 addr, const void* src, size_t n) override {
        if (!InRange(addr, n)) return MemFault::Unmapped;
        std::memcpy(bytes_.data() + (addr - base_), src, n);
        return MemFault::None;
    }
    u64 Base() const { return base_; }
    size_t Size() const { return bytes_.size(); }

private:
    bool InRange(u64 addr, size_t n) const {
        return addr >= base_ && n <= bytes_.size() && addr - base_ <= bytes_.size() - n;
    }
    u64 base_;
    std::vector<u8> bytes_;
};

} // namespace nexus
