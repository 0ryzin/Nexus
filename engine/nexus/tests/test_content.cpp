// SPDX-License-Identifier: GPL-3.0-or-later
// Packaged content (runtime/content.h, fs/bucket_tree.h) with the synthetic files of tools/mknca.py: a
// game with its updates (the newest is used: its ExeFS, its control data, and a RomFS merged from the
// game's and the update's data with a counter that changes from range to range), add-ons, a compressed
// RomFS, a firmware folder with a font and a version, damaged and mismatched files; and font decoding and
// collections with fonts made here.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>

#include "fs/bucket_tree.h"
#include "fs/romfs.h"
#include "horizon/services.h"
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
        CHECK(OpenGame(std::make_shared<fs::MemoryStorage>(p), {}, keys, g).find("compressed package") != std::string::npos, "NSZ is named");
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
    horizon::ReadConsoleSettings("[Core]\nuse_speed_limit=false\nspeed_limit=50\n", c);
    CHECK(c.speed_percent == 1000, "no limit");
}

int main(int argc, char** argv) {
    ConsoleSettings();
    Tables();
    Fonts();
    if (argc > 1) Games(argv[1]);
    else std::printf("(no fixture directory: package tests skipped)\n");
    std::printf("content: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
