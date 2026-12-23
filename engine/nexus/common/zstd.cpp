// SPDX-License-Identifier: GPL-3.0-or-later
// Zstandard decompression (see zstd.h). Original NEXUS code. Section numbers are RFC 8878's.
#include "common/zstd.h"

#include <algorithm>
#include <bit>
#include <cstring>

namespace nexus {

namespace {

constexpr u32 kMagic = 0xFD2FB528, kMagicZbic = 0x4349425A;
constexpr size_t kMaxBlock = 128 * 1024;
constexpr size_t kPad = 32;                     // room kept on both sides of buffers that are read in words
constexpr u64 kMaxWindow = u64{1} << 30;        // more memory than this for one stream is refused

u64 Load64(const u8* p) { u64 v; std::memcpy(&v, p, 8); return v; }
u32 Load32(const u8* p) { u32 v; std::memcpy(&v, p, 4); return v; }
u64 LoadLe(const u8* p, size_t n) { u64 v = 0; std::memcpy(&v, p, n); return v; }

// ---- XXH64 (the frame's checksum is its low half) ----
class Xxh64 {
public:
    void Reset() { a_[0] = P1 + P2; a_[1] = P2; a_[2] = 0; a_[3] = 0 - P1; total_ = 0; held_ = 0; }
    void Add(const u8* p, size_t n) {
        total_ += n;
        if (held_) {
            const size_t k = std::min(n, 32 - held_);
            std::memcpy(buf_ + held_, p, k);
            held_ += k; p += k; n -= k;
            if (held_ < 32) return;
            Stripe(buf_);
            held_ = 0;
        }
        for (; n >= 32; p += 32, n -= 32) Stripe(p);
        if (n) std::memcpy(buf_, p, held_ = n);
    }
    u64 Value() const {
        u64 h;
        if (total_ >= 32) {
            h = std::rotl(a_[0], 1) + std::rotl(a_[1], 7) + std::rotl(a_[2], 12) + std::rotl(a_[3], 18);
            for (u64 v : a_) h = (h ^ Round(0, v)) * P1 + P4;
        } else {
            h = P5;
        }
        h += total_;
        const u8* p = buf_;
        size_t n = held_;
        for (; n >= 8; p += 8, n -= 8) h = std::rotl(h ^ Round(0, Load64(p)), 27) * P1 + P4;
        if (n >= 4) { h = std::rotl(h ^ Load32(p) * P1, 23) * P2 + P3; p += 4; n -= 4; }
        for (; n; ++p, --n) h = std::rotl(h ^ *p * P5, 11) * P1;
        h = (h ^ (h >> 33)) * P2;
        h = (h ^ (h >> 29)) * P3;
        return h ^ (h >> 32);
    }

private:
    static constexpr u64 P1 = 0x9E3779B185EBCA87, P2 = 0xC2B2AE3D27D4EB4F, P3 = 0x165667B19E3779F9, P4 = 0x85EBCA77C2B2AE63, P5 = 0x27D4EB2F165667C5;
    static u64 Round(u64 acc, u64 v) { return std::rotl(acc + v * P2, 31) * P1; }
    void Stripe(const u8* p) { for (int i = 0; i < 4; ++i) a_[i] = Round(a_[i], Load64(p + 8 * i)); }
    u64 a_[4], total_ = 0;
    u8 buf_[32];
    size_t held_ = 0;
};

// Bits read from the end of a stream towards its start (4.1.2, 4.2.2). `left` counts what is unread; it
// goes below zero when more is read than there is, which the callers check. The buffers have kPad bytes
// in front, so that a peek near the start stays inside them.
struct BackBits {
    const u8* start = nullptr;
    i64 left = -1;
    bool Open(const u8* p, size_t n) {
        if (!n || !p[n - 1]) return false; // the highest set bit of the last byte ends the stream
        start = p;
        left = static_cast<i64>(n) * 8 - std::countl_zero(p[n - 1]) - 1;
        return true;
    }
    u64 Read(u32 n) { // up to 56 bits
        left -= n;
        if (left < 0) return 0;
        return (Load64(start + (left >> 3)) >> (left & 7)) & ((u64{1} << n) - 1);
    }
    // The next 56 bits or more at the top of a word; needs left >= 0.
    u64 Peek() const {
        const i64 at = (left - 56) >> 3;
        return Load64(start + at) << (64 - (left - at * 8));
    }
};

// ---- FSE tables (4.1) ----
constexpr int kMaxLog = 9;

struct FseEntry { u16 base; u8 bits; u8 symbol; };

struct Counts { i16 n[256]; u32 symbols = 0; int log = 0; };

// The probabilities as RFC 8878 stores them (4.1.1). Returns the bytes used, 0: malformed.
size_t ReadCounts(const u8* p, size_t n, u32 max_symbol, int max_log, Counts& c) {
    if (n < 1) return 0;
    size_t bit = 0;
    const size_t end = n * 8;
    auto peek = [&](int k) { // (bits past the end are zeros)
        u32 v = 0;
        const size_t at = bit >> 3;
        if (at < n) std::memcpy(&v, p + at, std::min<size_t>(4, n - at));
        return (v >> (bit & 7)) & ((1u << k) - 1);
    };
    c.log = static_cast<int>(peek(4)) + 5;
    bit += 4;
    if (c.log > max_log) return 0;
    i32 left = 1 << c.log;
    u32 s = 0;
    while (left > 0) {
        if (s > max_symbol || bit >= end) return 0;
        // a value in 0 .. left + 1, in one bit less for the low ones
        const int k = std::bit_width(static_cast<u32>(left + 1));
        const u32 low = (1u << k) - 1 - static_cast<u32>(left + 1); // values below this take k - 1 bits
        u32 v = peek(k - 1);
        if (v < low) {
            bit += static_cast<size_t>(k - 1);
        } else {
            v = peek(k);
            bit += static_cast<size_t>(k);
            if (v >= 1u << (k - 1)) v -= low;
        }
        const i32 count = static_cast<i32>(v) - 1;
        left -= count < 0 ? 1 : count;
        c.n[s++] = static_cast<i16>(count);
        if (count == 0) {
            for (;;) { // how many more zeros follow, by threes
                const u32 r = peek(2);
                bit += 2;
                if (s + r > max_symbol + 1 || bit > end) return 0;
                for (u32 i = 0; i < r; ++i) c.n[s++] = 0;
                if (r != 3) break;
            }
        }
    }
    if (left != 0 || bit > end) return 0;
    c.symbols = s;
    return (bit + 7) / 8;
}

// The probabilities as ZBIC stores them: a byte with the length n and a flag, then n bytes that are
// read from the last to the first into a number, which is kept above 40 bits while there are more. Divisions
// take the values out of it: the last symbol (52), the table's log
// (8), the total (the table's size), and the running totals of the symbols, halving the range each time
// with the upper half first. With the flag, one was added to each count, so that -1 can be stored.
size_t ReadCountsZbic(const u8* p, size_t n, u32 max_symbol, int max_log, Counts& c) {
    if (n < 1) return 0;
    size_t left = p[0] & 0x7F;
    const u32 extra = p[0] >> 7;
    const size_t used = left + 1;
    if (used >= n) return 0;
    u64 v = 0;
    auto fill = [&] { while (left && (v >> 40) == 0) v = v << 8 | p[left--]; };
    auto take = [&](u64 radix) { const u64 r = v % radix; v /= radix; fill(); return static_cast<u32>(r); };
    fill();
    const u32 last = take(52) + 1;
    if (last > max_symbol) return 0;
    c.log = static_cast<int>(take(8)) + 5;
    if (c.log > max_log) return 0;
    const u32 total = take(u64{1} << c.log) + 1 + (extra ? last + 1 : 0);
    u32 sums[257] = {};
    const u32 span = std::bit_ceil(last + 1);
    for (u32 i = last + 1; i <= span; ++i) sums[i] = total;
    auto halve = [&](auto&& self, u32 lo, u32 hi) -> void {
        if (hi - lo < 2) return;
        const u32 mid = (lo + hi) / 2;
        sums[mid] = sums[hi] == sums[lo] ? sums[lo] : sums[lo] + take(u64{sums[hi]} - sums[lo] + 1);
        self(self, mid, hi);
        self(self, lo, mid);
    };
    halve(halve, 0, span);
    if (left || sums[last + 1] != total) return 0;
    i32 rest = 1 << c.log;
    for (u32 s = 0; s <= last; ++s) {
        const i32 count = static_cast<i32>(sums[s + 1] - sums[s]) - static_cast<i32>(extra);
        rest -= count < 0 ? 1 : count;
        c.n[s] = static_cast<i16>(count);
    }
    if (rest != 0) return 0;
    c.symbols = last + 1;
    return used;
}

// 4.1.1: spreads the symbols over the table's states.
bool BuildFse(const Counts& c, FseEntry* t) {
    const u32 size = 1u << c.log, mask = size - 1, step = (size >> 1) + (size >> 3) + 3;
    u16 next[256];
    u32 high = size;
    for (u32 s = 0; s < c.symbols; ++s) {
        if (c.n[s] == -1) { t[--high].symbol = static_cast<u8>(s); next[s] = 1; }
        else next[s] = static_cast<u16>(c.n[s]);
    }
    u32 at = 0;
    for (u32 s = 0; s < c.symbols; ++s)
        for (i32 i = 0; i < c.n[s]; ++i) {
            t[at].symbol = static_cast<u8>(s);
            do at = (at + step) & mask; while (at >= high);
        }
    if (at != 0) return false;
    for (u32 i = 0; i < size; ++i) {
        const u32 k = next[t[i].symbol]++;
        t[i].bits = static_cast<u8>(c.log - (std::bit_width(k) - 1));
        t[i].base = static_cast<u16>((k << t[i].bits) - size);
    }
    return true;
}

// ---- sequences (3.1.1.3.2) ----
struct SeqEntry { u32 value; u16 base; u8 extra; u8 bits; }; // value + extra bits; the next state: base + bits
struct SeqTable { SeqEntry e[1 << kMaxLog]; int log = 0; bool valid = false; };

constexpr u32 kLlBase[36] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 18, 20, 22, 24, 28, 32, 40, 48, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768, 65536};
constexpr u8 kLlBits[36] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 3, 3, 4, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
constexpr u32 kMlBase[53] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34,
                             35, 37, 39, 41, 43, 47, 51, 59, 67, 83, 99, 131, 259, 515, 1027, 2051, 4099, 8195, 16387, 32771, 65539};
