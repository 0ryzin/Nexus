// SPDX-License-Identifier: GPL-3.0-or-later
// jit:u, for games that translate another machine's code. The game lends the service memory for the code and brings a plug-in (an
// NRO) that makes the code; the service runs the plug-in apart from the game. Here it runs on the reference interpreter in an
// address space of its own, in which only the three lent ranges of the game are seen, where the game has them.
//
// Commands, the plug-in's functions, their arguments and the order of the calls are interface facts taken from Lichii (GPL-3.0,
// commit ec988e1, after yuzu), which runs a game with them; libnx and switchbrew do not have them. Relocations: the ELF and
// AArch64 ABI documents. Assumed: the result code when the plug-in reports a failure. The plug-in's certificate (NRR) is not checked.
// Original NEXUS code.
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "cpu/a64_interp.h"
#include "horizon/services.h"
#include "horizon/table_service.h"
#include "kernel/kernel.h"
#include "kernel/memory_state.h"
#include "kernel/process.h"
#include "memory/address_space.h"

namespace nexus::horizon {
namespace {
using kernel::Result;
constexpr Result kPluginFailed{177, 1};         // (assumed)
constexpr u64 kPluginBase = u64{1} << 40;       // above every address a game can have
constexpr u64 kStack = 0x100000;
constexpr u64 kMostSteps = 2'000'000'000;       // of one call; a plug-in that needs more is taken as hung

struct Range { u64 offset = 0, size = 0; };
struct Configuration { Range user_rx, user_ro, transfer, sys_rx, sys_ro; }; // the plug-in's view: where each range is

// What the plug-in sees: its own memory, and the ranges the game lent.
class PluginMemory final : public GuestMemory {
public:
    explicit PluginMemory(std::shared_ptr<kernel::Process> p) : process_(std::move(p)) {}
    mem::AddressSpace own{48};
    std::vector<Range> lent;

    MemFault Read(u64 a, void* dst, size_t n, Access kind = Access::Read) override {
        if (a >= kPluginBase) return own.Read(a, dst, n, kind);
        return kind == Access::Execute ? MemFault::Permission : Game(a, n, [&](u8* host, size_t at, size_t m) { std::memcpy(static_cast<u8*>(dst) + at, host, m); }, false);
    }
    MemFault Write(u64 a, const void* src, size_t n) override {
        if (a >= kPluginBase) return own.Write(a, src, n);
        return Game(a, n, [&](u8* host, size_t at, size_t m) { std::memcpy(host, static_cast<const u8*>(src) + at, m); }, true);
    }
    MemFault CompareExchange(u64 a, const void* expected, const void* desired, size_t n, bool& stored) override {
        if (a >= kPluginBase) return own.CompareExchange(a, expected, desired, n, stored);
        u8 now[16];
        stored = false;
        if (n > sizeof now) return MemFault::Alignment;
        if (MemFault f = Read(a, now, n); f != MemFault::None) return f;
        if (std::memcmp(now, expected, n)) return MemFault::None;
        stored = true;
        return Write(a, desired, n);
    }

private:
    // The bytes of the game, page by page: the game itself cannot write them now (they are lent, or code), the service can.
    template <typename F> MemFault Game(u64 a, size_t n, F&& copy, bool write) {
        if (std::none_of(lent.begin(), lent.end(), [&](const Range& r) { return a >= r.offset && n <= r.size && a - r.offset <= r.size - n; })) return MemFault::Unmapped;
        for (size_t done = 0; done < n;) {
            const u64 at = a + done;
            const size_t m = std::min<size_t>(n - done, mem::kPageSize - (at & mem::kPageMask));
            const std::span<u8> host = process_->memory->HostSpan(at, m, mem::PermNone);
            if (host.empty()) return MemFault::Unmapped;
            copy(host.data(), done, m);
            done += m;
        }
        if (write) process_->memory->NotifyWrite(a, n); // (translated code of these bytes is out of date)
        return MemFault::None;
    }
    std::shared_ptr<kernel::Process> process_;
};

class Plugin {
public:
    explicit Plugin(std::shared_ptr<kernel::Process> p) : memory(std::move(p)), cpu_(memory) {}
    PluginMemory memory;
    std::string error; // why the last call ended before its return

