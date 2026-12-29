// SPDX-License-Identifier: GPL-3.0-or-later
// Content-format layer tests.
//  * AES-128, CTR and XTS against published vectors (FIPS-197 C.1, SP 800-38A F.5.1, IEEE 1619
//    vectors 1 and 2) and against Python "cryptography" results for Nintendo's big-endian XTS tweak
//    and a CTR counter carry (computed once, embedded below).
//  * With a fixture directory (argv[1], written by tools/mknca.py with SYNTHETIC keys, using an
//    independent AES implementation; the same files are accepted by hactool): NCA header and key
//    area decryption, the ExeFS (PFS0) with its hash verification, the RomFS tree and contents, a
//    corrupted NCA, a wrong key, and an NSP with a rights id and a common ticket.
#include <utility>
#include <thread>
#include <random>
#include <filesystem>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "common/aes.h"
#include "common/sha256.h"
#include "fs/nca.h"
#include "fs/partition.h"
#include "fs/romfs.h"

using namespace nexus;

namespace {
int failures = 0, checks = 0;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } while (0)

std::vector<u8> H(const std::string& hex) {
    std::vector<u8> v;
    for (size_t i = 0; i + 1 < hex.size(); i += 2) v.push_back(static_cast<u8>(std::stoi(hex.substr(i, 2), nullptr, 16)));
    return v;
}
AesKey K(const std::string& hex) { AesKey k; auto v = H(hex); std::memcpy(k.data(), v.data(), 16); return k; }
std::string Hex(const u8* p, size_t n) { std::string s; char b[3]; for (size_t i = 0; i < n; ++i) { std::snprintf(b, sizeof b, "%02x", p[i]); s += b; } return s; }

void AesVectors() {
    const Aes128 a(K("000102030405060708090a0b0c0d0e0f"));
    auto pt = H("00112233445566778899aabbccddeeff");
    u8 ct[16], back[16];
    a.EncryptBlock(pt.data(), ct);
    CHECK(Hex(ct, 16) == "69c4e0d86a7b0430d8cdb78070b4c55a", "FIPS-197 C.1 encrypt");
    a.DecryptBlock(ct, back);
    CHECK(!std::memcmp(back, pt.data(), 16), "FIPS-197 C.1 decrypt");
    // SP 800-38A F.5.1 CTR-AES128.Encrypt
    const Aes128 c(K("2b7e151628aed2a6abf7158809cf4f3c"));
    std::array<u8, 16> iv;
    auto ivv = H("f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff");
    std::memcpy(iv.data(), ivv.data(), 16);
    auto d = H("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51");
    AesCtrXor(c, iv, d.data(), d.size());
    CHECK(Hex(d.data(), 32) == "874d6191b620e3261bef6864990db6ce9806f66b7970fdff8617187bb9fffdff", "SP 800-38A CTR");
    // CTR starting mid-block and across a counter carry (reference: Python cryptography)
    std::vector<u8> z(100, 0);
    auto ivc = H("00000000000000ffffffffffffffffff");
    std::memcpy(iv.data(), ivc.data(), 16);
    const Aes128 k2(K("101112131415161718191a1b1c1d1e1f"));
    AesCtrXor(k2, iv, z.data(), 100);
    CHECK(Hex(z.data(), 100) == "c12057a4f1139777037687fd76a5b04cef87578017727447e6512a3f44af11ba1cb9739c751fdd151066c667554a41eb2485541bb214103b3adbc2355dc843d59ef4455a3d42ca461a4825759f1ebd75a7f66a35eff13f2fd21006eb656ae1ff5ad9104a",
          "CTR with a 64-bit carry");
    std::vector<u8> part(100, 0);
    { // the processor's AES instructions against the plain code: any place, any length, a counter that carries
        std::array<u8, 16> at{};
        for (int i = 6; i < 16; ++i) at[i] = 0xFF;
        at[15] = 0xF3;
        bool same = true;
        for (size_t offset : {0, 1, 7, 15}) for (size_t n : {0, 1, 15, 16, 63, 64, 65, 127, 128, 129, 143, 1000, 4096, 5003}) {
            std::vector<u8> a(n), b;
            for (size_t i = 0; i < n; ++i) a[i] = static_cast<u8>(i * 7 + n);
            b = a;
            AesCtrXor(k2, at, a.data(), n, offset);
            AesCtrXorPlain(k2, at, b.data(), n, offset);
            same &= a == b;
        }
        CHECK(same, "AES-CTR with and without the processor's instructions");
    }
    AesCtrXor(k2, CtrAdd(iv, 2), part.data() + 37, 63, 5); // bytes 37.. are block 2 offset 5
    CHECK(!std::memcmp(part.data() + 37, z.data() + 37, 63), "CTR from an offset inside a block");
    // IEEE 1619 XTS-AES-128 vectors 1 and 2 (standard little-endian tweak)
    {
        const Aes128 k1(K("00000000000000000000000000000000")), kt(K("00000000000000000000000000000000"));
        std::vector<u8> v(32, 0);
        XtsEncrypt(k1, kt, 0, v.data(), 32, false);
        CHECK(Hex(v.data(), 32) == "917cf69ebd68b2ec9b9fe9a3eadda692cd43d2f59598ed858c02c2652fbf922e", "IEEE 1619 XTS vector 1");
        XtsDecrypt(k1, kt, 0, v.data(), 32, false);
        CHECK(v == std::vector<u8>(32, 0), "XTS vector 1 decrypts");
    }
    {
        const Aes128 k1(K("11111111111111111111111111111111")), kt(K("22222222222222222222222222222222"));
        std::vector<u8> v(32, 0x44);
        XtsEncrypt(k1, kt, 0x3333333333ull, v.data(), 32, false);
        CHECK(Hex(v.data(), 32) == "c454185e6a16936e39334038acef838bfb186fff7480adc4289382ecd6d394f0", "IEEE 1619 XTS vector 2");
    }
    { // Nintendo tweak (big-endian sector number); reference: Python cryptography with the tweak bytes
        AesKey ka, kb;
        for (int i = 0; i < 16; ++i) { ka[i] = static_cast<u8>(i); kb[i] = static_cast<u8>(16 + i); }
        std::vector<u8> v(0x200);
        for (size_t i = 0; i < v.size(); ++i) v[i] = static_cast<u8>(i * 7 + 3);
        XtsEncrypt(Aes128(ka), Aes128(kb), 0x123456789ull, v.data(), v.size(), true);
        const auto h = Sha256::Hash(v);
        CHECK(Hex(h.data(), 32) == "718554b6db2e400d649ab70142127518b14c4e3cc1539126eef7f29200750b43", "XTS with the Nintendo sector tweak");
    }
}

