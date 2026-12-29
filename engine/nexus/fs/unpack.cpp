// SPDX-License-Identifier: GPL-3.0-or-later
// Compressed files as storages (see unpack.h). Original NEXUS code.
#include "fs/unpack.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <list>
#include <map>
#include <random>
#include <span>
#include <thread>

#include "common/host_alloc.h"
#include "common/paths.h"
#include "common/zstd.h"

namespace nexus::fs {

namespace {
template <typename T> T Get(const u8* p) { T v; std::memcpy(&v, p, sizeof v); return v; }

// A temporary file that is gone when it is closed, also after a crash. One thread writes it, in whole pieces of kPiece bytes (the last
// can be shorter), while others read what is there: neither waits for the other. A game reads small things under a lock that all of its
// cores need, and the system can make a program that writes much wait for many seconds.
class SideFile {
public:
    static constexpr size_t kPiece = 1u << 20;
    ~SideFile() {
#if defined(_WIN32)
        if (reader_ != INVALID_HANDLE_VALUE) CloseHandle(reader_);
        if (writer_ != INVALID_HANDLE_VALUE) CloseHandle(writer_);
#else
        if (fd_ >= 0) close(fd_);
#endif
    }
    bool Open(const std::filesystem::path& dir) {
        static std::atomic<u32> count{std::random_device{}()};
        for (int tries = 0; tries < 1000; ++tries) {
            const auto p = dir / ("unpacked-" + std::to_string(count++) + ".tmp");
#if defined(_WIN32)
            // Written past the system's cache: gigabytes of a file that is only here for a while would push everything else out of it.
            constexpr DWORD kShare = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
            writer_ = CreateFileW(p.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, kShare, nullptr, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_NO_BUFFERING | FILE_FLAG_OVERLAPPED, nullptr);
            if (writer_ == INVALID_HANDLE_VALUE) { if (GetLastError() == ERROR_FILE_EXISTS) continue; return false; }
            reader_ = CreateFileW(p.c_str(), GENERIC_READ, kShare, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
            return reader_ != INVALID_HANDLE_VALUE;
#else
            fd_ = open(p.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
            if (fd_ < 0) { if (errno == EEXIST) continue; return false; }
            unlink(p.c_str());
            return true;
#endif
        }
        return false;
    }
    // `data` is aligned to a page and has room for kPiece bytes.
    bool Write(u64 at, u8* data, size_t n) {
#if defined(_WIN32)
        const size_t whole = (n + 4095) & ~size_t{4095};
        std::memset(data + n, 0, whole - n);
        return Move(writer_, true, at, data, whole);
#else
        for (size_t done = 0; done < n;) {
            const ssize_t k = pwrite(fd_, data + done, n - done, static_cast<off_t>(at + done));
            if (k < 0 && errno == EINTR) continue;
            if (k <= 0) return false;
            done += static_cast<size_t>(k);
        }
        return true;
#endif
    }
    bool Read(u64 at, void* to, size_t n) const {
#if defined(_WIN32)
        for (u8* d = static_cast<u8*>(to); n;) {
            const size_t k = std::min<size_t>(n, 64u << 20);
            if (!Move(reader_, false, at, d, k)) return false;
            at += k; d += k; n -= k;
        }
        return true;
#else
        for (size_t done = 0; done < n;) {
            const ssize_t k = pread(fd_, static_cast<u8*>(to) + done, n - done, static_cast<off_t>(at + done));
            if (k < 0 && errno == EINTR) continue;
            if (k <= 0) return false;
            done += static_cast<size_t>(k);
        }
        return true;
#endif
    }

private:
#if defined(_WIN32)
    struct Event { HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr); ~Event() { if (h) CloseHandle(h); } };
    static bool Move(HANDLE f, bool write, u64 at, void* data, size_t n) {
        const Event done;
        OVERLAPPED o{};
        o.Offset = static_cast<DWORD>(at);
        o.OffsetHigh = static_cast<DWORD>(at >> 32);
        o.hEvent = done.h;
        const BOOL started = write ? WriteFile(f, data, static_cast<DWORD>(n), nullptr, &o) : ReadFile(f, data, static_cast<DWORD>(n), nullptr, &o);
        DWORD moved = 0;
        if (!done.h || (!started && GetLastError() != ERROR_IO_PENDING)) return false;
        return GetOverlappedResult(f, &o, &moved, TRUE) && moved == n;
    }
    HANDLE writer_ = INVALID_HANDLE_VALUE, reader_ = INVALID_HANDLE_VALUE;
#else
    int fd_ = -1;
#endif
};

constexpr u64 kInMemory = 64u << 20; // streams up to this size need no file
constexpr u64 kKeepFree = 1u << 30;  // what a temporary file leaves of the disk
constexpr u64 kAhead = 256u << 20;   // so far past what was read last at full speed; then slower: the game needs the disk too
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
    std::unique_ptr<SideFile> file;
    std::atomic<u64> wanted{0}; // the end of the furthest read
    std::string error;
    bool started = false;
    std::atomic<bool> stop{false};
    std::thread worker;
    ~Impl() {
        stop = true;
        if (worker.joinable()) worker.join();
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
        file = std::make_unique<SideFile>();
        return file->Open(dir) ? "" : "no temporary file can be made in " + Utf8Of(dir);
    }
    std::string All(u64 size) {
        ZstdStream stream([this](void* d, size_t n) {
            if (!src->Read(at, d, n)) return false;
            at += n;
            return true;
        });
        const HostAllocation piece = memory ? nullptr : AllocateHost(SideFile::kPiece); // for the file: not a write for each block
        size_t held = 0; // in it
        u64 got = 0, told = 0;
        const auto there = [&](u64 so_far) {
            { std::lock_guard<std::mutex> l(m); done = so_far; }
            more.notify_all();
        };
        while (got < size) {
            if (stop) return "stopped";
            std::span<const u8> out;
            if (std::string e = stream.Next(out); !e.empty()) return e;
            if (out.empty()) return "the compressed data ends early";
            if (out.size() > size - got) return "the compressed data is longer than it should be";
            if (memory) {
                std::memcpy(memory.get() + got, out.data(), out.size());
                got += out.size();
                there(got);
            } else while (!out.empty()) {
                const size_t k = std::min(out.size(), SideFile::kPiece - held);
                std::memcpy(piece.get() + held, out.data(), k);
                out = out.subspan(k);
                held += k;
                got += k;
                if (held < SideFile::kPiece && got < size) continue;
                if (!file->Write(got - held, piece.get(), held)) return "the temporary file cannot be written (is the disk full?)";
                held = 0;
                there(got);
                for (int n = 0; n < 5 && got > wanted + kAhead && !stop; ++n) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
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
bool ZstdStorage::Ready(u64 off, size_t n) const { // (in a file: never without waiting for the disk)
    return off <= size_ && n <= size_ - off && off + n <= impl_->done && impl_->memory;
}

bool ZstdStorage::Read(u64 off, void* dst, size_t n) const {
    if (off > size_ || n > size_ - off) return false;
    if (!n) return true;
    Impl& s = *impl_;
    for (u64 w = s.wanted; w < off + n && !s.wanted.compare_exchange_weak(w, off + n);) {}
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
    return s.file && s.file->Read(off, dst, n);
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
