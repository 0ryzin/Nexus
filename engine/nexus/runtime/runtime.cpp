// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS runtime (Stage 2). Original NEXUS code.
#include "runtime/runtime.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <random>

#include "common/paths.h"
#include "horizon/services.h"
#include "kernel/memory_state.h"
#include "loader/npdm.h"
#include "loader/nro.h"
#include "loader/nso.h"

namespace nexus::runtime {

namespace {
constexpr u64 kMainStackSize = 0x100000;    // 1 MiB (NEXUS default when no NPDM gives one)
constexpr i32 kMainThreadPriority = 44;     // NEXUS default when no NPDM gives one
constexpr u64 kTotalMemory2 = 9809ull << 20; // the same of a Switch 2 with 12 GiB (as far as known: the pool of the kernel's 12 GiB arrangement)
constexpr u64 kTotalMemory = 0xCD500000;    // svcGetInfo TotalMemorySize: 3285 MiB, the application pool of a console with 4 GiB (switchbrew, Memory layout)
} // namespace

Runtime::Runtime(const LaunchOptions& opt) {
    kernel::KernelOptions ko;
    ko.slice_instructions = opt.slice_instructions;
    ko.use_jit = opt.use_jit;
    ko.core_threads = opt.core_threads;
    ko.keep_going = opt.keep_going;
    ko.random_seed = opt.random_seed ? opt.random_seed : (static_cast<u64>(std::random_device{}()) << 32) ^ std::random_device{}();
    kernel_ = std::make_unique<kernel::Kernel>(ko);
    cfg_ = std::make_shared<horizon::HostConfig>();
    auto& cfg = cfg_;
    cfg->gpu_thread = opt.gpu_thread;
    cfg->sd_root = opt.sd_root;
    cfg->save_root = opt.save_root;
    cfg->renderer = opt.renderer;
    cfg->shader_cache = opt.shader_cache;
    cfg->present = opt.present;
    cfg->audio = opt.audio;
    cfg->input = opt.input;
    cfg->user_channel = opt.user_channel;
    cfg->previous_program = opt.previous_program;
    homebrew_arguments_ = opt.homebrew_arguments;
    cfg->romfs = [this](u64 program_id) -> fs::StoragePtr {
        if (process_ && process_->program_id == program_id) return romfs_;
        auto it = programs_.find(program_id);
        return it == programs_.end() ? nullptr : it->second;
    };
    cfg->data_content = [this](u64 title) -> fs::StoragePtr {
        auto it = add_ons_.find(title);
        return it == add_ons_.end() ? firmware_.Data(title) : it->second;
    };
    cfg->shared_font = [this](int type) {
        auto f = firmware_.Font(type);
        return f.empty() ? HostFont(type) : f;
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
    l.heap = {0x2000000000, 0x0200000000};
    l.stack = {0x3000000000, 0x0080000000};
    l.tls = {0x3800000000, 0x0010000000};
    return l;
}

kernel::Layout Runtime::DefaultLayout36() {
    kernel::Layout l;
    l.address_bits = 36;
    l.code = {0x08000000, 0x60000000};
    l.stack = {0x68000000, 0x17000000}; // (the console shares one region between the two, up to 0x80000000)
    l.tls = {0x7F000000, 0x01000000};
    l.alias = {0x080000000, 0x180000000};
    l.heap = {0x200000000, 0x200000000};
    return l;
}

kernel::Layout Runtime::DefaultLayout32(bool alias) {
    kernel::Layout l;
    l.address_bits = 32;
    l.code = {0x00200000, 0x3FE00000};
    l.alias = {0x40000000, 0x40000000};
    l.heap = {0x80000000, 0x40000000};
    l.stack = {0xC0000000, 0x20000000};
    l.tls = {0xE0000000, 0x01000000};
    if (!alias) { l.alias.size = 0; l.heap = {0x40000000, 0x80000000}; }
    return l;
}

namespace {
constexpr u64 kNextPath = 0x200, kNextArguments = 0x400; // in the page of settings: 0x200 and 0x800 bytes
}
// What the console's homebrew loader gives a program (switchbrew, Homebrew ABI): X0 a list of settings, X1 all ones, X30
// where to go at the end; among the settings its own path on the SD card, from which it finds its data and its RomFS.
// `at`: two free pages.
std::string Runtime::HomebrewEnvironment(kernel::Thread& t, kernel::Handle main_thread, u64 at, std::span<const u8> file, const std::string& name) {
    namespace fsys = std::filesystem;
    const fsys::path host = PathOf(name), sd = PathOf(cfg_->sd_root);
    std::error_code ec;
    fsys::create_directories(sd / "switch", ec);
    std::string leaf = Utf8Of(host.filename()), folder = Utf8Of(host.stem());
    for (char& c : leaf) if (c == '"') c = '_';
    // where it is on the card, or beside its data if there is a folder of its name
    const std::string there = Utf8Of(fsys::weakly_canonical(host, ec).lexically_relative(fsys::weakly_canonical(sd, ec)).generic_u8string());
    cfg_->program_path = !there.empty() && !there.starts_with("..") ? "/" + there : "/switch/" + (fsys::is_directory(sd / "switch" / PathOf(folder), ec) ? folder + "/" : "") + leaf;
    cfg_->program_file = std::make_shared<fs::MemoryStorage>(std::vector<u8>(file.begin(), file.end()));
    struct Entry { u32 key, flags; u64 value[2]; };
    static_assert(sizeof(Entry) == 24);
    constexpr u64 kArguments = 0xE00;
    const Entry list[] = {{1, 0, {main_thread, 0}},
                          {2, 0, {at + kNextPath, at + kNextArguments}}, // where it writes what to start after it
                          {5, 0, {0, at + kArguments}},      // the command line
                          {6, 0, {~u64{0}, ~u64{0}}},        // system calls that may be made
                          {17, 0, {~u64{0}, 0}},
                          {7, 0, {0, 0}},                    // it runs as an application
                          {0, 0, {0, 0}}};
    std::string arguments = homebrew_arguments_.empty() ? "\"sdmc:" + cfg_->program_path + "\"" : homebrew_arguments_;
    arguments.resize(std::min<size_t>(arguments.size(), mem::kPageSize - kArguments - 1));
    const u32 leave[2] = {0xD40000E1, 0x14000000}; // SVC ExitProcess; B .
    auto& p = *process_;
    namespace ms = kernel::memstate;
    if (!kernel_->MapNew(p, at, mem::kPageSize, ms::Normal, mem::PermRW).ok() || !kernel_->MapNew(p, at + mem::kPageSize, mem::kPageSize, ms::Code, mem::PermRW).ok()) return "mapping the homebrew settings failed";
    p.memory->Write(at, list, sizeof list);
    p.memory->Write(at + kArguments, arguments.c_str(), arguments.size() + 1);
    p.memory->Write(at + mem::kPageSize, leave, sizeof leave);
    p.memory->Protect(at + mem::kPageSize, mem::kPageSize, mem::PermRX);
    homebrew_settings_ = at;
    t.context.x[0] = at;
    t.context.x[1] = ~u64{0};
    t.context.x[30] = at + mem::kPageSize;
    return "";
}

std::string Runtime::next_homebrew(std::string* arguments) const {
    if (!homebrew_settings_) return "";
    auto text = [&](u64 at, size_t n) {
        std::string s(n, '\0');
        if (process_->memory->Read(at, s.data(), n) != MemFault::None) s.clear();
        s.resize(std::min(s.size(), s.find('\0')));
        return s;
    };
    std::string path = text(homebrew_settings_ + kNextPath, 0x200);
    if (path.starts_with("sdmc:")) path.erase(0, 5);
    if (path.empty() || path.find("..") != std::string::npos) return "";
    const std::filesystem::path file = PathOf(cfg_->sd_root) / PathOf(path.substr(path.find_first_not_of('/') == std::string::npos ? path.size() : path.find_first_not_of('/')));
    std::error_code ec;
    if (!std::filesystem::is_regular_file(file, ec)) return "";
    if (arguments) *arguments = text(homebrew_settings_ + kNextArguments, 0x800);
    return Utf8Of(file);
}

std::string Runtime::LoadNro(std::span<const u8> file, const std::string& name, bool aarch32) {
    loader::NroInfo nro;
    if (std::string e = loader::ParseNro(file, nro); !e.empty()) return "NRO: " + e;
    kernel::Capabilities caps;
    caps.allowed_svcs.set(); // homebrew: no NPDM to restrict it
    const kernel::Layout layout = aarch32 ? DefaultLayout32() : DefaultLayout39();
    process_ = kernel_->CreateProcess(name, layout, caps, 0, kTotalMemory);
    process_->homebrew = true;
    // what follows the program in the file ("ASET", switchbrew NRO): its icon, control data and RomFS
    if (nro.file_size + 0x38 <= file.size() && !std::memcmp(file.data() + nro.file_size, "ASET", 4)) {
        const auto rest = file.subspan(nro.file_size);
        auto part = [&](size_t at) {
            u64 off, size;
            std::memcpy(&off, rest.data() + at, 8);
            std::memcpy(&size, rest.data() + at + 8, 8);
            return off <= rest.size() && size <= rest.size() - off ? rest.subspan(static_cast<size_t>(off), static_cast<size_t>(size)) : std::span<const u8>{};
        };
        if (const auto c = part(0x18); c.size() >= 0x4000) cfg_->control.assign(c.begin(), c.begin() + 0x4000);
        if (const auto r = part(0x28); r.size() >= 0x50) romfs_ = std::make_shared<fs::MemoryStorage>(std::vector<u8>(r.begin(), r.end()));
    }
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
    if (!aarch32 && !cfg_->sd_root.empty())
        if (std::string e = HomebrewEnvironment(*t, h, stack_base + kMainStackSize + mem::kPageSize, file, name); !e.empty()) return e;
    p.entry = base;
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
    p.entry = entry;
    k.StartThread(*t);
    return "";
}

std::string Runtime::LoadExeFs(const std::map<std::string, std::vector<u8>>& files, const std::string& name) {
    auto npdm_file = files.find("main.npdm");
    if (npdm_file == files.end()) return "ExeFS without main.npdm";
    loader::Npdm npdm;
    if (std::string e = loader::ParseNpdm(npdm_file->second, npdm); !e.empty()) return "main.npdm: " + e;
    switch2_ = npdm.switch2();
    return LoadModules(files, npdm, name);
}

std::string Runtime::LoadNsoFile(const std::string& path, const std::string& name) {
    const std::filesystem::path file = PathOf(path), dir = file.parent_path();
    auto read = [](const std::filesystem::path& p, std::vector<u8>& out) { const auto s = fs::FileStorage::Open(Utf8Of(p)); return s && s->Size() <= 1u << 30 && s->ReadAll(out); };
    std::error_code ec;
    std::map<std::string, std::vector<u8>> files;
    if (std::filesystem::is_regular_file(dir / "main.npdm", ec)) {
        for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            if (!it->is_regular_file()) continue;
            const std::string ext = Utf8Of(it->path().extension());
            if (!ext.empty() && ext != ".nso" && ext != ".npdm") continue;
            const std::string mod = ext == ".npdm" ? Utf8Of(it->path().filename()) : Utf8Of(it->path().stem());
            if (!read(it->path(), files[mod])) return "cannot read " + mod;
        }
        if (std::filesystem::is_regular_file(dir / "romfs.bin", ec)) programs_[0] = romfs_ = fs::FileStorage::Open(Utf8Of(dir / "romfs.bin"));
        return LoadExeFs(files, name);
    }
    if (!read(file, files["main"])) return "cannot read " + name;
    loader::Npdm npdm;
    npdm.name = name;
    npdm.svcs.set();
    npdm.main_stack_size = static_cast<u32>(kMainStackSize);
    npdm.main_priority = static_cast<u8>(kMainThreadPriority);
    std::string e = LoadModules(files, npdm, name);
    if (process_) process_->homebrew = true;
    return e;
}

// The names of the functions a module exports (switchbrew: NSO, MOD0; the ELF's dynamic section).
void Runtime::ReadSymbols(kernel::Process& p, u64 base, u64 size) {
    const auto word = [&](u64 at, auto& v) { return at + sizeof v <= size && p.memory->Read(base + at, &v, sizeof v, Access::Read) == MemFault::None; };
    u32 mod = 0, magic = 0;
    i32 dynamic = 0;
    if (!word(4, mod) || !word(mod, magic) || magic != 0x30444F4D || !word(u64{mod} + 4, dynamic)) return;
    u64 symbols = 0, strings = 0, string_size = 0, hash = 0;
    for (u64 at = mod + static_cast<i64>(dynamic), k = 0; k < 256; ++k, at += 16) {
        u64 tag = 0, value = 0;
        if (!word(at, tag) || !word(at + 8, value) || !tag) break;
        (tag == 4 ? hash : tag == 5 ? strings : tag == 6 ? symbols : tag == 10 ? string_size : tag) = value;
    }
    u32 count = 0;
    if (!symbols || !strings || !string_size || string_size > size) return;
    if (hash) word(hash + 4, count);
    if (!count && strings > symbols) count = static_cast<u32>((strings - symbols) / 24);
    if (u64{count} * 24 > size) return;
    std::vector<u8> table(u64{count} * 24), text(string_size);
    if (!count || p.memory->Read(base + symbols, table.data(), table.size(), Access::Read) != MemFault::None || p.memory->Read(base + strings, text.data(), text.size(), Access::Read) != MemFault::None) return;
    text.back() = 0;
    for (u32 k = 0; k < count; ++k) {
        u32 name = 0;
        u64 value = 0;
        std::memcpy(&name, &table[24 * size_t{k}], 4);
        std::memcpy(&value, &table[24 * size_t{k} + 8], 8);
        if ((table[24 * size_t{k} + 4] & 15) == 2 && value && value < size && name < text.size()) p.symbols.emplace_back(base + value, reinterpret_cast<const char*>(&text[name]));
    }
}

std::string Runtime::LoadModules(const std::map<std::string, std::vector<u8>>& files, const loader::Npdm& npdm, const std::string& name) {
    kernel::Layout layout;
    switch (npdm.address_space) {
    case 3: layout = DefaultLayout39(); break;
    case 1: layout = DefaultLayout36(); break;
    case 0: case 2: layout = DefaultLayout32(npdm.address_space == 0); break;
    default: return "process address space type " + std::to_string(npdm.address_space) + " is not implemented in NEXUS yet";
    }
    if (switch2_ && layout.address_bits == 39) { // the order and the sizes that Lichii gives such games: stacks, alias, heap (16 GiB: a game may give it more than 8)
        layout.aslr_base = 0x0008000000;
        layout.code = {0x00806A8000, 0x0100000000};
        layout.tls = {0x0800000000, 0x0010000000};
        layout.stack = {0x1086800000, 0x0080000000};
        layout.alias = {0x1106800000, 0x1000000000};
        layout.heap = {0x2106800000, 0x0400000000};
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
    process_ = kernel_->CreateProcess(name.empty() ? npdm.name : name, layout, caps, npdm.program_id, switch2_ ? kTotalMemory2 : kTotalMemory);
    process_->switch2 = switch2_;
    process_->memory->AllowUnalignedAtomics(switch2_);
    process_->system_resource = npdm.system_resource_size;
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
        ReadSymbols(p, at, size);
        if (!entry) entry = at;
        at += size;
    }
    std::sort(p.symbols.begin(), p.symbols.end());
    return StartMainThread(entry, npdm.main_stack_size, npdm.main_priority, npdm.main_core);
}

std::string Runtime::LoadContent(fs::StoragePtr file, fs::KeySet& keys, const std::string& name, const std::vector<fs::StoragePtr>& extra, u32 program, const fs::Unpack& unpack) {
    GameContent g;
    const auto why = std::make_shared<std::string>(); // an archive could not be unpacked
    fs::Unpack u = unpack;
    u.failed = [why, given = unpack.failed](const std::string& e) { if (why->empty()) *why = e; if (given) given(e); };
    if (std::string e = OpenGame(std::move(file), extra, keys, g, program, u); !e.empty()) return why->empty() ? e : *why;
    for (const std::string& n : g.notes) kernel_->Trace("loader: " + n);
    notes_ = g.notes;
    switch2_ = g.switch2;
    romfs_ = g.romfs;
    cfg_->control = g.control;
    cfg_->add_ons.clear();
    for (const auto& [id, data] : g.add_ons) cfg_->add_ons.push_back(id);
    add_ons_ = g.add_ons;
    programs_ = g.programs;
    cfg_->programs = static_cast<u32>(std::max<size_t>(1, programs_.size()));
    char id[20];
    std::snprintf(id, sizeof id, "%016llx", static_cast<unsigned long long>(g.program_id));
    kernel_->Trace(std::string("loader: program ") + id + (romfs_ ? " with RomFS" : "") + (g.update_version ? ", update version " + std::to_string(g.update_version) : "") +
                   (add_ons_.empty() ? "" : ", " + std::to_string(add_ons_.size()) + " add-ons"));
    return LoadExeFs(g.exefs, name);
}

void Runtime::LeaveTo(LaunchOptions& next) const {
    next.user_channel = cfg_->next_channel;
    next.previous_program = process_ ? static_cast<i32>(process_->program_id - horizon::ApplicationOf(process_->program_id)) : -1;
}

size_t Runtime::UseFirmware(const std::string& registered_folder, const fs::KeySet& keys) {
    const size_t n = firmware_.Open(registered_folder, keys);
    firmware_.Version(cfg_->system_version);
    return n;
}

} // namespace nexus::runtime
