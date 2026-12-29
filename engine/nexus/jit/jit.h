// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS dynamic recompiler for AArch64 and AArch32 guests on x86-64 and ARM64 hosts. A drop-in alternative to
// cpu::Interpreter / cpu::A32Interpreter: same State, same Run/Step contract, same instruction
// counts and halts. The execution state comes from State::aarch32 (and State::thumb) at every
// block boundary, so one Jit serves a process whatever its threads run. Guest
// code is translated per block (decoder -> IR -> passes -> host code) into a W^X code arena and cached
// by guest PC. Instructions without a native translation run on the embedded interpreter from
// inside the block (counted in Stats). Code changes are picked up through InvalidateRange (called
// for IC IVAU by guest code, and by the kernel when it unmaps or reprotects memory).
#pragma once
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <deque>
#include <unordered_map>
#include <vector>

#include "cpu/a32_interp.h"
#include "cpu/a64_interp.h"
#include "jit/a32_translate.h"
#include "jit/a64_translate.h"
#include "jit/exec_mem.h"
#include "jit/backend.h"

namespace nexus::jit {

enum class HostIsa : u8 { None, X64, A64 };
constexpr HostIsa kHostIsa =
#if defined(__x86_64__) || defined(_M_X64)
    HostIsa::X64;
#elif defined(__aarch64__) && !defined(_WIN32) && !defined(__APPLE__)
    HostIsa::A64;
#else
    HostIsa::None;
#endif

struct JitOptions {
    TranslateOptions translate;
    bool optimize = true;          // run the IR passes
    bool native_simd = true;       // floating point and SIMD on the host's own unit, where the back end can (simd.h)
    size_t code_capacity = 256u << 20; // for each emulated core; memory is only taken as it fills
    // Tests only: generate code for another host and run its blocks with `run_block` (tools/a64_host_sim.h
    // runs ARM64 code on any host).
    HostIsa isa = kHostIsa;
    std::function<void(EnterFn, cpu::State*, JitContext*, const void* block, const Helpers&)> run_block;
};

struct JitStats {
    u64 blocks_compiled = 0, block_runs = 0 /* times generated code was entered */, cache_hits = 0, cache_misses = 0;
    u64 guest_insts_compiled = 0, interp_fallback_insts = 0, interp_steps = 0; // interp_steps: whole instructions run outside blocks
    u64 invalidations = 0, arena_resets = 0, code_writes = 0; // code_writes: guest writes that hit translated code
    u64 ir_insts = 0, host_bytes = 0;
    double compile_seconds = 0;
};

class Jit;
// What the recompilers of one process's emulated cores (each has its own) know of each other's code, so that a
// change made anywhere reaches the ones that have translated it. Any thread may call it.
class SharedCode {
public:
    unsigned Add(Jit& j);
    void Remove(Jit& j);
    // Before the bytes are read: a change from now on is told to recompiler `who`.
    void Translating(unsigned who, u64 page);
    // Guest bytes or mappings changed: returns when no core runs code made from them (the caller must not be
    // inside generated code).
    void Changed(u64 addr, u64 size);

private:
    std::mutex lock_;
    std::unordered_map<u64, u32> pages_; // guest page -> which recompilers translated from it
    std::vector<Jit*> jits_;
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
    // Joins the recompilers of the process's other cores (before the first Run).
    void Share(SharedCode& s) { shared_ = &s; index_ = s.Add(*this); }
    // From any thread: as InvalidateRange, before generated code is entered the next time.
    void InvalidateLater(u64 addr, u64 size);
    const JitStats& stats() const { return stats_; }
    // false on hosts there is no back end for (anything but x86-64 and ARM64 Linux): Run then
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
        MemFault CompareExchange(u64 addr, const void* expected, const void* desired, size_t n, bool& stored) override;
    private:
        void Wrote(u64 addr, size_t n);
        Jit& j_;
    };
    // Block cache key: the guest PC, with bit 62 set for AArch32 blocks and bit 61 for Thumb ones, and bit 60 for
    // blocks run with an FPCR other than 0 (AArch64 PCs never use those bits; FPCR only changes at the end
    // of a block).
    static constexpr u64 kOtherFpcr = u64{1} << 60;
    static u64 Key(const cpu::State& s) { return s.aarch32 ? (s.pc & 0xFFFFFFFFu) | (u64{1} << 62) | (u64{s.thumb} << 61) | (s.fpcr ? kOtherFpcr : 0) : s.pc | (s.fpcr ? kOtherFpcr : 0); }
    static unsigned FastIndex(u64 key) { return static_cast<unsigned>(key >> ((key >> 62) ? 1 : 2)) & (kFastEntries - 1); }
    const void* Lookup(u64 key); // the block's code; null: run one instruction on the interpreter
    const Link* LinkTo(u64 key);
    void Forget(u64 key);
    void MakeStub();
    void Clear(); // drops every translation; the code itself goes at the next Run
    cpu::HaltInfo MakeFault(u64 pc, MemFault f, u64 addr, Access a);
    void FillTlb(u64 addr, bool write);
    void FlushTlbPage(u64 page);
    void FlushTlb();
    void Ended(u64 from, u64 to); // the pointers that the epochs after `from`, up to `to`, ended
    static u64 HLoad(JitContext*, u64, u64);
    static void HStore(JitContext*, u64, u64, u64);
    static void HLoadV(JitContext*, u64, u64*);
    static void HStoreV(JitContext*, u64, const u64*);
    static u64 HStoreExcl(JitContext*, u64, u64, u64);
    static u64 HInterp(JitContext*);
    static const Helpers kHelpers;

    GuestMemory& mem_;
    JitOptions opt_;
    Watch watch_{*this};
    cpu::Interpreter interp_;
    cpu::A32Interpreter a32_{watch_, interp_.state()}; // shares the State
    ExecArena arena_;
    std::deque<cpu::Inst> decoded_pool_; // decoded fallback instructions; freed only with the arena
    std::deque<SimdForm> form_pool_;     // likewise for AArch32's SIMD instructions
    std::unordered_map<u64, const void*> cache_;
    std::unordered_map<u64, std::unique_ptr<Link>> links_; // by target; freed only with the arena
    EnterFn enter_ = nullptr;
    Link no_link_; // always out
    std::vector<FastEntry> fast_ = std::vector<FastEntry>(kFastEntries); // a front for cache_, also used by generated code
    std::unordered_map<u64, std::vector<u64>> by_page_; // guest page -> block PCs
    JitContext ctx_;
    JitStats stats_;
    u64 count_ = 0;
    bool reset_pending_ = false;
    // Where in the TLB a host page is: by the low bits of its number. A second page with the same bits takes the first one out,
    // so that what an epoch ended is found without looking through all of it.
    std::vector<u16> by_host_[2] = {std::vector<u16>(kTlbEntries), std::vector<u16>(kTlbEntries)};
    u64 access_epoch_ = 0; // GuestAccessEpoch() the TLB is good for
    GuestCore core_;       // inside while generated code runs; outside in its helpers
    bool EnterCode(); // true: blocks were dropped on the way in, look the code up again
    struct Outside { Jit& j; explicit Outside(Jit& x) : j(x) { j.core_.Leave(); } ~Outside() { if (j.EnterCode()) j.ctx_.code_written = 1; } };
    SharedCode* shared_ = nullptr;
    unsigned index_ = 0;
    std::mutex later_lock_;
    std::vector<std::pair<u64, u64>> later_; // InvalidateLater's ranges
    std::atomic<bool> any_later_{false};
    bool dump_ir_ = false;
};

} // namespace nexus::jit
