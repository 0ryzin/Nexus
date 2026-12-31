// SPDX-License-Identifier: GPL-3.0-or-later
// Packaged content (runtime/content.h, fs/bucket_tree.h) with the synthetic files of tools/mknca.py: a
// game with its updates (the newest is used: its ExeFS, its control data, and a RomFS merged from the
// game's and the update's data with a counter that changes from range to range), add-ons, a compressed
// RomFS, a firmware folder with a font and a version, damaged and mismatched files; and font decoding and
// collections with fonts made here.
#include <atomic>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "common/zstd.h"
#include "fs/bucket_tree.h"
#include "fs/partition.h"
#include "fs/romfs.h"
#include "fs/romfs_build.h"
#include "horizon/services.h"
#include "loader/nso.h"
#include "runtime/content.h"

using namespace nexus;
using namespace nexus::runtime;

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL %d: ", __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)

namespace {
std::vector<u8> Bytes(const std::string& p) { std::ifstream f(p, std::ios::binary); return {std::istreambuf_iterator<char>(f), {}}; }
std::string Text(const fs::StoragePtr& romfs, const std::string& path) {
    fs::RomFs r;
    fs::RomFs::File f;
    std::vector<u8> d;
    if (!romfs) return "(no RomFS)";
    if (std::string e = r.Open(romfs); !e.empty()) return "(" + e + ")";
    if (!r.FindFile(path, f)) return "(missing)";
    if (!r.OpenFile(f)->ReadAll(d)) return "(unreadable)";
    return {d.begin(), d.end()};
}
std::string Version(const GameContent& g) { return g.control.size() == 0x4000 ? reinterpret_cast<const char*>(&g.control[0x3060]) : "(none)"; }

void Games(const std::string& dir) {
    fs::KeySet keys;
    const auto text = Bytes(dir + "/test.keys");
    keys.LoadText(std::string(text.begin(), text.end()));
    auto open = [&](const char* n) -> fs::StoragePtr { return fs::FileStorage::Open(dir + "/" + n); };
    auto game = open("base.nsp"), update = open("update.nsp"), old = open("old_update.nsp"), addon = open("addon.nsp");
    CHECK(game && update && old && addon, "the test files");
    std::string numbers;
    for (int k = 0; k < 70 * 256; ++k) numbers += static_cast<char>(k);
    {
        GameContent g;
        const std::string e = OpenGame(game, {}, keys, g);
        CHECK(e.empty() && g.program_id == 0x0100000000AB0000ull && g.update_version == 0 && g.notes.empty(), "the game alone: %s", e.c_str());
        CHECK(Text(g.romfs, "/hello.txt") == "hello from a NEXUS RomFS\n" && Version(g) == "1.0.0" && !g.exefs.count("update.txt") && g.exefs.count("main"), "its files (%s, %s)", Text(g.romfs, "/hello.txt").c_str(), Version(g).c_str());
    }
    for (u32 program = 0; program < 3; ++program) { // a game of two programs
        GameContent g;
        const std::string e = OpenGame(open("two.nsp"), {}, keys, g, program);
        if (program == 2) { CHECK(e == "the game has no program 2", "%s", e.c_str()); continue; }
        CHECK(e.empty() && g.program_id == 0x0100000000AB0000ull + program && Version(g) == "1.0.0", "program %u (%s, %s)", program, e.c_str(), Version(g).c_str());
        CHECK(Text(g.romfs, "/hello.txt") == (program ? "hello from the second program\n" : "hello from a NEXUS RomFS\n"), "its own data");
        CHECK(g.programs.size() == 2 && Text(g.programs[0x0100000000AB0001ull], "/hello.txt") == "hello from the second program\n" && Text(g.programs[0x0100000000AB0000ull], "/hello.txt") == "hello from a NEXUS RomFS\n", "and the other's");
    }
    for (int order = 0; order < 2; ++order) {
        GameContent g;
        const std::string e = OpenGame(game, order ? std::vector<fs::StoragePtr>{update, addon, old} : std::vector<fs::StoragePtr>{old, addon, update}, keys, g);
        CHECK(e.empty() && g.notes.empty() && g.update_version == 0x20000, "with two updates and an add-on: the newer one (%s, %x, %s)", e.c_str(), g.update_version, g.notes.empty() ? "" : g.notes[0].c_str());
        CHECK(g.exefs.count("update.txt") && Version(g) == "1.2.0", "the update's program and control data (%s)", Version(g).c_str());
        CHECK(Text(g.romfs, "/hello.txt") == "hello from the update\n" && Text(g.romfs, "/more/note.txt") == "note\n" && Text(g.romfs, "/new.bin").size() == 50000, "the merged RomFS (%s)", Text(g.romfs, "/hello.txt").c_str());
        std::string longer = numbers;
        for (int k = 0; k < 300; ++k) longer += "longer now";
        CHECK(Text(g.romfs, "/data/numbers.bin") == longer, "a file from both");
        CHECK(g.add_ons.size() == 1 && Text(g.add_ons.begin()->second, "/extra.txt") == "an add-on\n" && g.add_ons.begin()->first == 0x0100000000AB1003ull, "the add-on");
        // reads of any size at any place give the same bytes
        std::vector<u8> all;
        g.romfs->ReadAll(all);
        u32 x = 99;
        bool same = true;
        for (int k = 0; k < 2000 && same; ++k) {
            x = x * 1664525 + 1013904223;
            const size_t at = x % all.size(), n = std::min<size_t>((x >> 8) % 9000, all.size() - at);
            std::vector<u8> b(n);
            same = g.romfs->Read(at, b.data(), n) && !std::memcmp(b.data(), all.data() + at, n);
        }
        CHECK(same, "random reads agree");
    }
    {
        GameContent g;
        CHECK(OpenGame(update, {}, keys, g).find("update") != std::string::npos, "an update opened as a game is refused");
        GameContent h; // an update damaged all over: the game starts without it, and says why
        auto raw = Bytes(dir + "/update.nsp");
        for (size_t at = 0x2000; at < raw.size(); at += 0x100) raw[at] ^= 0x55;
        const std::string e = OpenGame(game, {std::make_shared<fs::MemoryStorage>(raw)}, keys, h);
        CHECK(e.empty() && h.update_version == 0 && !h.notes.empty() && Text(h.romfs, "/hello.txt") == "hello from a NEXUS RomFS\n" && Version(h) == "1.0.0", "a damaged update is left out (%s)", h.notes.empty() ? "no note" : h.notes[0].c_str());
        size_t left_out = 0; // whatever single place is damaged, the game itself opens
        for (size_t at = 0x4100; at < raw.size(); at += raw.size() / 40) {
            auto one = Bytes(dir + "/update.nsp");
            for (size_t k = 0; k < 64 && at + k < one.size(); ++k) one[at + k] ^= 0xA5;
            GameContent d;
            CHECK(OpenGame(game, {std::make_shared<fs::MemoryStorage>(one)}, keys, d).empty() && d.exefs.count("main"), "damage at %zx", at);
            left_out += d.update_version == 0;
            Text(d.romfs, "/new.bin");
        }
        CHECK(left_out > 0, "some damage makes the update unusable");
        GameContent i;
        CHECK(OpenGame(game, {std::make_shared<fs::MemoryStorage>(std::vector<u8>(100, 1))}, keys, i).empty() && i.notes.size() == 1, "a file that is no package is noted");
        CHECK(!OpenGame(nullptr, {}, keys, i).empty(), "no file");
    }
    {
        GameContent g;
        const std::string e = OpenGame(open("compressed.nca"), {}, keys, g);
        CHECK(e.empty(), "a compressed RomFS: %s", e.c_str());
        const std::string z = Text(g.romfs, "/zeros.bin"), r = Text(g.romfs, "/runs.bin");
        bool ok = z.size() == 70000 && z.find_first_not_of('\0') == std::string::npos && r.size() == 70000;
        for (size_t k = 0; k < r.size() && ok; ++k) ok = static_cast<u8>(r[k]) == k / 700;
        CHECK(ok && Text(g.romfs, "/noise.bin").size() == 40000, "its files (%zu, %zu)", z.size(), r.size());
    }
    { // a game of which only what its update uses is there: the update gives the same files as with the whole game
        GameContent whole, thin;
        std::string e = OpenGame(open("base.nsp"), {open("update.nsp")}, keys, whole);
        CHECK(e.empty(), "the whole game with its update: %s", e.c_str());
        e = OpenGame(open("sparse.nsp"), {open("update.nsp")}, keys, thin);
        CHECK(e.empty() && thin.notes.empty(), "a sparse game with its update: %s%s", e.c_str(), thin.notes.empty() ? "" : thin.notes[0].c_str());
        std::vector<u8> a, b;
        CHECK(whole.romfs && thin.romfs && whole.romfs->ReadAll(a) && thin.romfs->ReadAll(b) && a == b && !a.empty(), "the same RomFS (%zu, %zu bytes)", a.size(), b.size());
        CHECK(Text(thin.romfs, "/hello.txt") == "hello from the update\n", "the update's file");
    }
    { // a compressed package is named as one
        std::vector<u8> p(0x40, 0); // a PFS0 of one empty file "a.ncz"
        std::memcpy(p.data(), "PFS0", 4);
        p[4] = 1; p[8] = 8;
        std::memcpy(p.data() + 0x28, "a.ncz", 5);
        GameContent g;
        CHECK(OpenGame(std::make_shared<fs::MemoryStorage>(p), {}, keys, g).find("compressed archive is truncated") != std::string::npos, "an empty compressed archive");
    }
    { // SHA3-256 hashes, hash layers left unencrypted
        GameContent g;
        const std::string e = OpenGame(open("sha3.nca"), {}, keys, g);
        CHECK(e.empty() && g.exefs.count("main") && Text(g.romfs, "/hello.txt") == "hello from a NEXUS RomFS\n", "an archive of a newer SDK: %s", e.c_str());
        auto bad = Bytes(dir + "/sha3.nca");
        const size_t at = 0xC00 + 0x2000; // inside the ExeFS
        bad[at] ^= 1;
        GameContent d;
        CHECK(OpenGame(std::make_shared<fs::MemoryStorage>(bad), {}, keys, d).find("hash") != std::string::npos, "damage is noticed with SHA3 too");
    }
    { // firmware: one archive in a file, one in parts
        Firmware f;
        CHECK(f.Open(dir + "/registered", keys) == 2, "two archives");
        u8 v[3] = {};
        CHECK(f.Version(v) && v[0] == 17 && v[1] == 0 && v[2] == 1, "the version (%u.%u.%u)", v[0], v[1], v[2]);
        CHECK(!f.Font(0).empty() && f.Font(0) == Bytes(dir + "/font.ttf"), "the standard font, decoded");
        CHECK(f.Font(4).empty() && f.Font(9).empty() && f.Data(0x0100000000000811ull) && !f.Data(1), "what is missing is missing");
        Firmware none;
        CHECK(none.Open(dir + "/nowhere", keys) == 0 && !none.Version(v), "no folder");
    }
}

void Tables() { // range tables large enough for a second level, and damaged ones
    const u32 per = (0x4000 - 0x10) / 0x18, count = per * 2100;
    const u64 offsets = (0x4000 - 0x10) / 8, sets = 2100, l2 = (sets + offsets - 1) / offsets, second = (sets - (offsets - (l2 - 1)) + offsets - 1) / offsets;
    std::vector<u8> t((1 + second + sets) * 0x4000, 0);
    auto put = [&](size_t at, auto v) { std::memcpy(&t[at], &v, sizeof v); };
    const u64 end = u64{count} * 0x10;
    put(8, end);
    for (u64 s = 0; s < sets; ++s) {
        const size_t at = (1 + second + s) * 0x4000;
        put(at, static_cast<u32>(s)); put(at + 4, per);
        for (u32 k = 0; k < per; ++k) { put(at + 0x10 + k * 0x18, (s * per + k) * 0x10); t[at + 0x10 + k * 0x18 + 0x10] = 1; }
    }
    fs::StoragePtr out;
    std::string e = fs::OpenCompressed(std::make_shared<fs::MemoryStorage>(std::vector<u8>(16)), fs::MemoryStorage(t), count, out);
    std::vector<u8> b(100, 9);
    CHECK(e.empty() && out->Size() == end && out->Read(end - 100, b.data(), 100) && b[0] == 0 && b[99] == 0 && !out->Read(end - 50, b.data(), 100), "a table of %u ranges: %s", count, e.c_str());
    CHECK(!fs::OpenCompressed(out, fs::MemoryStorage(t), count + per, out).empty(), "more entries than it holds");
    t[(1 + second) * 0x4000 + 0x10 + 0x18] = 0; // the second range starts where the first does
    t[(1 + second) * 0x4000 + 0x10 + 0x18 + 1] = 0;
    CHECK(!fs::OpenCompressed(out, fs::MemoryStorage(t), count, out).empty(), "ranges out of order");
}

void Fonts() {
    CHECK(DecodeFont(std::vector<u8>(10)).empty() && DecodeFont(std::vector<u8>(100, 7)).empty(), "not a font");
    // a collection of two fonts sharing a table
    std::vector<u8> c(12 + 8 + 2 * (12 + 32) + 24, 0);
    auto be = [&](size_t at, u32 v) { for (int k = 0; k < 4; ++k) c[at + static_cast<size_t>(k)] = static_cast<u8>(v >> (24 - 8 * k)); };
    std::memcpy(&c[0], "ttcf", 4);
    be(8, 2);
    const size_t d[2] = {20, 64}, data = 108;
    for (size_t f = 0; f < 2; ++f) {
        be(12 + 4 * f, static_cast<u32>(d[f]));
        be(d[f], 0x00010000);
        c[d[f] + 5] = 2;
        std::memcpy(&c[d[f] + 12], "aaaa", 4); be(d[f] + 20, static_cast<u32>(data)); be(d[f] + 24, 6);
        std::memcpy(&c[d[f] + 28], "bbbb", 4); be(d[f] + 36, static_cast<u32>(data + 8 + 8 * f)); be(d[f] + 40, 4);
    }
    for (size_t k = 0; k < 24; ++k) c[data + k] = static_cast<u8>(0x80 + k);
    const auto one = FontFromCollection(c, 1);
    CHECK(one.size() == 44 + 8 + 4 && one[0] == 0 && one[1] == 1 && one[12 + 11] == 44 && one[28 + 11] == 52 && one[44] == 0x80 && one[52] == 0x90, "the second font of a collection as a file (%zu)", one.size());
    CHECK(FontFromCollection(c, 2).empty() && FontFromCollection(one) == one, "one that is not there; a plain font stays as it is");
}

// ---- zstd (tools/zstdenc.py makes the files: written with common/zstd.cpp, not by another tool)
void Zstd(const std::string& dir) {
    u32 seed = 1;
    auto rnd = [&seed] { seed = seed * 1664525 + 1013904223; return seed >> 8; };
    for (const char* name : {"text", "numbers", "runs", "noise", "patterns", "short", "one", "none"}) {
        const auto raw = Bytes(dir + "/zstd/" + name + ".raw");
        for (int k = 0; k < 4; ++k) {
            const auto z = Bytes(dir + "/zstd/" + name + "." + std::to_string(k) + ".zst");
            std::vector<u8> out;
            std::string e = ZstdDecompress(z, raw.size(), out);
            CHECK(!z.empty() && e.empty() && out == raw, "%s.%d: %s", name, k, e.c_str());
            // as a stream, whose source gives it piece by piece
            size_t at = 0;
            std::vector<u8> all;
            ZstdStream s([&](void* d, size_t n) { if (n > z.size() - at) return false; if (n) std::memcpy(d, z.data() + at, n); at += n; return true; });
            for (std::span<const u8> part;;) {
                e = s.Next(part);
                if (!e.empty() || part.empty()) break;
                all.insert(all.end(), part.begin(), part.end());
            }
            CHECK(e.empty() && all == raw && at == z.size(), "%s.%d as a stream: %s", name, k, e.c_str());
            // damaged and cut off: said, or (without a checksum in the damaged part) other data, never a crash
            if (raw.empty()) continue;
            CHECK(!ZstdDecompress(std::span(z).first(z.size() - 1), raw.size(), out).empty() && !ZstdDecompress(z, raw.size() - 1, out).empty() && !ZstdDecompress(z, raw.size() + 1, out).empty(), "%s.%d cut off, and with wrong sizes", name, k);
            int missed = 0;
            for (int t = 0; t < 60; ++t) {
                auto bad = z;
                const size_t p = 5 + rnd() % (z.size() - 5);
                bad[p] ^= static_cast<u8>(1u << (rnd() & 7));
                if (ZstdDecompress(bad, raw.size(), out).empty() && out != raw) ++missed;
            }
            CHECK(!missed, "%s.%d: %d damaged files taken for good ones", name, k, missed);
        }
    }
}

// ---- compressed packages, game card images, NUP packages
bool Same(const fs::StoragePtr& a, const fs::StoragePtr& b) {
    std::vector<u8> x, y;
    return a && b && a->Size() == b->Size() && a->ReadAll(x) && b->ReadAll(y) && x == y;
}
void Forms(const std::string& dir) {
    fs::KeySet keys;
    const auto text = Bytes(dir + "/test.keys");
    keys.LoadText(std::string(text.begin(), text.end()));
    auto open = [&](const std::string& n) -> fs::StoragePtr { return fs::FileStorage::Open(dir + "/" + n); };
    // the archive inside is the original one, byte for byte, also read from the middle
    auto inside = [&](const std::string& package, const char* ext, bool card) -> fs::StoragePtr {
        fs::Partition root, p;
        const auto f = open(package);
        if (!f) return nullptr;
        if (card) {
            if (!root.Open(fs::Sub(f, 0xF000, f->Size() - 0xF000)).empty() || !root.Find("secure") || !p.Open(root.OpenFile(*root.Find("secure"))).empty()) return nullptr;
        } else if (!p.Open(f).empty()) return nullptr;
        for (const auto& e : p.entries()) if (e.name.ends_with(ext)) return p.OpenFile(e);
        return nullptr;
    };
    const struct { const char *name, *original; bool card; } kPacked[] = {{"base.nsz", "program.nca", false}, {"base_blocks.nsz", "program.nca", false}, {"base.xcz", "program.nca", true}, {"update.nsz", "update.nca", false}};
    for (const auto& c : kPacked) {
        const auto original = open(c.original);
        for (int order = 0; order < 2; ++order) {
            fs::StoragePtr nca;
            const std::string e = fs::OpenNcz(inside(c.name, ".ncz", c.card), {}, nca);
            CHECK(e.empty(), "%s: %s", c.name, e.c_str());
            if (!e.empty()) continue;
            std::vector<u8> a(5000), b(5000);
            u32 at = 12345;
            bool same = true;
            if (order) for (int k = 0; k < 200; ++k, at = (at * 7919 + 17) % static_cast<u32>(original->Size() - 5000)) same = same && nca->Read(at, a.data(), 1 + at % 5000) && original->Read(at, b.data(), 1 + at % 5000) && !std::memcmp(a.data(), b.data(), 1 + at % 5000);
            CHECK(same && Same(nca, original) && !nca->Read(nca->Size() - 1, a.data(), 2), "%s holds the archive as it was", c.name);
        }
    }
    const std::string add_on = "an add-on\n";
    struct Case { const char* game; std::vector<const char*> extra; bool updated, add_on; };
    for (const Case& c : {Case{"base.nsz", {}, false, false}, {"base.nsz", {"update.nsz", "addon.nsp"}, true, true}, {"base_blocks.nsz", {"update.nsp"}, true, false}, {"base.xci", {}, false, false},
                          {"base.xci", {"update.nsz"}, true, false}, {"base.xcz", {}, false, false}, {"base.xcz", {"update.nsp"}, true, false}, {"base.nup", {}, false, false},
                          {"base.nup", {"update.nup", "addon.nup"}, true, true}, {"all.nup", {}, true, true}}) {
        std::vector<fs::StoragePtr> extra;
        for (const char* x : c.extra) extra.push_back(open(x));
        GameContent g;
        const std::string e = OpenGame(open(c.game), extra, keys, g);
        CHECK(e.empty() && g.program_id == 0x0100000000AB0000ull && g.notes.empty() && g.exefs.count("main") && g.exefs.count("main.npdm"), "%s: %s%s", c.game, e.c_str(), g.notes.empty() ? "" : g.notes[0].c_str());
        CHECK(Text(g.romfs, "/hello.txt") == (c.updated ? "hello from the update\n" : "hello from a NEXUS RomFS\n") && Text(g.romfs, "/more/deeper/leaf.txt") == "leaf\n" && Version(g) == (c.updated ? "1.2.0" : "1.0.0") &&
              g.exefs.count("update.txt") == c.updated && Text(g.romfs, "/data/numbers.bin").size() == (c.updated ? 70 * 256 + 3000u : 70 * 256u), "%s: its files (%s, %s)", c.game, Text(g.romfs, "/hello.txt").c_str(), Version(g).c_str());
        CHECK(c.add_on ? g.add_ons.size() == 1 && Text(g.add_ons[0x0100000000AB1003ull], "/extra.txt") == add_on : g.add_ons.empty(), "%s: add-ons", c.game);
    }
    {
        GameContent g;
        const std::string e = OpenGame(open("game.nsz"), {}, keys, g);
        CHECK(e.empty() && Text(g.romfs, "/hello.txt") == "hello from a NEXUS RomFS\n", "a compressed package with a title key: %s", e.c_str());
    }
    {
        GameContent g;
        CHECK(OpenGame(open("complete.nup"), {}, keys, g).empty() && Text(g.romfs, "/hello.txt") == "hello from the update\n" && Text(g.romfs, "/more/note.txt") == "(missing)", "an update that says it is complete");
    }
    {
        GameContent g;
        CHECK(OpenGame(open("switch2.nup"), {}, keys, g).empty() && g.switch2, "a Switch 2 game is known by its number");
    }
    {
        GameContent g, h, i;
        std::string e = OpenGame(open("control.nca"), {}, keys, g);
        CHECK(e.find("name and icon") != std::string::npos, "an archive that is not a program: %s", e.c_str());
        e = OpenGame(open("addon.nup"), {}, keys, h);
        CHECK(e.find("add-ons only") != std::string::npos, "%s", e.c_str());
        e = OpenGame(open("program.nca"), {}, keys, i);
        CHECK(e.empty() && Text(i.romfs, "/hello.txt") == "hello from a NEXUS RomFS\n", "a program's archive alone: %s", e.c_str());
    }
    // damaged packages are refused or read as something else, without a crash
    u32 seed = 7;
    auto rnd = [&seed] { seed = seed * 1664525 + 1013904223; return seed >> 8; };
    for (const char* n : {"base.nsz", "base_blocks.nsz", "base.xcz", "all.nup"}) {
        const auto good = Bytes(dir + "/" + n);
        for (int t = 0; t < 60; ++t) {
            auto bad = good;
            if (t % 6 == 0) bad.resize(rnd() % bad.size());
            else for (int k = 0; k < 4; ++k) bad[rnd() % (t % 2 ? bad.size() : std::min<size_t>(bad.size(), 0x8000))] ^= static_cast<u8>(1 + rnd() % 255);
            GameContent g;
            const std::string e = OpenGame(std::make_shared<fs::MemoryStorage>(std::move(bad)), {}, keys, g);
            if (e.empty()) Text(g.romfs, "/hello.txt");
        }
    }
    ++checks;
    // NSO modules of newer SDKs
    loader::NsoImage zstd, zbic;
    const std::string e1 = loader::LoadNso(Bytes(dir + "/main_zstd.nso"), zstd), e2 = loader::LoadNso(Bytes(dir + "/main_zbic.nso"), zbic);
    CHECK(e1.empty() && e2.empty() && zstd.text.data == zbic.text.data && !zstd.text.data.empty(), "modules compressed with zstd: %s %s", e1.c_str(), e2.c_str()); // (their hashes are checked)
}

// A long stream goes through a temporary file, as far as it is read; what is told, and giving up.
void Long(const std::string& dir) {
    std::vector<u8> z = {0x28, 0xB5, 0x2F, 0xFD, 0x00, 0x38}; // blocks of one byte repeated, 128 KiB window
    const u32 blocks = 803, size = 128 * 1024;
    for (u32 k = 0; k < blocks; ++k) { const u32 h = (k + 1 == blocks) | 1 << 1 | size << 3; z.insert(z.end(), {static_cast<u8>(h), static_cast<u8>(h >> 8), static_cast<u8>(h >> 16), static_cast<u8>(k)}); }
    const u64 total = u64{blocks} * size;
    fs::Unpack u;
    u.folder = dir + "/unpacked";
    std::atomic<u64> told = 0;
    std::atomic<bool> go_on = true;
    std::string why;
    u.progress = [&](u64 done, u64 all) { told = done; return all == total && go_on; };
    u.failed = [&](const std::string& e) { why = e; };
    {
        fs::ZstdStorage s(std::make_shared<fs::MemoryStorage>(z), total, u);
        u8 b[3];
        CHECK(!s.Ready(0, 1) && s.Read(size - 1, b, 3) && b[0] == 0 && b[1] == 1 && b[2] == 1 && !s.Ready(size - 1, 3), "the start"); // (a file is never read under a lock that a game's cores need)
        CHECK(s.Read(total - 1, b, 1) && b[0] == static_cast<u8>(blocks - 1) && told > total / 2, "the end");
        CHECK(s.Read(300 * u64{size} - 1, b, 2) && b[0] == static_cast<u8>(299) && b[1] == static_cast<u8>(300) && !s.Read(total - 1, b, 2), "back in the middle");
    }
    { // read by several threads at once, while it is unpacked and after
        fs::ZstdStorage s(std::make_shared<fs::MemoryStorage>(z), total, u);
        std::atomic<int> wrong = 0;
        std::vector<std::thread> readers;
        for (u32 t = 0; t < 4; ++t)
            readers.emplace_back([&, t] {
                std::mt19937 rnd(t + 1);
                std::vector<u8> d(300000);
                for (int k = 0; k < 200; ++k) {
                    const u64 most = std::min<u64>(total, (u64{static_cast<u64>(k)} + 1) * total / 150), n = 1 + rnd() % std::min<u64>(d.size(), most), at = rnd() % (most - n + 1);
                    if (!s.Read(at, d.data(), static_cast<size_t>(n))) { ++wrong; continue; }
                    for (u64 i = 0; i < n; i += 997) wrong += d[static_cast<size_t>(i)] != static_cast<u8>((at + i) / size);
                }
            });
        for (std::thread& t : readers) t.join();
        CHECK(!wrong, "read by several threads: %d wrong", wrong.load());
    }
    go_on = false;
    {
        fs::ZstdStorage s(std::make_shared<fs::MemoryStorage>(z), total, u);
        u8 b;
        CHECK(!s.Read(total - 1, &b, 1) && why == "stopped" && s.error() == "stopped", "given up");
    }
    std::error_code ec;
    CHECK(std::filesystem::is_empty(dir + "/unpacked", ec), "the temporary files are gone");
}

// The names' hash tables, as a game's own code looks files up.
void Image() {
    std::map<std::string, fs::StoragePtr> files;
    for (int k = 0; k < 500; ++k) files["/d" + std::to_string(k % 23) + "/x/file " + std::to_string(k)] = std::make_shared<fs::MemoryStorage>(std::vector<u8>(static_cast<size_t>(k), static_cast<u8>(k)));
    const auto s = fs::BuildRomFs(files);
    std::vector<u8> d;
    CHECK(s && s->ReadAll(d), "an image");
    auto w = [&](u64 at) { u32 v; std::memcpy(&v, &d[static_cast<size_t>(at)], 4); return v; };
    auto l = [&](u64 at) { u64 v; std::memcpy(&v, &d[static_cast<size_t>(at)], 8); return v; };
    auto find = [&](int table, u32 parent, const std::string& name) { // (table 0: folders, 1: files)
        const u64 hash = l(8 + 32 * static_cast<u64>(table)), n = l(16 + 32 * static_cast<u64>(table)) / 4, meta = l(24 + 32 * static_cast<u64>(table));
        const u32 fields = table ? 0x20 : 0x18;
        u32 h = parent ^ 123456789;
        for (char c : name) h = (h >> 5 | h << 27) ^ static_cast<u8>(c);
        for (u32 e = w(hash + 4 * (h % n)); e != ~0u; e = w(meta + e + fields - 8))
            if (w(meta + e) == parent && w(meta + e + fields - 4) == name.size() && !std::memcmp(&d[static_cast<size_t>(meta + e + fields)], name.data(), name.size())) return e;
        return ~0u;
    };
    int bad = 0;
    for (int k = 0; k < 500; ++k) {
        const u32 dir = find(0, 0, "d" + std::to_string(k % 23)), x = dir == ~0u ? dir : find(0, dir, "x"), f = x == ~0u ? x : find(1, x, "file " + std::to_string(k));
        if (f == ~0u || l(l(56) + f + 16) != static_cast<u64>(k) || (k && d[static_cast<size_t>(l(0x48) + l(l(56) + f + 8) + static_cast<u64>(k) - 1)] != static_cast<u8>(k))) ++bad;
    }
    CHECK(!bad && find(1, 0, "none") == ~0u, "%d of 500 files not found by their hashes", bad);
}
} // namespace