constexpr u8 kMlBits[53] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                            1, 1, 1, 1, 2, 2, 3, 3, 4, 4, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
constexpr i16 kLlDefault[36] = {4, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 3, 2, 1, 1, 1, 1, 1, -1, -1, -1, -1};
constexpr i16 kMlDefault[53] = {1, 4, 3, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                                1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1, -1, -1};
constexpr i16 kOfDefault[29] = {1, 1, 1, 1, 1, 1, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1};

enum Kind { LL, OF, ML };
struct KindInfo { u32 max_symbol; int max_log; const i16* def; u32 def_symbols; int def_log; };
constexpr KindInfo kKinds[3] = {{35, 9, kLlDefault, 36, 6}, {31, 8, kOfDefault, 29, 5}, {52, 9, kMlDefault, 53, 6}};

SeqEntry Meaning(Kind kind, u32 symbol) {
    if (kind == LL) return {kLlBase[symbol], 0, kLlBits[symbol], 0};
    if (kind == ML) return {kMlBase[symbol], 0, kMlBits[symbol], 0};
    return {1u << symbol, 0, static_cast<u8>(symbol), 0};
}

bool BuildSeq(Kind kind, const Counts& c, SeqTable& t) {
    FseEntry f[1 << kMaxLog];
    if (!BuildFse(c, f)) return false;
    for (u32 i = 0; i < 1u << c.log; ++i) {
        t.e[i] = Meaning(kind, f[i].symbol);
        t.e[i].base = f[i].base;
        t.e[i].bits = f[i].bits;
    }
    t.log = c.log;
    return t.valid = true;
}

