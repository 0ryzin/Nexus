// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS runtime (Stage 2). Original NEXUS code.
#include "runtime/runtime.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <random>

#include "horizon/services.h"
#include "fs/nca.h"
#include "fs/partition.h"
#include "kernel/memory_state.h"
#include "loader/npdm.h"
#include "loader/nro.h"
#include "loader/nso.h"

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
    auto cfg = std::make_shared<horizon::HostConfig>();
    cfg->sd_root = opt.sd_root;
    cfg->save_root = opt.save_root;
    cfg->renderer = opt.renderer;
    cfg->present = opt.present;
    cfg->audio = opt.audio;
    cfg->input = opt.input;
    cfg->romfs = [this](u64 program_id) -> fs::StoragePtr {
        return process_ && process_->program_id == program_id ? romfs_ : nullptr;
    };
    horizon::RegisterServices(*kernel_, cfg);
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

namespace {
std::string Hex(u64 v) { char b[24]; std::snprintf(b, sizeof b, "0x%llx", static_cast<unsigned long long>(v)); return b; }
} // namespace

std::string Runtime::StartMainThread(u64 entry, u64 stack_size, i32 priority, i32 core) {
    auto& k = *kernel_;
    auto& p = *process_;
    namespace ms = kernel::memstate;
    u64 sp = 0; // NPDM stack size 0: the kernel starts the thread with sp = 0 (switchbrew NPDM)
    if (stack_size) {
        const u64 stack_base = p.layout.stack.base;
        if (!k.MapNew(p, stack_base, stack_size, ms::Stack, mem::PermRW).ok()) return "mapping the main stack failed";
        sp = stack_base + stack_size;
    }
    std::shared_ptr<kernel::Thread> t;
    kernel::Handle h = 0;
    if (kernel::Result r = k.CreateThread(p, entry, 0, sp, priority, core, &t, &h); !r.ok()) return "creating the main thread failed";
    t->context.x[1] = h;
    k.StartThread(*t);
    return "";
}

std::string Runtime::LoadExeFs(const std::map<std::string, std::vector<u8>>& files, const std::string& name) {
    auto npdm_file = files.find("main.npdm");
    if (npdm_file == files.end()) return "ExeFS without main.npdm";
    loader::Npdm npdm;
    if (std::string e = loader::ParseNpdm(npdm_file->second, npdm); !e.empty()) return "main.npdm: " + e;
    kernel::Layout layout;
    switch (npdm.address_space) {
    case 3: layout = DefaultLayout39(); break;
    case 0: case 2: layout = DefaultLayout32(); break; // (the "no reserved" variant differs only above 0x40000000 in Horizon's map)
    default: return "process address space type " + std::to_string(npdm.address_space) + " is not implemented in NEXUS yet";
    }
    if (!npdm.is_64bit && layout.address_bits != 32) return "a 32-bit program in a 64-bit address space";
    kernel::Capabilities caps;
    caps.allowed_svcs = npdm.svcs;
    if (npdm.has_thread_info) {
        caps.highest_priority = npdm.highest_priority;
        caps.lowest_priority = npdm.lowest_priority;
        u64 mask = 0;
        for (u32 c = npdm.min_core; c <= npdm.max_core && c < 64; ++c) mask |= u64{1} << c;
        caps.core_mask = mask;
    }
    if (npdm.handle_table_size) caps.handle_table_size = npdm.handle_table_size;
    caps.default_core = npdm.main_core;
    process_ = kernel_->CreateProcess(name.empty() ? npdm.name : name, layout, caps, npdm.program_id, kTotalMemory);
    auto& k = *kernel_;
    auto& p = *process_;
    namespace ms = kernel::memstate;
    static const char* const kOrder[] = {"rtld", "main", "subsdk0", "subsdk1", "subsdk2", "subsdk3", "subsdk4",
                                         "subsdk5", "subsdk6", "subsdk7", "subsdk8", "subsdk9", "sdk"};
    if (!files.count("main")) return "ExeFS without a main module";
    u64 at = layout.code.base, entry = 0;
    for (const char* mod : kOrder) {
        auto f = files.find(mod);
        if (f == files.end()) continue;
        loader::NsoImage img;
        if (std::string e = loader::LoadNso(f->second, img); !e.empty()) return std::string(mod) + ": " + e;
        const u64 size = img.ImageSize();
        if (!layout.code.Contains(at, size)) return std::string(mod) + ": does not fit the code region";
        const u64 ro = img.ro.memory_offset, data = img.data.memory_offset;
        struct Range { u64 off, size; u32 state; u8 perm; const loader::NsoSegment* seg; };
        const Range ranges[3] = {{0, ro, ms::Code, mem::PermRX, &img.text}, {ro, data - ro, ms::Code, mem::PermR, &img.ro},
                                 {data, size - data, ms::CodeData, mem::PermRW, &img.data}};
        for (const Range& r : ranges) {
            if (!r.size) continue;
            if (!k.MapNew(p, at + r.off, r.size, r.state, mem::PermRW).ok()) return std::string(mod) + ": mapping failed";
            p.memory->Write(at + r.off, r.seg->data.data(), r.seg->data.size());
            p.memory->Protect(at + r.off, r.size, r.perm);
        }
        k.Trace(std::string("loader: ") + mod + " loaded at " + Hex(at) + " (" + Hex(size) + " bytes)");
        if (!entry) entry = at;
        at += size;
    }
    return StartMainThread(entry, npdm.main_stack_size, npdm.main_priority, npdm.main_core);
}

