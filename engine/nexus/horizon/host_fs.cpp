// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS host-directory file system (see host_fs.h). Original NEXUS code.
#include "horizon/host_fs.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <system_error>
#include <thread>

namespace nexus::horizon {

namespace stdfs = std::filesystem;
using kernel::Result;
namespace R = fsresult;

namespace {
// Horizon paths are UTF-8; host paths are built from and read back as UTF-8 on every platform.
stdfs::path FromU8(const std::string& s) { return stdfs::path(std::u8string(s.begin(), s.end())); }
std::string ToU8(const stdfs::path& p) { const auto s = p.u8string(); return std::string(s.begin(), s.end()); }
} // namespace

Result NormalizePath(const std::string& in, std::string& out) {
    if (in.size() > 0x300) return R::TooLongPath;
    if (in.empty() || in[0] != '/') return R::InvalidPathFormat;
    std::vector<std::string> parts;
    size_t i = 0;
    while (i < in.size()) {
        while (i < in.size() && in[i] == '/') ++i;
        size_t j = i;
        while (j < in.size() && in[j] != '/') ++j;
        const std::string c = in.substr(i, j - i);
        i = j;
        if (c.empty() || c == ".") continue;
        if (c == "..") {
            if (parts.empty()) return R::DirectoryUnobtainable;
            parts.pop_back();
            continue;
        }
        for (char ch : c)
            if (ch == ':' || ch == '*' || ch == '?' || ch == '<' || ch == '>' || ch == '|' || ch == '\\' || static_cast<unsigned char>(ch) < 0x20)
                return R::InvalidCharacter;
        parts.push_back(c);
    }
    out = "/";
    for (size_t k = 0; k < parts.size(); ++k) out += (k ? "/" : "") + parts[k];
    return kernel::result::Success;
}

stdfs::path HostFileSystem::Host(const std::string& p) const {
    stdfs::path h = root_;
    if (p.size() > 1) h /= FromU8(p.substr(1));
    return h;
}

Result HostFileSystem::Own() {
    if (later_.empty()) return kernel::result::Success;
    std::error_code ec;
    stdfs::remove_all(later_, ec);
    stdfs::copy(root_, later_, stdfs::copy_options::recursive, ec);
    if (ec) return R::NotEnoughFreeSpaceSdCard;
    root_ = std::move(later_);
    later_.clear();
    return kernel::result::Success;
}

bool HostFileSystem::Busy(const std::string& p) const {
    for (const auto& [k, v] : open_) {
        if (!v.first && !v.second) continue;
        if (k == p || (k.size() > p.size() && k.compare(0, p.size(), p) == 0 && (p == "/" || k[p.size()] == '/'))) return true;
    }
    return false;
}

Result HostFileSystem::Acquire(const std::string& p, bool write) {
    if (write) if (Result r = Own(); !r.ok()) return r;
    std::lock_guard<std::mutex> l(m_);
    auto& c = open_[p];
    if (c.second || (write && c.first)) return R::TargetLocked;
    (write ? c.second : c.first)++;
    if (write) touched_.insert(p);
    return kernel::result::Success;
}

void HostFileSystem::Release(const std::string& p, bool write) {
    std::lock_guard<std::mutex> l(m_);
    auto it = open_.find(p);
    if (it == open_.end()) return;
    auto& n = write ? it->second.second : it->second.first;
    if (n) --n;
    if (!it->second.first && !it->second.second) open_.erase(it);
}

namespace {
Result ParentMustBeDir(const stdfs::path& h) {
    std::error_code ec;
    return stdfs::is_directory(h.parent_path(), ec) ? kernel::result::Success : R::PathNotFound;
}
} // namespace

void HostFileSystem::Touch(const std::string& p) {
    std::lock_guard<std::mutex> l(m_);
    touched_.insert(p);
}
bool HostFileSystem::Touched(const std::string& p) const {
    if (touched_.count("/") || touched_.count(p)) return true;
    for (size_t at = p.rfind('/'); at && at != std::string::npos; at = p.rfind('/', at - 1))
        if (touched_.count(p.substr(0, at))) return true;
    return false;
}

namespace {
// Windows refuses to move a directory while anything in it is open, also for the moment in which a virus scanner looks at new files.
bool MoveTree(const stdfs::path& from, const stdfs::path& to) {
    std::error_code ec;
    for (int k = 0;; ++k) {
        stdfs::remove_all(to, ec);
        stdfs::rename(from, to, ec);
        if (!ec) return true;
        if (k == 40 || !stdfs::exists(from)) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
}
} // namespace

Result HostFileSystem::Commit(const stdfs::path& dir) {
    std::lock_guard<std::mutex> l(m_);
    if (touched_.empty()) return kernel::result::Success;
    const stdfs::path committed = dir / "committed", previous = dir / "previous", staging = dir / "staging";
    std::error_code ec;
    stdfs::remove_all(staging, ec);
    stdfs::create_directory(staging, ec);
    if (ec) return R::NotEnoughFreeSpaceSdCard;
    for (stdfs::recursive_directory_iterator it(root_, ec), end; !ec && it != end; it.increment(ec)) {
        const stdfs::path rel = it->path().lexically_relative(root_);
        if (it->is_directory(ec)) { stdfs::create_directory(staging / rel, ec); if (ec) break; continue; }
        const std::u8string u = rel.generic_u8string();
        if (!Touched("/" + std::string(u.begin(), u.end()))) {
            std::error_code no;
            if (stdfs::file_size(committed / rel, no) == it->file_size(ec) && !no && !ec) {
                stdfs::create_hard_link(committed / rel, staging / rel, no);
                if (!no) continue; // (else a file system without links)
            }
        }
        stdfs::copy_file(it->path(), staging / rel, stdfs::copy_options::overwrite_existing, ec);
        if (ec) break;
    }
    if (ec) { stdfs::remove_all(staging, ec); return R::NotEnoughFreeSpaceSdCard; }
    if (!MoveTree(committed, previous)) return R::TargetLocked;
    if (!MoveTree(staging, committed)) { MoveTree(previous, committed); return R::TargetLocked; }
    stdfs::remove_all(previous, ec);
    touched_.clear();
    for (const auto& [path, n] : open_) if (n.second) touched_.insert(path); // still open for writing
    return kernel::result::Success;
}

Result HostFileSystem::CreateFile(const std::string& p, u64 size) {
    if (Result r = Own(); !r.ok()) return r;
    const auto h = Host(p);
    std::error_code ec;
    if (p == "/") return R::PathAlreadyExists;
    if (stdfs::exists(h, ec)) return R::PathAlreadyExists;
    if (Result r = ParentMustBeDir(h); !r.ok()) return r;
    {
        std::FILE* f = nullptr;
#if defined(_WIN32)
        f = _wfopen(h.c_str(), L"wb");
#else
        f = std::fopen(h.c_str(), "wb");
#endif
        if (!f) return R::PathNotFound;
        std::fclose(f);
    }
    stdfs::resize_file(h, size, ec);
    if (ec) { stdfs::remove(h, ec); return R::NotEnoughFreeSpaceSdCard; }
    Touch(p);
    return kernel::result::Success;
}

Result HostFileSystem::DeleteFile(const std::string& p) {
    if (Result r = Own(); !r.ok()) return r;
    const auto h = Host(p);
    std::error_code ec;
    if (!stdfs::is_regular_file(h, ec)) return R::PathNotFound;
    std::lock_guard<std::mutex> l(m_);
    if (Busy(p)) return R::TargetLocked;
    touched_.insert(p);
    return stdfs::remove(h, ec) ? kernel::result::Success : R::PathNotFound;
}

Result HostFileSystem::CreateDirectory(const std::string& p) {
    if (Result r = Own(); !r.ok()) return r;
    const auto h = Host(p);
    std::error_code ec;
    if (p == "/" || stdfs::exists(h, ec)) return R::PathAlreadyExists;
    if (Result r = ParentMustBeDir(h); !r.ok()) return r;
    Touch(p);
    return stdfs::create_directory(h, ec) ? kernel::result::Success : R::PathNotFound;
}

Result HostFileSystem::DeleteDirectory(const std::string& p, bool recursive) {
    if (Result r = Own(); !r.ok()) return r;
    const auto h = Host(p);
    std::error_code ec;
    if (!stdfs::is_directory(h, ec)) return R::PathNotFound;
    if (p == "/") return R::DirectoryUnobtainable; // the root itself cannot be deleted
    std::lock_guard<std::mutex> l(m_);
    if (Busy(p)) return R::TargetLocked;
    if (!recursive && !stdfs::is_empty(h, ec)) return R::DirectoryNotEmpty;
    touched_.insert(p);
    stdfs::remove_all(h, ec);
    return ec ? R::PathNotFound : kernel::result::Success;
}

Result HostFileSystem::CleanDirectory(const std::string& p) {
    if (Result r = Own(); !r.ok()) return r;
    const auto h = Host(p);
    std::error_code ec;
    if (!stdfs::is_directory(h, ec)) return R::PathNotFound;
    std::lock_guard<std::mutex> l(m_);
    if (Busy(p)) return R::TargetLocked;
    touched_.insert(p);
    for (const auto& e : stdfs::directory_iterator(h, ec)) stdfs::remove_all(e.path(), ec);
    return kernel::result::Success;
}

Result HostFileSystem::Rename(const std::string& from, const std::string& to, bool directory) {
    if (Result r = Own(); !r.ok()) return r;
    const auto a = Host(from), b = Host(to);
    std::error_code ec;
    if (directory ? !stdfs::is_directory(a, ec) : !stdfs::is_regular_file(a, ec)) return R::PathNotFound;
    if (stdfs::exists(b, ec)) return R::PathAlreadyExists;
    if (Result r = ParentMustBeDir(b); !r.ok()) return r;
    if (directory && (to.compare(0, from.size(), from) == 0 && (to.size() == from.size() || to[from.size()] == '/')))
        return R::DirectoryUnobtainable; // into itself
    std::lock_guard<std::mutex> l(m_);
    if (Busy(from)) return R::TargetLocked;
    touched_.insert(from);
    touched_.insert(to);
    stdfs::rename(a, b, ec);
    return ec ? R::PathNotFound : kernel::result::Success;
}

Result HostFileSystem::GetEntryType(const std::string& p, u32& type) {
    const auto h = Host(p);
    std::error_code ec;
    if (stdfs::is_directory(h, ec)) { type = 0; return kernel::result::Success; }
    if (stdfs::is_regular_file(h, ec)) { type = 1; return kernel::result::Success; }
    return R::PathNotFound;
}

Result HostFileSystem::GetTimeStamp(const std::string& p, u64& modified) {
    std::error_code ec;
    const auto t = stdfs::last_write_time(Host(p), ec);
    if (ec) return R::PathNotFound;
    // (portable: the file clock's epoch differs between standard libraries, and not all offer to_sys)
    const auto sys = std::chrono::system_clock::now() +
                     std::chrono::duration_cast<std::chrono::system_clock::duration>(t - stdfs::file_time_type::clock::now());
    modified = static_cast<u64>(std::chrono::duration_cast<std::chrono::seconds>(sys.time_since_epoch()).count());
    return kernel::result::Success;
}

Result HostFileSystem::FreeSpace(u64& out) {
    std::error_code ec;
    const auto s = stdfs::space(root_, ec);
    out = ec ? 0 : s.available;
    return kernel::result::Success;
}

Result HostFileSystem::TotalSpace(u64& out) {
    std::error_code ec;
    const auto s = stdfs::space(root_, ec);
    out = ec ? 0 : s.capacity;
    return kernel::result::Success;
}

Result HostFileSystem::List(const std::string& p, std::vector<Entry>& out) {
    const auto h = Host(p);
    std::error_code ec;
    if (!stdfs::is_directory(h, ec)) return R::PathNotFound;
    out.clear();
    for (const auto& e : stdfs::directory_iterator(h, ec)) {
        const bool dir = e.is_directory(ec);
        out.push_back({ToU8(e.path().filename()), dir, dir ? 0 : static_cast<u64>(e.file_size(ec))});
    }
    std::sort(out.begin(), out.end(), [](const Entry& x, const Entry& y) { return x.name < y.name; });
    return kernel::result::Success;
}

} // namespace nexus::horizon
