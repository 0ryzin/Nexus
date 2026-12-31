// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS GPU command processor (Stage 2): GPFIFO entries, pushbuffer decoding and the host class's
// methods. Original NEXUS code written from NVIDIA's open-gpu-doc headers clb06f.h (GPFIFO entry
// and pushbuffer formats, host methods of MAXWELL_CHANNEL_GPFIFO_A) and cla26f.h (the Tegra
// SYNCPOINTA/B host methods, which clb06f.h does not list).
//
// Model: every channel has a queue. Submission appends to it and then runs all channels in turn
// until each has finished or waits (a semaphore acquire or syncpoint wait that is not satisfied yet);
// a waiting channel is retried on the next submission or when a host wait asks for progress.
// Execution is synchronous with the submitting thread: when Submit returns, everything that could
// run has run, so a fence whose work did not wait is already reached.
//
// Pushbuffer words (clb06f.h NVB06F_DMA_*): bits 31:29 SEC_OP: 1 incrementing method, 3
// non-incrementing, 4 immediate data (bits 28:16), 5 increment once, 7 end of segment; 0 and 2 use
// TERT_OP (bits 17:16) for the subdevice-mask and old-format forms, which NEXUS reports as gaps; the
// word 0 is a NOP. Bits 28:16 COUNT, 15:13 SUBCHANNEL, 11:0 method dword address.
#include <algorithm>
#include <cstdio>

#include "gpu/gpu.h"
#include "gpu/renderer.h"

