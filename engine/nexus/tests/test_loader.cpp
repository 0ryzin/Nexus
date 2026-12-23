// SPDX-License-Identifier: GPL-3.0-or-later
// Loader building blocks: SHA-256 (FIPS 180-2 appendix test vectors), LZ4 block decoding (blocks
// written by hand from the block format description: long literal/match lengths, overlapping
// matches, malformed input), NSO validation (hash check, zstd, bounds) and NPDM kernel capability
// decoding (descriptors written by hand from the switchbrew table). The end-to-end path (an NSO and
// NPDM built by tools/mknso.py / mknpdm.py running the guest test program) is the guest_exefs_* tests.
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "common/sha256.h"
#include "loader/lz4.h"
#include "loader/npdm.h"
#include "loader/nso.h"

using namespace nexus;

namespace {
int failures = 0, checks = 0;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } while (0)

std::string Hex(const std::array<u8, 32>& h) {
    std::string s;
    char b[3];
    for (u8 x : h) { std::snprintf(b, sizeof b, "%02x", x); s += b; }
    return s;
}
std::vector<u8> Bytes(const std::string& s) { return {s.begin(), s.end()}; }

void Sha() {
    CHECK(Hex(Sha256::Hash(Bytes(""))) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "sha256 empty");
    CHECK(Hex(Sha256::Hash(Bytes("abc"))) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "sha256 abc");
    CHECK(Hex(Sha256::Hash(Bytes("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"))) ==
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1", "sha256 two-block message");
    Sha256 s;
    const std::vector<u8> a(1000, 'a');
    for (int i = 0; i < 1000; ++i) s.Update(a); // one million 'a', in pieces
    CHECK(Hex(s.Final()) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", "sha256 million a");
    // split at every position gives the same digest
    const std::vector<u8> m = Bytes("The quick brown fox jumps over the lazy dog, 0123456789 0123456789 0123456789!");
    const auto whole = Sha256::Hash(m);
    bool same = true;
    for (size_t k = 0; k <= m.size(); ++k) {
        Sha256 t;
        t.Update({m.data(), k});
        t.Update({m.data() + k, m.size() - k});
        same &= t.Final() == whole;
    }
    CHECK(same, "sha256 incremental updates");
}

void Lz4() {
    std::vector<u8> out;
    std::vector<u8> b = {0x50, 'h', 'e', 'l', 'l', 'o'};
    CHECK(loader::Lz4Decompress(b, 5, out).empty() && out == Bytes("hello"), "literals only");
    b = {0x14, 'a', 1, 0, 0x00}; // 'a', then match offset 1 length 8 (overlapping repeat), then an empty final sequence
    CHECK(loader::Lz4Decompress(b, 9, out).empty() && out == std::vector<u8>(9, 'a'), "overlapping match");
    b = {0xF0, 255, 30};
    for (int i = 0; i < 300; ++i) b.push_back(static_cast<u8>(i));
    CHECK(loader::Lz4Decompress(b, 300, out).empty() && out.size() == 300 && out[299] == static_cast<u8>(299), "literal length 15 + 255 + 30");
    b = {0x1F, 'x', 1, 0, 255, 10, 0x10, 'y'}; // match length 4 + 15 + 255 + 10 = 284, then literal 'y'
    CHECK(loader::Lz4Decompress(b, 286, out).empty() && out.size() == 286 && out[284] == 'x' && out[285] == 'y', "match length extension");
    b = {0x24, 'a', 'b', 2, 0, 0x10, 'c'}; // "ab" + match offset 2 length 8 -> "ababababab" + "c"
    CHECK(loader::Lz4Decompress(b, 11, out).empty() && out == Bytes("abababababc"), "offset 2 repeat");
    // malformed
    CHECK(!loader::Lz4Decompress(std::vector<u8>{0x10, 'a', 0, 0}, 5, out).empty(), "offset 0 rejected");
    CHECK(!loader::Lz4Decompress(std::vector<u8>{0x10, 'a', 2, 0}, 5, out).empty(), "offset before the output rejected");
    CHECK(!loader::Lz4Decompress(std::vector<u8>{0x50, 'a', 'b'}, 5, out).empty(), "truncated literals rejected");
    CHECK(!loader::Lz4Decompress(std::vector<u8>{0x50, 'h', 'e', 'l', 'l', 'o'}, 4, out).empty(), "output larger than declared rejected");
    CHECK(!loader::Lz4Decompress(std::vector<u8>{0x50, 'h', 'e', 'l', 'l', 'o'}, 6, out).empty(), "output smaller than declared rejected");
    CHECK(!loader::Lz4Decompress(std::vector<u8>{0xF0, 255}, 300, out).empty(), "truncated length rejected");
}

void Put32(std::vector<u8>& v, size_t off, u32 x) { std::memcpy(v.data() + off, &x, 4); }

std::vector<u8> MakeNso(const std::vector<u8>& text, u32 flags) {
    std::vector<u8> f(0x100);
    std::memcpy(f.data(), "NSO0", 4);
    Put32(f, 0xC, flags);
    const u32 sizes[3] = {static_cast<u32>(text.size()), 0, 0};
    const u32 mem[3] = {0, 0x1000, 0x1000};
    for (int i = 0; i < 3; ++i) {
        Put32(f, 0x10 + 0x10 * i, 0x100);
        Put32(f, 0x14 + 0x10 * i, mem[i]);
        Put32(f, 0x18 + 0x10 * i, sizes[i]);
        Put32(f, 0x60 + 4 * i, sizes[i]);
    }
    const auto h = Sha256::Hash(text);
    std::memcpy(f.data() + 0xA0, h.data(), 32);
    const auto e = Sha256::Hash({});
    std::memcpy(f.data() + 0xC0, e.data(), 32);
    std::memcpy(f.data() + 0xE0, e.data(), 32);
    Put32(f, 0x3C, 0x2000);
    f.insert(f.end(), text.begin(), text.end());
    return f;
}

void Nso() {
    const std::vector<u8> text(0x800, 0xAB);
    loader::NsoImage img;
    CHECK(loader::LoadNso(MakeNso(text, 0x38), img).empty() && img.text.data == text && img.bss_size == 0x2000, "uncompressed NSO with hashes");
    CHECK(img.ImageSize() == 0x3000, "image size covers data + bss (0x%llx)", (unsigned long long)img.ImageSize());
    auto bad = MakeNso(text, 0x38);
    bad[0x100 + 5] ^= 1;
    CHECK(loader::LoadNso(bad, img).find("SHA-256") != std::string::npos, "corrupted .text fails the hash check");
    auto unchecked = MakeNso(text, 0x30);
    unchecked[0x100 + 5] ^= 1;
    CHECK(loader::LoadNso(unchecked, img).empty(), "unchecked segment loads despite a wrong hash");
    CHECK(loader::LoadNso(MakeNso(text, 0xB9), img).find("zstd") != std::string::npos, "a zstd segment that holds none");
    auto trunc = MakeNso(text, 0x38);
    trunc.resize(0x400);
    CHECK(!loader::LoadNso(trunc, img).empty(), "segment outside the file rejected");
    CHECK(!loader::LoadNso(std::vector<u8>(0x100, 0), img).empty(), "missing magic rejected");
}

void Npdm() {
    std::vector<u8> f(0x80 + 0x40 + 0x40);
    std::memcpy(f.data(), "META", 4);
    f[0xC] = 1 | (3 << 1);
    f[0xE] = 49;
    f[0xF] = 1;
    Put32(f, 0x1C, 0x40000);
    std::memcpy(f.data() + 0x20, "Application", 11);
    Put32(f, 0x70, 0x80);
    Put32(f, 0x74, 0x80);
    const size_t a = 0x80;
    std::memcpy(f.data() + a, "ACI0", 4);
    const u64 pid = 0x0100ABCD00001000ull;
    std::memcpy(f.data() + a + 0x10, &pid, 8);
    // service access control: "sm:" (client), "nx:t" (server)
    const u8 sac[] = {2, 's', 'm', ':', 0x80 | 3, 'n', 'x', ':', 't'};
    std::memcpy(f.data() + a + 0x40, sac, sizeof sac);
    Put32(f, a + 0x28, 0x40);
    Put32(f, a + 0x2C, sizeof sac);
    const u32 kc[] = {
        0x7u | (59u << 4) | (28u << 10) | (0u << 16) | (2u << 24), // ThreadInfo: priorities 28..59, cores 0..2
        0xFu | ((1u << 1 | 1u << 23) << 5),                        // EnableSystemCalls index 0: SVC 0x01, 0x17
        0xFu | ((1u << 3) << 5) | (1u << 29),                      // index 1: SVC 24 + 3 = 0x1B
        0x1FFFu | (1u << 14),                                      // MiscParams: application
        0x3FFFu | (4u << 15) | (15u << 19),                        // KernelVersion 15.4
        0x7FFFu | (512u << 16),                                    // HandleTableSize
        0xFFFFu | (1u << 17),                                      // MiscFlags: EnableDebug
        0xFFFFFFFFu,                                               // unused
    };
    f.resize(a + 0x50 + sizeof kc);
    std::memcpy(f.data() + a + 0x50, kc, sizeof kc);
    Put32(f, a + 0x30, 0x50);
    Put32(f, a + 0x34, sizeof kc);
    Put32(f, 0x74, static_cast<u32>(f.size() - a));
    loader::Npdm n;
    const std::string e = loader::ParseNpdm(f, n);
    CHECK(e.empty(), "NPDM parses: %s", e.c_str());
    CHECK(n.is_64bit && n.address_space == 3 && n.main_priority == 49 && n.main_core == 1 && n.main_stack_size == 0x40000 &&
              n.name == "Application" && n.program_id == pid, "META fields");
    CHECK(n.has_thread_info && n.lowest_priority == 59 && n.highest_priority == 28 && n.min_core == 0 && n.max_core == 2, "ThreadInfo");
    CHECK(n.svcs.count() == 3 && n.svcs[0x01] && n.svcs[0x17] && n.svcs[0x1B], "EnableSystemCalls (%zu SVCs)", n.svcs.count());
    CHECK(n.program_type == 1 && n.kernel_major == 15 && n.kernel_minor == 4 && n.handle_table_size == 512 && n.enable_debug, "misc descriptors");
    CHECK(n.services_allowed == std::vector<std::string>{"sm:"} && n.services_hosted == std::vector<std::string>{"nx:t"}, "service access control");
    auto bad = f;
    Put32(bad, a + 0x50, 0x00000000u); // pattern with no recognised descriptor type (lowest clear bit 0)
    CHECK(!loader::ParseNpdm(bad, n).empty(), "unknown descriptor rejected");
    bad = f;
    bad[0xC] = 1 | (5 << 1);
    CHECK(!loader::ParseNpdm(bad, n).empty(), "unknown address space type rejected");
}
} // namespace

int main() {
    Sha();
    Lz4();
    Nso();
    Npdm();
    std::printf("loader tests: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
