// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS runtime (Stage 2). Original NEXUS code.
#include "runtime/runtime.h"

#include <cstdio>
#include <random>

#include "horizon/services.h"
#include "kernel/memory_state.h"
#include "loader/nro.h"

namespace nexus::runtime {

namespace {
constexpr u64 kMainStackSize = 0x100000;    // 1 MiB (NEXUS default when no NPDM gives one)
constexpr i32 kMainThreadPriority = 44;     // NEXUS default when no NPDM gives one
constexpr u64 kTotalMemory = 0xC0000000;    // 3 GiB budget for svcGetInfo TotalMemorySize (NEXUS default)
} // namespace

Runtime::Runtime(const LaunchOptions& opt) {
    kernel::KernelOptions ko;
    ko.slice_instructions = opt.slice_instructions;
    ko.use_jit = opt.use_jit;
    ko.random_seed = opt.random_seed ? opt.random_seed : (static_cast<u64>(std::random_device{}()) << 32) ^ std::random_device{}();
    kernel_ = std::make_unique<kernel::Kernel>(ko);
    horizon::RegisterServices(*kernel_);
}

// A 39-bit address space with 2 MiB-aligned, non-overlapping regions. Horizon randomises these
// (ASLR) and reports them through svcGetInfo, which is all guest code may rely on; these fixed
// values are NEXUS's choice for deterministic runs.
kernel::Layout Runtime::DefaultLayout39() {
    kernel::Layout l;
    l.address_bits = 39;
    l.code = {0x0008000000, 0x0080000000};
    l.alias = {0x1000000000, 0x1000000000};
    l.heap = {0x2000000000, 0x0180000000};
    l.stack = {0x3000000000, 0x0080000000};
    l.tls = {0x3800000000, 0x0010000000};
    return l;
}

kernel::Layout Runtime::DefaultLayout32() {
    kernel::Layout l;
    l.address_bits = 32;
    l.code = {0x00200000, 0x3FE00000};
    l.alias = {0x40000000, 0x40000000};
    l.heap = {0x80000000, 0x40000000};
    l.stack = {0xC0000000, 0x20000000};
    l.tls = {0xE0000000, 0x01000000};
    return l;
}

std::string Runtime::LoadNro(std::span<const u8> file, const std::string& name, bool aarch32) {
    loader::NroInfo nro;
    if (std::string e = loader::ParseNro(file, nro); !e.empty()) return "NRO: " + e;
    kernel::Capabilities caps;
    caps.allowed_svcs.set(); // homebrew: no NPDM to restrict it
    const kernel::Layout layout = aarch32 ? DefaultLayout32() : DefaultLayout39();
    process_ = kernel_->CreateProcess(name, layout, caps, 0, kTotalMemory);
    auto& k = *kernel_;
    auto& p = *process_;
    const u64 base = layout.code.base;
    namespace ms = kernel::memstate;
    struct Seg { u32 off, size; u32 state; u8 perm; };
    const u64 rw_size = static_cast<u64>(nro.data_size) + nro.bss_size;
    const Seg segs[3] = {{nro.text_offset, nro.text_size, ms::Code, mem::PermRX},
                         {nro.ro_offset, nro.ro_size, ms::Code, mem::PermR},
                         {nro.data_offset, static_cast<u32>(rw_size), ms::CodeData, mem::PermRW}};
    for (const Seg& s : segs) {
        if (!s.size) continue;
        if (kernel::Result r = k.MapNew(p, base + s.off, s.size, s.state, mem::PermRW); !r.ok()) return "mapping a segment failed";
        const u64 file_bytes = s.off == nro.data_offset ? nro.data_size : s.size;
        if (file_bytes) p.memory->Write(base + s.off, file.data() + s.off, file_bytes);
        p.memory->Protect(base + s.off, s.size, s.perm);
    }
    // Main thread: stack at the top of a 1 MiB Stack mapping; X0/R0 = 0, X1/R1 = its own handle.
    const u64 stack_base = layout.stack.base;
    if (!k.MapNew(p, stack_base, kMainStackSize, ms::Stack, mem::PermRW).ok()) return "mapping the main stack failed";
    std::shared_ptr<kernel::Thread> t;
    kernel::Handle h = 0;
    if (kernel::Result r = k.CreateThread(p, base, 0, stack_base + kMainStackSize, kMainThreadPriority, 0, &t, &h); !r.ok())
        return "creating the main thread failed";
    t->context.x[1] = h;
    k.StartThread(*t);
    k.Trace("loader: " + name + " loaded at 0x" + [](u64 v) { char b[20]; std::snprintf(b, sizeof b, "%llx", (unsigned long long)v); return std::string(b); }(base) +
            " (text " + std::to_string(nro.text_size) + ", ro " + std::to_string(nro.ro_size) + ", data " +
            std::to_string(nro.data_size) + ", bss " + std::to_string(nro.bss_size) + " bytes)");
    return "";
}

} // namespace nexus::runtime
