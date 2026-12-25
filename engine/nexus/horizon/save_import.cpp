// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS: the save the user already has from the production engine, copied once for this one. Original NEXUS code.
//
// The two engines keep their own saves (docs/stage2/INTEGRATION.md). The first time a game starts here, the save from the
// production engine is copied in; that one is only read. A save that is here already is moved to "set aside", never
// deleted. A note says that it was done: what is played here afterwards is not replaced again.
#include "horizon/services.h"

#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>

#include "common/paths.h"

namespace nexus::horizon {

std::string SaveDataPath(const HostConfig& cfg, u8 space, u64 app, const u64 uid[2], u64 system_id, u8 type, u16 index); // fsp_srv.cpp

namespace {
namespace stdfs = std::filesystem;

// NEXUS's and the production engine's own notes inside a save folder are no part of the save.
bool Note(const stdfs::path& p) {
    const std::string n = Utf8Of(p.filename());
    return n.rfind(".yuzu", 0) == 0 || n.rfind(".nexus", 0) == 0;
}
bool HasFiles(const stdfs::path& dir) {
    std::error_code ec;
    for (stdfs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
        if (it->is_regular_file(ec) && !Note(it->path())) return true;
    return false;
}
std::string CopyTree(const stdfs::path& from, const stdfs::path& to, u32& files) {
    std::error_code ec;
    stdfs::create_directories(to, ec);
    if (ec) return "cannot create " + Utf8Of(to);
    stdfs::directory_iterator it(from, ec), end;
    for (; !ec && it != end; it.increment(ec)) {
        if (Note(it->path())) continue;
        const stdfs::file_status s = it->symlink_status(ec);
        if (ec) break;
        if (stdfs::is_directory(s)) {
            if (std::string e = CopyTree(it->path(), to / it->path().filename(), files); !e.empty()) return e;
        } else if (stdfs::is_regular_file(s)) {
            stdfs::copy_file(it->path(), to / it->path().filename(), ec);
            if (ec) return "cannot copy " + Utf8Of(it->path().filename());
            ++files;
        }
    }
    return ec ? "cannot read " + Utf8Of(from) : "";
}
} // namespace

std::string ImportSave(const HostConfig& cfg, u64 app, const u64 uid[2], u8 type, const std::string& from) {
    if (cfg.save_root.empty() || from.empty() || !app) return "";
    const stdfs::path root = PathOf(cfg.save_root), dir = PathOf(SaveDataPath(cfg, 1, app, uid, 0, type, 0)), source = PathOf(from);
    const std::string leaf = Utf8Of(dir.parent_path().filename()) + "_" + Utf8Of(dir.filename());
    const stdfs::path done = root / "imported" / PathOf(leaf + ".txt"), fresh = dir / "import";
    std::error_code ec;
    if (stdfs::exists(done, ec) || !stdfs::is_directory(source, ec) || !HasFiles(source)) return "";
    stdfs::remove_all(fresh, ec); // what an interrupted copy left
    u32 files = 0;
    if (std::string e = CopyTree(source, fresh, files); !e.empty()) { stdfs::remove_all(fresh, ec); return "the save from the NEXUS Engine was not copied: " + e; }
    std::string kept;
    if (HasFiles(dir / "committed") || HasFiles(dir / "previous")) {
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        const stdfs::path aside = root / "set aside" / PathOf(leaf + "_" + std::to_string(now));
        stdfs::create_directories(aside, ec);
        for (const char* part : {"committed", "previous"}) {
            if (!stdfs::exists(dir / part, ec)) continue;
            stdfs::rename(dir / part, aside / part, ec);
            if (ec) { // nothing is lost: put back what was moved
                std::error_code undo;
                if (stdfs::exists(aside / "committed", undo) && !stdfs::exists(dir / "committed", undo)) stdfs::rename(aside / "committed", dir / "committed", undo);
                stdfs::remove_all(fresh, undo);
                return "the save from the NEXUS Engine was not copied: the one that is here cannot be moved";
            }
        }
        kept = "; the one that was here is kept in the folder \"set aside\"";
    } else {
        stdfs::remove_all(dir / "committed", ec); // empty
        stdfs::remove_all(dir / "previous", ec);
    }
    stdfs::rename(fresh, dir / "committed", ec);
    if (ec) return "the save from the NEXUS Engine was not copied: " + ec.message();
    stdfs::create_directories(done.parent_path(), ec);
    std::ofstream(done, std::ios::binary) << "copied from " << from << "\n";
    return "the save from the NEXUS Engine was copied (" + std::to_string(files) + " files)" + kept;
}

} // namespace nexus::horizon
