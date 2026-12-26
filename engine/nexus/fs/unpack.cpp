// SPDX-License-Identifier: GPL-3.0-or-later
// Compressed files as storages (see unpack.h). Original NEXUS code.
#include "fs/unpack.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <list>
#include <map>
#include <random>
#include <span>
#include <thread>

#include "common/paths.h"
#include "common/zstd.h"

namespace nexus::fs {

namespace {
template <typename T> T Get(const u8* p) { T v; std::memcpy(&v, p, sizeof v); return v; }

bool Seek(std::FILE* f, u64 at) {
#if defined(_WIN32)
    return _fseeki64(f, static_cast<long long>(at), SEEK_SET) == 0;
#else
    return fseeko(f, static_cast<off_t>(at), SEEK_SET) == 0;
#endif
}

// A file that is gone when it is closed, also after a crash.
std::FILE* TemporaryFile(const std::string& folder) {
    static std::atomic<u32> count{std::random_device{}()};
    std::error_code ec;
    const std::filesystem::path dir = folder.empty() ? std::filesystem::temp_directory_path(ec) : PathOf(folder);
    std::filesystem::create_directories(dir, ec);
    for (int tries = 0; tries < 1000; ++tries) {
        const auto p = dir / ("unpacked-" + std::to_string(count++) + ".tmp");
        if (std::filesystem::exists(p, ec)) continue;
#if defined(_WIN32)
        if (std::FILE* f = _wfopen(p.c_str(), L"w+bD")) return f; // (D: deleted when closed)
#else
        if (std::FILE* f = std::fopen(p.c_str(), "w+bx")) { std::filesystem::remove(p, ec); return f; }
#endif
    }
    return nullptr;
}

constexpr u64 kInMemory = 64u << 20; // streams up to this size need no file
constexpr u64 kKeepFree = 1u << 30;  // what a temporary file leaves of the disk
} // namespace

// The unpacking goes on by itself from the first read on, in a thread of its own: what is read next is mostly there already, and a read
// waits no longer than until its own bytes are.
struct ZstdStorage::Impl {
    std::mutex m;
    std::condition_variable more;
    StoragePtr src;
    Unpack unpack;
    u64 at = 0;               // read of the source (the unpacking thread's)
    std::atomic<u64> done{0}; // unpacked so far
    std::unique_ptr<u8[]> memory;
    std::FILE* file = nullptr;
    std::mutex on_file;       // its position
    std::string error;
    bool started = false;
    std::atomic<bool> stop{false};
    std::thread worker;
    ~Impl() {
        stop = true;
        if (worker.joinable()) worker.join();
        if (file) std::fclose(file);
    }

