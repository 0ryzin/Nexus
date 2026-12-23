// SPDX-License-Identifier: GPL-3.0-or-later
// Numbers as text with a decimal point whatever the user's language is: GTK, which draws NEXUS's window on Linux, gives
// the process the desktop's language, and then printf writes 59,9 and strtod stops at the point of 59.9. Original NEXUS code.
#pragma once
#include <charconv>
#include <cstring>
#include <string>

namespace nexus {

// The shortest text that reads back as the same number, or a fixed number of decimals.
inline std::string NumberText(double v, int decimals = -1) {
    char b[400];
    const auto r = decimals < 0 ? std::to_chars(b, b + sizeof b, v) : std::to_chars(b, b + sizeof b, v, std::chars_format::fixed, decimals);
    return {b, r.ptr};
}
// The number at the start of `s` as strtod reads it in English, without hexadecimal; `end` (if wanted) is where it stopped, `s`
// when there is none.
inline double ReadNumber(const char* s, const char** end = nullptr) {
    const char* p = s;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p == '+') ++p;
    double v = 0;
    const auto r = std::from_chars(p, p + std::strlen(p), v);
    if (end) *end = r.ptr == p ? s : r.ptr;
    return r.ec == std::errc{} ? v : 0;
}

} // namespace nexus
