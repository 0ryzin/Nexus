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
#include <algorithm>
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
    size_t code_capacity = 256u << 20; // for all cores that share it; memory is only taken as it fills
    unsigned code_parts = 8;           // it is in so many parts: when all are full, the oldest one goes, and the others stay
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

// The instructions that the recompilers of this program had the interpreter run, one by one, most frequent first (every 64th is looked
// at): names of instructions and how often, for the performance log. "[mode]": because of the floating-point mode (FPCR).
std::string OneByOne(unsigned most);

class Jit;
class CodeAhead;
// The translated code of one process. Its emulated cores each have a recompiler (Jit) and all run the same code: what one of
// them has translated the others find here, so a block is made once and is in memory once. Each keeps for itself where the
// blocks are that it has run (its own table needs no lock), and is told when one of them is out of date. A Jit that is by
// itself has one of these of its own. Any thread may call it.
class SharedCode {
public:
    SharedCode() = default;
    SharedCode(const SharedCode&) = delete;
    SharedCode& operator=(const SharedCode&) = delete;
    unsigned Add(Jit& j, const JitOptions& opt); // (the first one's options say how much code there may be)
    void Remove(Jit& j);
    // Guest bytes or mappings changed: returns when no core runs code made from them (the caller must not be
    // inside generated code).
    void Changed(u64 addr, u64 size);
    size_t blocks() const { std::lock_guard<std::mutex> g(lock_); return cache_.size(); }
    // Keys of the blocks that the program came to, in the order of their first use, from the `from`th on (jit/ahead.h).
    std::vector<u64> Used(size_t from = 0) const { std::lock_guard<std::mutex> g(lock_); return {used_.begin() + static_cast<std::ptrdiff_t>(std::min(from, used_.size())), used_.end()}; }
    void SetAhead(CodeAhead* a) { ahead_.store(a, std::memory_order_release); } // (before the cores run, or when they do not any more)

private:
    friend class Jit;
    // What a block's code points to besides links; it stays as long as the code does.
    struct Kept { std::deque<cpu::Inst> decoded; std::deque<SimdForm> forms; };
    struct Chunk { std::unique_ptr<ExecArena> arena; std::vector<std::unique_ptr<Kept>> kept; std::vector<u64> keys; u64 retired = 0; }; // keys: whose code is or was in it
    struct Page { u32 who = 0, version = 0; std::vector<u64> keys; }; // which recompilers know blocks from it; counts its changes

    // The block, if there is one; recompiler `who` is told of changes from now on. Otherwise null and the versions of the pages
    // that are going to be read.
    const void* Find(unsigned who, u64 key, u64 first, u64 last, u32 version[2]);
    // Adds one. Null and `full`: there was no room; null: the pages have changed since. Another core's, if that was faster.
    const void* Publish(unsigned who, u64 key, u64 first, u64 last, const u32 version[2], const u8* code, size_t n, std::unique_ptr<Kept> kept, bool& full, bool& ours);
    const Link* LinkTo(u64 key);
    void Drop(u64 addr, u64 size); // the pages' blocks, without telling who knows them
    void Forget(Page& p);          // under lock_
    void Restart(u64 seen, bool all = true); // without any code (or without the oldest part), if that has not happened since `seen`; the old code goes when no core is in it
    void Begin(size_t least = 0);  // under lock_: a new part
    void FreeOld();                // under lock_

