// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS dynamic recompiler (see jit.h).
#include "jit/jit.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>

#include "cpu/a64_decode.h"

namespace nexus::jit {

namespace {
cpu::HaltInfo FaultInfo(GuestMemory& mem, u64 pc, MemFault f, u64 addr, Access a) {
    // the same HaltInfo the interpreter's Fault() builds for the instruction at pc
    u32 word = 0;
    mem.ReadValue(pc, word, Access::Execute);
    const cpu::Inst i = cpu::Decode(word);
    cpu::HaltInfo h;
    h.reason = cpu::Halt::MemoryFault;
    h.word = i.raw;
    h.addr = addr;
    h.fault = f;
    h.access = a;
    h.what = i.name;
    return h;
}
} // namespace

Jit::Jit(GuestMemory& mem, const JitOptions& opt) : mem_(mem), opt_(opt), interp_(watch_), arena_(opt.code_capacity) {
    dump_ir_ = std::getenv("NEXUS_JIT_DUMP") != nullptr; // diagnostics: print every block's IR to stderr
    ctx_.owner = this;
    interp_.read_counter = [this]() -> u64 { return read_counter ? read_counter() : interp_.state().cntvct_el0; };
    interp_.on_icache_invalidate = [this](u64 addr) {
        InvalidateRange(addr & ~u64{63}, 64); // IC IVAU works on one cache line (64 bytes on the A57)
        if (on_icache_invalidate) on_icache_invalidate(addr);
    };
}

Jit::~Jit() = default;

MemFault Jit::Watch::Write(u64 addr, const void* src, size_t n) {
    const MemFault f = j_.mem_.Write(addr, src, n);
    if (f != MemFault::None || n == 0 || j_.by_page_.empty()) return f;
    const u64 first = addr >> 12, last = (addr + n - 1) >> 12;
    for (u64 p = first; p <= last; ++p) {
        if (!j_.by_page_.count(p)) continue;
        ++j_.stats_.code_writes;
        j_.InvalidateRange(p << 12, 0x1000);
        j_.ctx_.code_written = 1;
    }
    return f;
}

void Jit::FlushTlbPage(u64 page) {
    const unsigned i = static_cast<unsigned>(page >> 12) & (kTlbEntries - 1);
    if (ctx_.tlb_read[i].page == page) ctx_.tlb_read[i] = TlbEntry{};
    if (ctx_.tlb_write[i].page == page) ctx_.tlb_write[i] = TlbEntry{};
}

void Jit::FillTlb(u64 addr, bool write) {
    const u64 page = addr & ~u64{0xFFF};
    if (write && by_page_.count(page >> 12)) return; // code page: writes stay on the watched path
    u8* host = mem_.HostPage(page, write);
    if (!host) return;
    TlbEntry& e = (write ? ctx_.tlb_write : ctx_.tlb_read)[static_cast<unsigned>(page >> 12) & (kTlbEntries - 1)];
    e.page = page;
    e.host = host;
}

u64 Jit::HLoad(JitContext* c, u64 addr, u64 log2) {
    Jit& j = *static_cast<Jit*>(c->owner);
    u64 v = 0;
    if (const auto f = j.watch_.Read(addr, &v, size_t{1} << log2, Access::Read); f != MemFault::None) {
        c->stop = 1;
        c->halt = FaultInfo(j.mem_, c->cur_pc, f, addr, Access::Read);
        j.state().pc = c->cur_pc;
        return 0;
    }
    j.FillTlb(addr, false);
    return v;
}

void Jit::HStore(JitContext* c, u64 addr, u64 value, u64 log2) {
    Jit& j = *static_cast<Jit*>(c->owner);
    if (const auto f = j.watch_.Write(addr, &value, size_t{1} << log2); f != MemFault::None) {
        c->stop = 1;
        c->halt = FaultInfo(j.mem_, c->cur_pc, f, addr, Access::Write);
        j.state().pc = c->cur_pc;
        return;
    }
    j.FillTlb(addr, true);
}

u64 Jit::HInterp(JitContext* c) {
    Jit& j = *static_cast<Jit*>(c->owner);
    cpu::State& s = j.state();
    s.pc = c->cur_pc;
    ++j.stats_.interp_fallback_insts;
    const cpu::HaltInfo h = c->cur_inst ? j.interp_.ExecuteDecoded(*c->cur_inst) : j.interp_.Step();
    if (h.reason == cpu::Halt::None) {
        if (s.pc == c->cur_pc + 4) return 0; // continue with the next instruction of the block
        c->halt = h;
        return 2;                             // the instruction retired and changed the PC
    }
    c->halt = h;
    return h.reason == cpu::Halt::Svc ? 2 : 1; // SVC retires (as the interpreter counts it)
}

bool Jit::HostSupported() {
#if defined(__x86_64__) || defined(_M_X64)
    return true;
#else
    return false;
#endif
}

const Jit::Compiled* Jit::Lookup(u64 pc) {
    if (!HostSupported()) return nullptr;
    FastEntry& fe = fast_[(pc >> 2) & (kFast - 1)];
    if (fe.c && fe.pc == pc) { ++stats_.cache_hits; return fe.c; } // (an empty entry may carry any pc)
    if (auto it = cache_.find(pc); it != cache_.end()) { ++stats_.cache_hits; fe = {pc, &it->second}; return &it->second; }
    ++stats_.cache_misses;
    const auto t0 = std::chrono::steady_clock::now();
    Block b = TranslateA64(mem_, pc, opt_.translate);
    if (opt_.optimize) {
        FoldConstants(b);
        RemoveRedundantState(b);
        EliminateDeadCode(b);
    }
    if (const std::string err = Validate(b); !err.empty()) {
        std::fprintf(stderr, "NEXUS JIT internal error: invalid IR for block 0x%llx: %s\n%s", (unsigned long long)pc, err.c_str(), Print(b).c_str());
        return nullptr; // the caller steps the interpreter instead
    }
    if (dump_ir_) std::fprintf(stderr, "%s", Print(b).c_str());
    // decoded fallback instructions move to storage that lives as long as the code (until the arena
    // resets): a block invalidated while it runs may still call the interpreter for them
    for (Inst& x : b.code)
        if (x.op == Opc::Interp && x.imm) {
            decoded_pool_.push_back(b.decoded[x.imm - 1]);
            x.imm = reinterpret_cast<u64>(&decoded_pool_.back());
        }
    x64::Emitter e;
    const Helpers h{&Jit::HLoad, &Jit::HStore, &Jit::HInterp};
    if (const std::string err = CompileX64(b, h, e); !err.empty()) return nullptr;
    const void* code = arena_.Commit(e.code().data(), e.code().size());
    if (!code) {
        reset_pending_ = true; // arena full: start over at the next block boundary
        return nullptr;
    }
    ++stats_.blocks_compiled;
    stats_.guest_insts_compiled += b.guest_insts;
    stats_.ir_insts += b.code.size();
    stats_.host_bytes += e.code().size();
    stats_.compile_seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    Compiled c{reinterpret_cast<BlockFn>(const_cast<void*>(code)), b.guest_insts};
    by_page_[pc >> 12].push_back(pc);
    fast_[(pc >> 2) & (kFast - 1)] = {pc, nullptr}; // filled below
    FlushTlbPage(pc & ~u64{0xFFF}); // the page now holds code: drop its write fast path
    const Compiled* stored = &cache_.emplace(pc, c).first->second;
    fast_[(pc >> 2) & (kFast - 1)] = {pc, stored};
    return stored;
}

void Jit::InvalidateRange(u64 addr, u64 size) {
    if (size == 0) return;
    const u64 first = addr >> 12, last = (addr + size - 1) >> 12;
    for (u64 p = first; p <= last; ++p) {
        FlushTlbPage(p << 12); // unmapped / reprotected / rewritten: the host pointer must be re-checked
        auto it = by_page_.find(p);
        if (it == by_page_.end()) continue;
        for (u64 pc : it->second) {
            cache_.erase(pc);
            FastEntry& fe = fast_[(pc >> 2) & (kFast - 1)];
            if (fe.pc == pc) fe = FastEntry{};
        }
        stats_.invalidations += it->second.size();
        by_page_.erase(it);
    }
}

void Jit::InvalidateAll() {
    for (unsigned i = 0; i < kTlbEntries; ++i) ctx_.tlb_read[i] = ctx_.tlb_write[i] = TlbEntry{};
    stats_.invalidations += cache_.size();
    cache_.clear();
    by_page_.clear();
    for (auto& fe : fast_) fe = FastEntry{};
    reset_pending_ = true; // the arena is reset outside of block execution
}

cpu::HaltInfo Jit::Step() {
    const cpu::HaltInfo h = interp_.Step();
    if (h.reason == cpu::Halt::None || h.reason == cpu::Halt::Svc) ++count_;
    ++stats_.interp_steps;
    return h;
}

cpu::HaltInfo Jit::Run(u64 max_steps) {
    u64 left = max_steps;
    while (left > 0) {
        if (reset_pending_) {
            cache_.clear();
            by_page_.clear();
            for (auto& fe : fast_) fe = FastEntry{};
            arena_.Reset();
            decoded_pool_.clear(); // no code that refers to it remains
            ++stats_.arena_resets;
            reset_pending_ = false;
        }
        const Compiled* c = Lookup(state().pc);
        if (!c || c->insts > left) { // no translation, or not enough budget left for the whole block
            const cpu::HaltInfo h = Step();
            if (h.reason != cpu::Halt::None) return h;
            --left;
            continue;
        }
        ctx_.stop = 0;
        ctx_.code_written = 0;
        ctx_.halt = cpu::HaltInfo{};
        ++stats_.block_runs;
        const u64 n = c->fn(&state(), &ctx_);
        count_ += n;
        left -= n;
        if (ctx_.halt.reason != cpu::Halt::None) return ctx_.halt;
    }
    cpu::HaltInfo h;
    h.reason = cpu::Halt::StepLimit;
    return h;
}

} // namespace nexus::jit
