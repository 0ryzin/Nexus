// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS: committing save data (HostFileSystem::Commit): the committed tree is what the program wrote, a file that did not change is not written
// again, no later write reaches a committed tree, and a file held open by another program is waited for. Original NEXUS code.
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <map>
#include <thread>

#include "horizon/host_fs.h"
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#undef CreateFile
#undef DeleteFile
#undef CreateDirectory
#endif

namespace stdfs = std::filesystem;
using nexus::horizon::HostFileSystem;
static int passed, failed;
static void Check(bool ok, const char* what) { ok ? ++passed : ++failed; if (!ok) std::printf("FAIL %s\n", what); }
static std::string Get(const stdfs::path& p) { std::ifstream f(p, std::ios::binary); return {std::istreambuf_iterator<char>(f), {}}; }
static void Put(const stdfs::path& p, const std::string& s) { std::ofstream(p, std::ios::binary | std::ios::trunc) << s; }
static std::map<std::string, std::string> Tree(const stdfs::path& d) {
    std::map<std::string, std::string> t;
    for (const auto& e : stdfs::recursive_directory_iterator(d)) t[e.path().lexically_relative(d).generic_string()] = e.is_directory() ? "/" : Get(e.path());
    return t;
}
static void Write(HostFileSystem& fs, const std::string& p, const std::string& s) { // as IFile does
    Check(fs.Acquire(p, true).ok(), "open for writing");
    Put(fs.Host(p), s);
    fs.Release(p, true);
}

int main() {
    const stdfs::path dir = stdfs::temp_directory_path() / ("nexus_commit_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const stdfs::path working = dir / "working", committed = dir / "committed";
    stdfs::create_directories(committed);
    const auto mount = [&] { stdfs::remove_all(working); stdfs::copy(committed, working, stdfs::copy_options::recursive); return HostFileSystem(working).root(); };
    {
        HostFileSystem fs(mount());
        Check(fs.CreateDirectory("/a").ok() && fs.CreateDirectory("/a/b").ok() && fs.CreateDirectory("/empty").ok(), "directories");
        Check(fs.CreateFile("/a/b/one", 3).ok() && fs.CreateFile("/two", 0).ok() && fs.CreateFile("/a/three", 0).ok(), "files");
        Write(fs, "/a/b/one", "one"); Write(fs, "/two", "two"); Write(fs, "/a/three", "three");
        Check(fs.Commit(dir).ok() && Tree(working) == Tree(committed) && Tree(committed).size() == 6, "the first commit");
        Check(!stdfs::exists(dir / "previous") && !stdfs::exists(dir / "staging"), "nothing left over");

        const auto links = [&](const char* p) { return stdfs::hard_link_count(committed / p); };
        const auto before = stdfs::last_write_time(committed / "two");
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        Write(fs, "/a/b/one", "ONE"); // of the same size
        Check(fs.Commit(dir).ok() && Tree(working) == Tree(committed) && Get(committed / "a/b/one") == "ONE", "one file changed, same size");
        Check(stdfs::last_write_time(committed / "two") == before && links("two") == 1, "the others are the files they were");
        Write(fs, "/two", "TWO, longer");
        Check(Get(committed / "two") == "two", "a write does not reach the committed tree");
        Check(fs.Rename("/a", "/c", true).ok() && fs.DeleteFile("/two").ok() && fs.CreateFile("/two", 2).ok(), "moved, deleted, made again");
        Check(fs.Commit(dir).ok() && Tree(working) == Tree(committed) && Get(committed / "c/b/one") == "ONE" && Get(committed / "two") == std::string(2, '\0'), "and committed");
        Check(fs.Rename("/c/b", "/empty/b", true).ok() && fs.CreateDirectory("/c/b").ok() && fs.CreateFile("/c/b/one", 3).ok() && fs.Commit(dir).ok() && Tree(working) == Tree(committed), "another file under a name that was there");
        Check(fs.CleanDirectory("/c").ok() && fs.DeleteDirectory("/empty", true).ok() && fs.Commit(dir).ok() && Tree(working) == Tree(committed) && Tree(committed).size() == 2, "emptied");

        // a file that stays open for writing over a commit
        Check(fs.Acquire("/two", true).ok(), "open");
        Put(working / "two", "AA"); Check(fs.Commit(dir).ok() && Get(committed / "two") == "AA", "committed while open");
        Put(working / "two", "BB"); Check(fs.Commit(dir).ok() && Get(committed / "two") == "BB", "and what is written after it");
        fs.Release("/two", true);
        Check(fs.Commit(dir).ok(), "closed");
        Put(dir / "staging", "x"); // (would be removed by a commit that does something)
        Check(fs.Commit(dir).ok() && stdfs::exists(dir / "staging"), "nothing changed: nothing done");
        stdfs::remove(dir / "staging");
#if defined(_WIN32)
        Write(fs, "/two", "CC");
        HANDLE h = CreateFileW((committed / "two").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        std::thread scanner([h] { Sleep(200); CloseHandle(h); });
        Check(h != INVALID_HANDLE_VALUE && fs.Commit(dir).ok() && Get(committed / "two") == "CC", "a file held open for 0.2 s by another program");
        scanner.join();
#endif
    }
    { // a large save: 200 files of 256 KiB, one small one changes
        for (int k = 0; k < 200; ++k) Put(committed / ("f" + std::to_string(k)), std::string(256 << 10, static_cast<char>(k)));
        HostFileSystem fs(mount());
        const auto time = [&] { const auto a = std::chrono::steady_clock::now(); Check(fs.Commit(dir).ok(), "commit"); return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - a).count(); };
        double some = 1e9, all = 1e9;
        for (int k = 0; k < 5; ++k) { Write(fs, "/two", std::to_string(k)); some = std::min(some, time()); }
        Check(Tree(working) == Tree(committed), "the large save");
        for (int k = 0; k < 5; ++k) { for (int f = 0; f < 200; ++f) { fs.Acquire("/f" + std::to_string(f), true); fs.Release("/f" + std::to_string(f), true); } all = std::min(all, time()); }
        std::printf("a commit of 201 files, 50 MiB: %.1f ms with one changed, %.1f ms with all\n", some, all);
    }
    { // a mount that is only read makes no copy; the first change does
        stdfs::remove_all(working);
        HostFileSystem fs(working, committed);
        nexus::u32 type = 0;
        std::vector<HostFileSystem::Entry> list;
        Check(fs.GetEntryType("/two", type).ok() && type == 1 && fs.List("/", list).ok() && list.size() > 200, "read without a copy");
        Check(fs.Acquire("/two", false).ok() && fs.Lent() && fs.Commit(dir).ok() && !stdfs::exists(working), "and no copy is there");
        fs.Release("/two", false);
        const std::string was = Get(committed / "two");
        Write(fs, "/two", "after");
        Check(!fs.Lent() && Get(working / "two") == "after" && Get(committed / "two") == was, "a write goes to the copy");
        Check(fs.Commit(dir).ok() && Get(committed / "two") == "after" && Tree(working) == Tree(committed), "and is committed");
        stdfs::remove_all(working);
        HostFileSystem gone(working, committed);
        Check(gone.DeleteFile("/two").ok() && stdfs::exists(committed / "two") && !stdfs::exists(working / "two"), "a deletion too");
    }
    std::error_code ec;
    stdfs::remove_all(dir, ec);
    std::printf("test_save_commit: %d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
