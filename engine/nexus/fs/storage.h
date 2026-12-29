// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS file-system storage layers: random-access byte sources (a host file, memory, a window of
// another storage, an AES-CTR-decrypting view) that the content formats (NCA, PFS0, HFS0, RomFS)
// are read through. Original NEXUS code. Only large files are read ahead, by a thread of their own.
#pragma once
#include <array>
#include <atomic>
#include <condition_variable>
#include <list>
#include <thread>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "common/aes.h"
#include "common/types.h"

namespace nexus::fs {

class Storage {
public:
    virtual ~Storage() = default;
    virtual u64 Size() const = 0;
    // Reads n bytes at off; false if the range is outside the storage or the read failed.
    virtual bool Read(u64 off, void* dst, size_t n) const = 0;
    // Whether a read here takes no longer than the disk: nothing has to be unpacked first.
    virtual bool Ready(u64 off, size_t n) const { (void)off; (void)n; return true; }
    bool ReadAll(std::vector<u8>& out) const { out.resize(static_cast<size_t>(Size())); return out.empty() || Read(0, out.data(), out.size()); }
};
using StoragePtr = std::shared_ptr<const Storage>;

class MemoryStorage final : public Storage {
public:
    explicit MemoryStorage(std::vector<u8> d) : d_(std::move(d)) {}
    u64 Size() const override { return d_.size(); }
    bool Read(u64 off, void* dst, size_t n) const override;
private:
    std::vector<u8> d_;
};

// What all files together asked of the disk, for the report. ahead, unused: pieces read before they were asked for; never used.
struct FileStats { std::atomic<u64> reads{0}, bytes{0}, ns{0}, worst_ns{0}, ahead{0}, unused{0}, early{0}; }; // early: bytes that an earlier run needed, read at the start

class FileStorage final : public Storage {
public:
    static std::shared_ptr<FileStorage> Open(const std::string& path); // null if it cannot be opened
    ~FileStorage() override;
    u64 Size() const override { return size_; }
    bool Read(u64 off, void* dst, size_t n) const override;
    static inline u64 ahead_from = u64{64} << 20; // files of this size on: where a game reads piece after piece, the next ones are read already
    u64 ahead() const { std::lock_guard<std::mutex> l(a_); return hits_; } // reads that needed no disk
    static inline FileStats stats;
    // Which parts of the file are read, in the order in which they are first needed, is kept in a file in `folder` (places only: no
    // contents, no names), and what the runs before this one needed is read now, so that the system has it when the game asks. On a
    // slow disk a game otherwise waits for the same thousands of small reads at each start.
    void Remember(const std::string& folder);
    void Forget(); // ends that (the list is written)
    static inline u64 most_early = u64{2} << 30; // bytes
    bool early_done() const { return early_done_; }
private:
    static constexpr u64 kPart = u64{256} << 10; // what is remembered of
    void Early();
    void Seen(u64 off, size_t n) const;
    void Write() const;
    bool remembers_ = false;
    std::string list_;
    std::thread early_;
    std::atomic<bool> early_done_{false}, early_stop_{false};
    mutable std::mutex s_;
    mutable std::condition_variable s_wake_;
    mutable std::vector<bool> seen_;   // by part: this run has read it
    mutable std::vector<u32> order_;   // this run's parts
    std::vector<u32> before_;          // those of the runs before
    static constexpr u64 kPiece = u64{1} << 20;
    static constexpr size_t kPieces = 48, kRuns = 16;
    static constexpr u64 kAhead = 6;
    struct Piece { u64 at = 0; bool done = false, good = false, ahead = false; std::vector<u8> d; };
    struct Run { u64 end = 0; u32 reads = 0; }; // reads that follow each other: where the last one ended, how many there were
    using PiecePtr = std::shared_ptr<Piece>;
    bool Direct(u64 off, void* dst, size_t n, bool early = false) const; // from the disk; several at a time
    PiecePtr Get(u64 at, bool& mine) const; // under a_; mine: the caller reads it
    void Fill(Piece& p) const;
    void Ahead();
#if defined(_WIN32)
    void* f_ = nullptr; // HANDLE, opened for reads at several places at once
#else
    int f_ = -1;
#endif
    u64 size_ = 0;
    mutable std::atomic<u32> asked_{0}; // reads of the game that are under way: the thread lets them go first
    mutable std::mutex a_;       // what follows
    mutable std::condition_variable work_, there_;
    mutable std::list<PiecePtr> pieces_; // the last used first
    mutable std::list<PiecePtr> wanted_;
    mutable std::array<Run, kRuns> runs_{};
    mutable u32 next_run_ = 0;
    mutable u64 hits_ = 0;
    bool stop_ = false;
    std::thread thread_;
};

class SubStorage final : public Storage {
public:
    SubStorage(StoragePtr base, u64 off, u64 size) : base_(std::move(base)), off_(off), size_(size) {}
    u64 Size() const override { return size_; }
    bool Read(u64 off, void* dst, size_t n) const override {
        return off <= size_ && n <= size_ - off && base_->Read(off_ + off, dst, n);
    }
    bool Ready(u64 off, size_t n) const override { return base_->Ready(off_ + off, n); }
private:
    StoragePtr base_;
    u64 off_, size_;
};
// A window [off, off + size) of base, or null if it does not fit.
StoragePtr Sub(StoragePtr base, u64 off, u64 size);

// AES-128-CTR view of an encrypted NCA section: the counter for the byte at section offset o is
// upper_iv (8 bytes) || big-endian((base_offset + o) / 16), base_offset being the section's offset
// in the NCA.
class AesCtrStorage final : public Storage {
public:
    AesCtrStorage(StoragePtr base, const AesKey& key, const std::array<u8, 8>& upper_iv, u64 base_offset)
        : base_(std::move(base)), aes_(key), upper_(upper_iv), base_offset_(base_offset) {}
    u64 Size() const override { return base_->Size(); }
    bool Read(u64 off, void* dst, size_t n) const override;
    bool Ready(u64 off, size_t n) const override { return base_->Ready(off, n); }
private:
    StoragePtr base_;
    Aes128 aes_;
    std::array<u8, 8> upper_;
    u64 base_offset_;
};

} // namespace nexus::fs
