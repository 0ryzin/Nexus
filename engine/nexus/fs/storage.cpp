// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS file-system storage layers (see storage.h). Original NEXUS code.
#include "fs/storage.h"

#include <algorithm>
#include <cstring>
#include "common/paths.h"

namespace nexus::fs {

bool MemoryStorage::Read(u64 off, void* dst, size_t n) const {
    if (off > d_.size() || n > d_.size() - off) return false;
    if (n) std::memcpy(dst, d_.data() + off, n);
    return true;
}

std::shared_ptr<FileStorage> FileStorage::Open(const std::string& path) {
#if defined(_WIN32)
    std::FILE* f = _wfopen(PathOf(path).c_str(), L"rb");
#else
    std::FILE* f = std::fopen(path.c_str(), "rb");
#endif
    if (!f) return nullptr;
    auto s = std::shared_ptr<FileStorage>(new FileStorage());
    s->f_ = f;
#if defined(_WIN32)
    _fseeki64(f, 0, SEEK_END);
    s->size_ = static_cast<u64>(_ftelli64(f));
#else
    fseeko(f, 0, SEEK_END);
    s->size_ = static_cast<u64>(ftello(f));
#endif
    if (s->size_ >= ahead_from) {
#if defined(_WIN32)
        s->g_ = _wfopen(PathOf(path).c_str(), L"rb");
#else
        s->g_ = std::fopen(path.c_str(), "rb");
#endif
        if (s->g_) s->thread_ = std::thread([p = s.get()] { p->Ahead(); });
    }
    return s;
}

FileStorage::~FileStorage() {
    if (thread_.joinable()) {
        { std::lock_guard<std::mutex> l(a_); stop_ = true; }
        work_.notify_all();
        thread_.join();
    }
    if (g_) std::fclose(g_);
    if (f_) std::fclose(f_);
}

bool FileStorage::Direct(std::FILE* f, std::mutex& m, u64 off, void* dst, size_t n) const {
    std::lock_guard<std::mutex> l(m);
#if defined(_WIN32)
    if (_fseeki64(f, static_cast<long long>(off), SEEK_SET) != 0) return false;
#else
    if (fseeko(f, static_cast<off_t>(off), SEEK_SET) != 0) return false;
#endif
    return std::fread(dst, 1, n, f) == n;
}

bool FileStorage::Read(u64 off, void* dst, size_t n) const {
    if (off > size_ || n > size_ - off) return false;
    if (!g_ || !n || n >= 4 * kPiece) return Direct(f_, m_, off, dst, n);
    // A read that goes on near where one of the last ones ended belongs to a run: its pieces are kept, and the next ones asked for.
    // Any other is done as it is, unless its pieces are there.
    std::unique_lock<std::mutex> l(a_);
    bool run = false;
    for (u64& end : runs_) if (end && off + kPiece / 4 >= end && off <= end + kPiece / 2) { run = true; end = off + n; break; }
    if (!run) runs_[next_run_++ % kRuns] = off + n;
    const u64 first = off / kPiece, last = (off + n - 1) / kPiece;
    if (!run)
        for (u64 at = first; at <= last; ++at)
            if (std::none_of(pieces_.begin(), pieces_.end(), [&](const PiecePtr& p) { return p->at == at; })) { l.unlock(); return Direct(f_, m_, off, dst, n); }
    bool disk = false;
    std::vector<PiecePtr> mine;
    for (u64 at = first; at <= last; ++at) {
        bool read = false;
        PiecePtr p = Get(at, read);
        mine.push_back(p);
        if (!read) continue;
        disk = true;
        l.unlock();
        Fill(*p, f_, m_);
        l.lock();
        p->done = true;
        there_.notify_all();
    }
    if (run) {
        for (u64 at = last + 1; at <= last + kAhead && at * kPiece < size_; ++at) {
            bool read = false;
            PiecePtr p = Get(at, read);
            if (read) wanted_.push_back(std::move(p));
        }
        work_.notify_one();
    }
    for (const PiecePtr& p : mine) {
        if (p->done) continue;
        disk = true;
        if (const auto it = std::find(wanted_.begin(), wanted_.end(), p); it != wanted_.end()) { // not begun yet: it is done here
            wanted_.erase(it);
            l.unlock();
            Fill(*p, f_, m_);
            l.lock();
            p->done = true;
            there_.notify_all();
        } else there_.wait(l, [&] { return p->done; });
    }
    hits_ += !disk;
    l.unlock();
    for (const PiecePtr& p : mine) { // (what is in a piece does not change any more)
        if (!p->good) return Direct(f_, m_, off, dst, n);
        const u64 from = std::max(off, p->at * kPiece), to = std::min(off + n, (p->at + 1) * kPiece);
        std::memcpy(static_cast<u8*>(dst) + (from - off), p->d.data() + (from - p->at * kPiece), static_cast<size_t>(to - from));
    }
    return true;
}

FileStorage::PiecePtr FileStorage::Get(u64 at, bool& mine) const {
    for (auto it = pieces_.begin(); it != pieces_.end(); ++it)
        if ((*it)->at == at) { pieces_.splice(pieces_.begin(), pieces_, it); return pieces_.front(); }
    mine = true;
    if (pieces_.size() >= kPieces) pieces_.pop_back(); // (who still reads it keeps it)
    auto p = std::make_shared<Piece>();
    p->at = at;
    pieces_.push_front(p);
    return p;
}

void FileStorage::Fill(Piece& p, std::FILE* f, std::mutex& m) const {
    p.d.resize(static_cast<size_t>(std::min(kPiece, size_ - p.at * kPiece)));
    p.good = Direct(f, m, p.at * kPiece, p.d.data(), p.d.size());
}

void FileStorage::Ahead() {
    std::unique_lock<std::mutex> l(a_);
    for (;;) {
        work_.wait(l, [&] { return stop_ || !wanted_.empty(); });
        if (stop_) return;
        const PiecePtr p = std::move(wanted_.front());
        wanted_.pop_front();
        l.unlock();
        Fill(*p, g_, n_);
        l.lock();
        p->done = true;
        there_.notify_all();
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
