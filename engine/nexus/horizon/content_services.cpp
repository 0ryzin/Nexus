// SPDX-License-Identifier: GPL-3.0-or-later
// Services about what is installed and what the console can do besides running the game: add-on content
// (aoc:u), the shared fonts (pl:u), modules loaded while the game runs (ldr:ro, ro:1), the media clock
// (mm:u), screenshots (caps:su, caps:u, caps:c), amiibo and NFC (nfp:user, nfc:user: a console with no
// reader attached), the microphone (audin:u: none), fatal errors (fatal:u) and error reports (erpt:c,
// not kept). Layouts: libnx (pl.c, ro.c, mm.c, capssu.c, nfc.c, audin.c, fatal.c; ISC, read, not copied);
// aoc and the NRR header from switchbrew; result codes checked against Lichii as interface facts (GPL-3.0,
// commit ec988e1). Original NEXUS code.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>

#include "common/paths.h"
#include "common/sha256.h"
#include "horizon/services.h"
#include "horizon/table_service.h"
#include "kernel/kernel.h"
#include "kernel/memory_state.h"
#include "kernel/process.h"

namespace nexus::horizon {

namespace {
using kernel::Result;
using ServicePtr = std::shared_ptr<kernel::ServiceObject>;
std::shared_ptr<TableService> Table(std::string name) { return std::make_shared<TableService>(std::move(name)); }
TableService::Fn Fails(Result r) { return [r](CmifContext& c) { c.result = r; return kReplied; }; }
TableService::Fn QuietEvent() { return GivesEvent(std::make_shared<kernel::ReadableEvent>()); }

// ---- aoc:u -----------------------------------------------------------------------------------------
constexpr u64 kAddOnOffset = 0x1000; // an application's add-ons follow its id + 0x1000
ServicePtr MakeAoc(std::shared_ptr<HostConfig> cfg) {
    auto base = [](const CmifContext& c) { return (c.client.program_id & ~u64{0x1FFF}) + kAddOnOffset; };
    auto mine = [cfg, base](const CmifContext& c) { // the indices (1, 2, ...) of the program's add-ons
        std::vector<u32> v;
        for (u64 id : cfg->add_ons) if ((id & ~u64{0xFFF}) == base(c)) v.push_back(static_cast<u32>(id & 0xFFF));
        std::sort(v.begin(), v.end());
        return v;
    };
    auto changed = std::make_shared<kernel::ReadableEvent>();
    auto purchases = [] {
        auto s = Table("aoc:IPurchaseEventManager");
        s->On(0, Ack());
        s->On(1, Ack());
        s->On(2, QuietEvent());
        s->On(3, Fails(Result{164, 400})); // PopPurchasedProductInfo: none
        s->On(4, Fails(Result{164, 400}));
        s->On(200, Ack()); // SetRequiredAddOnContentsOnContentsAvailabilityTransition
    return s;
    };
    auto s = Table("aoc:u");
    s->On(2, [mine](CmifContext& c) { c.Out<u32>(static_cast<u32>(mine(c).size())); return kReplied; }); // CountAddOnContent
    s->On(3, [mine](CmifContext& c) { // ListAddOnContent(u32 offset, u32 count, pid)
        u32 offset = 0, count = 0;
        c.In(0, offset); c.In(4, count);
        auto v = mine(c);
        if (offset > v.size()) offset = static_cast<u32>(v.size());
        v.erase(v.begin(), v.begin() + offset);
        v.resize(std::min<size_t>(v.size(), count));
        size_t w = 0;
        if (!v.empty() && !c.WriteOutBuffer(0, v.data(), v.size() * 4, &w)) return c.Gap("ListAddOnContent without its buffer");
        c.Out<u32>(static_cast<u32>(v.size()));
        return kReplied;
    });
    s->On(5, [base](CmifContext& c) { c.Out<u64>(base(c)); return kReplied; }); // GetAddOnContentBaseId
    s->On(7, Ack());                    // PrepareAddOnContent
    s->On(8, GivesEvent(changed));      // GetAddOnContentListChangedEvent
    s->On(9, Returns<u32>(0));          // GetAddOnContentLostErrorCode
    s->On(10, GivesEvent(changed));
    s->On(11, Ack());                   // NotifyMountAddOnContent
    s->On(12, Ack());
    s->On(50, Ack());                   // CheckAddOnContentMountStatus
    s->On(100, Opens(purchases));
    s->On(101, Opens(purchases));
    return s;
}

// ---- pl:u ------------------------------------------------------------------------------------------
constexpr u64 kFontMemory = 0x1100000; // the shared memory's size, as every client maps it
constexpr int kFontTypes = 6;
struct Fonts {
    std::shared_ptr<HostConfig> cfg;
    std::shared_ptr<kernel::SharedMemory> memory;
    struct Place { u32 offset = 0, size = 0; } place[kFontTypes];
    // Puts the fonts in the shared memory the first time one is asked for. A type that is missing gets the
    // standard font (its characters, for a text the game wants shown at all). False: there is no font.
    bool Load() {
        if (memory) return place[0].size != 0;
        memory = std::make_shared<kernel::SharedMemory>();
        memory->block = std::make_shared<mem::MemoryBlock>(kFontMemory);
        u64 at = 8;
        for (int t = 0; t < kFontTypes && cfg->shared_font; ++t) {
            const std::vector<u8> f = cfg->shared_font(t);
            if (f.empty() || at + f.size() > kFontMemory) continue;
            std::memcpy(memory->block->data() + at, f.data(), f.size());
            place[t] = {static_cast<u32>(at), static_cast<u32>(f.size())};
            at = (at + f.size() + 15) / 8 * 8; // (room for the header of the console's files before each)
        }
        for (Place& p : place) if (!place[0].size && p.size) place[0] = p;
        for (Place& p : place) if (!p.size) p = place[0];
        return place[0].size != 0;
    }
};
ServicePtr MakePl(const std::string& name, std::shared_ptr<Fonts> f) {
    static const char kNone[] = "shared fonts: none are available (install the console's firmware in NEXUS, or a system font)";
    auto s = Table(name);
    auto one = [f](std::function<u32(const Fonts::Place&)> what) {
        return [f, what](CmifContext& c) {
            u32 type = 0;
            c.In(0, type);
            if (type >= kFontTypes) return c.Gap("shared font type " + std::to_string(type));
            if (!f->Load()) return c.Gap(kNone);
            c.Out<u32>(what(f->place[type]));
            return kReplied;
        };
    };
    s->On(0, [f](CmifContext& c) { return f->Load() ? kReplied : c.Gap(kNone); }); // RequestLoad
    s->On(1, one([](const Fonts::Place&) { return 1u; }));                         // GetLoadState: loaded
    s->On(2, one([](const Fonts::Place& p) { return p.size; }));
    s->On(3, one([](const Fonts::Place& p) { return p.offset; }));
    s->On(4, [f](CmifContext& c) { f->Load(); c.out_copy.push_back(f->memory); return kReplied; }); // GetSharedMemoryNativeHandle
    s->On(2000, [f](CmifContext& c) { // (Switch 2) GetBuiltInFontSharedMemory -> its size, the memory: here the same as 4's
        if (!f->Load()) return c.Gap(kNone);
        c.out_copy.push_back(f->memory);
        c.Out<u32>(static_cast<u32>(f->memory->block->size()));
        return kReplied;
    });
    s->On(2010, [f](CmifContext& c) { // (Switch 2) GetBuiltInFontData {u8 type, u8} -> is there one, flags, offset, size
        u8 type = 0;
        c.In(0, type);
        const bool found = type < kFontTypes && f->Load();
        c.Out<u32>(found);
        c.Out<u32>(0);
        c.Out<u32>(found ? f->place[type].offset : 0);
        c.Out<u32>(found ? f->place[type].size : 0);
        return kReplied;
    });
    auto ordered = [f](CmifContext& c) { // GetSharedFontInOrderOfPriority(u64 language) -> u8 loaded, s32 count; types, offsets, sizes
        u64 lang = 0;
        c.In(0, lang);
        if (!f->Load()) return c.Gap(kNone);
        std::vector<u32> order{0, 1, 2, 3, 4, 5};
        auto first = [&](std::initializer_list<u32> l) { std::vector<u32> o(l); for (u32 t : order) if (std::find(o.begin(), o.end(), t) == o.end()) o.push_back(t); order = o; };
        if (lang == LanguageCodeValue("zh-CN") || lang == LanguageCodeValue("zh-Hans")) first({1, 2});
        if (lang == LanguageCodeValue("zh-TW") || lang == LanguageCodeValue("zh-Hant")) first({3});
        if (lang == LanguageCodeValue("ko")) first({4});
        std::vector<u32> offsets, sizes;
        for (u32 t : order) { offsets.push_back(f->place[t].offset); sizes.push_back(f->place[t].size); }
        size_t w = 0;
        const std::vector<u32>* lists[] = {&order, &offsets, &sizes};
        size_t n = kFontTypes;
        for (unsigned k = 0; k < 3; ++k) n = std::min<size_t>(n, k < c.request.b.size() ? c.request.b[k].size / 4 : 0);
        for (unsigned k = 0; k < 3 && n; ++k) if (!c.WriteOutBuffer(k, lists[k]->data(), n * 4, &w)) return c.Gap("GetSharedFontInOrderOfPriority: a list cannot be written");
        c.Out<u32>(1); // (a bool, padded)
        c.Out<i32>(static_cast<i32>(n));
        return kReplied;
    };
    s->On(5, ordered);
    s->On(6, ordered);
    return s;
}

// ---- ldr:ro ----------------------------------------------------------------------------------------
constexpr u32 kModuleRo = 22;
constexpr Result kRoNoSpace{kModuleRo, 2}, kRoAlreadyLoaded{kModuleRo, 3}, kRoInvalidNro{kModuleRo, 4}, kRoInvalidNrr{kModuleRo, 6}, kRoTooManyNro{kModuleRo, 7}, kRoTooManyNrr{kModuleRo, 8}, kRoNotAuthorized{kModuleRo, 9},
    kRoInvalidAddress{kModuleRo, 1025}, kRoInvalidSize{kModuleRo, 1026}, kRoNotLoaded{kModuleRo, 1028}, kRoNotRegistered{kModuleRo, 1029}, kRoInvalidProcess{kModuleRo, 1031};
constexpr size_t kMaxModules = 0x40;

struct Ro {
    struct Module { u64 heap, size, bss, bss_size, base; std::array<u8, 0x20> id; };
    std::map<u64, Module> modules;                                     // by the address they run at
    std::map<u64, std::vector<std::array<u8, 32>>> registrations;      // NRRs by address: the hashes of modules allowed
    bool process = false;