    std::string Load(const std::vector<u8>& nro) {
        u32 head[4] = {}, seg[7] = {}; // from 0x10: magic, version, size, flags; text, rodata, data (offset, size), bss
        if (nro.size() < 0x80) return "no NRO";
        std::memcpy(head, &nro[0x10], sizeof head);
        std::memcpy(seg, &nro[0x20], sizeof seg);
        if (head[0] != 0x304F524E || head[2] > nro.size()) return "no NRO";
        const u64 image = (u64{head[2]} + seg[6] + mem::kPageMask) & ~u64{mem::kPageMask};
        if (!image || image > (256u << 20)) return "an NRO of that size";
        if (memory.own.MapNew(kPluginBase, image, mem::PermRW) != mem::Result::Ok || memory.own.Write(kPluginBase, nro.data(), head[2]) != MemFault::None) return "no room for it";
        if (std::string e = Relocate(image); !e.empty()) return e;
        for (int s = 0; s < 3; ++s) {
            if ((seg[s * 2] | seg[s * 2 + 1]) & mem::kPageMask || u64{seg[s * 2]} + seg[s * 2 + 1] > image) return "a segment out of place";
            if (s < 2 && seg[s * 2 + 1]) memory.own.Protect(kPluginBase + seg[s * 2], seg[s * 2 + 1], s ? mem::PermR : mem::PermRX);
        }
        // what the plug-in calls from outside: SVC n, RET for each
        helpers_ = kPluginBase + image + mem::kPageSize;
        u32 code[kHelpers * 2];
        for (u32 k = 0; k < kHelpers; ++k) { code[k * 2] = 0xD4000001 | (kSvc + k) << 5; code[k * 2 + 1] = 0xD65F03C0; }
        memory.own.MapNew(helpers_, mem::kPageSize, mem::PermRW);
        memory.own.Write(helpers_, code, sizeof code);
        memory.own.Protect(helpers_, mem::kPageSize, mem::PermRX);
        stack_ = helpers_ + 2 * mem::kPageSize;
        memory.own.MapNew(stack_, kStack, mem::PermRW);
        room_ = used_ = heap_ = stack_ + kStack + mem::kPageSize;
        return "";
    }
    u64 Symbol(const std::string& name) const { auto it = symbols_.find(name); return it == symbols_.end() ? 0 : it->second; }
    u64 Resolver() const { return Helper(kResolve); }

    // Values for the next call, at addresses the plug-in can use. They are gone after Forget().
    u64 Put(const void* data, size_t n) {
        const u64 at = used_, need = (std::max<u64>(n, 1) + 15) & ~u64{15};
        if (at + need > room_) {
            const u64 more = (at + need - room_ + mem::kPageMask) & ~u64{mem::kPageMask};
            memory.own.MapNew(room_, more, mem::PermRW);
            room_ += more;
        }
        used_ += need;
        if (n) memory.own.Write(at, data, n);
        return at;
    }
    template <typename T> u64 Put(const T& v) { return Put(&v, sizeof v); }
    template <typename T> T Get(u64 at) { T v{}; memory.own.Read(at, &v, sizeof v); return v; }
    void Forget() { used_ = heap_; }

