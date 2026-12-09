// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS key set: the user's own keys, read at runtime from their files (prod.keys / title.keys
// text format: "name = hex" per line). Original NEXUS code. Keys are never bundled, logged,
// printed or written anywhere by NEXUS; error messages name a missing key, never a value.
#pragma once
#include <array>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "common/aes.h"
#include "common/types.h"

namespace nexus::fs {

using RightsId = std::array<u8, 16>;

class KeySet {
public:
    // Adds the "name = hex" lines of a keys file. Returns "" or the line number of the first line
    // that is not a key (never its contents).
    std::string LoadText(const std::string& text);
    // title.keys: "rights id (32 hex) = title key (32 hex)", the title key still encrypted with titlekek
    std::string LoadTitleKeysText(const std::string& text);

    std::optional<std::vector<u8>> Get(const std::string& name) const;
    std::optional<AesKey> Get128(const std::string& name) const;
    std::optional<AesKey> TitleKey(const RightsId& r) const; // encrypted title key, if known
    void AddTitleKey(const RightsId& r, const AesKey& encrypted) { title_keys_[r] = encrypted; }
    size_t size() const { return keys_.size(); }

private:
    std::map<std::string, std::vector<u8>> keys_;
    std::map<RightsId, AesKey> title_keys_;
};

std::string KeyName(const char* base, unsigned generation); // e.g. "titlekek_0a"

} // namespace nexus::fs