// Copies n bytes in steps of 16, writing up to 15 more.
void CopyWild(u8* d, const u8* s, size_t n) {
    u8* const end = d + n;
    do { std::memcpy(d, s, 16); d += 16; s += 16; } while (d < end);
}

// What one frame carries from block to block, and the decoding of a block.
class Blocks {
public:
    void Begin(bool zbic) {
        zbic_ = zbic;
        rep_[0] = 1; rep_[1] = 4; rep_[2] = 8;
        huf_log_ = 0;
        for (SeqTable& t : tab_) t.valid = false;
        if (lit_.empty()) lit_.resize(kMaxBlock + 2 * kPad);
    }
    // A compressed block of n bytes at p (kPad bytes on both sides can be read). Its output goes to `out`,
    // which has `room` bytes; [history, out) is what came before. Returns the size, -1: malformed.
    i64 Decode(const u8* p, size_t n, const u8* history, u8* out, size_t room) {
        const u8* lit = nullptr;
        size_t lit_size = 0;
        const size_t used = Literals(p, n, lit, lit_size);
        if (!used) return -1;
        p += used;
        n -= used;
        if (n < 1) return -1;
        // the sequences' header
        u32 count = p[0];
        size_t at = 1;
        if (count == 255) {
            if (n < 3) return -1;
            count = p[1] + (p[2] << 8) + 0x7F00;
            at = 3;
        } else if (count >= 128) {
            if (n < 2) return -1;
            count = ((count - 128) << 8) + p[1];
            at = 2;
        }
        u8* const out_end = out + room;
        if (!count) {
            if (at != n || lit_size > room) return -1;
            std::memcpy(out, lit, lit_size);
            return static_cast<i64>(lit_size);
        }
        if (at >= n) return -1;
        const u32 modes = p[at++];
        if (modes & 3) return -1;
        for (int k = 0; k < 3; ++k)
            if (!Table(static_cast<Kind>(k), (modes >> (6 - 2 * k)) & 3, p, n, at)) return -1;
        BackBits b;
        if (at >= n || !b.Open(p + at, n - at)) return -1;
        const SeqEntry *const ll_t = tab_[LL].e, *const of_t = tab_[OF].e, *const ml_t = tab_[ML].e;
        u64 ll_s = b.Read(static_cast<u32>(tab_[LL].log)), of_s = b.Read(static_cast<u32>(tab_[OF].log)), ml_s = b.Read(static_cast<u32>(tab_[ML].log));
        const u8* const lit_end = lit + lit_size;
        u8* o = out;
        u64 r0 = rep_[0], r1 = rep_[1], r2 = rep_[2];
        for (u32 i = count;;) {
            const SeqEntry le = ll_t[ll_s], oe = of_t[of_s], me = ml_t[ml_s];
            const u64 of_v = oe.value + b.Read(oe.extra);
            const size_t ml = me.value + static_cast<size_t>(b.Read(me.extra));
            const size_t ll = le.value + static_cast<size_t>(b.Read(le.extra));
            u64 offset;
            if (of_v > 3) {
                offset = of_v - 3;
                r2 = r1; r1 = r0; r0 = offset;
            } else { // 3.1.1.5: one of the last three, counted from the second when there are no literals
                const u64 which = of_v + (ll == 0);
                if (which == 1) {
                    offset = r0;
                } else {
                    offset = which == 2 ? r1 : which == 3 ? r2 : r0 - 1;
                    if (which != 2) r2 = r1;
                    r1 = r0;
                    r0 = offset;
                }
            }
            // the literals, then the match
            const size_t lit_left = static_cast<size_t>(lit_end - lit), out_left = static_cast<size_t>(out_end - o);
            if (ll > lit_left || ll + ml > out_left || !offset || offset > static_cast<u64>(o - history) + ll) return -1;
            if (out_left - ll - ml >= 32) {
                CopyWild(o, lit, ll); // (lit_ and the input have kPad bytes behind them)
                o += ll;
                const u8* m = o - offset;
                if (offset >= 16) {
                    CopyWild(o, m, ml);
                } else {
                    size_t k = 0;
                    if (ml > 16) { // a short pattern: lay out its first 16 bytes, then copy from a whole number of patterns back
                        for (; k < 16; ++k) o[k] = m[k];
                        const size_t back = 16 / offset * offset;
                        if (back == 16) CopyWild(o + 16, o, ml - 16);
                        else for (; k < ml; ++k) o[k] = m[k];
                    } else {
                        for (; k < ml; ++k) o[k] = m[k];
                    }
                }
            } else {
                std::memcpy(o, lit, ll);
                o += ll;
                const u8* m = o - offset;
                for (size_t k = 0; k < ml; ++k) o[k] = m[k];
            }
            o += ml;
            lit += ll;
            if (!--i) break;
            ll_s = le.base + b.Read(le.bits);
            ml_s = me.base + b.Read(me.bits);
            of_s = oe.base + b.Read(oe.bits);
        }
        if (b.left != 0) return -1; // every bit is used, no more
        rep_[0] = r0; rep_[1] = r1; rep_[2] = r2;
        const size_t rest = static_cast<size_t>(lit_end - lit);
        if (rest > static_cast<size_t>(out_end - o)) return -1;
        std::memcpy(o, lit, rest);
        return o + rest - out;
    }

private:
    size_t ReadTable(const u8* p, size_t n, u32 max_symbol, int max_log, Counts& c) const {
        return zbic_ ? ReadCountsZbic(p, n, max_symbol, max_log, c) : ReadCounts(p, n, max_symbol, max_log, c);
    }
    bool Table(Kind kind, u32 mode, const u8* p, size_t n, size_t& at) {
        const KindInfo& k = kKinds[kind];
        SeqTable& t = tab_[kind];
        switch (mode) {
        case 0: { // the predefined table
            Counts c;
            std::copy(k.def, k.def + k.def_symbols, c.n);
            c.symbols = k.def_symbols;
            c.log = k.def_log;
            return BuildSeq(kind, c, t);
        }
        case 1: // one symbol for all
            if (at >= n || p[at] > k.max_symbol) return false;
            t.e[0] = Meaning(kind, p[at++]);
            t.log = 0;
            return t.valid = true;
        case 2: {
            Counts c;
            const size_t used = ReadTable(p + at, n - at, k.max_symbol, k.max_log, c);
            at += used;
            return used && BuildSeq(kind, c, t);
        }
        default: return t.valid; // the previous block's
        }
    }