std::string ReadText(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

void Fixture(const std::string& dir) {
    fs::KeySet keys;
    CHECK(keys.LoadText(ReadText(dir + "/test.keys")).empty() && keys.size() == 3, "synthetic keys file");
    auto file = fs::FileStorage::Open(dir + "/program.nca");
    CHECK(file != nullptr, "fixture NCA present");
    if (!file) return;
    fs::Nca nca;
    std::string e = nca.Open(file, keys);
    CHECK(e.empty(), "NCA opens: %s", e.c_str());
    if (!e.empty()) return;
    CHECK(nca.content_type() == fs::ContentType::Program && nca.program_id() == 0x0100000000AB0000ull && nca.key_generation() == 0x0B && !nca.has_rights_id(),
          "NCA header fields");
    CHECK(nca.section(0).present && nca.section(0).hash_type == 2 && nca.section(1).present && nca.section(1).hash_type == 3, "sections");
    CHECK(nca.VerifyPfs0Section(0).empty(), "ExeFS section hash verification");
    fs::StoragePtr exefs_img;
    CHECK(nca.OpenFs(0, exefs_img).empty(), "ExeFS opens");
    fs::Partition exefs;
    e = exefs.Open(exefs_img);
    CHECK(e.empty() && exefs.Find("main") && exefs.Find("main.npdm") && !exefs.is_hfs0(), "ExeFS lists main and main.npdm: %s", e.c_str());
    if (auto* m = exefs.Find("main")) {
        std::vector<u8> nso;
        exefs.OpenFile(*m)->ReadAll(nso);
        CHECK(nso.size() > 0x100 && !std::memcmp(nso.data(), "NSO0", 4), "ExeFS main decrypts to an NSO");
    }
    fs::StoragePtr rom_img;
    CHECK(nca.OpenFs(1, rom_img).empty(), "RomFS section opens");
    fs::RomFs rom;
    e = rom.Open(rom_img);
    CHECK(e.empty() && rom.file_count() == 5, "RomFS opens (%s, %zu files)", e.c_str(), rom.file_count());
    fs::RomFs::File f;
    std::vector<u8> data;
    CHECK(rom.FindFile("/hello.txt", f) && rom.OpenFile(f)->ReadAll(data) && std::string(data.begin(), data.end()) == "hello from a NEXUS RomFS\n", "RomFS /hello.txt");
    bool numbers = rom.FindFile("/data/numbers.bin", f) && rom.OpenFile(f)->ReadAll(data) && data.size() == 256 * 70;
    for (size_t i = 0; numbers && i < data.size(); ++i) numbers = data[i] == static_cast<u8>(i);
    CHECK(numbers, "RomFS /data/numbers.bin (17920 bytes, spans IVFC blocks)");
    CHECK(rom.FindFile("/data/empty", f) && f.size == 0, "RomFS empty file");
    std::vector<std::string> ds, fsn;
    CHECK(rom.ListDir("/", ds, fsn) && ds == (std::vector<std::string>{"data", "more"}) && fsn == std::vector<std::string>{"hello.txt"}, "RomFS root listing (sibling directories)");
    CHECK(rom.FindFile("/more/deeper/leaf.txt", f) && rom.OpenFile(f)->ReadAll(data) && std::string(data.begin(), data.end()) == "leaf\n", "RomFS nested directory file");
    CHECK(rom.ListDir("/data", ds, fsn) && ds.empty() && fsn.size() == 2, "RomFS /data listing");
    // corruption in the ExeFS data is caught by the hash verification
    std::vector<u8> raw;
    file->ReadAll(raw);
    auto bad = raw;
    bad[nca.section(0).offset + nca.section(0).fs_offset + 0x150] ^= 0x40;
    fs::Nca nb;
    CHECK(nb.Open(std::make_shared<fs::MemoryStorage>(bad), keys).empty() && !nb.VerifyPfs0Section(0).empty(), "corrupted ExeFS byte fails verification");
    // a wrong header key, a missing key area key
    fs::KeySet wrong;
    wrong.LoadText("header_key = " + std::string(64, '1') + "\n");
    CHECK(!fs::Nca().Open(file, wrong).empty(), "wrong header key refused");
    fs::KeySet only_header;
    auto hk = keys.Get("header_key");
    only_header.LoadText("header_key = " + Hex(hk->data(), 32) + "\n");
    e = fs::Nca().Open(file, only_header);
    CHECK(e.find("key_area_key_application_0a") != std::string::npos && e.find(Hex(hk->data(), 4)) == std::string::npos,
          "missing key named (and no key material in the message): %s", e.c_str());
    // NSP: rights-id NCA + common ticket
    auto nsp_file = fs::FileStorage::Open(dir + "/game.nsp");
    fs::Partition nsp;
    CHECK(nsp_file && nsp.Open(nsp_file).empty() && nsp.entries().size() == 2, "NSP opens");
    const fs::PartitionEntry *tik = nullptr, *nca_e = nullptr;
    for (auto& x : nsp.entries()) { if (x.name.find(".tik") != std::string::npos) tik = &x; else nca_e = &x; }
    CHECK(tik && nca_e, "NSP holds a ticket and an NCA");
    if (!tik || !nca_e) return;
    fs::Nca n2;
    e = n2.Open(nsp.OpenFile(*nca_e), keys);
    CHECK(!e.empty() && e.find("title key") != std::string::npos, "rights-id NCA without its ticket names the missing title key: %s", e.c_str());
    u8 t[0x2C0];
    nsp.OpenFile(*tik)->Read(0, t, sizeof t);
    fs::RightsId r;
    AesKey k;
    std::memcpy(r.data(), t + 0x2A0, 16);
    std::memcpy(k.data(), t + 0x180, 16);
    keys.AddTitleKey(r, k);
    e = n2.Open(nsp.OpenFile(*nca_e), keys);
    CHECK(e.empty() && n2.has_rights_id() && n2.VerifyPfs0Section(0).empty(), "rights-id NCA with the ticket's title key: %s", e.c_str());
}
} // namespace