    static bool Page(u64 v) { return !(v & 0xFFF); }

    Result Register(kernel::Process& p, u64 at, u64 size) {
        if (!Page(at)) return kRoInvalidAddress;
        if (!size || !Page(size) || at + size < at) return kRoInvalidSize;
        if (registrations.size() >= kMaxModules) return kRoTooManyNrr;
        u8 h[0x350];
        if (size < sizeof h || p.memory->Read(at, h, sizeof h) != MemFault::None || std::memcmp(h, "NRR0", 4)) return kRoInvalidNrr;
        u32 offset, count;
        std::memcpy(&offset, h + 0x340, 4);
        std::memcpy(&count, h + 0x344, 4);
        if (offset > size || count > (size - offset) / 32) return kRoInvalidNrr;
        std::vector<std::array<u8, 32>> hashes(count);
        if (count && p.memory->Read(at + offset, hashes.data(), size_t{count} * 32) != MemFault::None) return kRoInvalidNrr;
        registrations[at] = std::move(hashes);
        return {};
    }

    Result Load(kernel::Kernel& k, kernel::Process& p, u64 at, u64 size, u64 bss, u64 bss_size, u64& out) {
        if (!Page(at) || !Page(bss)) return kRoInvalidAddress;
        if (!size || !Page(size) || !Page(bss_size) || at + size < at || bss + bss_size < bss) return kRoInvalidSize;
        if (modules.size() >= kMaxModules) return kRoTooManyNro;
        std::vector<u8> nro(size);
        if (size < 0x80 || p.memory->Read(at, nro.data(), size) != MemFault::None) return kRoInvalidNro;
        auto w = [&](size_t o) { u32 v; std::memcpy(&v, nro.data() + o, 4); return v; };
        const u32 text = w(0x20), text_size = w(0x24), ro = w(0x28), ro_size = w(0x2C), rw = w(0x30), rw_size = w(0x34);
        if (std::memcmp(nro.data() + 0x10, "NRO0", 4) || w(0x18) != size || w(0x38) != bss_size || text != 0 || ro != text_size || u64{ro} + ro_size != rw || u64{rw} + rw_size != size ||
            !Page(text_size) || !Page(ro_size) || !Page(rw_size))
            return kRoInvalidNro;
        const auto hash = Sha256::Hash(nro);
        bool allowed = false;
        for (const auto& [a, list] : registrations) allowed |= std::find(list.begin(), list.end(), hash) != list.end();
        if (!allowed) return kRoNotAuthorized;
        Module m{at, size, bss, bss_size, 0, {}};
        std::memcpy(m.id.data(), nro.data() + 0x40, 0x20);
        for (const auto& [a, other] : modules) if (other.id == m.id) return kRoAlreadyLoaded;
        // a free place for it, with a free page on each side, in the process's code region or, when that is
        // full, anywhere no other region is
        const u64 total = size + bss_size, room = total + 0x2000;
        u64 base = 0;
        auto usable = [&](u64 a) {
            const kernel::Layout& l = p.layout;
            auto apart = [&](const kernel::Region& r) { return a + room <= r.base || a >= r.base + r.size; };
            return apart(l.alias) && apart(l.heap) && apart(l.stack) && apart(l.tls);
        };
        const u64 limit = p.memory->limit() - room;
        for (u32 tries = 0; tries < 512 && !base; ++tries) {
            const u64 span = tries < 256 && p.layout.code.size > room ? p.layout.code.size - room : limit;
            const u64 from = tries < 256 && p.layout.code.size > room ? p.layout.code.base : 0x200000;
            const u64 a = (from + k.NextRandom() % std::max<u64>(span > from && tries >= 256 ? span - from : span, 1)) & ~u64{0xFFF};
            if (a > limit || !usable(a)) continue;
            const auto r = p.memory->QueryRegion(a);
            if (!r.mapped && r.base + r.size >= a + room) base = a + 0x1000;
        }
        if (!base) return kRoNoSpace;
        namespace ms = kernel::memstate;
        // the same pages under a second address, as svcMapProcessCodeMemory does; the originals are out of reach meanwhile
        if (p.memory->Alias(base, at, text_size, mem::PermRX, ms::AliasCode) != mem::Result::Ok) return Result{1, 106};
        auto undo = [&](u64 n) { p.memory->Unmap(base, n); };
        if (ro_size && p.memory->Alias(base + ro, at + ro, ro_size, mem::PermR, ms::AliasCode) != mem::Result::Ok) { undo(text_size); return Result{1, 106}; }
        if (rw_size && p.memory->Alias(base + rw, at + rw, rw_size, mem::PermRW, ms::AliasCodeData) != mem::Result::Ok) { undo(rw); return Result{1, 106}; }
        if (bss_size && p.memory->Alias(base + size, bss, bss_size, mem::PermRW, ms::AliasCodeData) != mem::Result::Ok) { undo(size); return Result{1, 106}; }
        Hide(p, at, size, true);
        if (bss_size) Hide(p, bss, bss_size, true);
        m.base = base;
        modules[base] = m;
        out = base;
        return {};
    }
    Result Unload(kernel::Process& p, u64 base) {
        if (!Page(base)) return kRoInvalidAddress;
        auto it = modules.find(base);
        if (it == modules.end()) return kRoNotLoaded;
        const Module m = it->second;
        modules.erase(it);
        p.memory->Unmap(base, m.size + m.bss_size);
        Hide(p, m.heap, m.size, false);
        if (m.bss_size) Hide(p, m.bss, m.bss_size, false);
        return {};
    }
    static void Hide(kernel::Process& p, u64 at, u64 size, bool hide) {
        namespace ms = kernel::memstate;
        const u32 state = ms::StateOf(p.memory->QueryRegion(at).tag);
        p.memory->Protect(at, size, hide ? mem::PermNone : mem::PermRW);
        p.memory->Retag(at, size, ms::TagOf(state, hide ? ms::AttrLocked : 0));
    }
};
ServicePtr MakeRo(const std::string& name) {
    auto st = std::make_shared<Ro>();
    auto s = Table(name);
    auto args = [](CmifContext& c, std::initializer_list<u64*> v) { size_t o = 8; for (u64* x : v) { c.In(o, *x); o += 8; } }; // (after the process id)
    auto ready = [st](std::function<Result(CmifContext&)> f) { return [st, f](CmifContext& c) { c.result = st->process ? f(c) : kRoInvalidProcess; return kReplied; }; };
    s->On(0, [st, args](CmifContext& c) { // LoadNro
        u64 at = 0, size = 0, bss = 0, bss_size = 0, out = 0;
        args(c, {&at, &size, &bss, &bss_size});
        c.result = st->process ? st->Load(c.kernel, c.client, at, size, bss, bss_size, out) : kRoInvalidProcess;
        if (c.result.ok()) c.Out<u64>(out);
        return kReplied;
    });
    s->On(1, ready([st, args](CmifContext& c) { u64 at = 0; args(c, {&at}); return st->Unload(c.client, at); }));
    auto nrr = ready([st, args](CmifContext& c) { u64 at = 0, size = 0; args(c, {&at, &size}); return st->Register(c.client, at, size); });
    s->On(2, nrr);
    s->On(10, nrr);
    s->On(3, ready([st, args](CmifContext& c) { u64 at = 0; args(c, {&at}); return !Ro::Page(at) ? kRoInvalidAddress : st->registrations.erase(at) ? Result{} : kRoNotRegistered; }));
    s->On(4, [st](CmifContext&) { st->process = true; return kReplied; }); // Initialize(pid, process handle)
    return s;
}

// ---- mm:u ------------------------------------------------------------------------------------------
ServicePtr MakeMm() {
    struct Requests { u32 next = 1; std::map<u32, u32> clock; };
    auto st = std::make_shared<Requests>();
    auto s = Table("mm:u");
    s->On(0, [st](CmifContext& c) { u32 module = 0; c.In(0, module); st->clock[module] = 0; return kReplied; });
    s->On(4, [st](CmifContext& c) { const u32 id = st->next++; st->clock[id] = 0; c.Out<u32>(id); return kReplied; });
    for (u32 cmd : {1u, 5u}) s->On(cmd, [st](CmifContext& c) { u32 id = 0; c.In(0, id); st->clock.erase(id); return kReplied; });
    for (u32 cmd : {2u, 6u}) s->On(cmd, [st](CmifContext& c) { u32 id = 0, hz = 0; c.In(0, id); c.In(4, hz); st->clock[id] = hz; return kReplied; }); // SetAndWait
    for (u32 cmd : {3u, 7u}) s->On(cmd, [st](CmifContext& c) { u32 id = 0; c.In(0, id); c.Out<u32>(st->clock[id]); return kReplied; });
    return s;
}

// ---- caps ------------------------------------------------------------------------------------------
u32 Crc32(const u8* p, size_t n, u32 crc) {
    crc = ~crc;
    for (size_t i = 0; i < n; ++i) { crc ^= p[i]; for (int k = 0; k < 8; ++k) crc = crc >> 1 ^ (0xEDB88320u & (0u - (crc & 1))); }
    return ~crc;
}
// An RGBA picture as an uncompressed PNG.
bool WritePng(const std::filesystem::path& path, const std::vector<u8>& px, u32 w, u32 h) {
    std::vector<u8> z{0x78, 0x01};
    u32 a = 1, b = 0;
    std::vector<u8> raw;
    raw.reserve(size_t{h} * (w * 4 + 1));
    for (u32 y = 0; y < h; ++y) { raw.push_back(0); raw.insert(raw.end(), px.begin() + static_cast<long>(size_t{y} * w * 4), px.begin() + static_cast<long>(size_t{y + 1} * w * 4)); }
    for (size_t at = 0; at < raw.size(); at += 0xFFFF) {
        const u16 n = static_cast<u16>(std::min<size_t>(raw.size() - at, 0xFFFF));
        const u8 head[5] = {static_cast<u8>(at + n == raw.size()), static_cast<u8>(n), static_cast<u8>(n >> 8), static_cast<u8>(~n), static_cast<u8>(~n >> 8)};
        z.insert(z.end(), head, head + 5);
        z.insert(z.end(), raw.begin() + static_cast<long>(at), raw.begin() + static_cast<long>(at + n));
    }
    for (u8 v : raw) { a = (a + v) % 65521; b = (b + a) % 65521; }
    for (u32 v : {b, a}) { z.push_back(static_cast<u8>(v >> 8)); z.push_back(static_cast<u8>(v)); }
    std::ofstream f(path, std::ios::binary);
    auto be = [](u8* p, u32 v) { for (int k = 0; k < 4; ++k) p[k] = static_cast<u8>(v >> (24 - 8 * k)); };
    auto chunk = [&](const char* type, const std::vector<u8>& d) {
        u8 n[4], crc[4];
        be(n, static_cast<u32>(d.size()));
        be(crc, Crc32(d.data(), d.size(), Crc32(reinterpret_cast<const u8*>(type), 4, 0)));
        f.write(reinterpret_cast<char*>(n), 4); f.write(type, 4); f.write(reinterpret_cast<const char*>(d.data()), static_cast<long>(d.size())); f.write(reinterpret_cast<char*>(crc), 4);
    };
    f.write("\x89PNG\r\n\x1a\n", 8);
    std::vector<u8> ihdr(13, 0);
    be(ihdr.data(), w); be(ihdr.data() + 4, h);
    ihdr[8] = 8; ihdr[9] = 6;
    chunk("IHDR", ihdr);
    chunk("IDAT", z);
    chunk("IEND", {});
    return static_cast<bool>(f);
}
ServicePtr MakeCapsSu(std::shared_ptr<HostConfig> cfg) {
    auto s = Table("caps:su");
    s->On(32, Ack()); // SetShimLibraryVersion
    auto save = [cfg](unsigned picture) { // the RGBA picture (1280x720) is the picture-th buffer
        return [cfg, picture](CmifContext& c) {
            std::vector<u8> px;
            if (!c.ReadInBuffer(picture, px, true) || px.size() < 1280 * 720 * 4) return c.Gap("SaveScreenShot without a 1280x720 picture");
            if (!cfg->album_root.empty()) {
                std::error_code ec;
                std::filesystem::create_directories(PathOf(cfg->album_root), ec);
                char id[20];
                std::snprintf(id, sizeof id, "%016llX", static_cast<unsigned long long>(c.client.program_id));
                std::filesystem::path p;
                for (u32 n = 1; p.empty() || std::filesystem::exists(p, ec); ++n) p = PathOf(cfg->album_root) / (std::string(id) + "-" + std::to_string(n) + ".png");
                if (!WritePng(p, px, 1280, 720)) return c.Gap("SaveScreenShot: cannot write " + Utf8Of(p));
            }
            u8 entry[0x20] = {}; // ApplicationAlbumEntry: opaque to the game
            std::memcpy(entry + 0x10, &c.client.program_id, 8);
            c.out.insert(c.out.end(), entry, entry + sizeof entry);
            return kReplied;
        };
    };
    s->On(203, save(0));
    s->On(205, save(1));
    s->On(210, save(1));
    return s;
}
ServicePtr MakeCapsList(const std::string& name) { // caps:u, caps:c: the game's own pictures are not listed
    auto s = Table(name);
    s->On(32, Ack());
    s->On(33, Ack());
    for (u32 cmd : {102u, 140u, 141u, 142u, 143u, 144u}) s->On(cmd, Returns<u64>(0));
    s->On(130, Ack()); // PrecheckToCreateContentsByAruid: there is room
    return s;
}

// ---- NFC: no reader --------------------------------------------------------------------------------
ServicePtr MakeNfp(const std::string& name) {
    auto user = [] {
        struct State { u32 state = 0; };
        auto st = std::make_shared<State>();
        auto s = Table("nfp:IUser");
        const Result none{115, 64}; // device not found
        s->On(0, [st](CmifContext&) { st->state = 1; return kReplied; });
        s->On(1, [st](CmifContext&) { st->state = 0; return kReplied; });
        s->On(2, Fails(none)); // ListDevices
        for (u32 cmd = 3; cmd <= 22; ++cmd) if (cmd != 19) s->On(cmd, Fails(none));
        s->On(19, [st](CmifContext& c) { c.Out<u32>(st->state); return kReplied; });
        s->On(23, QuietEvent()); // AttachAvailabilityChangeEvent
        s->On(24, Fails(none));
        return s;
    };
    auto s = Table(name);
    s->On(0, Opens(user));
    return s;
}
ServicePtr MakeNfc(const std::string& name) {
    auto user = [] {
        struct State { u32 state = 0; };
        auto st = std::make_shared<State>();
        auto s = Table("nfc:IUser");
        const Result none{161, 64};
        for (u32 at : {0u, 400u}) {
            s->On(at, [st](CmifContext&) { st->state = 1; return kReplied; });
            s->On(at + 1, [st](CmifContext&) { st->state = 0; return kReplied; });
            s->On(at + 2, [st](CmifContext& c) { c.Out<u32>(st->state); return kReplied; });
            s->On(at + 3, Returns<u8>(0)); // IsNfcEnabled
        }
        s->On(404, Fails(none)); // ListDevices
        s->On(407, QuietEvent());
        return s;
    };
    auto s = Table(name);
    s->On(0, Opens(user));
    return s;
}

ServicePtr MakeMifare(const std::string& name) { // nfc:mf:u, MIFARE tags
    auto user = [] {
        auto st = std::make_shared<u32>(0);
        auto s = Table("nfc:mf:IUser");
        const Result none{161, 64};
        s->On(0, [st](CmifContext&) { *st = 1; return kReplied; });
        s->On(1, [st](CmifContext&) { *st = 0; return kReplied; });
        for (u32 cmd : {2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 11u, 12u}) s->On(cmd, Fails(none)); // ListDevices, and all that needs one
        s->On(10, [st](CmifContext& c) { c.Out<u32>(*st); return kReplied; }); // GetState
        s->On(13, QuietEvent()); // GetAvailabilityChangeEventHandle
        return s;
    };
    auto s = Table(name);
    s->On(0, Opens(user));
    return s;
}

ServicePtr MakeAudin() {
    auto s = Table("audin:u");
    for (u32 cmd : {0u, 2u, 4u}) s->On(cmd, Returns<u32>(0)); // ListAudioIns: no microphone
    for (u32 cmd : {1u, 3u}) s->On(cmd, [](CmifContext& c) { c.result = kernel::Result{153, 1}; return kReplied; }); // OpenAudioIn: no such device
    return s;
}

// A game that ends itself with an error: the run stops with the code a console would show.
ServicePtr MakeFatal() {
    auto s = Table("fatal:u");
    auto stop = [](CmifContext& c) {
        u32 r = 0;
        c.In(0, r);
        char t[64];
        std::snprintf(t, sizeof t, "the game stopped itself with error %04u-%04u (0x%X)", 2000 + (r & 0x1FF), r >> 9 & 0x1FFF, r);
        return c.Gap(t);
    };
    for (u32 cmd : {0u, 1u, 2u}) s->On(cmd, stop);
    return s;
}
ServicePtr MakeErpt() {
    auto s = Table("erpt:c");
    for (u32 cmd : {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u, 12u}) s->On(cmd, Ack()); // reports are not kept
    return s;
}
} // namespace

std::shared_ptr<kernel::ServiceObject> MakeAudinManager() { return MakeAudin(); }

void RegisterContentServices(kernel::Kernel& k, std::shared_ptr<HostConfig> cfg) {
    k.RegisterService("aoc:u", [cfg] { return MakeAoc(cfg); });
    auto fonts = std::make_shared<Fonts>();
    fonts->cfg = cfg;
    for (const char* n : {"pl:u", "pl:s"}) k.RegisterService(n, [n = std::string(n), fonts] { return MakePl(n, fonts); });
    for (const char* n : {"ldr:ro", "ro:1"}) k.RegisterService(n, [n = std::string(n)] { return MakeRo(n); });
    k.RegisterService("mm:u", [] { return MakeMm(); });
    k.RegisterService("caps:su", [cfg] { return MakeCapsSu(cfg); });
    for (const char* n : {"caps:u", "caps:c"}) k.RegisterService(n, [n = std::string(n)] { return MakeCapsList(n); });
    k.RegisterService("nfp:user", [] { return MakeNfp("nfp:user"); });
    k.RegisterService("nfc:user", [] { return MakeNfc("nfc:user"); });
    k.RegisterService("nfc:mf:u", [] { return MakeMifare("nfc:mf:u"); });
    k.RegisterService("audin:u", [] { return MakeAudin(); });
    k.RegisterService("fatal:u", [] { return MakeFatal(); });
    k.RegisterService("erpt:c", [] { return MakeErpt(); });
}

} // namespace nexus::horizon
