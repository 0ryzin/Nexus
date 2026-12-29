// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS file-system storage layers (see storage.h). Original NEXUS code.
#include "fs/storage.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include "common/paths.h"

namespace nexus::fs {

bool MemoryStorage::Read(u64 off, void* dst, size_t n) const {
    if (off > d_.size() || n > d_.size() - off) return false;
    if (n) std::memcpy(dst, d_.data() + off, n);
    return true;
}

std::shared_ptr<FileStorage> FileStorage::Open(const std::string& path) {
    auto s = std::shared_ptr<FileStorage>(new FileStorage());
#if defined(_WIN32)
    const HANDLE f = CreateFileW(PathOf(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
    if (f == INVALID_HANDLE_VALUE) return nullptr;
    s->f_ = f;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(f, &size)) return nullptr;
    s->size_ = static_cast<u64>(size.QuadPart);
#else
    s->f_ = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    struct stat st{};
    if (s->f_ < 0 || fstat(s->f_, &st) != 0 || S_ISDIR(st.st_mode)) return nullptr;
    s->size_ = static_cast<u64>(st.st_size);
#endif
    if (s->size_ >= ahead_from) s->thread_ = std::thread([p = s.get()] { p->Ahead(); });
    return s;
}

FileStorage::~FileStorage() {
    Forget();
    if (thread_.joinable()) {
        { std::lock_guard<std::mutex> l(a_); stop_ = true; }
        work_.notify_all();
        thread_.join();
    }
#if defined(_WIN32)
    if (f_) CloseHandle(f_);
#else
    if (f_ >= 0) close(f_);
#endif
}

bool FileStorage::Direct(u64 off, void* dst, size_t n, bool early) const {
    if (!n) return true;
    const auto began = std::chrono::steady_clock::now();
    u8* to = static_cast<u8*>(dst);
    const size_t all = n;
#if defined(_WIN32)
    // (each read has its place and its own event: a file whose reads share one position does them one after the other)
    const HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!event) return false;
    while (n) {
        OVERLAPPED o{};
        o.Offset = static_cast<DWORD>(off);
        o.OffsetHigh = static_cast<DWORD>(off >> 32);
        o.hEvent = event;
        DWORD got = 0;
        const DWORD want = static_cast<DWORD>(std::min<size_t>(n, size_t{64} << 20));
        if (!ReadFile(f_, to, want, nullptr, &o) && GetLastError() != ERROR_IO_PENDING) break;
        if (!GetOverlappedResult(f_, &o, &got, TRUE) || !got) break;
        to += got; off += got; n -= got;
    }
    CloseHandle(event);
#else
    while (n) {
        const ssize_t got = pread(f_, to, n, static_cast<off_t>(off));
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) break;
        to += got; off += static_cast<u64>(got); n -= static_cast<size_t>(got);
    }
#endif
    if (early) return !n; // (nobody waited for it)
    const u64 ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - began).count());
    stats.reads += 1;
    stats.bytes += all - n;
    stats.ns += ns;
    for (u64 worst = stats.worst_ns; ns > worst && !stats.worst_ns.compare_exchange_weak(worst, ns);) {}
    return !n;
}