    // Calls a function (AAPCS64: eight arguments in registers, the others on the stack). False: `error`.
    bool Call(u64 function, const std::vector<u64>& args, u64* result = nullptr) {
        cpu::State& s = cpu_.state();
        const size_t beyond = args.size() > 8 ? args.size() - 8 : 0;
        s.sp = (stack_ + kStack - beyond * 8) & ~u64{15};
        for (size_t k = 0; k < args.size(); ++k)
            if (k < 8) s.x[k] = args[k]; else memory.own.Write(s.sp + (k - 8) * 8, &args[k], 8);
        s.x[30] = Helper(kReturn);
        s.pc = function;
        for (const u64 end = cpu_.instructions() + kMostSteps; cpu_.instructions() < end;) {
            const cpu::HaltInfo h = cpu_.Run(end - cpu_.instructions());
            if (h.reason == cpu::Halt::Svc) {
                const u32 which = h.imm - kSvc;
                if (which == kReturn) { if (result) *result = s.x[0]; return true; }
                if (which < kHelpers && Help(which)) continue;
                if (error.empty()) error = which < kHelpers ? "the plug-in gave up (" + last_ + ")" : "the plug-in asked the console for system call " + std::to_string(h.imm);
                return false;
            }
            char at[80];
            std::snprintf(at, sizeof at, " at 0x%llx, address 0x%llx", static_cast<unsigned long long>(s.pc - kPluginBase), static_cast<unsigned long long>(h.addr));
            error = h.reason == cpu::Halt::StepLimit ? "the plug-in does not come back" : std::string("the plug-in: ") + (h.reason == cpu::Halt::MemoryFault ? "a memory fault" : *h.what ? h.what : "an instruction that does not exist") + at;
            return false;
        }
        error = "the plug-in does not come back";
        return false;
    }

private:
    enum : u32 { kReturn, kResolve, kMemcpy, kMemmove, kMemset, kPanic, kHelpers, kSvc = 0x700 };
    u64 Helper(u32 k) const { return helpers_ + k * 8; }
    std::string Text(u64 at) {
        std::string s;
        for (char ch; s.size() < 512 && memory.Read(at++, &ch, 1) == MemFault::None && ch;) s += ch;
        return s;
    }
    bool Help(u32 which) {
        cpu::State& s = cpu_.state();
        const u64 n = s.x[2];
        if (which == kResolve) { // the address of a function by its name
            const std::string name = Text(s.x[0]);
            const std::map<std::string, u32> known = {{"memcpy", kMemcpy}, {"memmove", kMemmove}, {"memset", kMemset}};
            const auto it = known.find(name);
            s.x[0] = Helper(it == known.end() ? kPanic : it->second);
            if (it == known.end()) last_ = "it has " + (last_.empty() ? name : name + ", " + last_).substr(0, 300); // named if it is ever called
            return true;
        }
        if (which == kPanic || n > (256u << 20)) return false;
        std::vector<u8> b(static_cast<size_t>(n), static_cast<u8>(s.x[1]));
        if (which != kMemset && n && memory.Read(s.x[1], b.data(), b.size()) != MemFault::None) { error = "the plug-in copies from memory it does not have"; return false; }
        if (n && memory.Write(s.x[0], b.data(), b.size()) != MemFault::None) { error = "the plug-in writes to memory it does not have"; return false; }
        return true;
    }
    std::string Relocate(u64 image) {
        auto word = [&](u64 at) { return Get<u32>(kPluginBase + at); };
        auto quad = [&](u64 at) { return Get<u64>(kPluginBase + at); };
        const u64 mod = word(4);
        if (mod + 8 > image || word(mod) != 0x30444F4D) return "an NRO without its module header";
        std::map<u64, u64> d;
        for (u64 at = mod + static_cast<u64>(static_cast<i64>(static_cast<i32>(word(mod + 4)))); at + 16 <= image && quad(at); at += 16) d[quad(at)] = quad(at + 8);
        const u64 strings = d[5], table = d[6], end = d.count(4) ? table + u64{word(d[4] + 4)} * 24 : strings; // (DT_HASH counts them; else they end where the names begin)
        auto name = [&](u32 at) { return Text(kPluginBase + strings + at); };
        if (table) for (u64 at = table + 24; at + 24 <= std::min(end, image); at += 24)
            if (word(at + 4) >> 16) if (const std::string s = name(word(at)); !s.empty()) symbols_[s] = kPluginBase + quad(at + 8);
        auto relocate = [&](u64 from, u64 size) -> std::string {
            for (u64 at = from; at + 24 <= from + size && at + 24 <= image; at += 24) {
                const u64 where = quad(at), info = quad(at + 8), add = quad(at + 16);
                const u32 type = static_cast<u32>(info);
                if (where + 8 > image) return "a relocation out of place";
                u64 v = kPluginBase + add;
                if (type == 257 || type == 1025 || type == 1026) { // ABS64, GLOB_DAT, JUMP_SLOT: a symbol of its own (else 0: the plug-in resolves it itself)
                    const u64 sym = table + (info >> 32) * 24;
                    v = sym + 24 <= image && word(sym + 4) >> 16 ? kPluginBase + quad(sym + 8) + add : 0;
                } else if (type != 1027) return "relocation type " + std::to_string(type);
                memory.own.Write(kPluginBase + where, &v, 8);
            }
            return "";
        };
        if (std::string e = relocate(d[7], d[8]); !e.empty()) return e;   // DT_RELA, DT_RELASZ
        if (std::string e = relocate(d[23], d[2]); !e.empty()) return e;  // DT_JMPREL, DT_PLTRELSZ
        u64 next = 0;
        auto add = [&](u64 where) { if (where + 8 <= image) { const u64 v = quad(where) + kPluginBase; memory.own.Write(kPluginBase + where, &v, 8); } };
        for (u64 at = d[36], stop = d[36] + d[35]; at + 8 <= std::min(stop, image); at += 8) { // DT_RELR, DT_RELRSZ: addresses, and bit maps of the 63 words after
            const u64 e = quad(at);
            if (!(e & 1)) { add(e); next = e + 8; continue; }
            for (u64 bits = e >> 1, k = 0; bits; bits >>= 1, ++k) if (bits & 1) add(next + k * 8);
            next += 63 * 8;
        }
        return "";
    }

