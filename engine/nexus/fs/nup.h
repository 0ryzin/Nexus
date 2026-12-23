// SPDX-License-Identifier: GPL-3.0-or-later
// NUP ("NX Package"), the container of the Lichii emulator: the single files (ExeFS and RomFS, not
// encrypted) of a game, its updates and its add-ons. Original NEXUS code; the layout was learnt from Lichii's
// src/core/file_sys/nup_container.cpp (build 316, GPL-3.0-or-later), no code was taken from it:
//   * 0x80 bytes: "NUP" 1, header size and version (u16), the table's offset and size (u64), its SHA-256, the
//     data's offset, the file's size (u64), the number of packages, flags (u32);
//   * the table: "TOC" 1, the number of packages (u32), of folders and files, the names' offset and size (u64),
//     8 more bytes; the packages (0x40 bytes each), the folders (0x18), the files (0x50), the folders'
//     children (u32: a folder, or a file after all folders), the names;
//   * a package's metadata: records of type (u16), 2 bytes, size (u32), data; 1 the NPDM, 2 the NACP (older
//     files count from 0; the two are recognised by what they are).
#pragma once
#include <map>
#include <string>
#include <vector>

#include "fs/unpack.h"

namespace nexus::fs {

struct NupPackage {
    enum Kind : u8 { Base, Update, AddOn };
    u64 title_id = 0;
    u32 version = 0;
    Kind kind = Base;
    bool complete = false;                   // an update that holds everything, not only what changed
    std::map<std::string, StoragePtr> exefs; // by name
    std::map<std::string, StoragePtr> romfs; // by path ("/dir/file")
    bool has_romfs = false;
    std::vector<u8> npdm, nacp;
};

bool IsNup(const Storage& file);
// "" or what is wrong.
std::string OpenNup(StoragePtr file, const Unpack& unpack, std::vector<NupPackage>& out);

} // namespace nexus::fs
