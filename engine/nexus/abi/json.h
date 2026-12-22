// SPDX-License-Identifier: GPL-3.0-or-later
// The little JSON the engine interface needs (abi/nexus_engine.cpp): a writer of flat objects, and
// a reader of one object's top-level strings, numbers and booleans (nested values are skipped).
// Original NEXUS code.
#pragma once

#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>

namespace nexus::abi {

class JsonWriter {
public:
    void Str(const char* k, const std::string& v) { Key(k); Quote(v); }
    void Num(const char* k, double v) {
        Key(k);
        char b[32];
        std::snprintf(b, sizeof b, "%.17g", v);
        s_ += b;
    }
    void Bool(const char* k, bool v) { Key(k); s_ += v ? "true" : "false"; }
    void Raw(const char* k, const std::string& json) { Key(k); s_ += json; }
    std::string Done() { return s_ + "}"; }

private:
    void Key(const char* k) { s_ += s_.size() > 1 ? "," : ""; Quote(k); s_ += ":"; }
    void Quote(const std::string& v) {
        s_ += '"';
        for (unsigned char c : v) {
            switch (c) {
            case '"': s_ += "\\\""; break;
            case '\\': s_ += "\\\\"; break;
            case '\n': s_ += "\\n"; break;
            case '\r': s_ += "\\r"; break;
            case '\t': s_ += "\\t"; break;
            default:
                if (c < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); s_ += b; }
                else s_ += static_cast<char>(c);
            }
        }
        s_ += '"';
    }
    std::string s_ = "{";
};

class JsonObject {
public:
    bool Parse(const std::string& text) {
        p_ = text.c_str();
        end_ = p_ + text.size();
        Ws();
        if (!Eat('{')) return false;
        Ws();
        if (Eat('}')) return true;
        for (;;) {
            Ws();
            std::string key;
            if (!String(key)) return false;
            Ws();
            if (!Eat(':')) return false;
            Ws();
            if (*p_ == '"') { std::string v; if (!String(v)) return false; str_[key] = v; }
            else if (*p_ == '{' || *p_ == '[') { if (!Skip()) return false; }
            else if (Lit("true")) bool_[key] = true;
            else if (Lit("false")) bool_[key] = false;
            else if (Lit("null")) {}
            else {
                char* e = nullptr;
                const double d = std::strtod(p_, &e);
                if (e == p_) return false;
                num_[key] = d;
                p_ = e;
            }
            Ws();
            if (Eat(',')) continue;
            return Eat('}');
        }
    }
    std::string Str(const std::string& k) const { auto it = str_.find(k); return it == str_.end() ? std::string() : it->second; }
    double Num(const std::string& k, double def = 0) const { auto it = num_.find(k); return it == num_.end() ? def : it->second; }
    bool Bool(const std::string& k, bool def = false) const { auto it = bool_.find(k); return it == bool_.end() ? def : it->second; }

private:
    void Ws() { while (p_ < end_ && (*p_ == ' ' || *p_ == '\n' || *p_ == '\r' || *p_ == '\t')) ++p_; }
    bool Eat(char c) { if (p_ < end_ && *p_ == c) { ++p_; return true; } return false; }
    bool Lit(const char* w) {
        size_t n = 0;
        while (w[n]) ++n;
        if (static_cast<size_t>(end_ - p_) < n || std::string(p_, n) != w) return false;
        p_ += n;
        return true;
    }
    static void Utf8(std::string& out, unsigned cp) {
        if (cp < 0x80) out += static_cast<char>(cp);
        else if (cp < 0x800) { out += static_cast<char>(0xC0 | (cp >> 6)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) { out += static_cast<char>(0xE0 | (cp >> 12)); out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
        else { out += static_cast<char>(0xF0 | (cp >> 18)); out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F)); out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
    }
    bool Hex4(unsigned& v) {
        if (end_ - p_ < 4) return false;
        v = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = *p_++;
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<unsigned>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<unsigned>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<unsigned>(c - 'A' + 10);
            else return false;
        }
        return true;
    }
    bool String(std::string& out) {
        if (!Eat('"')) return false;
        while (p_ < end_ && *p_ != '"') {
            if (*p_ != '\\') { out += *p_++; continue; }
            ++p_;
            if (p_ >= end_) return false;
            switch (*p_++) {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u': {
                unsigned cp;
                if (!Hex4(cp)) return false;
                if (cp >= 0xD800 && cp < 0xDC00 && end_ - p_ >= 6 && p_[0] == '\\' && p_[1] == 'u') { // a surrogate pair
                    p_ += 2;
                    unsigned lo;
                    if (!Hex4(lo) || lo < 0xDC00 || lo >= 0xE000) return false;
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                }
                Utf8(out, cp);
                break;
            }
            default: return false;
            }
        }
        return Eat('"');
    }
    bool Skip() { // a nested object or array, strings inside it included
        int depth = 0;
        while (p_ < end_) {
            if (*p_ == '"') { std::string s; if (!String(s)) return false; continue; }
            if (*p_ == '{' || *p_ == '[') ++depth;
            else if (*p_ == '}' || *p_ == ']') { --depth; if (depth == 0) { ++p_; return true; } }
            ++p_;
        }
        return false;
    }
    const char* p_ = nullptr;
    const char* end_ = nullptr;
    std::map<std::string, std::string> str_;
    std::map<std::string, double> num_;
    std::map<std::string, bool> bool_;
};

} // namespace nexus::abi
