// SPDX-License-Identifier: GPL-3.0-or-later
// A game's packaged content, put together from the user's own files: the game (NSP, NSZ, XCI, XCZ, NUP or a
// program NCA), its updates and add-ons, and the parts of the console's firmware services need (fonts, the
// system version). Everything is read in place, decrypted with the user's keys in memory; nothing is
// written or copied. Original NEXUS code.
#pragma once
#include <array>
#include <map>
#include <string>
#include <vector>

#include "fs/keys.h"
#include "fs/nca.h"
#include "fs/storage.h"
#include "fs/unpack.h"

namespace nexus::runtime {

struct GameContent {
    u64 program_id = 0;
    u32 update_version = 0;                          // of the update in use (0: none)
    std::map<std::string, std::vector<u8>> exefs;    // the update's, when there is one
    fs::StoragePtr romfs;                            // null: none
    std::vector<u8> control;                         // control.nacp ("" when missing)
    std::map<u64, fs::StoragePtr> programs;          // the RomFS of every program of the game by program id (null: none)
    std::map<u64, fs::StoragePtr> add_ons;           // RomFS images by title id
    bool switch2 = false;                            // made for the Switch 2: not to be run here
    std::vector<std::string> notes;                  // files that could not be used, and why
};

// `game` is the game itself, `extra` its updates and add-ons (a file for another game, or one that cannot
// be opened, is left out with a note). `program`: which of the game's programs, for a game of several.
// "" or why the game cannot be used.
std::string OpenGame(fs::StoragePtr game, const std::vector<fs::StoragePtr>& extra, fs::KeySet& keys, GameContent& out, u32 program = 0, const fs::Unpack& unpack = {});

// The user's installed firmware (the folder of registered NCAs).
class Firmware {
public:
    // Reads the archives' headers. The number of archives usable with the keys.
    size_t Open(const std::string& registered_folder, const fs::KeySet& keys);
    // A file of a system data archive; false if it is not there.
    bool File(u64 title_id, const std::string& path, std::vector<u8>& out) const;
    fs::StoragePtr Data(u64 title_id) const { auto it = data_.find(title_id); return it == data_.end() ? nullptr : it->second; }
    // The shared font of a type (horizon::HostConfig::shared_font), decoded; empty: missing.
    std::vector<u8> Font(int type) const;
    // The firmware's version; false if it is not known.
    bool Version(u8 v[3]) const;

private:
    std::map<u64, fs::StoragePtr> data_; // the archives' RomFS by title id
};

// A console font file (BFTTF): the plain font, or empty if it is not one.
std::vector<u8> DecodeFont(std::vector<u8> file);
// A font installed on this computer that can stand in for a shared font type; empty: none found.
std::vector<u8> HostFont(int type);
// One font of a TrueType collection as a file of its own (a plain font comes back unchanged).
std::vector<u8> FontFromCollection(const std::vector<u8>& file, u32 index = 0);

} // namespace nexus::runtime
