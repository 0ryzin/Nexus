// SPDX-License-Identifier: GPL-3.0-or-later
// File names cross NEXUS as UTF-8 strings; Windows paths are wide, so they are converted here instead of
// through the system's code page (which loses other characters). Original NEXUS code.
#pragma once
#include <filesystem>
#include <string>

namespace nexus {
inline std::filesystem::path PathOf(const std::string& utf8) { return std::filesystem::path(std::u8string(utf8.begin(), utf8.end())); }
inline std::string Utf8Of(const std::filesystem::path& p) { const auto u = p.u8string(); return std::string(u.begin(), u.end()); }
} // namespace nexus