static void ConsoleSettings() {
    horizon::HostConfig c;
    horizon::ReadConsoleSettings("", c);
    CHECK(c.docked && c.language == "en-US" && c.region == 1, "without a file: the application's defaults");
    horizon::ReadConsoleSettings("[Controls]\nlanguage_index=5\n[System]\r\nuse_docked_mode\\default=false\r\nuse_docked_mode=0\r\nlanguage_index\\default=false\nlanguage_index=2\nregion_index\\default=false\nregion_index=4\n[Core]\nregion_index=0\n", c);
    CHECK(!c.docked && c.language == "fr" && c.region == 5, "handheld, French, China (%d %s %d)", c.docked, c.language.c_str(), c.region);
    horizon::ReadConsoleSettings("[System]\nlanguage_index\\default=true\nlanguage_index=3\nregion_index=99\nuse_docked_mode=true\n", c);
    CHECK(c.docked && c.language == "en-US" && c.region == 1, "a default stays one, and so does a wrong number");
    horizon::ConsoleSettings s = horizon::ReadConsoleSettings("", c);
    CHECK(s.vsync == 2 && s.aspect == 0 && s.filter == 1 && s.antialiasing == 0 && s.device == -1 && s.anisotropy == 0 && c.speed_percent == 100, "the picture as the game has it");
    s = horizon::ReadConsoleSettings("[Renderer]\nuse_vsync=1\naspect_ratio=4\nscaling_filter=0\nmax_anisotropy=5\n[Core]\nuse_speed_limit=true\nspeed_limit=150\n", c);
    CHECK(s.vsync == 1 && s.aspect == 4 && s.filter == 0 && s.anisotropy == 16 && c.speed_percent == 150, "the user's picture and speed");
    CHECK(!s.mono && !s.muted && !s.silent, "stereo, with sound");
    s = horizon::ReadConsoleSettings("[System]\nsound_index=0\n[Audio]\naudio_muted=true\noutput_engine=3\n", c);
    CHECK(s.mono && s.muted && s.silent, "mono, muted, no device");
    CHECK(c.refresh_rate == 60, "the display's rate, when nothing is said");
    horizon::ReadConsoleSettings("[Renderer]\nnexus_refresh_rate=120\n", c);
    CHECK(c.refresh_rate == 120, "the user's rate");
    horizon::ReadConsoleSettings("[Core]\nuse_speed_limit=false\nspeed_limit=50\n", c);
    CHECK(c.speed_percent == 1000, "no limit");
}

int main(int argc, char** argv) {
    ConsoleSettings();
    Tables();
    Fonts();
    Image();
    if (argc > 1) { Games(argv[1]); Zstd(argv[1]); Forms(argv[1]); Long(argv[1]); }
    else std::printf("(no fixture directory: package tests skipped)\n");
    std::printf("content: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