namespace nexus::gpu {

Channel::Channel() = default;
Channel::~Channel() = default;


namespace {
std::string Hex(u64 v) {
    char b[24];
    std::snprintf(b, sizeof b, "0x%llx", static_cast<unsigned long long>(v));
    return b;
}

constexpr u32 kHostMethodsEnd = 0x100; // byte offsets below this are the host class's

// The Switch 2's host semaphores (clc56f.h SEM_*): address and payload in registers, then what to do.
// SEM_EXECUTE: OPERATION 2:0, RELEASE_WFI 20, PAYLOAD_SIZE 24 (64 bits), RELEASE_TIMESTAMP 25, REDUCTION 30:27, its sign 31.
Exec SemExecute(u32 v, Ctx& c) {
    const u64 addr = (u64{c.ch.sem[1] & 0xFF} << 32) | (c.ch.sem[0] & ~3u);
    const u32 op = v & 7, payload = c.ch.sem[2];
    const bool wide = v >> 24 & 1, timestamp = v >> 25 & 1;
    if (op == 1) {
        if (std::string e = c.gpu.BeforeSignal(c.as); !e.empty()) return c.Gap(e);
        if (!(wide ? semaphore::Release64(c.gpu, c.as, addr, u64{c.ch.sem[3]} << 32 | payload, timestamp) : semaphore::Release(c.gpu, c.as, addr, payload, timestamp)))
            return c.Gap("GPU channel error: semaphore release at unmapped GPU address " + Hex(addr));
        return Exec::Done;
    }
    if (op == 6) {
        const u32 what = v >> 27 & 0xF;
        if (wide || what > 7) return c.Gap("host semaphore reduction " + std::to_string(what) + (wide ? " of 64 bits" : ""));
        if (std::string e = c.gpu.Synchronise(c.as); !e.empty()) return c.Gap(e);
        if (!semaphore::Reduce(c.gpu, c.as, addr, payload, what, !(v >> 31))) return c.Gap("GPU channel error: semaphore reduction at unmapped GPU address " + Hex(addr));
        return Exec::Done;
    }
    if (op == 7) return c.Gap("host semaphore operation 7");
    static constexpr u32 kTest[6] = {semaphore::AcqEqual, 0, semaphore::AcqStrictGeq, semaphore::AcqCircularGeq, semaphore::AcqAnd, semaphore::AcqNor};
    return semaphore::Await(c, addr, wide ? u64{c.ch.sem[3]} << 32 | payload : payload, kTest[op], wide);
}

// The host class's methods (clb06f.h, cla26f.h for SYNCPOINTA/B).
Exec HostMethod(u32 method, u32 value, Ctx& c) {
    Channel& ch = c.ch;
    if (ch.ampere && method >= 0x05C && method <= 0x06C) { // SEM_ADDR_LO, _HI, SEM_PAYLOAD_LO, _HI, SEM_EXECUTE
        if (method == 0x06C) return SemExecute(value, c);
        ch.sem[(method - 0x05C) / 4] = value;
        return Exec::Done;
    }
    if (ch.ampere && (method == 0x02C || (method == 0x034 && (value >> 27 == 0xA || value >> 27 == 0x15 || value >> 27 == 0x16)))) return Exec::Done; // MEM_OP_B: an operand here; more TLB and cache care
    switch (method) {
    case 0x000: { // SET_OBJECT: NVCLASS 15:0, ENGINE 20:16 (0x1F: software engine)
        return c.Gap("SET_OBJECT is handled with the subchannel"); // (not reached: see Dispatch)
    }
    case 0x008: return Exec::Done; // NOP
    case 0x010: ch.semaphore_a = value; return Exec::Done; // SEMAPHOREA: offset upper 7:0
    case 0x014: ch.semaphore_b = value; return Exec::Done; // SEMAPHOREB: offset lower 31:2
    case 0x018: ch.semaphore_c = value; return Exec::Done; // SEMAPHOREC: payload
    case 0x01C: { // SEMAPHORED
        const u64 addr = (u64{ch.semaphore_a & 0xFF} << 32) | (ch.semaphore_b & ~3u);
        const u32 op = value & 0x1F, payload = ch.semaphore_c;
        const bool release_wfi_disabled = (value >> 20) & 1;
        (void)release_wfi_disabled; // execution is in order: there is nothing to wait for
        const bool four_byte = (value >> 24) & 1;
        const u32 reduction = (value >> 27) & 0xF;
        const bool is_unsigned = (value >> 31) & 1;
        switch (op) {
        case 1: case 4: case 8: // ACQUIRE (==), ACQ_GEQ, ACQ_AND
            return semaphore::Await(c, addr, payload, op == 1 ? semaphore::AcqEqual : op == 4 ? semaphore::AcqCircularGeq : semaphore::AcqAnd, false);
        case 2: // RELEASE: 16-byte form {payload, 0, timestamp} unless RELEASE_SIZE is 4 bytes
            if (std::string e = c.gpu.BeforeSignal(c.as); !e.empty()) return c.Gap(e);
            if (!semaphore::Release(c.gpu, c.as, addr, payload, !four_byte))
                return c.Gap("GPU channel error: semaphore release at unmapped GPU address " + Hex(addr));
            return Exec::Done;
        case 16: // REDUCTION
            if (reduction > 7) return c.Gap("host semaphore reduction " + std::to_string(reduction));
            if (!semaphore::Reduce(c.gpu, c.as, addr, payload, reduction, !is_unsigned))
                return c.Gap("GPU channel error: semaphore reduction at unmapped GPU address " + Hex(addr));
            return Exec::Done;
        default: return c.Gap("host SEMAPHORED operation " + Hex(op));
        }
    }
    case 0x020: return Exec::Done; // NON_STALL_INTERRUPT: no interrupt listener in NEXUS's driver model
    case 0x024: return Exec::Done; // FB_FLUSH: memory is coherent
    case 0x028: case 0x030: return Exec::Done; // MEM_OP_A, MEM_OP_C: operand for MEM_OP_B, MEM_OP_D
    // MEM_OP_D: OPERATION 31:27. MEM_OP_A/B are the earlier classes' names for the same methods; clb06f.h
    // says this class dropped them, but deko3d sends MEM_OP_B on the Switch at every flush.
    case 0x02C: case 0x034: {
        const u32 op = value >> 27;
        if (op == 5 || op == 6 || op == 9 || op == 0xD || op == 0xE || op == 0xF || op == 0x10) return Exec::Done; // membar, TLB/L2 maintenance: coherent
        return c.Gap("host MEM_OP_B/D operation " + Hex(op));
    }
    case 0x050: ch.reference = value; return Exec::Done; // SET_REFERENCE
    case 0x070: ch.syncpoint_payload = value; return Exec::Done; // SYNCPOINTA: payload
    case 0x074: { // SYNCPOINTB: OPERATION 1:0 (0 wait, 1 incr), WAIT_SWITCH 4, SYNCPT_INDEX 15:8 (cla26f.h)
        const u32 op = value & 3, id = (value >> 8) & 0xFF;
        if (!c.gpu.syncpoints.Valid(id)) return c.Gap("GPU channel error: SYNCPOINTB with syncpoint " + std::to_string(id));
        if (op == 1) {
            if (std::string e = c.gpu.BeforeSignal(c.as); !e.empty()) return c.Gap(e);
            c.gpu.Increment(c.as, id);
            return Exec::Done;
        }
        if (op == 0) return c.gpu.syncpoints.WillBeReached(id, ch.syncpoint_payload) ? Exec::Done : Exec::Blocked;
        return c.Gap("SYNCPOINTB operation " + std::to_string(op) + " (wait base)");
    }
    case 0x078: return Exec::Done; // WFI: execution is in order
    case 0x080: return Exec::Done; // YIELD
    default: return c.Gap(std::string("host method ") + MethodNameOf(ch.ampere ? 0xC56F : 0xB06F, method) + " (" + Hex(method) + ")");
    }
}

// One method write from the pushbuffer.
Exec Dispatch(u32 subchannel, u32 method, u32 value, Ctx& c) {
    Channel& ch = c.ch;
    // what the engine written last still holds back (a macro's parameters, a draw) happens before anything elsewhere
    Engine* const next = method < kHostMethodsEnd ? nullptr : ch.subchannels[subchannel];
    if (ch.last_engine && ch.last_engine != next) {
        if (const Exec r = ch.last_engine->EndOfSegment(c); r != Exec::Done) return r;
        ch.last_engine = nullptr;
    }
    if (method == 0) { // SET_OBJECT binds a class to the subchannel
        const u32 cls = value & 0xFFFF, engine = (value >> 16) & 0x1F;
        if (engine == 0x1F) return c.Gap("SET_OBJECT for the software engine");
        if (ch.ampere && !cls) { ch.subchannels[subchannel] = nullptr; return Exec::Done; } // nothing bound
        // One allocated class makes the graphics context, and with it every class of the engine can be bound: libnx and
        // Mesa allocate the 3D class only, and bind compute, 2D, copies and inline uploads as well.
        if (ch.classes.empty()) return c.Gap("GPU channel error: SET_OBJECT of class " + Hex(cls) + " on a channel that allocated none");
        auto& e = ch.engines[cls];
        if (!e) e = MakeEngine(cls);
        if (!e) return c.Gap("GPU class " + Hex(cls));
        ch.subchannels[subchannel] = e.get();
        return Exec::Done;
    }
    if (method < kHostMethodsEnd) return HostMethod(method, value, c);
    Engine* e = ch.subchannels[subchannel];
    if (!e && ch.ampere && subchannel == 2) { // (NVN2 sends its inline uploads here and binds nothing)
        auto& upload = ch.engines[0xA140];
        if (!upload) upload = MakeEngine(0xA140);
        ch.subchannels[subchannel] = e = upload.get();
    }
    if (!e) return c.Gap("GPU channel error: method " + Hex(method) + " on subchannel " + std::to_string(subchannel) + " with no object bound");
    ch.last_engine = e;
    return e->Write(method, value, c);
}
} // namespace

bool Gpu::RunQueued(std::string& gap) {
    bool any = false;
    struct InRun { bool& b; bool was = b; explicit InRun(bool& x) : b(x) { b = true; } ~InRun() { b = was; } } in(in_run_);
    for (bool progress = true; progress;) {
        progress = false;
        for (Channel* ch : channels_) {
            if (!ch->error.empty()) continue;
            bool p = false;
            if (RunChannel(*ch, gap, p) == Exec::Stop) {
                ch->error = gap;
                ch->stopped = true;
                return false;
            }
            progress |= p;
            any |= p;
            if (interrupt_.load(std::memory_order_relaxed)) return true; // (gpu_thread.cpp: this goes on later)
        }
    }
    polls_ = std::any_of(channels_.begin(), channels_.end(), [](const Channel* ch) { return ch->waiting.on && ch->error.empty(); });
    if (!any && !(renderer && renderer->Holds())) return true; // (it holds something: this was interrupted before)
    // the end of the submitted work: a synchronisation point for every channel
    for (Channel* ch : channels_)
        if (ch->address_space && ch->error.empty())
            if (std::string e = threaded() ? BeforeSignal(*ch->address_space, true) : Synchronise(*ch->address_space); !e.empty() && !LeaveOut(e)) {
                gap = e;
                ch->error = e;
                ch->stopped = true;
                return false;
            }
    if (!threaded() && renderer) while (renderer->Poll(~u64{0} >> 1)) {}
    return true;
}

std::string Gpu::Synchronise(AddressSpace& as) { return renderer ? renderer->Flush(as) : std::string(); }
std::string Gpu::BeforeSignal(AddressSpace& as, bool last) { return renderer ? renderer->Submit(as, last) : std::string(); }
void Gpu::Increment(AddressSpace& as, u32 id) {
    syncpoints.ToCome(id, 1);
    if (renderer && renderer->Later(as, 0, 0, [this, id] { syncpoints.ToCome(id, -1); syncpoints.Increment(id); })) return;
    syncpoints.ToCome(id, -1);
    syncpoints.Increment(id);
}

Exec Gpu::RunChannel(Channel& ch, std::string& gap, bool& progress) {
    const std::shared_ptr<AddressSpace> as = ch.address_space; // (kept while this runs)
    if (!as) return Exec::Done;
    Ctx c{*this, ch, *as, {}};
    auto stop = [&](std::string what) { gap = std::move(what); return Exec::Stop; };
    ch.push.words = 0; // (the CPU may have written since the last run)
    for (;;) {
        Channel::Push& p = ch.push;
        if (!p.active) {
            if (ch.queue.empty()) return Exec::Done;
            WorkItem w = ch.queue.front();
            if (Syncpoints::Valid(w.wait.id)) { // a fence this work waits for
                if (!syncpoints.WillBeReached(w.wait.id, w.wait.value)) return Exec::Blocked;
                ch.queue.pop_front();
                progress = true;
                continue;
            }
            if (w.increment_syncpoint) {
                ch.queue.pop_front();
                ch.parked.clear(); // (the end of what was sent together)
                if (std::string e = BeforeSignal(*as); !e.empty() && !LeaveOut(e)) return stop(e);
                Increment(*as, w.increment_syncpoint);
                progress = true;
                continue;
            }
            const GpfifoEntry& e = w.entry;
            if (e.conditional()) return stop("conditional GPFIFO fetch");
            if (e.words() == 0) {
                if (e.control_opcode() != 0) return stop("GPFIFO control entry opcode " + std::to_string(e.control_opcode()));
                ch.queue.pop_front();
                progress = true;
                continue;
            }
            if (p.count && e.address() != p.addr && p.method * 4 < 0x3800 && e.words() != p.count &&
                std::any_of(ch.queue.begin() + 1, ch.queue.end(), [&](const WorkItem& later) { return later.entry.words() && later.entry.address() == p.addr; })) {
                // the last entry cut a method, and this one is a call: the rest of the data comes at the old place later
                if (ch.parked.size() >= 8) ch.parked.erase(ch.parked.begin());
                ch.parked.push_back({p.addr, p.method, p.subchannel, p.count, p.mode});
                p.count = 0;
            }
            if (p.count) { p.at = p.writes = 0; p.words = 0; } // (goes on here)
            else {
                p = {};
                if (const auto k = std::find_if(ch.parked.begin(), ch.parked.end(), [&](const Channel::Parked& x) { return x.resume == e.address(); }); k != ch.parked.end()) {
                    p.method = k->method; p.subchannel = k->subchannel; p.count = k->count; p.mode = k->mode;
                    ch.parked.erase(k);
                }
            }
            p.active = true;
            p.addr = e.address();
            p.left = e.words();
            ch.queue.pop_front();
            progress = true;
        }
        // decode the segment
        while (p.left) {
            if (threaded() && (Lock().Wanted() || interrupt_.load(std::memory_order_relaxed)) && !Yield()) { gap.clear(); return Exec::Blocked; } // (nothing is under way)
            // A draw's counts that the card's own programs make, as the last parameters of a macro: perhaps nobody here needs to know them.
            if (p.count && p.left == p.count && p.left <= 5 && !p.words && renderer && ch.subchannels[p.subchannel] && renderer->OnTheCard(c.as, p.addr, u64{p.left} * 4)) {
                Exec r = Exec::Done;
                Engine& engine = *ch.subchannels[p.subchannel];
                const bool taken = p.method * 4 >= 0x3800 ? engine.TakeFromCard(p.method * 4, p.addr, p.left, c, r) : p.method * 4 == 0x1B4 && engine.TakeInline(p.addr, p.left, c, r);
                if (!taken && p.method * 4 < 0x3800) {
                    char b[160];
                    std::snprintf(b, sizeof b, "%u words of commands that a program of the graphics card makes are read by the processor, which waits for them: method 0x%x of class 0x%x", p.left, p.method * 4, engine.Class());
                    TellOnce(b);
                }
                if (taken) {
                    if (r == Exec::Stop) return stop(c.stop);
                    if (r == Exec::Blocked) return Exec::Blocked;
                    ch.methods_executed += p.left;
                    p.addr += 4 * p.left;
                    p.left = p.count = 0;
                    progress = true;
                    continue;
                }
            }
            u32 word = 0;
            if (p.addr < p.at || p.addr >= p.at + 4 * p.words || p.writes != c.as.writes()) {
                p.at = p.addr;
                p.writes = c.as.writes();
                p.words = std::min<u32>(p.left, static_cast<u32>(p.ahead.size()));
                const AddressSpace::Reading what(c.as, "lists of commands");
                if (!c.as.Read(p.addr, p.ahead.data(), u64{p.words} * 4)) p.words = 0; // (it may end inside: one by one)
            }
            if (p.words) word = p.ahead[(p.addr - p.at) / 4];
            else if (!c.as.Read(p.addr, &word, 4)) return stop("GPU channel error: pushbuffer read at unmapped GPU address " + Hex(p.addr));
            if (p.count) { // a data word for the current header
                const Exec r = Dispatch(p.subchannel, p.method * 4, word, c);
                if (r == Exec::Blocked) return Exec::Blocked;
                if (r == Exec::Stop) return stop(c.stop);
                ++ch.methods_executed;
                progress = true;
                --p.count;
                if (p.mode == 1) ++p.method;
                else if (p.mode == 3) { ++p.method; p.mode = 2; }
                p.addr += 4;
                --p.left;
                continue;
            }
            const u32 sec = word >> 29, count = (word >> 16) & 0x1FFF, sub = (word >> 13) & 7, method = word & 0xFFF;
            if (word == 0) { // NOP
            } else if (sec == 1 || sec == 3 || sec == 5) {
                p.method = method;
                p.subchannel = sub;
                p.count = count;
                p.mode = sec == 1 ? 1 : sec == 3 ? 2 : 3;
            } else if (sec == 4) { // immediate data
                const Exec r = Dispatch(sub, method * 4, count, c);
                if (r == Exec::Blocked) return Exec::Blocked;
                if (r == Exec::Stop) return stop(c.stop);
                ++ch.methods_executed;
            } else if (sec == 7) { // END_PB_SEGMENT
                p.left = 1;
            } else {
                // No command. The console would stop the whole channel, and the game with it; here the rest of this list is left out,
                // and told: what it would have drawn is missing, and the next list goes on.
                char what[320];
                std::snprintf(what, sizeof what, "%s: pushbuffer word %s (SEC_OP %u, TERT_OP %u) at %s, %u words before the end of its list, is no command; the one before it: method %s of subchannel %u, way %u. The rest of the list is left out",
                              "a list of commands is damaged", Hex(word).c_str(), sec, (word >> 16) & 3, Hex(p.addr).c_str(), p.left, Hex(p.method * 4).c_str(), p.subchannel, p.mode);
                TellOnce(what);
                p.left = 1;
            }
            p.addr += 4;
            --p.left;
            progress = true;
        }
        if (p.count) { // a list may end inside a method's data (a macro's parameters, a block of constants): it goes on in the next entry
            p.active = false;
            continue;
        }
        p.active = false;
        for (auto& [cls, e] : ch.engines) {
            const Exec r = e->EndOfSegment(c);
            if (r == Exec::Stop) return stop(c.stop);
        }
    }
}

} // namespace nexus::gpu
