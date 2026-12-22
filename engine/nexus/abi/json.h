// SPDX-License-Identifier: GPL-3.0-or-later
// The JSON the engine interface needs (abi/nexus_engine.cpp): a writer of objects and a parser.
// Original NEXUS code.
#pragma once

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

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

// A parsed JSON value.
struct JsonValue {
    enum Type { Null, Bool, Number, String, Array, Object } type = Null;
    bool b = false;
    double n = 0;
    std::string s;
    std::vector<JsonValue> items;  // an array's; an object's, in order
    std::vector<std::string> names; // an object's field names

    const JsonValue* Find(const std::string& k) const {
        for (size_t i = 0; i < names.size(); ++i) if (names[i] == k) return &items[i];
        return nullptr;
    }
    // A field of the wanted type, or the default.
    std::string Str(const std::string& k, const std::string& d = {}) const { const auto* v = Find(k); return v && v->type == String ? v->s : d; }
    double Num(const std::string& k, double d = 0) const { const auto* v = Find(k); return v && v->type == Number ? v->n : d; }
    bool Flag(const std::string& k, bool d = false) const { const auto* v = Find(k); return v && v->type == Bool ? v->b : d; }
    std::vector<std::string> Strings(const std::string& k) const {
        std::vector<std::string> r;
        if (const auto* v = Find(k)) for (const auto& i : v->items) if (i.type == String) r.push_back(i.s);
        return r;
    }
};

// Reads one JSON value; false if the text is not valid JSON (or nested deeper than 64).
class JsonParser {
public:
    static bool Parse(const std::string& text, JsonValue& out) {
        JsonParser p;
        p.p_ = text.c_str();
        p.end_ = p.p_ + text.size();
        if (!p.Value(out, 0)) return false;
        p.Ws();
        return p.p_ == p.end_;
    }

private:
    void Ws() { while (p_ < end_ && (*p_ == ' ' || *p_ == '\t' || *p_ == '\n' || *p_ == '\r')) ++p_; }
    bool Eat(char c) { if (p_ < end_ && *p_ == c) { ++p_; return true; } return false; }
    bool Lit(const char* w) {
        const size_t n = std::char_traits<char>::length(w);
        if (static_cast<size_t>(end_ - p_) < n || std::string(p_, n) != w) return false;
        p_ += n;
        return true;
    }
    bool Hex4(unsigned& v) {
        v = 0;
        for (int i = 0; i < 4; ++i, ++p_) {
            if (p_ >= end_) return false;
            const char c = *p_;
            v = v * 16 + (c >= '0' && c <= '9' ? static_cast<unsigned>(c - '0') : c >= 'a' && c <= 'f' ? static_cast<unsigned>(c - 'a' + 10) : c >= 'A' && c <= 'F' ? static_cast<unsigned>(c - 'A' + 10) : 0x10000u);
            if (v > 0xFFFF) return false;
        }
        return true;
    }
    static void Utf8(std::string& s, unsigned c) {
        if (c < 0x80) s += static_cast<char>(c);
        else if (c < 0x800) { s += static_cast<char>(0xC0 | c >> 6); s += static_cast<char>(0x80 | (c & 63)); }
        else if (c < 0x10000) { s += static_cast<char>(0xE0 | c >> 12); s += static_cast<char>(0x80 | (c >> 6 & 63)); s += static_cast<char>(0x80 | (c & 63)); }
        else { s += static_cast<char>(0xF0 | c >> 18); s += static_cast<char>(0x80 | (c >> 12 & 63)); s += static_cast<char>(0x80 | (c >> 6 & 63)); s += static_cast<char>(0x80 | (c & 63)); }
    }
    bool Text(std::string& s) {
        if (!Eat('"')) return false;
        while (p_ < end_ && *p_ != '"') {
            if (static_cast<unsigned char>(*p_) < 0x20) return false;
            if (*p_ != '\\') { s += *p_++; continue; }
            if (++p_ >= end_) return false;
            const char c = *p_++;
            switch (c) {
            case 'n': s += '\n'; break;
            case 't': s += '\t'; break;
            case 'r': s += '\r'; break;
            case 'b': s += '\b'; break;
            case 'f': s += '\f'; break;
            case '"': case '\\': case '/': s += c; break;
            case 'u': {
                unsigned v = 0, w = 0;
                if (!Hex4(v)) return false;
                if (v >= 0xD800 && v < 0xDC00) {
                    if (!Eat('\\') || !Eat('u') || !Hex4(w) || w < 0xDC00 || w > 0xDFFF) return false;
                    v = 0x10000 + ((v - 0xD800) << 10) + (w - 0xDC00);
                }
                Utf8(s, v);
                break;
            }
            default: return false;
            }
        }
        return Eat('"');
    }
    bool Value(JsonValue& v, int depth) {
        if (depth > 64) return false;
        Ws();
        if (p_ >= end_) return false;
        if (*p_ == '"') { v.type = JsonValue::String; return Text(v.s); }
        if (Eat('[')) {
            v.type = JsonValue::Array;
            Ws();
            if (Eat(']')) return true;
            do { v.items.emplace_back(); if (!Value(v.items.back(), depth + 1)) return false; Ws(); } while (Eat(','));
            return Eat(']');
        }
        if (Eat('{')) {
            v.type = JsonValue::Object;
            Ws();
            if (Eat('}')) return true;
            do {
                Ws();
                v.names.emplace_back();
                v.items.emplace_back();
                if (!Text(v.names.back())) return false;
                Ws();
                if (!Eat(':') || !Value(v.items.back(), depth + 1)) return false;
                Ws();
            } while (Eat(','));
            return Eat('}');
        }
        if (Lit("true")) { v.type = JsonValue::Bool; v.b = true; return true; }
        if (Lit("false")) { v.type = JsonValue::Bool; return true; }
        if (Lit("null")) return true;
        if (*p_ != '-' && (*p_ < '0' || *p_ > '9')) return false;
        char* e = nullptr;
        v.type = JsonValue::Number;
        v.n = std::strtod(p_, &e); // (the text ends in a zero byte)
        if (e == p_) return false;
        p_ = e;
        return true;
    }
    const char *p_ = nullptr, *end_ = nullptr;
};

} // namespace nexus::abi