    std::string Start(u64 size) {
        if (unpack.in_memory || size <= kInMemory) {
            memory = std::make_unique_for_overwrite<u8[]>(static_cast<size_t>(size));
            return "";
        }
        std::error_code ec;
        const auto dir = unpack.folder.empty() ? std::filesystem::temp_directory_path(ec) : PathOf(unpack.folder);
        std::filesystem::create_directories(dir, ec);
        const auto space = std::filesystem::space(dir, ec);
        if (!ec && space.available < size + kKeepFree)
            return "not enough free disk space to unpack this compressed game: " + std::to_string((size + kKeepFree) >> 20) + " MB are needed in " + Utf8Of(dir);
        file = TemporaryFile(unpack.folder);
        return file ? "" : "no temporary file can be made in " + Utf8Of(dir);
    }
    std::string All(u64 size) {
        ZstdStream stream([this](void* d, size_t n) {
            if (!src->Read(at, d, n)) return false;
            at += n;
            return true;
        });
        std::vector<u8> piece; // for the file: not a write for each block
        u64 got = 0, told = 0;
        const auto there = [&] {
            if (!piece.empty()) {
                std::lock_guard<std::mutex> l(on_file);
                if (!Seek(file, done) || std::fwrite(piece.data(), 1, piece.size(), file) != piece.size()) return false;
                piece.clear();
            }
            { std::lock_guard<std::mutex> l(m); done = got; }
            more.notify_all();
            return true;
        };
        while (got < size) {
            if (stop) return "stopped";
            std::span<const u8> out;
            if (std::string e = stream.Next(out); !e.empty()) return e;
            if (out.empty()) return "the compressed data ends early";
            if (out.size() > size - got) return "the compressed data is longer than it should be";
            if (memory) std::memcpy(memory.get() + got, out.data(), out.size());
            else piece.insert(piece.end(), out.begin(), out.end());
            got += out.size();
            if ((memory || piece.size() >= (1u << 20) || got == size) && !there()) return "the temporary file cannot be written (is the disk full?)";
            if (unpack.progress && got - told >= (4u << 20)) {
                told = got;
                if (!unpack.progress(got, size)) return "stopped";
            }
        }
        return "";
    }
    void Run(u64 size) {
        std::string e = All(size);
        if (e.empty()) return;
        { std::lock_guard<std::mutex> l(m); error = std::move(e); }
        more.notify_all();
    }
};

ZstdStorage::ZstdStorage(StoragePtr src, u64 size, Unpack unpack) : size_(size), impl_(std::make_unique<Impl>()) {
    impl_->src = std::move(src);
    impl_->unpack = std::move(unpack);
}
ZstdStorage::~ZstdStorage() = default;
std::string ZstdStorage::error() const { std::lock_guard<std::mutex> l(impl_->m); return impl_->error; }
bool ZstdStorage::Ready(u64 off, size_t n) const { return off <= size_ && n <= size_ - off && off + n <= impl_->done; }

bool ZstdStorage::Read(u64 off, void* dst, size_t n) const {
    if (off > size_ || n > size_ - off) return false;
    if (!n) return true;
    Impl& s = *impl_;
    if (s.done < off + n) {
        std::unique_lock<std::mutex> l(s.m);
        if (!s.started) {
            s.started = true;
            s.error = s.Start(size_);
            if (s.error.empty()) s.worker = std::thread([&s, size = size_] { s.Run(size); });
        }
        s.more.wait(l, [&] { return s.done >= off + n || !s.error.empty(); });
        if (s.done < off + n) {
            const std::string why = s.error;
            l.unlock();
            if (s.unpack.failed) s.unpack.failed(why);
            return false;
        }
    }
    if (s.memory) { std::memcpy(dst, s.memory.get() + off, n); return true; }
    std::lock_guard<std::mutex> l(s.on_file);
    return Seek(s.file, off) && std::fread(dst, 1, n, s.file) == n;
}

// ---- NCZ -------------------------------------------------------------------------------------------
namespace {
constexpr u64 kHeader = 0x4000; // of the archive, stored as it is

// The unpacked data of an NCZ made of blocks; a few unpacked blocks are kept.
class Blocks final : public Storage {
public:
    StoragePtr src;
    std::function<void(const std::string&)> failed;
    u64 size = 0, block = 0;
    std::vector<u64> start; // of each block in src, and the end
    u64 Size() const override { return size; }
    bool Ready(u64 off, size_t n) const override {
        std::unique_lock<std::mutex> l(m_, std::try_to_lock);
        if (!l) return false;
        for (u64 k = off / block; n && k <= (off + n - 1) / block; ++k)
            if (std::none_of(kept_.begin(), kept_.end(), [&](const auto& b) { return b.first == k; })) return false;
        return true;
    }
    bool Read(u64 off, void* dst, size_t n) const override {
        if (off > size || n > size - off) return false;
        auto* d = static_cast<u8*>(dst);
        std::lock_guard<std::mutex> l(m_);
        while (n) {
            const u64 k = off / block, in = off % block;
            const std::vector<u8>* b = Block(k);
            if (!b || in >= b->size()) return false;
            const size_t c = static_cast<size_t>(std::min<u64>(n, b->size() - in));
            std::memcpy(d, b->data() + in, c);
            d += c; off += c; n -= c;
        }
        return true;
    }

private:
    const std::vector<u8>* Block(u64 k) const {
        for (auto it = kept_.begin(); it != kept_.end(); ++it)
            if (it->first == k) { kept_.splice(kept_.begin(), kept_, it); return &kept_.front().second; }
        const size_t stored = static_cast<size_t>(start[k + 1] - start[k]), full = static_cast<size_t>(std::min(block, size - k * block));
        std::vector<u8> data;
        if (kept_.size() >= std::max<u64>(4, (32u << 20) / block)) { data = std::move(kept_.back().second); kept_.pop_back(); }
        if (stored >= full) {
            data.resize(full);
            if (stored != full || !src->Read(start[k], data.data(), full)) return nullptr;
        } else {
            packed_.resize(stored);
            if (!src->Read(start[k], packed_.data(), stored)) return nullptr;
            if (std::string e = ZstdDecompress(packed_, full, data); !e.empty()) { if (failed) failed(e); return nullptr; }
        }
        kept_.emplace_front(k, std::move(data));
        return &kept_.front().second;
    }
    mutable std::mutex m_;
    mutable std::list<std::pair<u64, std::vector<u8>>> kept_; // the newest first
    mutable std::vector<u8> packed_;
};

class Ncz final : public Storage {
public:
    struct Section { u64 at, end; size_t key; std::array<u8, 16> counter; }; // an encrypted one
    StoragePtr file, body; // body: what follows the header, not encrypted
    std::vector<Section> sections; // by offset
    std::vector<Aes128> keys;
    u64 Size() const override { return kHeader + body->Size(); }
    bool Ready(u64 off, size_t n) const override { return off < kHeader || body->Ready(off - kHeader, n); }
    bool Read(u64 off, void* dst, size_t n) const override {
        if (off > Size() || n > Size() - off) return false;
        auto* d = static_cast<u8*>(dst);
        if (off < kHeader) {
            const size_t k = static_cast<size_t>(std::min<u64>(n, kHeader - off));
            if (!file->Read(off, d, k)) return false;
            d += k; off += k; n -= k;
        }
        if (!n) return true;
        if (!body->Read(off - kHeader, d, n)) return false;
        const u64 end = off + n;
        auto s = std::upper_bound(sections.begin(), sections.end(), off, [](u64 v, const Section& x) { return v < x.end; });
        for (; s != sections.end() && s->at < end; ++s) {
            const u64 from = std::max(off, s->at), to = std::min(end, s->end);
            std::array<u8, 16> iv = s->counter; // its upper half, then the place in the archive
            for (int i = 0; i < 8; ++i) iv[static_cast<size_t>(15 - i)] = static_cast<u8>((from / 16) >> (8 * i));
            AesCtrXor(keys[s->key], iv, d + (from - off), static_cast<size_t>(to - from), static_cast<size_t>(from % 16));
        }
        return true;
    }
};
} // namespace

std::string OpenNcz(StoragePtr file, const Unpack& unpack, StoragePtr& out) {
    u8 h[0x18];
    if (!file || !file->Read(kHeader, h, 0x10)) return "the compressed archive is truncated";
    if (std::memcmp(h, "NCZSECTN", 8)) return "not a compressed archive (NCZ)";
    const u64 count = Get<u64>(h + 8);
    if (count > 1u << 20) return "the compressed archive's header is damaged";
    std::vector<u8> table(static_cast<size_t>(count * 0x40));
    u64 at = kHeader + 0x10;
    if (!file->Read(at, table.data(), table.size())) return "the compressed archive is truncated";
    at += table.size();
    auto z = std::make_shared<Ncz>();
    std::map<AesKey, size_t> known;
    u64 end = kHeader;
    for (u64 k = 0; k < count; ++k) {
        const u8* e = &table[static_cast<size_t>(k * 0x40)];
        const u64 off = Get<u64>(e), size = Get<u64>(e + 8), type = Get<u64>(e + 0x10);
        if (off > u64{1} << 48 || size > u64{1} << 48) return "the compressed archive's header is damaged";
        end = std::max(end, off + size);
        if (type != 3 && type != 4) {
            if (type > 1) return "a section of the compressed archive has the encryption " + std::to_string(type) + ", which NEXUS does not know";
            continue;
        }
        if (!size) continue;
        const AesKey key = Get<AesKey>(e + 0x20);
        const auto [it, fresh] = known.emplace(key, z->keys.size());
        if (fresh) z->keys.emplace_back(key);
        z->sections.push_back({off, off + size, it->second, Get<std::array<u8, 16>>(e + 0x30)});
    }
    std::sort(z->sections.begin(), z->sections.end(), [](const auto& a, const auto& b) { return a.at < b.at; });
    for (size_t k = 1; k < z->sections.size(); ++k)
        if (z->sections[k].at < z->sections[k - 1].end) return "the compressed archive's sections overlap";
    z->file = file;
    if (file->Read(at, h, sizeof h) && !std::memcmp(h, "NCZBLOCK", 8)) {
        auto b = std::make_shared<Blocks>();
        const u32 blocks = Get<u32>(h + 12);
        if (h[8] != 2 || h[9] != 1 || h[11] < 14 || h[11] > 30) return "the compressed archive's blocks are of a kind NEXUS does not know";
        b->block = u64{1} << h[11];
        b->size = Get<u64>(h + 16);
        if (b->size > u64{1} << 48 || blocks != (b->size + b->block - 1) / b->block) return "the compressed archive's header is damaged";
        std::vector<u32> sizes(blocks);
        if (u64{blocks} * 4 > file->Size() || !file->Read(at + sizeof h, sizes.data(), sizes.size() * 4)) return "the compressed archive is truncated";
        u64 pos = at + sizeof h + u64{blocks} * 4;
        for (u32 n : sizes) { b->start.push_back(pos); pos += n; }
        b->start.push_back(pos);
        if (pos > file->Size()) return "the compressed archive is truncated";
        b->src = file;
        b->failed = unpack.failed;
        z->body = b;
    } else {
        z->body = std::make_shared<ZstdStorage>(Sub(file, at, file->Size() - at), end - kHeader, unpack);
    }
    out = z;
    return "";
}

} // namespace nexus::fs
