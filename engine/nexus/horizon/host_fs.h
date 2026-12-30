// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS: Horizon file-system semantics on a host directory (SD card, save data). Original NEXUS
// code. Paths are Horizon paths ("/dir/file"), normalised and confined to the root: a path can
// never name anything outside it. Result codes are fs (module 2) codes as listed in switchbrew's
// error code table and Atmosphère's fs_results.hpp (numbers only).
#pragma once
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "kernel/result.h"

namespace nexus::horizon {

constexpr u32 kModuleFs = 2;
namespace fsresult {
constexpr kernel::Result PathNotFound{kModuleFs, 1};
constexpr kernel::Result PathAlreadyExists{kModuleFs, 2};
constexpr kernel::Result TargetLocked{kModuleFs, 7};
constexpr kernel::Result DirectoryNotEmpty{kModuleFs, 8};
constexpr kernel::Result NotEnoughFreeSpaceSdCard{kModuleFs, 39};
constexpr kernel::Result TargetNotFound{kModuleFs, 1002};
constexpr kernel::Result OutOfRange{kModuleFs, 3005};
constexpr kernel::Result TooLongPath{kModuleFs, 6003};
constexpr kernel::Result InvalidCharacter{kModuleFs, 6004};
constexpr kernel::Result InvalidPathFormat{kModuleFs, 6005};
constexpr kernel::Result DirectoryUnobtainable{kModuleFs, 6006};
constexpr kernel::Result InvalidOffset{kModuleFs, 6061};
constexpr kernel::Result InvalidSize{kModuleFs, 6062};
constexpr kernel::Result InvalidOpenMode{kModuleFs, 6072};
constexpr kernel::Result FileExtensionWithoutOpenModeAllowAppend{kModuleFs, 6201};
constexpr kernel::Result ReadNotPermitted{kModuleFs, 6202};
constexpr kernel::Result WriteNotPermitted{kModuleFs, 6203};
} // namespace fsresult

// "/a/./b/../c" -> "/a/c"; errors for a missing leading '/', ".." above the root, forbidden
// characters (':', '*', '?', '<', '>', '|', '\\') and paths longer than 0x300 bytes.
kernel::Result NormalizePath(const std::string& in, std::string& out);

// A host directory seen as a Horizon file system. Tracks open files so that, as on the console,
// a file open for writing cannot be opened again, and an open file cannot be deleted or renamed.
class HostFileSystem {
public:
    explicit HostFileSystem(std::filesystem::path root) : root_(std::move(root)) {}
    // Save data that is only read so far: `source` is read, and copied to `root` when something is about to be changed. (A copy at each
    // mount took 0.2 s, up to 1.7 with a virus scanner looking at each new file, 31 times in three minutes of one game.)
    HostFileSystem(std::filesystem::path root, std::filesystem::path source) : root_(std::move(source)), later_(std::move(root)) {}
    const std::filesystem::path& root() const { return root_; }
    bool Lent() const { return !later_.empty(); } // root() is still the source
    kernel::Result Own();                         // from here on it is not
    std::filesystem::path Host(const std::string& normalized) const; // root / path

    kernel::Result CreateFile(const std::string& path, u64 size);
    kernel::Result DeleteFile(const std::string& path);
    kernel::Result CreateDirectory(const std::string& path);
    kernel::Result DeleteDirectory(const std::string& path, bool recursive);
    kernel::Result CleanDirectory(const std::string& path);
    kernel::Result Rename(const std::string& from, const std::string& to, bool directory);
    kernel::Result GetEntryType(const std::string& path, u32& type); // 0 directory, 1 file
    kernel::Result GetTimeStamp(const std::string& path, u64& modified_posix);
    kernel::Result FreeSpace(u64& out);
    kernel::Result TotalSpace(u64& out);

    struct Entry { std::string name; bool dir; u64 size; };
    kernel::Result List(const std::string& path, std::vector<Entry>& out);

    // open-file bookkeeping
    kernel::Result Acquire(const std::string& path, bool write);
    void Release(const std::string& path, bool write);

    // For save data, where root() is the working copy <dir>/working: makes <dir>/committed the same as it, through <dir>/staging and with
    // the tree before kept as <dir>/previous until the new one is in place. Files not touched since the last commit (or since the working copy
    // was made from the committed tree) are the same file on the disk as before (a hard link: nothing writes into these trees), others are copied.
    // Nothing touched: nothing to do. Another program that has a file open for a moment (Windows: a virus scanner) is waited for.
    kernel::Result Commit(const std::filesystem::path& dir);

private:
    bool Busy(const std::string& path) const; // the path or anything below it is open
    void Touch(const std::string& path);
    bool Touched(const std::string& path) const; // the path or a directory that it is in (m_ held)
    std::filesystem::path root_, later_;
    std::set<std::string> touched_; // since the last commit
    std::map<std::string, std::pair<u32, u32>> open_; // path -> (readers, writers)
    mutable std::mutex m_;
};

} // namespace nexus::horizon