// A large file read by several threads, each piece after piece with jumps: the same bytes, and most without waiting for the disk.
void ReadAhead() {
    const auto path = std::filesystem::temp_directory_path() / ("nexus-ahead-" + std::to_string(std::random_device{}()) + ".bin");
    std::vector<u32> data(10u << 20); // 40 MiB
    std::mt19937 r(5);
    for (u32& v : data) v = r();
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size() * 4));
    const u64 was = std::exchange(fs::FileStorage::ahead_from, u64{1} << 20);
    {
        const auto f = fs::FileStorage::Open(path.string());
        CHECK(f && f->Size() == data.size() * 4, "a large file");
        std::atomic<int> wrong{0};
        std::vector<std::thread> threads;
        for (u32 t = 0; t < 4 && f; ++t)
            threads.emplace_back([&, t] {
                std::mt19937 rnd(t);
                std::vector<u8> b;
                u64 at = 0;
                for (int k = 0; k < 1500; ++k) {
                    if (rnd() % 40 == 0) at = rnd() % f->Size();
                    const size_t n = static_cast<size_t>(std::min<u64>(1 + rnd() % (rnd() % 20 ? 300000 : 5000000), f->Size() - at));
                    b.resize(n);
                    if (!f->Read(at, b.data(), n) || std::memcmp(b.data(), reinterpret_cast<const u8*>(data.data()) + at, n)) ++wrong;
                    at = (at + n) % f->Size();
                }
            });
        for (std::thread& t : threads) t.join();
        CHECK(!wrong, "a large file read ahead: %d reads differ", wrong.load());
        CHECK(f->ahead() > 1000, "a large file read ahead: %llu reads needed no disk", static_cast<unsigned long long>(f->ahead()));
        // Reads here and there, also two that follow each other, take no more from the disk than was asked for.
        const auto g = fs::FileStorage::Open(path.string());
        const u64 before = fs::FileStorage::stats.bytes;
        u64 asked = 0;
        std::vector<u8> piece(65536);
        std::mt19937 rnd(9);
        for (u32 k = 0; k < 300; ++k) {
            const u64 at = rnd() % (g->Size() - 200000);
            for (u32 n = 0; n <= k % 2; ++n) { CHECK(g->Read(at + n * piece.size(), piece.data(), piece.size()) && !std::memcmp(piece.data(), reinterpret_cast<const u8*>(data.data()) + at + n * piece.size(), piece.size()), "a read here and there"); asked += piece.size(); }
        }
        CHECK(fs::FileStorage::stats.bytes - before < asked + asked / 2, "reads here and there took %llu bytes for %llu", static_cast<unsigned long long>(fs::FileStorage::stats.bytes - before), static_cast<unsigned long long>(asked));
        std::vector<u8> b(16);
        CHECK(!f->Read(f->Size() - 8, b.data(), 16) && f->Read(f->Size() - 16, b.data(), 16), "a large file's end");
    }
    { // what a run read, the next one has read before it asks; and what a short run did not read is not forgotten
        const auto folder = std::filesystem::temp_directory_path() / ("nexus-reads-" + std::to_string(std::random_device{}()));
        std::vector<u8> b(65536);
        const auto run = [&](std::vector<u64> places, u64 expect, const char* what) {
            const u64 early = fs::FileStorage::stats.early;
            const auto f = fs::FileStorage::Open(path.string());
            f->Remember(folder.string());
            for (int k = 0; k < 5000 && !f->early_done(); ++k) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            CHECK(f->early_done() && fs::FileStorage::stats.early - early == expect, "%s: %llu bytes were read early, not %llu", what,
                  static_cast<unsigned long long>(fs::FileStorage::stats.early - early), static_cast<unsigned long long>(expect));
            for (const u64 at : places) CHECK(f->Read(at, b.data(), b.size()) && !std::memcmp(b.data(), reinterpret_cast<const u8*>(data.data()) + at, b.size()), "%s: the bytes", what);
        };
        constexpr u64 kPart = 256 << 10;
        run({30 * kPart, 3 * kPart + 5, 4 * kPart - 100}, 0, "the first run");
        run({7 * kPart}, 3 * kPart, "the second run");
        run({}, 4 * kPart, "the third run");
        std::error_code e;
        u32 files = 0;
        for (const auto& f : std::filesystem::directory_iterator(folder, e)) { ++files; CHECK(f.file_size() == 4 + 4 * 4, "the list has %llu bytes", static_cast<unsigned long long>(f.file_size())); }
        CHECK(files == 1, "%u lists", files);
        std::ofstream(std::filesystem::directory_iterator(folder)->path(), std::ios::binary) << "NRD1\xff\xff\xff\xff????????x"; // damaged: places that the file does not have
        run({}, 0, "a damaged list");
        std::filesystem::remove_all(folder, e);
    }
    fs::FileStorage::ahead_from = was;
    std::error_code e;
    std::filesystem::remove(path, e);
}

int main(int argc, char** argv) {
    AesVectors();
    ReadAhead();
    if (argc > 1) Fixture(argv[1]);
    else std::printf("(no fixture directory: content tests skipped)\n");
    std::printf("fs tests: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
