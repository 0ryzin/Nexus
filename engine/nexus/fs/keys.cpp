// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS key set (see keys.h). Original NEXUS code.
#include "fs/keys.h"

#include <cctype>
#include <cstdio>
#include <cstring>
#include <sstream>

namespace nexus::fs {

namespace {
std::string Trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    size_t i = 0;
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    return s.substr(i);
}
bool Hex(const std::string& s, std::vector<u8>& out) {
    if (s.size() % 2) return false;
    out.clear();
    for (size_t i = 0; i < s.size(); i += 2) {
        int v = 0;
        for (int k = 0; k < 2; ++k) {
            const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(s[i + k])));
            int d;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
            else return false;
            v = v * 16 + d;
        }
        out.push_back(static_cast<u8>(v));
    }
    return true;
}
template <typename F>
std::string Lines(const std::string& text, F f) {
    std::istringstream in(text);
    std::string line;
    unsigned n = 0;
    while (std::getline(in, line)) {
        ++n;
        line = Trim(line);
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        const size_t eq = line.find('=');
        std::vector<u8> v;
        if (eq == std::string::npos || !Hex(Trim(line.substr(eq + 1)), v) || !f(Trim(line.substr(0, eq)), v))
            return "line " + std::to_string(n) + " is not a key entry";
    }
    return "";
}
} // namespace

std::string KeySet::LoadText(const std::string& text) {
    return Lines(text, [this](std::string name, std::vector<u8>& v) {
        for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        keys_[name] = std::move(v);
        return true;
    });
}

std::string KeySet::LoadTitleKeysText(const std::string& text) {
    return Lines(text, [this](const std::string& name, std::vector<u8>& v) {
        std::vector<u8> r;
        if (!Hex(name, r) || r.size() != 16 || v.size() != 16) return false;
        RightsId id;
        AesKey k;
        std::memcpy(id.data(), r.data(), 16);
        std::memcpy(k.data(), v.data(), 16);
        title_keys_[id] = k;
        return true;
    });
}

std::optional<std::vector<u8>> KeySet::Get(const std::string& name) const {
    auto it = keys_.find(name);
    if (it == keys_.end()) return std::nullopt;
    return it->second;
}

std::optional<AesKey> KeySet::Get128(const std::string& name) const {
    auto v = Get(name);
    if (!v || v->size() != 16) return std::nullopt;
    AesKey k;
    std::memcpy(k.data(), v->data(), 16);
    return k;
}

std::optional<AesKey> KeySet::TitleKey(const RightsId& r) const {
    auto it = title_keys_.find(r);
    if (it == title_keys_.end()) return std::nullopt;
    return it->second;
}

std::string KeyName(const char* base, unsigned generation) {
    char b[64];
    std::snprintf(b, sizeof b, "%s_%02x", base, generation);
    return b;
}

} // namespace nexus::fs
