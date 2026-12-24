// SPDX-License-Identifier: GPL-3.0-or-later
// Packaged content (content.h). Original NEXUS code; formats from switchbrew (NCA, NCM meta records,
// Shared Memory/fonts) and the OpenType specification (collections).
#include "runtime/content.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>

#include "common/paths.h"
#include "fs/nup.h"
#include "fs/partition.h"
#include "fs/romfs.h"
#include "fs/romfs_build.h"

namespace nexus::runtime {

namespace {
template <typename T> T Get(const u8* p) { T v; std::memcpy(&v, p, sizeof v); return v; }
std::string Hex16(u64 v) { char b[20]; std::snprintf(b, sizeof b, "%016llX", static_cast<unsigned long long>(v)); return b; }

// Adds the title keys of a partition's tickets.
std::string AddTickets(const fs::Partition& part, fs::KeySet& keys) {
    for (const auto& e : part.entries()) {
        if (e.name.size() < 5 || e.name.substr(e.name.size() - 4) != ".tik") continue;
        std::vector<u8> t;
        auto f = part.OpenFile(e);
        if (!f || !f->ReadAll(t) || t.size() < 4) continue;
        // the signature's size depends on its type (switchbrew "Ticket")
        u64 body = 0;
        switch (Get<u32>(t.data())) {
        case 0x10000: case 0x10003: body = 0x240; break;
        case 0x10001: case 0x10004: body = 0x140; break;
        case 0x10002: case 0x10005: body = 0x80; break;
        default: return "ticket " + e.name + " has an unknown signature type";
        }
        if (t.size() < body + 0x180) return "ticket " + e.name + " is truncated";
        if (t[body + 0x141] != 0) return "ticket " + e.name + " is personalised (a console-specific title key), which NEXUS cannot decrypt";
        AesKey k;
        std::memcpy(k.data(), &t[body + 0x40], 16);
        fs::RightsId r;
        std::memcpy(r.data(), &t[body + 0x160], 16);
        keys.AddTitleKey(r, k);
    }
    return "";
}

// The archives of a package (NSP, XCI, or a single NCA).
std::string Archives(const fs::StoragePtr& file, fs::KeySet& keys, const fs::Unpack& unpack, std::vector<fs::StoragePtr>& out) {
    if (!file) return "content unreadable";
    u8 magic[4] = {}, head[4] = {};
    file->Read(0, magic, 4);
    if (file->Size() >= 0x104) file->Read(0x100, head, 4);
    if (std::memcmp(magic, "PFS0", 4) && std::memcmp(head, "HEAD", 4)) { out.push_back(file); return ""; }
    fs::Partition part;
    if (!std::memcmp(head, "HEAD", 4)) { // XCI: root HFS0 at the offset in the header (0x130), its "secure" partition holds the content
        u64 root_off = 0;
        file->Read(0x130, &root_off, 8);
        fs::Partition root;
        if (std::string e = root.Open(fs::Sub(file, root_off, file->Size() - std::min(root_off, file->Size()))); !e.empty()) return "XCI root partition: " + e;
        const auto* secure = root.Find("secure");
        if (!secure) return "XCI without a secure partition";
        if (std::string e = part.Open(root.OpenFile(*secure)); !e.empty()) return "XCI secure partition: " + e;
    } else if (std::string e = part.Open(file); !e.empty()) {
        return "NSP: " + e;
    }
    if (std::string e = AddTickets(part, keys); !e.empty()) return e;
    const size_t before = out.size();
    for (const auto& e : part.entries()) {
        const std::string ext = e.name.size() > 4 ? e.name.substr(e.name.size() - 4) : "";
        if (ext == ".nca") out.push_back(part.OpenFile(e));
        if (ext != ".ncz") continue; // (in NSZ and XCZ packages)
        fs::StoragePtr nca;
        if (std::string err = fs::OpenNcz(part.OpenFile(e), unpack, nca); !err.empty()) return err;
        out.push_back(nca);
    }
    return out.size() == before ? "no NCA in the package" : "";
}

struct Archive { std::shared_ptr<fs::Nca> nca; u32 version = 0; bool patch = false; };

// Why there is nothing to start: what is there instead.
std::string NoProgram(const std::vector<Archive>& all) {
    if (all.size() != 1) return "no program NCA in the package";
    switch (all[0].nca->content_type()) {
    case fs::ContentType::Program: return "this archive holds a program's data only, not the program";
    case fs::ContentType::Control: return "this archive holds only a game's name and icon, not the game; open the program's archive or the whole package";
    case fs::ContentType::Manual: return "this archive holds only a game's manual, not the game; open the program's archive or the whole package";
    default: return "this archive holds only data, not a game; open the program's archive or the whole package";
    }
}

// Opens a package's archives; the versions come from its meta archives.
std::string OpenPackage(const fs::StoragePtr& file, fs::KeySet& keys, const fs::Unpack& unpack, std::vector<Archive>& out, std::vector<std::string>& notes) {
    std::vector<fs::StoragePtr> files;
    if (std::string e = Archives(file, keys, unpack, files); !e.empty()) return e;
    std::string last;
    std::vector<Archive> list;
    u32 patch_version = 0;
    for (const auto& s : files) {
        Archive a;
        a.nca = std::make_shared<fs::Nca>();
        if (std::string e = a.nca->Open(s, keys); !e.empty()) { last = e; notes.push_back("an archive cannot be opened: " + e); continue; }
        if (a.nca->content_type() == fs::ContentType::Meta) { // a PFS0 with one .cnmt: title id, version, type (0x81: a patch)
            fs::StoragePtr image;
            fs::Partition p;
            if (!a.nca->OpenFs(0, image).empty() || !p.Open(image).empty()) continue;
            for (const auto& e : p.entries()) {
                u8 h[0x20];
                auto f = p.OpenFile(e);
                if (f && f->Read(0, h, sizeof h) && h[0xC] == 0x81) patch_version = Get<u32>(h + 8);
            }
            continue;
        }
        list.push_back(std::move(a));
    }
    if (list.empty() && !last.empty()) notes.pop_back(); // (said once)
    if (list.empty()) return last.empty() ? "no archive that can be used" : last;
    for (Archive& a : list) {
        a.patch = a.nca->is_patch(1) || a.nca->is_patch(0) || (patch_version && a.nca->content_type() == fs::ContentType::Control);
        a.version = a.patch ? std::max(patch_version, 1u) : 0;
        out.push_back(std::move(a));
    }
    return "";
}

// A game in NUP containers, which hold its files as they are. As Lichii reads them: the newest update's
// ExeFS replaces the game's, its RomFS is laid over the game's, unless it says that it is complete.
std::string OpenNupGame(const fs::StoragePtr& game, const std::vector<fs::StoragePtr>& extra, const fs::Unpack& unpack, GameContent& out) {
    std::vector<fs::NupPackage> all;
    if (std::string e = fs::OpenNup(game, unpack, all); !e.empty()) return e;
    const fs::NupPackage *base = nullptr, *update = nullptr;
    for (size_t k = 0; k < extra.size(); ++k) {
        if (!extra[k] || !fs::IsNup(*extra[k])) { out.notes.push_back("extra file " + std::to_string(k + 1) + ": a game in a NUP package takes only NUP packages"); continue; }
        std::vector<fs::NupPackage> more;
        if (std::string e = fs::OpenNup(extra[k], unpack, more); !e.empty()) { out.notes.push_back("extra file " + std::to_string(k + 1) + ": " + e); continue; }
        for (auto& p : more) if (p.kind != fs::NupPackage::Base) all.push_back(std::move(p));
    }
    for (const auto& p : all) if (p.kind == fs::NupPackage::Base && !base) base = &p;
    const u64 mask = ~u64{0x1FFF};
    for (const auto& p : all)
        if (p.kind == fs::NupPackage::Update && (!base || (p.title_id & mask) == (base->title_id & mask)) && (!update || p.version > update->version)) update = &p;
    if (!base && !update) return "the NUP package holds add-ons only, not a game";
    const fs::NupPackage* const runs = update && update->exefs.count("main") ? update : base;
    if (!runs || !runs->exefs.count("main")) return "the NUP package has no program (an ExeFS with a main module)";
    out.program_id = base ? base->title_id : update->title_id & mask;
    out.update_version = update ? std::max(update->version, 1u) : 0;
    for (const auto& [name, f] : runs->exefs)
        if (!f->ReadAll(out.exefs[name])) return "ExeFS file " + name + " unreadable";
    if (!out.exefs.count("main.npdm")) {
        const std::vector<u8>& npdm = !runs->npdm.empty() || !base ? runs->npdm : base->npdm;
        if (npdm.empty()) return "the NUP package has no program metadata (NPDM)";
        out.exefs["main.npdm"] = npdm;
    }
    out.control = update && !update->nacp.empty() ? update->nacp : base ? base->nacp : std::vector<u8>{};
    std::map<std::string, fs::StoragePtr> files;
    if (update) files = update->romfs;
    if (base && !(update && update->complete)) files.insert(base->romfs.begin(), base->romfs.end()); // (what is there stays)
    if ((base && base->has_romfs) || (update && update->has_romfs))
        if (!(out.romfs = fs::BuildRomFs(files))) return "the NUP package's RomFS is too large";
    out.programs[out.program_id] = out.romfs;
    for (const auto& p : all)
        if (p.kind == fs::NupPackage::AddOn && p.has_romfs) out.add_ons[p.title_id] = fs::BuildRomFs(p.romfs);
    std::erase_if(out.add_ons, [](const auto& a) { return !a.second; });
    out.switch2 = out.program_id >> 56 == 4;
    if (out.switch2) out.notes.push_back("this is a Switch 2 game; NEXUS's own engine emulates the original Switch, so it is not expected to run. The NEXUS Engine is made for it");
    return "";
}
} // namespace

std::string OpenGame(fs::StoragePtr game, const std::vector<fs::StoragePtr>& extra, fs::KeySet& keys, GameContent& out, u32 program, const fs::Unpack& unpack) {
    if (game && fs::IsNup(*game)) return program ? "the game has no program " + std::to_string(program) : OpenNupGame(game, extra, unpack, out);
    std::vector<Archive> all;
    if (std::string e = OpenPackage(game, keys, unpack, all, out.notes); !e.empty()) return e;
    const size_t own = all.size();
    for (size_t k = 0; k < extra.size(); ++k)
        if (std::string e = OpenPackage(extra[k], keys, unpack, all, out.notes); !e.empty()) out.notes.push_back("extra file " + std::to_string(k + 1) + ": " + e);
    // the game: the first program that is not an update (the lowest id, for games of several programs)
    const Archive* base = nullptr;
    for (size_t k = 0; k < own; ++k) {
        const Archive& a = all[k];
        if (a.nca->content_type() == fs::ContentType::Program && !a.patch && a.nca->section(0).present && (!base || a.nca->program_id() < base->nca->program_id())) base = &a;
    }
    if (!base) return std::any_of(all.begin(), all.begin() + static_cast<long>(own), [](const Archive& a) { return a.patch; }) ? "this file is a game update; open the game itself" : NoProgram(all);
    const u64 first = base->nca->program_id();
    // one of the game's programs, and its newest update
    auto find = [&](u64 id, const Archive*& plain, const Archive*& newest) {
        plain = newest = nullptr;
        for (size_t k = 0; k < all.size(); ++k) {
            const Archive& a = all[k];
            if (a.nca->content_type() != fs::ContentType::Program || a.nca->program_id() != id) continue;
            if (a.patch) { if (!newest || a.version > newest->version) newest = &a; }
            else if (k < own && a.nca->section(0).present && !plain) plain = &a;
        }
        return plain != nullptr;
    };
    const Archive* update = nullptr;
    if (!find(first + program, base, update)) return "the game has no program " + std::to_string(program);
    out.program_id = first + program;
    out.switch2 = out.program_id >> 56 == 4;
    auto load = [&](const Archive& a, std::map<std::string, std::vector<u8>>& files, fs::StoragePtr& romfs) -> std::string {
        fs::StoragePtr image;
        if (std::string e = a.nca->OpenFs(0, image, base->nca.get()); !e.empty()) return "program NCA ExeFS: " + e;
        if (!a.nca->is_patch(0))
            if (std::string e = a.nca->VerifyPfs0Section(0); !e.empty()) return "program NCA ExeFS: " + e;
        fs::Partition exefs;
        if (std::string e = exefs.Open(image); !e.empty()) return "ExeFS: " + e;
        for (const auto& e : exefs.entries()) {
            auto f = exefs.OpenFile(e);
            if (!f || !f->ReadAll(files[e.name])) return "ExeFS file " + e.name + " unreadable";
        }
        if (a.nca->section(1).present)
            if (std::string e = a.nca->OpenFs(1, romfs, base->nca.get()); !e.empty()) return "program NCA RomFS: " + e;
        return "";
    };
    if (update) {
        std::map<std::string, std::vector<u8>> files;
        fs::StoragePtr romfs;
        const std::string e = load(*update, files, romfs);
        if (e.empty()) {
            out.exefs = std::move(files);
            out.romfs = romfs;
            out.update_version = update->version;
        } else {
            out.notes.push_back("the update cannot be used, the game starts without it: " + e);
            update = nullptr;
        }
    }
    if (!update)
        if (std::string e = load(*base, out.exefs, out.romfs); !e.empty()) return e;
    if (!out.romfs && base->nca->section(1).present) base->nca->OpenFs(1, out.romfs);
    // the data of the game's other programs, which any of them may read
    for (u64 id = first; id < first + 0x100; ++id) {
        const Archive *plain, *newest;
        if (!find(id, plain, newest)) continue;
        fs::StoragePtr r;
        if (id == out.program_id) r = out.romfs;
        else if (!(newest && newest->nca->section(1).present && newest->nca->OpenFs(1, r, plain->nca.get()).empty()) && plain->nca->section(1).present) plain->nca->OpenFs(1, r);
        out.programs[id] = r;
    }
    // its control data (the update's first; a program without its own has the first program's) and its add-ons
    for (int pass = 0; pass < 4 && out.control.empty(); ++pass)
        for (const Archive& a : all) {
            const bool of_update = pass % 2 == 0;
            if (a.nca->content_type() != fs::ContentType::Control || a.nca->program_id() != (pass < 2 ? out.program_id : first) || a.patch != of_update || (a.patch && (!update || a.version != update->version))) continue;
            fs::StoragePtr image;
            fs::RomFs r;
            fs::RomFs::File f;
            if (a.nca->OpenFs(0, image).empty() && r.Open(image).empty() && r.FindFile("/control.nacp", f)) r.OpenFile(f)->ReadAll(out.control);
        }
    for (const Archive& a : all) {
        const u64 id = a.nca->program_id();
        const bool data = a.nca->content_type() == fs::ContentType::Data || a.nca->content_type() == fs::ContentType::PublicData;
        if (!data || (id & ~u64{0xFFF}) != (out.program_id & ~u64{0x1FFF}) + 0x1000) continue;
        fs::StoragePtr image;
        if (std::string e = a.nca->OpenFs(0, image); e.empty()) out.add_ons[id] = image;
        else out.notes.push_back("add-on " + Hex16(id) + ": " + e);
    }
    return "";
}

// ---- firmware --------------------------------------------------------------------------------------
namespace {
// An installed archive: a file, or a folder of parts "00", "01", ...
class Parts final : public fs::Storage {
public:
    std::vector<fs::StoragePtr> part;
    u64 Size() const override { u64 n = 0; for (const auto& p : part) n += p->Size(); return n; }
    bool Read(u64 off, void* dst, size_t n) const override {
        auto* p = static_cast<u8*>(dst);
        for (const auto& s : part) {
            if (off >= s->Size()) { off -= s->Size(); continue; }
            const size_t k = static_cast<size_t>(std::min<u64>(n, s->Size() - off));
            if (!s->Read(off, p, k)) return false;
            p += k; n -= k; off = 0;
            if (!n) return true;
        }
        return n == 0;
    }
};
} // namespace

size_t Firmware::Open(const std::string& registered_folder, const fs::KeySet& keys) {
    std::error_code ec;
    size_t n = 0;
    for (std::filesystem::directory_iterator it(PathOf(registered_folder), ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() != ".nca") continue;
        fs::StoragePtr s;
        if (it->is_directory(ec)) {
            auto parts = std::make_shared<Parts>();
            for (int k = 0; k < 256; ++k) {
                char name[4];
                std::snprintf(name, sizeof name, "%02X", k);
                auto f = fs::FileStorage::Open(Utf8Of(it->path() / name));
                if (!f) { std::snprintf(name, sizeof name, "%02x", k); f = fs::FileStorage::Open(Utf8Of(it->path() / name)); }
                if (!f) break;
                parts->part.push_back(f);
            }
            s = parts;
        } else s = fs::FileStorage::Open(Utf8Of(it->path()));
        fs::Nca nca;
        fs::StoragePtr romfs;
        if (!s || !nca.Open(s, keys).empty()) continue;
        ++n;
        if (nca.content_type() == fs::ContentType::Data && nca.OpenFs(0, romfs).empty()) data_[nca.program_id()] = romfs;
    }
    return n;
}
bool Firmware::File(u64 title_id, const std::string& path, std::vector<u8>& out) const {
    auto it = data_.find(title_id);
    fs::RomFs r;
    fs::RomFs::File f;
    return it != data_.end() && r.Open(it->second).empty() && r.FindFile(path, f) && r.OpenFile(f)->ReadAll(out);
}
std::vector<u8> Firmware::Font(int type) const {
    static const struct { u64 title; const char* file; } kFonts[] = {
        {0x0100000000000811, "/nintendo_udsg-r_std_003.bfttf"}, {0x0100000000000814, "/nintendo_udsg-r_org_zh-cn_003.bfttf"}, {0x0100000000000814, "/nintendo_udsg-r_ext_zh-cn_003.bfttf"},
        {0x0100000000000813, "/nintendo_udjxh-db_zh-tw_003.bfttf"}, {0x0100000000000812, "/nintendo_udsg-r_ko_003.bfttf"}, {0x0100000000000810, "/nintendo_ext_003.bfttf"}};
    std::vector<u8> f;
    if (type < 0 || type >= static_cast<int>(std::size(kFonts)) || !File(kFonts[type].title, kFonts[type].file, f)) return {};
    return DecodeFont(std::move(f));
}
bool Firmware::Version(u8 v[3]) const {
    std::vector<u8> f;
    if (!File(0x0100000000000809, "/file", f) || f.size() < 0x100) return false;
    std::memcpy(v, f.data(), 3);
    return v[0] != 0;
}

// The file is a header of two words and the font, all XORed with one 32-bit key. The key follows from
// what is known of the content: the second word is the font's size (big-endian), so key = word ^ size; a
// font then starts with its version (0x00010000, or "OTTO").
std::vector<u8> DecodeFont(std::vector<u8> f) {
    if (f.size() < 16) return {};
    const u32 size = static_cast<u32>(f.size() - 8);
    const u8 want[4] = {static_cast<u8>(size >> 24), static_cast<u8>(size >> 16), static_cast<u8>(size >> 8), static_cast<u8>(size)};
    u8 key[4];
    for (int k = 0; k < 4; ++k) key[k] = f[static_cast<size_t>(4 + k)] ^ want[k];
    std::vector<u8> out(f.begin() + 8, f.end());
    for (size_t k = 0; k < out.size(); ++k) out[k] ^= key[k & 3];
    const u8 ttf[4] = {0, 1, 0, 0};
    return !std::memcmp(out.data(), ttf, 4) || !std::memcmp(out.data(), "OTTO", 4) ? out : std::vector<u8>{};
}

std::vector<u8> FontFromCollection(const std::vector<u8>& f, u32 index) {
    auto b32 = [](const std::vector<u8>& d, size_t o) { return o + 4 <= d.size() ? u32{d[o]} << 24 | u32{d[o + 1]} << 16 | u32{d[o + 2]} << 8 | d[o + 3] : 0u; };
    if (f.size() < 12 || std::memcmp(f.data(), "ttcf", 4)) return f;
    if (index >= b32(f, 8)) return {};
    const size_t dir = b32(f, 12 + 4 * size_t{index});
    if (dir + 12 > f.size()) return {};
    const u32 tables = static_cast<u32>(f[dir + 4] << 8 | f[dir + 5]);
    const size_t head = 12 + 16 * size_t{tables};
    if (dir + head > f.size()) return {};
    std::vector<u8> out(f.begin() + static_cast<long>(dir), f.begin() + static_cast<long>(dir + head));
    for (u32 t = 0; t < tables; ++t) { // each table is copied behind the directory, its new offset written there
        const size_t rec = 12 + 16 * size_t{t}, at = b32(out, rec + 8), n = b32(out, rec + 12);
        if (at > f.size() || n > f.size() - at) return {};
        out.resize((out.size() + 3) & ~size_t{3});
        const u32 to = static_cast<u32>(out.size());
        out.insert(out.end(), f.begin() + static_cast<long>(at), f.begin() + static_cast<long>(at + n));
        for (int k = 0; k < 4; ++k) out[rec + 8 + static_cast<size_t>(k)] = static_cast<u8>(to >> (24 - 8 * k));
    }
    return out;
}

std::vector<u8> HostFont(int type) {
    namespace fsys = std::filesystem;
    std::vector<fsys::path> files;
#ifdef _WIN32
    const wchar_t* w = _wgetenv(L"WINDIR");
    const fsys::path d = fsys::path(w ? w : L"C:\\Windows") / "Fonts";
    static const char* const kNames[6][4] = {{"YuGothM.ttc", "meiryo.ttc", "msgothic.ttc", "segoeui.ttf"}, {"msyh.ttc", "simsun.ttc", nullptr, nullptr}, {"msyh.ttc", "simsun.ttc", nullptr, nullptr}, {"msjh.ttc", "mingliu.ttc", nullptr, nullptr}, {"malgun.ttf", "gulim.ttc", nullptr, nullptr}, {nullptr, nullptr, nullptr, nullptr}};
    if (type < 0 || type > 5) return {};
    for (const char* n : kNames[type]) if (n) files.push_back(d / n);
#else
    if (type < 0 || type > 4) return {};
    // Noto Sans CJK (its collection holds Japanese, Korean, Chinese in this order), then any plain sans font
    const u32 index = type == 0 ? 0 : type == 4 ? 1 : type == 3 ? 3 : 2;
    for (const char* n : {"/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc", "/usr/share/fonts/google-noto-cjk/NotoSansCJK-Regular.ttc", "/run/host/fonts/noto-cjk/NotoSansCJK-Regular.ttc"}) {
        std::ifstream f(n, std::ios::binary);
        if (f) return FontFromCollection(std::vector<u8>(std::istreambuf_iterator<char>(f), {}), index);
    }
    if (type == 0)
        for (const char* n : {"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf", "/usr/share/fonts/noto/NotoSans-Regular.ttf", "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf"}) files.emplace_back(n);
#endif
    for (const auto& p : files) {
        std::ifstream f(p, std::ios::binary);
        if (f) return FontFromCollection(std::vector<u8>(std::istreambuf_iterator<char>(f), {}));
    }
    return {};
}

} // namespace nexus::runtime