    // 4.2.1: the code lengths ("weights") of the literals. Returns the bytes used, 0: malformed.
    size_t HuffmanTable(const u8* p, size_t n) {
        if (!n) return 0;
        u8 w[256] = {};
        u32 count = 0;
        size_t used = 1;
        if (p[0] >= 128) {
            count = p[0] - 127u;
            used += (count + 1) / 2;
            if (used > n) return 0;
            for (u32 i = 0; i < count; ++i) w[i] = (i & 1) ? p[1 + i / 2] & 15 : p[1 + i / 2] >> 4;
        } else {
            used += p[0];
            if (used > n) return 0;
            Counts c;
            FseEntry t[1 << 6];
            const size_t head = ReadTable(p + 1, used - 1, 255, 6, c);
            BackBits b;
            if (!head || !BuildFse(c, t) || !b.Open(p + 1 + head, used - 1 - head)) return 0;
            u64 s[2];
            s[0] = b.Read(static_cast<u32>(c.log));
            s[1] = b.Read(static_cast<u32>(c.log));
            if (b.left < 0) return 0;
            for (int k = 0;; k ^= 1) { // two states in turn, until one cannot go on: then the other's symbol is the last
                if (count >= 254) return 0;
                const FseEntry e = t[s[k]];
                w[count++] = e.symbol;
                s[k] = e.base + b.Read(e.bits);
                if (b.left < 0) { w[count++] = t[s[k ^ 1]].symbol; break; }
            }
        }
        u32 sum = 0, rank[16] = {};
        for (u32 i = 0; i < count; ++i) {
            if (w[i] > 12) return 0;
            if (w[i]) sum += 1u << (w[i] - 1);
        }
        if (!sum) return 0;
        const int log = std::bit_width(sum);
        const u32 rest = (1u << log) - sum;
        if (log > 12 || !std::has_single_bit(rest)) return 0;
        w[count++] = static_cast<u8>(std::bit_width(rest)); // the last symbol takes what is left
        // the longest codes come first in the table, symbols of one length in their order
        for (u32 i = 0; i < count; ++i) ++rank[w[i]];
        u32 at[16] = {}, pos = 0;
        for (int k = 1; k <= log; ++k) { at[k] = pos; pos += rank[k] << (k - 1); }
        if (pos != 1u << log) return 0;
        for (u32 i = 0; i < count; ++i) {
            if (!w[i]) continue;
            const u32 len = 1u << (w[i] - 1);
            const u16 e = static_cast<u16>(i << 8 | static_cast<u32>(log + 1 - w[i]));
            std::fill_n(huf_ + at[w[i]], len, e);
            at[w[i]] += len;
        }
        huf_log_ = log;
        return used;
    }