namespace {
// Adds the title keys of the common tickets in a PFS0/HFS0 (NSP or XCI partition). Ticket layout
// (switchbrew Ticket, RSA-2048 signature type 0x10004): the data starts at 0x140; title key block
// at 0x180 (a common ticket's first 16 bytes are the title key encrypted with titlekek); title key
// type at 0x281 (0 common, 1 personalized); rights id at 0x2A0.
std::string AddTickets(const fs::Partition& part, fs::KeySet& keys) {
    for (const auto& e : part.entries()) {
        if (e.name.size() < 4 || e.name.substr(e.name.size() - 4) != ".tik") continue;
        u8 t[0x2C0];
        auto st = part.OpenFile(e);
        if (!st || st->Size() < sizeof t || !st->Read(0, t, sizeof t)) return "ticket " + e.name + " unreadable";
        u32 sig;
        std::memcpy(&sig, t, 4);
        if (sig != 0x10004) return "ticket " + e.name + ": signature type other than RSA-2048/SHA-256 is not implemented";
        if (t[0x281] != 0) return "ticket " + e.name + ": personalized tickets are not supported (they need the console's own keys)";
        fs::RightsId r;
        AesKey k;
        std::memcpy(r.data(), t + 0x2A0, 16);
        std::memcpy(k.data(), t + 0x180, 16);
        keys.AddTitleKey(r, k);
    }
    return "";
}
} // namespace

std::string Runtime::LoadContent(fs::StoragePtr file, fs::KeySet& keys, const std::string& name) {
    if (!file) return "content unreadable";
    u8 magic[4] = {}, head[4] = {};
    file->Read(0, magic, 4);
    if (file->Size() >= 0x104) file->Read(0x100, head, 4);
    std::vector<fs::StoragePtr> ncas;
    if (!std::memcmp(magic, "PFS0", 4) || !std::memcmp(head, "HEAD", 4)) {
        fs::Partition part;
        if (!std::memcmp(head, "HEAD", 4)) { // XCI: root HFS0 at the offset in the header (0x130), its "secure" partition holds the content
            u64 root_off = 0, root_size = 0;
            file->Read(0x130, &root_off, 8);
            file->Read(0x138, &root_size, 8);
            fs::Partition root;
            if (std::string e = root.Open(fs::Sub(file, root_off, file->Size() - std::min(root_off, file->Size()))); !e.empty()) return "XCI root partition: " + e;
            const auto* secure = root.Find("secure");
            if (!secure) return "XCI without a secure partition";
            if (std::string e = part.Open(root.OpenFile(*secure)); !e.empty()) return "XCI secure partition: " + e;
        } else if (std::string e = part.Open(file); !e.empty()) {
            return "NSP: " + e;
        }
        if (std::string e = AddTickets(part, keys); !e.empty()) return e;
        for (const auto& e : part.entries())
            if (e.name.size() > 4 && e.name.substr(e.name.size() - 4) == ".nca") ncas.push_back(part.OpenFile(e));
        if (ncas.empty()) return "no NCA in the package";
    } else {
        ncas.push_back(file);
    }
    // the program NCA with an ExeFS
    std::string last_error = "no program NCA in the package";
    for (auto& s : ncas) {
        fs::Nca nca;
        if (std::string e = nca.Open(s, keys); !e.empty()) { last_error = e; continue; }
        if (nca.content_type() != fs::ContentType::Program || !nca.section(0).present) continue;
        fs::StoragePtr exefs_image;
        if (std::string e = nca.OpenFs(0, exefs_image); !e.empty()) return "program NCA ExeFS: " + e;
        if (std::string e = nca.VerifyPfs0Section(0); !e.empty()) return "program NCA ExeFS: " + e;
        fs::Partition exefs;
        if (std::string e = exefs.Open(exefs_image); !e.empty()) return "ExeFS: " + e;
        std::map<std::string, std::vector<u8>> files;
        for (const auto& e : exefs.entries()) {
            auto f = exefs.OpenFile(e);
            if (!f || !f->ReadAll(files[e.name])) return "ExeFS file " + e.name + " unreadable";
        }
        if (nca.section(1).present) {
            if (std::string e = nca.OpenFs(1, romfs_); !e.empty()) return "program NCA RomFS: " + e;
        }
        kernel_->Trace("loader: program NCA " + [](u64 v) { char b[20]; std::snprintf(b, sizeof b, "%016llx", (unsigned long long)v); return std::string(b); }(nca.program_id()) +
                       (romfs_ ? " with RomFS" : ""));
        return LoadExeFs(files, name);
    }
    return last_error;
}

} // namespace nexus::runtime
