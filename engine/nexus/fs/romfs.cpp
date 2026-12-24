// SPDX-License-Identifier: GPL-3.0-or-later
// RomFS (see romfs.h). Original NEXUS code. The whole directory and file tables are read once and
// indexed by path; file data is read on demand.
#include "fs/romfs.h"

#include <cstring>
#include <functional>

namespace nexus::fs {

namespace {
constexpr u32 kNone = 0xFFFFFFFFu;
u32 U32(const std::vector<u8>& v, size_t o) { u32 x; std::memcpy(&x, v.data() + o, 4); return x; }
u64 U64(const std::vector<u8>& v, size_t o) { u64 x; std::memcpy(&x, v.data() + o, 8); return x; }
} // namespace

std::string RomFs::Open(StoragePtr s) {
    s_ = std::move(s);
    files_.clear();
    dirs_.clear();
    u64 h[10];
    if (!s_ || !s_->Read(0, h, sizeof h)) return "RomFS header unreadable";
    if (h[0] != 0x50) return "RomFS header size is not 0x50";
    const u64 dir_meta = h[3], dir_meta_size = h[4], file_meta = h[7], file_meta_size = h[8];
    data_offset_ = h[9];
    if (dir_meta_size > (64u << 20) || file_meta_size > (256u << 20)) return "RomFS tables too large";
    std::vector<u8> dirs(static_cast<size_t>(dir_meta_size)), files(static_cast<size_t>(file_meta_size));
    if (!s_->Read(dir_meta, dirs.data(), dirs.size()) || !s_->Read(file_meta, files.data(), files.size())) return "RomFS tables truncated";
    std::string err;
    size_t visited = 0;
    std::function<void(u32, const std::string&)> walk_dir = [&](u32 d, const std::string& path) {
        if (!err.empty()) return;
        if (++visited > 1000000 || d + 0x18 > dirs.size()) { err = "RomFS directory entry out of range"; return; }
        auto& listing = dirs_[path.empty() ? "/" : path];
        // files
        for (u32 f = U32(dirs, d + 12); f != kNone;) {
            if (++visited > 10000000 || f + 0x20 > files.size()) { err = "RomFS file entry out of range"; return; }
            const u32 nlen = U32(files, f + 0x1C);
            if (f + 0x20 + nlen > files.size()) { err = "RomFS file name out of range"; return; }
            const std::string name(reinterpret_cast<const char*>(files.data() + f + 0x20), nlen);
            files_[path + "/" + name] = File{U64(files, f + 8), U64(files, f + 16)};
            listing.second.push_back(name);
            f = U32(files, f + 4);
        }
        // subdirectories
        for (u32 c = U32(dirs, d + 8); c != kNone;) {
            if (c + 0x18 > dirs.size()) { err = "RomFS directory entry out of range"; return; }
            const u32 nlen = U32(dirs, c + 0x14);
            if (c + 0x18 + nlen > dirs.size()) { err = "RomFS directory name out of range"; return; }
            const std::string name(reinterpret_cast<const char*>(dirs.data() + c + 0x18), nlen);
            dirs_[path.empty() ? "/" : path].first.push_back(name);
            walk_dir(c, path + "/" + name);
            if (!err.empty()) return;
            c = U32(dirs, c + 4);
        }
    };
    walk_dir(0, "");
    if (!err.empty()) return err;
    for (const auto& [p, f] : files_)
        if (data_offset_ > s_->Size() || f.offset > s_->Size() - data_offset_ || f.size > s_->Size() - data_offset_ - f.offset)
            return "RomFS file \"" + p + "\" lies outside the image";
    return "";
}

bool RomFs::FindFile(const std::string& path, File& out) const {
    auto it = files_.find(path);
    if (it == files_.end()) return false;
    out = it->second;
    return true;
}

bool RomFs::ListDir(const std::string& path, std::vector<std::string>& dirs, std::vector<std::string>& files) const {
    auto it = dirs_.find(path.empty() ? "/" : path);
    if (it == dirs_.end()) return false;
    dirs = it->second.first;
    files = it->second.second;
    return true;
}

std::string RomFs::FileAt(u64 offset, u64* within) const {
    if (offset < data_offset_) return "";
    offset -= data_offset_;
    for (const auto& [path, f] : files_)
        if (offset >= f.offset && offset - f.offset < f.size) { if (within) *within = offset - f.offset; return path; }
    return "";
}

} // namespace nexus::fs