    bool HuffmanStream(BackBits& b, u8* o, u8* end) const {
        const int shift = 64 - huf_log_;
        while (end - o >= 4 && b.left >= 48) {
            u64 w = b.Peek();
            for (int k = 0; k < 4; ++k) { const u16 e = huf_[w >> shift]; o[k] = static_cast<u8>(e >> 8); w <<= e & 0xFF; b.left -= e & 0xFF; }
            o += 4;
        }
        for (; o < end; ++o) {
            if (b.left <= 0) return false;
            const u16 e = huf_[b.Peek() >> shift];
            *o = static_cast<u8>(e >> 8);
            b.left -= e & 0xFF;
        }
        return b.left == 0;
    }

    // 3.1.1.3.1. Returns the bytes used, 0: malformed.
    size_t Literals(const u8* p, size_t n, const u8*& lit, size_t& size) {
        if (!n) return 0;
        const u32 type = p[0] & 3, format = (p[0] >> 2) & 3;
        if (type < 2) { // as they are, or one byte repeated
            const size_t head = format == 1 ? 2 : format == 3 ? 3 : 1;
            if (head > n) return 0;
            size = static_cast<size_t>(LoadLe(p, head) >> (head == 1 ? 3 : 4));
            if (size > kMaxBlock) return 0;
            if (type == 0) {
                if (size > n - head) return 0;
                lit = p + head;
                return head + size;
            }
            if (n < head + 1) return 0;
            std::memset(lit_.data() + kPad, p[head], size);
            lit = lit_.data() + kPad;
            return head + 1;
        }
        const size_t head = format < 2 ? 3 : format + 2;
        const u32 width = format < 2 ? 10 : format == 2 ? 14 : 18;
        if (head > n) return 0;
        const u64 h = LoadLe(p, head) >> 4;
        size = static_cast<size_t>(h & ((1u << width) - 1));
        const size_t packed = static_cast<size_t>(h >> width);
        if (size > kMaxBlock || packed > n - head) return 0;
        const u8* q = p + head;
        size_t left = packed;
        if (type == 2) {
            const size_t t = HuffmanTable(q, left);
            if (!t) return 0;
            q += t;
            left -= t;
        } else if (!huf_log_) {
            return 0;
        }
        u8* o = lit_.data() + kPad;
        lit = o;
        BackBits b[4];
        if (format == 0) return b[0].Open(q, left) && HuffmanStream(b[0], o, o + size) ? head + packed : 0;
        if (left < 10) return 0;
        const size_t a[3] = {static_cast<size_t>(LoadLe(q, 2)), static_cast<size_t>(LoadLe(q + 2, 2)), static_cast<size_t>(LoadLe(q + 4, 2))};
        if (a[0] + a[1] + a[2] + 6 >= left) return 0;
        const size_t each = (size + 3) / 4;
        if (each * 3 > size) return 0;
        const size_t len[4] = {a[0], a[1], a[2], left - 6 - a[0] - a[1] - a[2]};
        q += 6;
        for (int k = 0; k < 4; ++k) { if (!b[k].Open(q, len[k])) return 0; q += len[k]; }
        u8* w[4] = {o, o + each, o + 2 * each, o + 3 * each};
        // the four streams side by side as long as all of them have enough, then each by itself
        const int shift = 64 - huf_log_;
        const u8* const stop = o + size;
        while (stop - w[3] >= 4 && b[0].left >= 48 && b[1].left >= 48 && b[2].left >= 48 && b[3].left >= 48) {
            u64 v[4] = {b[0].Peek(), b[1].Peek(), b[2].Peek(), b[3].Peek()};
            u32 bits[4] = {};
            for (int i = 0; i < 4; ++i)
                for (int k = 0; k < 4; ++k) {
                    const u16 e = huf_[v[k] >> shift];
                    w[k][i] = static_cast<u8>(e >> 8);
                    v[k] <<= e & 0xFF;
                    bits[k] += e & 0xFF;
                }
            for (int k = 0; k < 4; ++k) { w[k] += 4; b[k].left -= bits[k]; }
        }
        for (size_t k = 0; k < 4; ++k)
            if (!HuffmanStream(b[k], w[k], k == 3 ? o + size : o + (k + 1) * each)) return 0;
        return head + packed;
    }

