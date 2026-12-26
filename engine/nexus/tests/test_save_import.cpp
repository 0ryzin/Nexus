// SPDX-License-Identifier: GPL-3.0-or-later
// The save of the production engine is copied once, and nothing is lost by it. Original NEXUS code.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>

#include "common/paths.h"
#include "horizon/services.h"

using namespace nexus;
namespace stdfs = std::filesystem;
namespace nexus::horizon { std::string SaveDataPath(const HostConfig&, u8, u64, const u64[2], u64, u8, u16); }

static int g_fails = 0;
#define CHECK(c, m) do { if (!(c)) { ++g_fails; std::printf("FAIL %s\n", m); std::fflush(stdout); } } while (0)
static void Put(const stdfs::path& p, const std::string& s) { stdfs::create_directories(p.parent_path()); std::ofstream(p, std::ios::binary) << s; }
static std::string Get(const stdfs::path& p) { std::ifstream f(p, std::ios::binary); std::stringstream s; s << f.rdbuf(); return s.str(); }

int main() {
    const stdfs::path base = stdfs::temp_directory_path() / ("nexus-import-" + std::to_string(std::random_device{}()));
    horizon::HostConfig cfg;
    cfg.save_root = Utf8Of(base / "save");
    const u64 uid[2] = {5, 6}, app = 0x0100000000010000;
    const stdfs::path from = base / "production" / PathOf("0100000000010000-T \xC3\xA9"), dir = PathOf(horizon::SaveDataPath(cfg, 1, app, uid, 0, 1, 0));

    CHECK(horizon::ImportSave(cfg, app, uid, 1, Utf8Of(from)).empty(), "no save: nothing is done");
    CHECK(horizon::EnsureAccountSave(cfg, app, uid).empty(), "the game's own empty save");
    Put(from / ".yuzu_save_size", "x");
    CHECK(horizon::ImportSave(cfg, app, uid, 1, Utf8Of(from)).empty() && stdfs::is_directory(dir / "committed"), "only notes: nothing is done");
    Put(from / "slot0" / "data.sav", "progress");
    Put(from / "system.sav", "settings");
    Put(dir / "committed" / "system.sav", "new game");
    const std::string said = horizon::ImportSave(cfg, app, uid, 1, Utf8Of(from));
    CHECK(said.find("copied (2 files)") != std::string::npos, said.c_str());
    CHECK(Get(dir / "committed" / "slot0" / "data.sav") == "progress" && Get(dir / "committed" / "system.sav") == "settings", "the save is the production engine's");
    CHECK(!stdfs::exists(dir / "committed" / ".yuzu_save_size") && !stdfs::exists(dir / "import"), "without notes and rests");
    CHECK(Get(from / "slot0" / "data.sav") == "progress" && Get(from / ".yuzu_save_size") == "x", "the original is as it was");
    int kept = 0;
    for (const auto& e : stdfs::directory_iterator(base / "save" / "set aside")) kept += Get(e.path() / "committed" / "system.sav") == "new game";
    CHECK(kept == 1, "what was here is kept");
    Put(dir / "committed" / "slot0" / "data.sav", "further");
    CHECK(horizon::ImportSave(cfg, app, uid, 1, Utf8Of(from)).empty() && Get(dir / "committed" / "slot0" / "data.sav") == "further", "only once");
    Put(from / "slot0" / "data.sav", "later there");
    CHECK(horizon::ImportSave(cfg, app, uid, 1, Utf8Of(from)).find("the one here is used") != std::string::npos && Get(dir / "committed" / "slot0" / "data.sav") == "further", "both have gone on: this one stays");
    Put(dir / "committed" / "slot0" / "data.sav", "progress"); // as it was copied
    CHECK(horizon::ImportSave(cfg, app, uid, 1, Utf8Of(from)).find("copied (2 files)") != std::string::npos && Get(dir / "committed" / "slot0" / "data.sav") == "later there",
          "played there and not here: copied again");
    CHECK(horizon::ImportSave(cfg, app, uid, 1, Utf8Of(from)).empty(), "and once");
    const u64 other[2] = {7, 8};
    CHECK(!horizon::ImportSave(cfg, app, other, 1, Utf8Of(from)).empty(), "for each user");
    stdfs::remove_all(base);
    std::printf("save import: %d failures\n", g_fails);
    return g_fails ? 1 : 0;
}