    cpu::Interpreter cpu_;
    std::map<std::string, u64> symbols_;
    std::string last_ = "";
    u64 helpers_ = 0, stack_ = 0, heap_ = 0, used_ = 0, room_ = 0;
};

// The code memory seen by the game, for as long as the environment lives.
struct View {
    std::shared_ptr<kernel::Process> process;
    std::shared_ptr<kernel::CodeMemory> code;
    Range at;
    View() = default;
    View(const View&) = delete;
    View& operator=(const View&) = delete;
    bool Map(std::shared_ptr<kernel::Process> p, std::shared_ptr<kernel::CodeMemory> m, u64 size, u8 perm) {
        if (size != m->size || m->mapped[1]) return false;
        mem::AddressSpace& s = *p->memory;
        // the first room, with a page left free on both sides
        for (u64 a = 0x8000000; a + size + 2 * mem::kPageSize < s.limit();) {
            const mem::RegionInfo r = s.QueryRegion(a);
            const u64 end = r.base + r.size;
            const bool reserved = Overlaps(*p, a, size + 2 * mem::kPageSize);
            if (!r.mapped && !reserved && end - a >= size + 2 * mem::kPageSize) {
                if (s.Alias(a + mem::kPageSize, m->address, size, perm, kernel::memstate::TagOf(kernel::memstate::GeneratedCode, 0)) != mem::Result::Ok) return false;
                process = std::move(p);
                code = std::move(m);
                code->mapped[1] = true;
                at = {a + mem::kPageSize, size};
                return true;
            }
            a = !r.mapped && reserved ? std::min(end, a + 0x200000) : end;
        }
        return false;
    }
    ~View() {
        if (!code) return;
        process->memory->Unmap(at.offset, at.size);
        code->mapped[1] = false;
    }
    static bool Overlaps(const kernel::Process& p, u64 a, u64 n) { // the regions the kernel gives out itself
        for (const auto* r : {&p.layout.alias, &p.layout.heap, &p.layout.stack, &p.layout.tls})
            if (a < r->base + r->size && r->base < a + n) return true;
        return false;
    }
};

struct Environment {
    View rx, ro;
    Configuration config;
    std::shared_ptr<kernel::KObject> transfer; // keeps the memory lent
    std::unique_ptr<Plugin> plugin;
    u64 generate = 0, control = 0;
};

std::shared_ptr<kernel::ServiceObject> MakeEnvironment(std::shared_ptr<Environment> e) {
    auto s = std::make_shared<TableService>("jit:IJitEnvironment");
    auto failed = [e](CmifContext& c) { return c.Gap("jit:u: " + std::exchange(e->plugin->error, "")); };
    s->On(0, [e, failed](CmifContext& c) { // GenerateCode(u32 data size, u64 command, two ranges, 0x20 bytes) + a buffer in, one out -> s32, two ranges
        u32 data_size = 0;
        u64 command = 0;
        Range r[2];
        std::array<u64, 4> data{};
        std::vector<u8> in;
        if (!e->plugin) return c.Gap("jit:u: GenerateCode without a plug-in");
        if (!c.In(0, data_size) || !c.In(8, command) || !c.In(0x10, r) || !c.In(0x30, data)) return c.Gap("jit:u: GenerateCode: arguments");
        c.ReadInBuffer(0, in, true);
        std::vector<u8> out(static_cast<size_t>(std::min<u64>(c.OutBufferSize(0), 64u << 20)));
        Plugin& p = *e->plugin;
        p.Forget();
        const u64 ret = p.Put(u64{0}), in0 = p.Put(r[0]), in1 = p.Put(r[1]), out0 = p.Put(Range{r[0].offset, 0}), out1 = p.Put(Range{r[1].offset, 0});
        const u64 input = p.Put(in.data(), in.size()), output = p.Put(out.data(), out.size()), more = p.Put(data), config = p.Put(e->config);
        if (!p.Call(e->generate, {ret, out0, out1, config, command, input, in.size(), in0, in1, more, data_size, output, out.size()})) return failed(c);
        if (const i32 v = p.Get<i32>(ret); v) { c.kernel.Trace("jit:u: the plug-in's GenerateCode says " + std::to_string(v)); c.result = kPluginFailed; return kReplied; }
        if (!out.empty()) {
            p.memory.own.Read(output, out.data(), out.size());
            if (!c.WriteOutBuffer(0, out.data(), out.size(), nullptr)) return c.Gap("jit:u: GenerateCode: buffer");
        }
        c.Out<u64>(0); // (s32 result and padding)
        c.Out(p.Get<Range>(out0));
        c.Out(p.Get<Range>(out1));
        return kReplied;
    });
    s->On(1, [e, failed](CmifContext& c) { // Control(u64 command) + a buffer in, one out -> s32
        u64 command = 0, value = 0;
        std::vector<u8> in;
        if (!e->plugin) return c.Gap("jit:u: Control without a plug-in");
        if (!c.In(0, command)) return c.Gap("jit:u: Control: arguments");
        c.ReadInBuffer(0, in, true);
        std::vector<u8> out(static_cast<size_t>(std::min<u64>(c.OutBufferSize(0), 64u << 20)));
        Plugin& p = *e->plugin;
        p.Forget();
        const u64 ret = p.Put(u64{0}), config = p.Put(e->config), input = p.Put(in.data(), in.size()), output = p.Put(out.data(), out.size());
        if (!p.Call(e->control, {ret, config, command, input, in.size(), output, out.size()}, &value)) return failed(c);
        const i32 v = p.Get<i32>(ret);
        if (value || v) { c.kernel.Trace("jit:u: the plug-in's Control says " + std::to_string(v)); c.result = kPluginFailed; return kReplied; }
        if (!out.empty()) {
            p.memory.own.Read(output, out.data(), out.size());
            if (!c.WriteOutBuffer(0, out.data(), out.size(), nullptr)) return c.Gap("jit:u: Control: buffer");
        }
        c.Out<i32>(v);
        return kReplied;
    });
    s->On(1000, [e, failed](CmifContext& c) { // LoadPlugin(u64 size of the transfer memory, its handle) + NRR, NRO
        u64 size = 0;
        std::vector<u8> nro;
        auto tm = c.in_copy.empty() ? nullptr : std::dynamic_pointer_cast<kernel::TransferMemory>(c.in_copy[0]);
        if (!c.In(0, size) || !tm || size > tm->size || !c.ReadInBuffer(1, nro, true)) return c.Gap("jit:u: LoadPlugin: arguments");
        e->transfer = tm;
        e->config.transfer = {tm->address, size};
        auto p = std::make_unique<Plugin>(e->rx.process);
        if (std::string why = p->Load(nro); !why.empty()) return c.Gap("jit:u: the plug-in cannot be loaded: " + why);
        p->memory.lent = {e->config.sys_rx, e->config.sys_ro, e->config.transfer};
        auto f = [&q = *p](const char* n) { return q.Symbol(std::string("nnjitplugin") + n); };
        e->generate = f("GenerateCode");
        e->control = f("Control");
        const u64 version = f("GetVersion"), configure = f("Configure"), prepared = f("OnPrepared");
        if (!e->generate || !e->control || !version || !configure || !prepared) return c.Gap("jit:u: the plug-in lacks one of its functions");
        e->plugin = std::move(p);
        Plugin& q = *e->plugin;
        u64 v = 0;
        if (const u64 init = q.Symbol("_init"); init && !q.Call(init, {})) return failed(c);
        if (!q.Call(version, {}, &v)) return failed(c);
        if (v > 1) return c.Gap("jit:u: a plug-in of version " + std::to_string(v));
        if (const u64 resolve = f("ResolveBasicSymbols"); resolve && !q.Call(resolve, {q.Resolver()})) return failed(c);
        if (const u64 diagnostics = f("SetupDiagnostics"); diagnostics && !q.Call(diagnostics, {0, q.Put(q.Resolver())})) return failed(c);
        if (!q.Call(configure, {q.Put(u64{0})})) return failed(c); // (flags it may set; nothing here depends on them)
        if (!q.Call(prepared, {q.Put(e->config)})) return failed(c);
        return kReplied;
    });
    s->On(1001, [e](CmifContext& c) { c.Out<u64>(e->config.user_rx.offset); c.Out<u64>(e->config.user_ro.offset); return kReplied; }); // GetCodeAddress
    return s;
}

std::shared_ptr<kernel::ServiceObject> MakeJit() {
    auto s = std::make_shared<TableService>("jit:u");
    s->On(0, [](CmifContext& c) { // CreateJitEnvironment(u64, u64 sizes; process, code memory to run, code memory to read)
        u64 size[2] = {};
        auto at = [&](size_t k) { return k < c.in_copy.size() ? c.in_copy[k] : nullptr; };
        auto p = std::dynamic_pointer_cast<kernel::Process>(at(0));
        auto rx = std::dynamic_pointer_cast<kernel::CodeMemory>(at(1)), ro = std::dynamic_pointer_cast<kernel::CodeMemory>(at(2));
        if (!c.In(0, size) || !p || !rx || !ro) return c.Gap("jit:u: CreateJitEnvironment: arguments");
        if (rx->owner.lock() != p || ro->owner.lock() != p) return c.Gap("jit:u: code memory of another process");
        auto e = std::make_shared<Environment>();
        if (!e->rx.Map(p, rx, size[0], mem::PermRX) || !e->ro.Map(p, ro, size[1], mem::PermR)) return c.Gap("jit:u: the code memory cannot be mapped");
        e->config.user_rx = e->config.sys_rx = e->rx.at;
        e->config.user_ro = e->config.sys_ro = e->ro.at;
        c.out_objects.push_back(MakeEnvironment(e));
        return kReplied;
    });
    return s;
}
} // namespace

void RegisterJitService(kernel::Kernel& k) {
    k.RegisterService("jit:u", MakeJit);
}

} // namespace nexus::horizon