    bool zbic_ = false;
    u64 rep_[3] = {1, 4, 8};
    SeqTable tab_[3];
    u16 huf_[1 << 12]; // symbol << 8 | code length
    int huf_log_ = 0;
    std::vector<u8> lit_;
};

struct FrameHead { bool skip = false, zbic = false, checksum = false, has_size = false; u64 window = 0, size = 0; };

// 3.1.1.1 and 3.1.2. `get` reads the next bytes.
template <class Get>
std::string ReadFrameHead(Get&& get, FrameHead& f) {
    u8 b[8];
    if (!get(b, 4)) return "zstd: no frame";
    const u32 magic = Load32(b);
    if ((magic & ~0xFu) == 0x184D2A50) {
        if (!get(b, 4)) return "zstd: truncated";
        f.skip = true;
        f.size = Load32(b);
        return "";
    }
    if (magic != kMagic && magic != kMagicZbic) return "zstd: not a zstd frame";
    f.zbic = magic == kMagicZbic;
    u8 d;
    if (!get(&d, 1)) return "zstd: truncated";
    if (d & 8) return "zstd: a reserved bit is set";
    const bool single = d & 0x20;
    f.checksum = d & 4;
    if (!single) {
        u8 w;
        if (!get(&w, 1)) return "zstd: truncated";
        const u64 base = u64{1} << (10 + (w >> 3));
        f.window = base + base / 8 * (w & 7);
    }
    static constexpr u8 kDict[4] = {0, 1, 2, 4}, kSize[4] = {0, 2, 4, 8};
    if (const size_t n = kDict[d & 3]) {
        if (!get(b, n)) return "zstd: truncated";
        if (LoadLe(b, n)) return "zstd: made with a dictionary, which is not supported";
    }
    const size_t n = (d >> 6) == 0 && single ? 1 : kSize[d >> 6];
    if (n) {
        if (!get(b, n)) return "zstd: truncated";
        f.size = LoadLe(b, n) + (n == 2 ? 256 : 0);
        f.has_size = true;
    }
    if (single || (f.has_size && f.size < f.window)) f.window = f.size;
    return "";
}