    mutable std::mutex lock_;
    std::vector<Jit*> jits_;
    std::unique_ptr<ExecArena> stub_;
    EnterFn enter_ = nullptr;
    const void* leave_ = nullptr;
    const void* thunks_[kThunks] = {};
    Link nowhere_; // always out
    size_t capacity_ = 0;
    unsigned parts_ = 1;
    Chunk now_;             // the part that is being filled
    std::deque<Chunk> full_; // the full ones, the oldest first
    std::vector<Chunk> old_;
    struct Made { const void* code = nullptr; bool used = false; };
    std::unordered_map<u64, Made> cache_;
    std::vector<u64> used_;
    std::atomic<CodeAhead*> ahead_{nullptr};
    std::unordered_map<u64, std::unique_ptr<Link>> links_; // by target; they stay
    std::unordered_map<u64, Page> pages_;
    // Where code may have been read from, by the low bits of a page's number: most writes that come to Changed (the first to each page
    // since it was last watched or mapped) go to pages without any, and need no lock. Set before the code is read (Find), never cleared.
    std::vector<std::atomic<u8>> may_have_ = std::vector<std::atomic<u8>>(size_t{1} << 16);
    Page& PageAt(u64 p) { may_have_[p & 0xFFFF].store(1, std::memory_order_seq_cst); return pages_[p]; }
    std::atomic<u64> restarts_{1};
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
    void Share(SharedCode& s);
    // Translates a block that is not there yet for the others, without running anything; whether it did. (A recompiler that only does this.)
    bool Prepare(u64 key);
    // From any thread: as InvalidateRange, before generated code is entered the next time.
    void InvalidateLater(u64 addr, u64 size);
    const JitStats& stats() const { return stats_; }
    // false on hosts there is no back end for (anything but x86-64 and ARM64 Linux): Run then
    // steps the interpreter, so behaviour is unchanged, only slower.
    static bool HostSupported();
    bool ok() const { return enter_ != nullptr; }

private:
    friend class SharedCode;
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
    // Block cache key: the guest PC, with bit 62 set for AArch32 blocks and bit 61 for Thumb ones, and bits 60 to 58 for
    // blocks run with an FPCR other than 0 (AArch64 PCs never use those bits; FPCR only changes at the end
    // of a block).
    static constexpr u64 kOtherFpcr = u64{1} << 60;
    // Of AArch64 blocks among those (x86-64): bit 59 when the host's unit does what this FPCR says, which is so for flush to zero
    // and default NaNs; bit 58 when it flushes. (Games set that for their animation and physics.)
    static constexpr u64 kNativeFpcr = u64{1} << 59, kFlushFpcr = u64{1} << 58, kFpcrBits = kOtherFpcr | kNativeFpcr | kFlushFpcr;
    static u64 FpcrBits(u32 fpcr) {
        constexpr u32 kFz16 = 1u << 19, kFz = 1u << 24, kDn = 1u << 25;
        return !fpcr ? 0 : fpcr & ~(kFz16 | kFz | kDn) ? kOtherFpcr : kOtherFpcr | kNativeFpcr | (fpcr & kFz ? kFlushFpcr : 0);
    }
    static u64 Key(const cpu::State& s) { return s.aarch32 ? (s.pc & 0xFFFFFFFFu) | (u64{1} << 62) | (u64{s.thumb} << 61) | (s.fpcr ? kOtherFpcr : 0) : s.pc | FpcrBits(s.fpcr); }
    static unsigned FastIndex(u64 key) { return static_cast<unsigned>(key >> ((key >> 62) ? 1 : 2)) & (kFastEntries - 1); }
    const void* Lookup(u64 key); // the block's code; null: run one instruction on the interpreter
    void Forget(u64 key);
    void Attach();                       // to shared_
    void DropOwn(u64 addr, u64 size);    // what this recompiler knows of these pages
    void Clear();                        // forgets every block
    const void* Translate(u64 key, u64 first, u64 last, const u32 version[2], bool& again);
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
    std::unordered_map<u64, const void*> cache_; // the blocks it has run; SharedCode has all
    EnterFn enter_ = nullptr;
    std::vector<FastEntry> fast_ = std::vector<FastEntry>(kFastEntries); // a front for cache_, also used by generated code
    std::unordered_map<u64, std::vector<u64>> by_page_; // guest page -> block PCs
    JitContext ctx_;
    JitStats stats_;
    u64 count_ = 0;
    // Where in the TLB a host page is: by the low bits of its number. A second page with the same bits takes the first one out,
    // so that what an epoch ended is found without looking through all of it.
    std::vector<u16> by_host_[2] = {std::vector<u16>(kTlbEntries), std::vector<u16>(kTlbEntries)};
    u64 access_epoch_ = 0; // GuestAccessEpoch() the TLB is good for
    GuestCore core_;       // inside while generated code runs; outside in its helpers
    bool EnterCode(); // true: blocks were dropped on the way in, look the code up again
    struct Outside { Jit& j; explicit Outside(Jit& x) : j(x) { j.core_.Leave(); } ~Outside() { if (j.EnterCode()) j.ctx_.code_written = 1; } };
    std::unique_ptr<SharedCode> own_; // when it is by itself
    SharedCode* shared_ = nullptr;
    unsigned index_ = 0;
    u64 restarts_ = 0;                // SharedCode::restarts_ that cache_ is good for
    std::atomic<u64> inside_{~u64{0}}; // the same while it may be in generated code: older code is not needed any more; ~0: outside
    std::mutex later_lock_;
    std::vector<std::pair<u64, u64>> later_; // InvalidateLater's ranges
    std::atomic<bool> any_later_{false};
    bool dump_ir_ = false;
    bool preparing_ = false;
};

} // namespace nexus::jit
