// SPDX-License-Identifier: GPL-3.0-or-later
// RomFS (read-only file system of NCA data sections). Original NEXUS code; layout from
// https://switchbrew.org/wiki/RomFS (cross-checked with hactool's ivfc.h): a 0x50-byte header
// (header size, directory hash table, directory meta table, file hash table, file meta table,
// data offset), directory entries (parent, sibling, first child dir, first file, hash link, name
// size, name) and file entries (parent, sibling, data offset u64, size u64, hash link, name size,
// name); "no entry" is 0xFFFFFFFF; names are padded to 4 bytes.
#pragma once
#include <map>
#include <string>
#include <vector>

#include "fs/storage.h"

namespace nexus::fs {

class RomFs {
public:
    std::string Open(StoragePtr s);
    struct File { u64 offset = 0, size = 0; };
    // Paths are "/dir/file" (case sensitive). Directories list their children's names.
    bool FindFile(const std::string& path, File& out) const;
    bool ListDir(const std::string& path, std::vector<std::string>& dirs, std::vector<std::string>& files) const;
    StoragePtr OpenFile(const File& f) const { return Sub(s_, data_offset_ + f.offset, f.size); }
    std::string FileAt(u64 offset, u64* within = nullptr) const; // the path of the file with this byte of the image; "" for the tables
    size_t file_count() const { return files_.size(); }

private:
    StoragePtr s_;
    u64 data_offset_ = 0;
    std::map<std::string, File> files_;
    std::map<std::string, std::pair<std::vector<std::string>, std::vector<std::string>>> dirs_;
};

} // namespace nexus::fs