struct BlockHead { bool last; u32 type; size_t size; };
BlockHead ParseBlock(const u8* b) { const u32 v = static_cast<u32>(LoadLe(b, 3)); return {(v & 1) != 0, (v >> 1) & 3, v >> 3}; }

const char* const kDamaged = "zstd: the data is damaged";

} // namespace

std::string ZstdDecompress(std::span<const u8> in, u8* out, size_t out_size) {
    size_t at = 0, done = 0;
    auto get = [&](u8* d, size_t n) { if (n > in.size() - at) return false; std::memcpy(d, in.data() + at, n); at += n; return true; };
    auto blocks = std::make_unique<Blocks>();
    std::vector<u8> src(kMaxBlock + 2 * kPad); // (a block is read in words, also a little beside it)
    while (at < in.size()) {
        FrameHead f;
        if (std::string e = ReadFrameHead(get, f); !e.empty()) return e;
        if (f.skip) { if (f.size > in.size() - at) return "zstd: truncated"; at += static_cast<size_t>(f.size); continue; }
        if (f.has_size && f.size > out_size - done) return "zstd: output larger than expected";
        blocks->Begin(f.zbic);
        const size_t start = done;
        for (bool last = false; !last;) {
            u8 h[4];
            if (!get(h, 3)) return "zstd: truncated";
            const BlockHead b = ParseBlock(h);
            last = b.last;
            const size_t stored = b.type == 1 ? 1 : b.size;
            if (b.type == 3 || b.size > kMaxBlock) return kDamaged;
            if (stored > in.size() - at) return "zstd: truncated";
            if (b.type == 2) {
                std::memcpy(src.data() + kPad, in.data() + at, stored);
                const i64 n = blocks->Decode(src.data() + kPad, stored, out + start, out + done, std::min(out_size - done, kMaxBlock));
                if (n < 0) return kDamaged;
                done += static_cast<size_t>(n);
            } else {
                if (b.size > out_size - done) return "zstd: output larger than expected";
                if (!b.size) {}
                else if (b.type == 0) std::memcpy(out + done, in.data() + at, b.size);
                else std::memset(out + done, in[at], b.size);
                done += b.size;
            }
            at += stored;
        }
        if (f.has_size && done - start != f.size) return kDamaged;
        if (f.checksum) {
            u8 c[4];
            if (!get(c, 4)) return "zstd: truncated";
            Xxh64 x;
            x.Reset();
            x.Add(out + start, done - start);
            if (static_cast<u32>(x.Value()) != Load32(c)) return "zstd: the checksum does not match";
        }
    }
    return done == out_size ? "" : "zstd: output smaller than expected";
}