bool FileStorage::Read(u64 off, void* dst, size_t n) const {
    if (off > size_ || n > size_ - off) return false;
    if (remembers_ && n) Seen(off, n);
    if (!thread_.joinable() || !n) return Direct(off, dst, n);
    struct Asked { std::atomic<u32>& n; explicit Asked(std::atomic<u32>& a) : n(a) { ++n; } ~Asked() { --n; } } asked(asked_);
    if (n >= 4 * kPiece) return Direct(off, dst, n);
    // The third read that goes on where the one before it ended makes a run: its pieces are kept, and the next ones are asked for, more
    // of them the longer the run is. Any other read is done as it is, unless its pieces are there. (Every read near an earlier one
    // was taken for a run at first: on a slow disk the game then waited for megabytes that nobody wanted.)
    std::unique_lock<std::mutex> l(a_);
    u32 follows = 0;
    for (Run& r : runs_) if (r.end && off + kPiece / 16 >= r.end && off <= r.end + kPiece / 16) { follows = ++r.reads; r.end = off + n; break; }
    if (!follows) runs_[next_run_++ % kRuns] = {off + n, 0};
    const bool run = follows >= 2;
    const u64 first = off / kPiece, last = (off + n - 1) / kPiece;
    if (!run)
        for (u64 at = first; at <= last; ++at)
            if (std::none_of(pieces_.begin(), pieces_.end(), [&](const PiecePtr& p) { return p->at == at; })) { l.unlock(); return Direct(off, dst, n); }
    bool disk = false;
    std::vector<PiecePtr> mine;
    for (u64 at = first; at <= last; ++at) {
        bool read = false;
        PiecePtr p = Get(at, read);
        mine.push_back(p);
        p->ahead = false; // (used)
        if (!read) continue;
        disk = true;
        l.unlock();
        Fill(*p);
        l.lock();
        p->done = true;
        there_.notify_all();
    }
    if (run) {
        for (u64 at = last + 1; at <= last + std::min<u64>(kAhead, follows / 4) && at * kPiece < size_; ++at) {
            bool read = false;
            PiecePtr p = Get(at, read);
            if (read) { p->ahead = true; wanted_.push_back(std::move(p)); }
        }
        work_.notify_one();
    }
    for (const PiecePtr& p : mine) {
        if (p->done) continue;
        disk = true;
        if (const auto it = std::find(wanted_.begin(), wanted_.end(), p); it != wanted_.end()) { // not begun yet: it is done here
            wanted_.erase(it);
            l.unlock();
            Fill(*p);
            l.lock();
            p->done = true;
            there_.notify_all();
        } else there_.wait(l, [&] { return p->done; });
    }
    hits_ += !disk;
    l.unlock();
    for (const PiecePtr& p : mine) { // (what is in a piece does not change any more)
        if (!p->good) return Direct(off, dst, n);
        const u64 from = std::max(off, p->at * kPiece), to = std::min(off + n, (p->at + 1) * kPiece);
        std::memcpy(static_cast<u8*>(dst) + (from - off), p->d.data() + (from - p->at * kPiece), static_cast<size_t>(to - from));
    }
    return true;
}

FileStorage::PiecePtr FileStorage::Get(u64 at, bool& mine) const {
    for (auto it = pieces_.begin(); it != pieces_.end(); ++it)
        if ((*it)->at == at) { pieces_.splice(pieces_.begin(), pieces_, it); return pieces_.front(); }
    mine = true;
    if (pieces_.size() >= kPieces) { // (who still reads it keeps it)
        const PiecePtr old = std::move(pieces_.back());
        pieces_.pop_back();
        if (old->ahead) {
            if (const auto it = std::find(wanted_.begin(), wanted_.end(), old); it != wanted_.end()) wanted_.erase(it); // nobody came for it
            else ++stats.unused;
        }
    }
    auto p = std::make_shared<Piece>();
    p->at = at;
    pieces_.push_front(p);
    return p;
}

void FileStorage::Fill(Piece& p) const {
    p.d.resize(static_cast<size_t>(std::min(kPiece, size_ - p.at * kPiece)));
    p.good = Direct(p.at * kPiece, p.d.data(), p.d.size());
}

void FileStorage::Ahead() {
    std::unique_lock<std::mutex> l(a_);
    for (;;) {
        work_.wait(l, [&] { return stop_ || !wanted_.empty(); });
        for (int waited = 0; !stop_ && asked_ && waited < 20; ++waited) work_.wait_for(l, std::chrono::milliseconds(1)); // what is asked for goes first
        if (stop_) return;
        if (wanted_.empty()) continue;
        const PiecePtr p = std::move(wanted_.front());
        wanted_.pop_front();
        l.unlock();
        ++stats.ahead;
        Fill(*p);
        l.lock();
        p->done = true;
        there_.notify_all();
    }
}

void FileStorage::Remember(const std::string& folder) {
    if (remembers_ || size_ < ahead_from || folder.empty()) return;
    u64 key = 0xCBF29CE484222325ull ^ size_; // the file is known by its size and its first bytes, wherever it is
    std::vector<u8> first(static_cast<size_t>(std::min<u64>(size_, 64 << 10)));
    if (!Direct(0, first.data(), first.size())) return;
    for (const u8 b : first) key = (key ^ b) * 0x100000001B3ull;
    char name[40];
    std::snprintf(name, sizeof name, "/%016llx.reads", static_cast<unsigned long long>(key));
    list_ = folder + name;
    std::error_code ec;
    std::filesystem::create_directories(PathOf(folder), ec);
    const u64 parts = (size_ + kPart - 1) / kPart;
    if (parts >= ~u32{0}) return;
    seen_.assign(static_cast<size_t>(parts), false);
    std::ifstream f(PathOf(list_), std::ios::binary);
    u32 magic = 0;
    if (f.read(reinterpret_cast<char*>(&magic), 4) && magic == 0x3144524Eu) { // "NRD1"
        std::vector<bool> had(static_cast<size_t>(parts), false);
        for (u32 p; before_.size() < most_early / kPart && f.read(reinterpret_cast<char*>(&p), 4);)
            if (p < parts && !had[p]) { had[p] = true; before_.push_back(p); }
    }
    remembers_ = true;
    early_ = std::thread([this] { Early(); });
}

