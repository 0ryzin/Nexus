// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS dynamic recompiler for AArch64 guests on x86-64 hosts. A drop-in alternative to
// cpu::Interpreter: same State, same Run/Step contract, same instruction counts and halts. Guest
// code is translated per block (decoder -> IR -> passes -> x86-64) into a W^X code arena and cached
// by guest PC. Instructions without a native translation run on the embedded interpreter from
// inside the block (counted in Stats). Code changes are picked up through InvalidateRange (called
// for IC IVAU by guest code, and by the kernel when it unmaps or reprotects memory).
#pragma once
#include <functional>
#include <memory>
#include <deque>
#include <unordered_map>
#include <vector>

#include "cpu/a64_interp.h"
#include "jit/a64_translate.h"
#include "jit/exec_mem.h"
#include "jit/x64_backend.h"

namespace nexus::jit {

struct JitOptions {
    TranslateOptions translate;
    bool optimize = true;          // run the IR passes
    size_t code_capacity = 64u << 20;
};

struct JitStats {
    u64 blocks_compiled = 0, block_runs = 0, cache_hits = 0, cache_misses = 0;
    u64 guest_insts_compiled = 0, interp_fallback_insts = 0, interp_steps = 0; // interp_steps: whole instructions run outside blocks
    u64 invalidations = 0, arena_resets = 0, code_writes = 0; // code_writes: guest writes that hit translated code
    u64 ir_insts = 0, host_bytes = 0;
    double compile_seconds = 0;
};

class Jit {
public:
    explicit Jit(GuestMemory& mem, const JitOptions& opt = {});
    ~Jit();
    cpu::State& state() { return interp_.state(); }
    u64 instructions() const { return count_; }
    // as cpu::Interpreter::read_counter / on_icache_invalidate (the latter is called after the Jit
    // has dropped its own translations)
    std::function<u64()> read_counter;
    std::function<void(u64)> on_icache_invalidate;

    cpu::HaltInfo Step();
    cpu::HaltInfo Run(u64 max_steps);
    void InvalidateRange(u64 addr, u64 size);
    void InvalidateAll();
    const JitStats& stats() const { return stats_; }
    // false on hosts the back end cannot generate code for (anything but x86-64 so far): Run then
    // steps the interpreter, so behaviour is unchanged, only slower.
    static bool HostSupported();
    bool ok() const { return arena_.ok(); }

private:
    // All guest accesses made by the Jit (generated code and the embedded interpreter) go through
    // this: a write to a page holding translated code invalidates that page's blocks and tells the
    // running block to leave at the next instruction boundary (self-modifying code).
    class Watch final : public GuestMemory {
    public:
        explicit Watch(Jit& j) : j_(j) {}
        MemFault Read(u64 addr, void* dst, size_t n, Access kind) override { return j_.mem_.Read(addr, dst, n, kind); }
        MemFault Write(u64 addr, const void* src, size_t n) override;
    private:
        Jit& j_;
    };
    struct Compiled { BlockFn fn; u32 insts; };
    const Compiled* Lookup(u64 pc);
    void FillTlb(u64 addr, bool write);
    void FlushTlbPage(u64 page);
    static u64 HLoad(JitContext*, u64, u64);
    static void HStore(JitContext*, u64, u64, u64);
    static u64 HInterp(JitContext*);

    GuestMemory& mem_;
    JitOptions opt_;
    Watch watch_{*this};
    cpu::Interpreter interp_;
    ExecArena arena_;
    std::deque<cpu::Inst> decoded_pool_; // decoded fallback instructions; freed only with the arena
    std::unordered_map<u64, Compiled> cache_;
    // direct-mapped front for cache_ (guest PC -> entry); cleared with any invalidation
    struct FastEntry { u64 pc = ~u64{0}; const Compiled* c = nullptr; };
    static constexpr unsigned kFast = 4096;
    std::vector<FastEntry> fast_ = std::vector<FastEntry>(kFast);
    std::unordered_map<u64, std::vector<u64>> by_page_; // guest page -> block PCs
    JitContext ctx_;
    JitStats stats_;
    u64 count_ = 0;
    bool reset_pending_ = false;
    bool dump_ir_ = false;
};

} // namespace nexus::jit