std::string ZstdDecompress(std::span<const u8> in, size_t out_size, std::vector<u8>& out) {
    out.resize(out_size);
    return ZstdDecompress(in, out.data(), out_size);
}

struct ZstdStream::Impl {
    Source source;
    Blocks blocks;
    FrameHead f;
    Xxh64 sum;
    std::vector<u8> src, buf; // buf: the window, then new output
    size_t at = 0;
    bool started = false, ended = false;
};

ZstdStream::ZstdStream(Source source) : impl_(std::make_unique<Impl>()) { impl_->source = std::move(source); }
ZstdStream::~ZstdStream() = default;

std::string ZstdStream::Next(std::span<const u8>& out) {
    Impl& s = *impl_;
    out = {};
    auto get = [&](u8* d, size_t n) { return s.source(d, n); };
    if (!s.started) {
        for (;;) {
            s.f = {};
            if (std::string e = ReadFrameHead(get, s.f); !e.empty()) return e;
            if (!s.f.skip) break;
            u8 skip[256];
            for (u64 n = s.f.size; n;) { const size_t k = static_cast<size_t>(std::min<u64>(n, sizeof skip)); if (!get(skip, k)) return "zstd: truncated"; n -= k; }
        }
        if (s.f.window > kMaxWindow) return "zstd: made with a window of more than 1 GiB, which is not supported";
        s.blocks.Begin(s.f.zbic);
        s.sum.Reset();
        s.src.resize(kMaxBlock + 2 * kPad);
        s.buf.resize(static_cast<size_t>(s.f.window + std::clamp<u64>(s.f.window, 4 * kMaxBlock, 64 * kMaxBlock)));
        s.started = true;
    }
    while (!s.ended && out.empty()) {
        u8 h[4];
        if (!get(h, 3)) return "zstd: truncated";
        const BlockHead b = ParseBlock(h);
        const size_t stored = b.type == 1 ? 1 : b.size;
        if (b.type == 3 || b.size > kMaxBlock) return kDamaged;
        if (!get(s.src.data() + kPad, stored)) return "zstd: truncated";
        if (s.buf.size() - s.at < kMaxBlock) { // the window moves to the front
            const size_t keep = static_cast<size_t>(std::min<u64>(s.f.window, s.at));
            std::memmove(s.buf.data(), s.buf.data() + s.at - keep, keep);
            s.at = keep;
        }
        u8* const to = s.buf.data() + s.at;
        size_t n = b.size;
        if (b.type == 2) {
            const i64 r = s.blocks.Decode(s.src.data() + kPad, stored, s.buf.data(), to, kMaxBlock);
            if (r < 0) return kDamaged;
            n = static_cast<size_t>(r);
        } else if (b.type == 0) {
            std::memcpy(to, s.src.data() + kPad, n);
        } else {
            std::memset(to, s.src[kPad], n);
        }
        s.at += n;
        if (s.f.checksum) s.sum.Add(to, n);
        out = {to, n};
        if (b.last) {
            s.ended = true;
            if (s.f.checksum) {
                if (!get(h, 4)) return "zstd: truncated";
                if (static_cast<u32>(s.sum.Value()) != Load32(h)) return "zstd: the checksum does not match";
            }
        }
    }
    return "";
}

} // namespace nexus