void FileStorage::Forget() {
    if (!early_.joinable()) return;
    { std::lock_guard<std::mutex> l(s_); early_stop_ = true; }
    s_wake_.notify_all();
    early_.join();
    Write();
}

void FileStorage::Seen(u64 off, size_t n) const {
    std::lock_guard<std::mutex> l(s_);
    for (u64 p = off / kPart; p <= (off + n - 1) / kPart; ++p)
        if (!seen_[p]) { seen_[p] = true; order_.push_back(static_cast<u32>(p)); }
}

void FileStorage::Write() const {
    std::vector<u32> all;
    {
        std::lock_guard<std::mutex> l(s_);
        all = order_;
        for (const u32 p : before_) if (!seen_[p]) all.push_back(p); // (a short run does not lose what a longer one needed)
    }
    if (all.size() > most_early / kPart) all.resize(static_cast<size_t>(most_early / kPart));
    const std::filesystem::path to = PathOf(list_), part = PathOf(list_ + ".new");
    {
        std::ofstream f(part, std::ios::binary | std::ios::trunc);
        const u32 magic = 0x3144524Eu;
        f.write(reinterpret_cast<const char*>(&magic), 4);
        f.write(reinterpret_cast<const char*>(all.data()), static_cast<std::streamsize>(all.size() * 4));
        if (!f.flush()) return;
    }
    std::error_code ec;
    std::filesystem::rename(part, to, ec);
}

void FileStorage::Early() {
    std::vector<u8> sink(static_cast<size_t>(kPiece));
    // in the order in which the game wants them, but a group at a time in the order of the file: a hard disk then hardly moves its head
    constexpr size_t kGroup = 1024;
    for (size_t g = 0; g < before_.size() && !early_stop_; g += kGroup) {
        std::vector<u32> group(before_.begin() + static_cast<std::ptrdiff_t>(g), before_.begin() + static_cast<std::ptrdiff_t>(std::min(g + kGroup, before_.size())));
        std::sort(group.begin(), group.end());
        for (size_t i = 0; i < group.size() && !early_stop_;) {
            size_t n = 1;
            while (i + n < group.size() && n < kPiece / kPart && group[i + n] == group[i] + n) ++n;
            bool wanted = false;
            {
                std::lock_guard<std::mutex> l(s_);
                for (size_t k = 0; k < n; ++k) wanted |= !seen_[group[i + k]];
            }
            for (int waited = 0; wanted && asked_ && waited < 10 && !early_stop_; ++waited) std::this_thread::sleep_for(std::chrono::milliseconds(1)); // the game's own reads go first
            const u64 at = u64{group[i]} * kPart, bytes = std::min<u64>(n * kPart, size_ - at);
            if (wanted && Direct(at, sink.data(), static_cast<size_t>(bytes), true)) stats.early += bytes;
            i += n;
        }
    }
    early_done_ = true;
    for (size_t written = 0; !early_stop_;) { // (a session that ends badly has its list too)
        std::unique_lock<std::mutex> l(s_);
        s_wake_.wait_for(l, std::chrono::seconds(30), [&] { return early_stop_.load(); });
        const size_t now = order_.size();
        l.unlock();
        if (!early_stop_ && now != written) { Write(); written = now; }
    }
}

StoragePtr Sub(StoragePtr base, u64 off, u64 size) {
    if (!base || off > base->Size() || size > base->Size() - off) return nullptr;
    return std::make_shared<SubStorage>(std::move(base), off, size);
}

bool AesCtrStorage::Read(u64 off, void* dst, size_t n) const {
    if (!base_->Read(off, dst, n)) return false;
    if (!n) return true;
    std::array<u8, 16> iv{};
    std::memcpy(iv.data(), upper_.data(), 8);
    const u64 block = (base_offset_ + off) / 16;
    for (int i = 0; i < 8; ++i) iv[15 - i] = static_cast<u8>(block >> (8 * i));
    AesCtrXor(aes_, iv, static_cast<u8*>(dst), n, static_cast<size_t>((base_offset_ + off) % 16));
    return true;
}

} // namespace nexus::fs
