// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS "fsp-srv": the file-system service, written from switchbrew's "Filesystem services" page
// and cross-checked with libnx's fs.c (argument layouts). Original NEXUS code.
//
// fsp-srv commands: 1 SetCurrentProcess, 18 OpenSdCardFileSystem, 22 CreateSaveDataFileSystem,
// 25 DeleteSaveDataFileSystemBySaveDataSpaceId, 51 OpenSaveDataFileSystem, 53 the same read-only, 60/61/67/68 the
// program's own saves, 205 OpenDataStorageByProgramIndex, 400 OpenDeviceOperator, 1008, 1011, 200 OpenDataStorageByCurrentProcess, 1003 DisableAutoSaveDataCreation,
// 1004 SetGlobalAccessLogMode, 1005 GetGlobalAccessLogMode, 1006 OutputAccessLogToSdCard.
// IFileSystem: 0-16 (CreateFile ... GetFileSystemAttribute). IFile: 0 Read, 1 Write, 2 Flush,
// 3 SetSize, 4 GetSize, 5 OperateRange. IDirectory: 0 Read, 1 GetEntryCount. IStorage: 0-5.
// Anything else is a reported NEXUS gap.
//
// Save data lives under the configured save root (never the production engine's saves), as
// <space>/<application id>/<type>_<user id>_<system save id>_<index>/ with a "committed" tree and,
// while open, a "working" copy. Writes go to the working copy; IFileSystem::Commit replaces the
// committed tree with it (keeping the previous tree until the swap is done, and restoring it on the
// next open if the swap was interrupted); closing without Commit discards the changes, as on the
// console.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <set>
#include <system_error>

#include "common/paths.h"
#include "horizon/host_fs.h"
#include "horizon/services.h"
#include "kernel/process.h"

namespace nexus::horizon {

std::string SaveDataPath(const HostConfig& cfg, u8 space, u64 app, const u64 uid[2], u64 system_id, u8 type, u16 index);

namespace {
namespace stdfs = std::filesystem;
using kernel::CmifContext;
using kernel::HandlerStatus;
using kernel::Result;
namespace R = fsresult;
constexpr HandlerStatus kOk = HandlerStatus::Replied;

std::string Hex64(u64 v) { char b[20]; std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v)); return b; }

// Reads and normalises the path in X buffer `index`. On failure sets c.result and returns false.
bool PathArg(CmifContext& c, unsigned index, std::string& out) {
    std::string raw;
    if (!c.ReadInString(index, raw)) { c.result = R::InvalidPathFormat; return false; }
    if (Result r = NormalizePath(raw, out); !r.ok()) { c.result = r; return false; }
    return true;
}

// Called when the last reference to a save file system goes away: discards an uncommitted
// working copy.
struct SaveMount {
    stdfs::path dir; // .../<save>/
    ~SaveMount() {
        std::error_code ec;
        stdfs::remove_all(dir / "working", ec);
    }
};

// OperateRange(u32 operation, u32 pad, s64 offset, s64 size) -> QueryRangeInfo (0x40 bytes): drop cached data (2), or
// how the range is stored (3): nothing special, all zeros.
HandlerStatus Operate(CmifContext& c) {
    u32 op = 0;
    c.In(0, op);
    if (op != 2 && op != 3 && op != 1) return c.Gap("OperateRange: operation " + std::to_string(op));
    c.out.insert(c.out.end(), 0x40, u8{0});
    return kOk;
}

// Without a buffer of the C library: what a program writes is in the file at once, for Commit and for whoever reads it.
struct HostFile {
    explicit HostFile(std::FILE* f) : file(f) { std::setvbuf(f, nullptr, _IONBF, 0); }
    // All of a small file, closed again: a save's tree can be replaced by a commit while a program reads it.
    explicit HostFile(std::vector<u8> all) : file(nullptr), bytes(std::move(all)) {}
    ~HostFile() { if (file) std::fclose(file); }
    HostFile(const HostFile&) = delete;
    HostFile& operator=(const HostFile&) = delete;
    bool Read(u64 at, void* to, size_t n) {
        if (!file) { if (at > bytes.size() || n > bytes.size() - at) return false; if (n) std::memcpy(to, bytes.data() + at, n); return true; }
        std::lock_guard<std::mutex> l(m); return Seek(at) && std::fread(to, 1, n, file) == n;
    }
    bool Write(u64 at, const void* from, size_t n) { if (!file) return false; std::lock_guard<std::mutex> l(m); return Seek(at) && std::fwrite(from, 1, n, file) == n; }
    bool Seek(u64 at) {
#if defined(_WIN32)
        return !_fseeki64(file, static_cast<i64>(at), SEEK_SET);
#else
        return !fseeko(file, static_cast<off_t>(at), SEEK_SET);
#endif
    }
    std::FILE* file;
    std::vector<u8> bytes;
    std::mutex m;
};

class IFile final : public kernel::ServiceObject {
public:
    IFile(std::shared_ptr<HostFileSystem> fs, std::shared_ptr<void> keep, std::string path, u32 mode, std::shared_ptr<HostFile> f)
        : fs_(std::move(fs)), keep_(std::move(keep)), path_(std::move(path)), mode_(mode), f_(std::move(f)) { Measure(); }
    ~IFile() override {
        f_.reset();
        fs_->Release(path_, mode_ & 2);
    }
    const char* Name() const override { return "fsp-srv:IFile"; }
    HandlerStatus Dispatch(CmifContext& c) override {
        switch (c.command) {
        case 0: { // Read(u32 option, u32 pad, i64 offset, u64 size) + B buffer -> u64 bytes read
            i64 off = 0;
            u64 size = 0;
            if (!c.In(8, off) || !c.In(16, size)) return c.Gap("IFile::Read: short input");
            if (!(mode_ & 1)) { c.result = R::ReadNotPermitted; return kOk; }
            if (off < 0) { c.result = R::InvalidOffset; return kOk; }
            if (static_cast<u64>(off) > size_ || size > size_ - static_cast<u64>(off)) Measure(); // (the SD card may be open twice)
            const u64 fsize = size_;
            if (static_cast<u64>(off) > fsize) { c.result = R::OutOfRange; return kOk; }
            if (c.request.b.empty()) return c.Gap("IFile::Read without an output buffer");
            const u64 n = std::min<u64>({size, fsize - static_cast<u64>(off), c.request.b[0].size});
            if (c.kernel.core_threads() && n > 0x10000) {
                c.slow = {[f = f_, off](u64 at, void* to, size_t k) { return f->Read(static_cast<u64>(off) + at, to, k); }, c.request.b[0].address, n, "host read failed on " + path_};
                c.Out<u64>(n);
                return kOk;
            }
            std::vector<u8> buf(static_cast<size_t>(n));
            bool read = true; // (without the kernel's lock, which every core needs: the disk can take its time)
            if (n) c.kernel.Outside(c.client_thread, [&, f = f_] { read = f->Read(static_cast<u64>(off), buf.data(), buf.size()); });
            if (!read) return c.Gap("host read failed on " + path_);
            size_t written = 0;
            if (n && !c.WriteOutBuffer(0, buf.data(), buf.size(), &written)) return c.Gap("IFile::Read: output buffer not writable");
            c.Out<u64>(n);
            return kOk;
        }
        case 1: { // Write(u32 option, u32 pad, i64 offset, u64 size) + A buffer
            u32 option = 0;
            i64 off = 0;
            u64 size = 0;
            if (!c.In(0, option) || !c.In(8, off) || !c.In(16, size)) return c.Gap("IFile::Write: short input");
            if (!(mode_ & 2)) { c.result = R::WriteNotPermitted; return kOk; }
            if (off < 0) { c.result = R::InvalidOffset; return kOk; }
            if (static_cast<u64>(off) + size > size_ && !(mode_ & 4)) { c.result = R::FileExtensionWithoutOpenModeAllowAppend; return kOk; }
            std::vector<u8> data;
            if (!c.ReadInBuffer(0, data, true) || data.size() < size) return c.Gap("IFile::Write: input buffer");
            if (size && !f_->Write(static_cast<u64>(off), data.data(), static_cast<size_t>(size))) { Measure(); c.result = R::NotEnoughFreeSpaceSdCard; return kOk; }
            if (size) size_ = std::max(size_, static_cast<u64>(off) + size);
            return kOk;
        }
        case 2: return kOk; // Flush: nothing is held back
        case 3: { // SetSize(i64)
            i64 sz = 0;
            if (!c.In(0, sz)) return c.Gap("IFile::SetSize: short input");
            if (!(mode_ & 2)) { c.result = R::WriteNotPermitted; return kOk; }
            if (sz < 0) { c.result = R::InvalidSize; return kOk; }
            std::error_code ec;
            stdfs::resize_file(fs_->Host(path_), static_cast<u64>(sz), ec);
            if (ec) c.result = R::NotEnoughFreeSpaceSdCard;
            Measure();
            return kOk;
        }
        case 4: Measure(); c.Out<i64>(static_cast<i64>(size_)); return kOk; // GetSize
        case 5: return Operate(c);
        default: return HandlerStatus::NotImplemented;
        }
    }

private:
    void Measure() {
        std::error_code ec;
        const auto s = stdfs::file_size(fs_->Host(path_), ec);
        size_ = ec ? 0 : static_cast<u64>(s);
    }
    std::shared_ptr<HostFileSystem> fs_;
    std::shared_ptr<void> keep_;
    std::string path_;
    u32 mode_;
    std::shared_ptr<HostFile> f_; // (also of a read that is under way)
    u64 size_ = 0;
};

// A file that is not in the host folder: only read.
class IStorageFile final : public kernel::ServiceObject {
public:
    explicit IStorageFile(fs::StoragePtr s) : s_(std::move(s)) {}
    const char* Name() const override { return "fsp-srv:IFile"; }
    HandlerStatus Dispatch(CmifContext& c) override {
        switch (c.command) {
        case 0: { // Read, as IFile
            i64 off = 0;
            u64 size = 0;
            if (!c.In(8, off) || !c.In(16, size)) return c.Gap("IFile::Read: short input");
            if (off < 0) { c.result = R::InvalidOffset; return kOk; }
            if (static_cast<u64>(off) > s_->Size()) { c.result = R::OutOfRange; return kOk; }
            if (c.request.b.empty()) return c.Gap("IFile::Read without an output buffer");
            std::vector<u8> buf(static_cast<size_t>(std::min<u64>({size, s_->Size() - static_cast<u64>(off), c.request.b[0].size})));
            bool read = true;
            if (!buf.empty()) c.kernel.Outside(c.client_thread, [&, s = s_] { read = s->Read(static_cast<u64>(off), buf.data(), buf.size()); });
            if (!read) return c.Gap("IFile::Read: the program's file is unreadable");
            if (!buf.empty() && !c.WriteOutBuffer(0, buf.data(), buf.size(), nullptr)) return c.Gap("IFile::Read: output buffer not writable");
            c.Out<u64>(buf.size());
            return kOk;
        }
        case 1: case 3: c.result = R::WriteNotPermitted; return kOk;
        case 2: return kOk;
        case 4: c.Out<i64>(static_cast<i64>(s_->Size())); return kOk;
        case 5: return Operate(c);
        default: return HandlerStatus::NotImplemented;
        }
    }

private:
    fs::StoragePtr s_;
};

class IDirectory final : public kernel::ServiceObject {
public:
    IDirectory(std::vector<HostFileSystem::Entry> e, std::shared_ptr<void> keep) : entries_(std::move(e)), keep_(std::move(keep)) {}
    const char* Name() const override { return "fsp-srv:IDirectory"; }
    HandlerStatus Dispatch(CmifContext& c) override {
        switch (c.command) {
        case 0: { // Read + B buffer of 0x310-byte entries -> i64 count
            if (c.request.b.empty()) return c.Gap("IDirectory::Read without an output buffer");
            const size_t cap = static_cast<size_t>(c.request.b[0].size / 0x310);
            std::vector<u8> out;
            i64 n = 0;
            while (next_ < entries_.size() && static_cast<size_t>(n) < cap) {
                const auto& e = entries_[next_++];
                u8 rec[0x310] = {};
                std::memcpy(rec, e.name.data(), std::min<size_t>(e.name.size(), 0x300));
                rec[0x304] = e.dir ? 0 : 1;
                const i64 size = static_cast<i64>(e.size);
                std::memcpy(rec + 0x308, &size, 8);
                out.insert(out.end(), rec, rec + sizeof rec);
                ++n;
            }
            size_t written = 0;
            if (!out.empty() && !c.WriteOutBuffer(0, out.data(), out.size(), &written)) return c.Gap("IDirectory::Read: output buffer not writable");
            c.Out<i64>(n);
            return kOk;
        }
        case 1: c.Out<i64>(static_cast<i64>(entries_.size() - next_)); return kOk; // GetEntryCount (entries not yet read)
        default: return HandlerStatus::NotImplemented;
        }
    }

private:
    std::vector<HostFileSystem::Entry> entries_;
    size_t next_ = 0;
    std::shared_ptr<void> keep_;
};

class IFileSystem final : public kernel::ServiceObject {
public:
    // `save`: a save data mount (Commit applies the working copy); null for the SD card.
    // `program`: the configuration that names the running homebrew program, which the SD card holds (program_path).
    IFileSystem(std::shared_ptr<HostFileSystem> fs, std::shared_ptr<SaveMount> save, std::string name, std::shared_ptr<HostConfig> program = nullptr)
        : fs_(std::move(fs)), save_(std::move(save)), name_(std::move(name)), program_(std::move(program)) {}
    const char* Name() const override { return name_.c_str(); }
    HandlerStatus Dispatch(CmifContext& c) override {
        std::string p, q;
        switch (c.command) {
        case 0: { // CreateFile(u32 option, u64 size) + path
            u64 size = 0;
            if (!c.In(8, size)) return c.Gap("CreateFile: short input");
            if (PathArg(c, 0, p)) c.result = fs_->CreateFile(p, size);
            return kOk;
        }
        case 1: if (PathArg(c, 0, p)) c.result = fs_->DeleteFile(p); return kOk;
        case 2: if (PathArg(c, 0, p)) c.result = fs_->CreateDirectory(p); return kOk;
        case 3: if (PathArg(c, 0, p)) c.result = fs_->DeleteDirectory(p, false); return kOk;
        case 4: if (PathArg(c, 0, p)) c.result = fs_->DeleteDirectory(p, true); return kOk;
        case 5: case 6: if (PathArg(c, 0, p) && PathArg(c, 1, q)) c.result = fs_->Rename(p, q, c.command == 6); return kOk;
        case 7: { // GetEntryType -> u32
            u32 t = 0;
            if (!PathArg(c, 0, p)) return kOk;
            c.result = fs_->GetEntryType(p, t);
            if (!c.result.ok() && IsProgram(p)) { c.result = kernel::result::Success; t = 1; }
            if (c.result.ok()) c.Out<u32>(t);
            return kOk;
        }
        case 8: { // OpenFile(u32 mode) + path -> IFile
            u32 mode = 0;
            if (!c.In(0, mode)) return c.Gap("OpenFile: short input");
            if (!PathArg(c, 0, p)) return kOk;
            if (!(mode & 3) || (mode & ~7u)) { c.result = R::InvalidOpenMode; return kOk; }
            u32 type = 0;
            const bool there = fs_->GetEntryType(p, type).ok();
            if (save_ && told_.insert(p).second) { // for the report: which files of its save the game looked for
                std::error_code ec;
                const auto size = there && type == 1 ? stdfs::file_size(fs_->Host(p), ec) : 0;
                c.kernel.Trace("save: the game opens " + p + (there ? " (" + std::to_string(size) + " bytes)" : ": not there"));
            }
            if (!there && IsProgram(p) && !(mode & 6)) { c.out_objects.push_back(std::make_shared<IStorageFile>(program_->program_file)); return kOk; }
            if (!there || type != 1) { c.result = R::PathNotFound; return kOk; }
            constexpr u64 kInMemory = u64{16} << 20;
            if (std::error_code ec; fs_->Lent() && stdfs::file_size(fs_->Host(p), ec) > kInMemory) if (Result r = fs_->Own(); !r.ok()) { c.result = r; return kOk; }
            if (Result r = fs_->Acquire(p, mode & 2); !r.ok()) { c.result = r; return kOk; }
#if defined(_WIN32)
            std::FILE* f = _wfopen(fs_->Host(p).c_str(), (mode & 2) ? L"r+b" : L"rb");
#else
            std::FILE* f = std::fopen(fs_->Host(p).c_str(), (mode & 2) ? "r+b" : "rb");
#endif
            if (!f) { fs_->Release(p, mode & 2); c.result = R::PathNotFound; return kOk; }
            auto file = std::make_shared<HostFile>(f);
            if (fs_->Lent()) {
                std::error_code ec;
                std::vector<u8> all(static_cast<size_t>(stdfs::file_size(fs_->Host(p), ec)));
                if (ec || !file->Read(0, all.data(), all.size())) { fs_->Release(p, mode & 2); c.result = R::PathNotFound; return kOk; }
                file = std::make_shared<HostFile>(std::move(all));
            }
            c.out_objects.push_back(std::make_shared<IFile>(fs_, save_, p, mode, file));
            return kOk;
        }
        case 9: { // OpenDirectory(u32 mode) + path -> IDirectory
            u32 mode = 0;
            if (!c.In(0, mode)) return c.Gap("OpenDirectory: short input");
            if (!PathArg(c, 0, p)) return kOk;
            if (!(mode & 3)) { c.result = R::InvalidOpenMode; return kOk; }
            std::vector<HostFileSystem::Entry> all, keep;
            c.result = fs_->List(p, all);
            if (!c.result.ok()) return kOk;
            for (auto& e : all)
                if ((e.dir && (mode & 1)) || (!e.dir && (mode & 2))) keep.push_back(std::move(e));
            c.out_objects.push_back(std::make_shared<IDirectory>(std::move(keep), save_));
            return kOk;
        }
        case 10: // Commit
            c.result = Commit();
            return kOk;
        case 11: case 12: { // GetFreeSpaceSize / GetTotalSpaceSize + path -> i64
            if (!PathArg(c, 0, p)) return kOk;
            u64 v = 0;
            c.result = c.command == 11 ? fs_->FreeSpace(v) : fs_->TotalSpace(v);
            c.Out<i64>(static_cast<i64>(v));
            return kOk;
        }
        case 13: if (PathArg(c, 0, p)) c.result = fs_->CleanDirectory(p); return kOk;
        case 14: { // GetFileTimeStampRaw + path -> {created, modified, accessed, is_valid}
            if (!PathArg(c, 0, p)) return kOk;
            u64 t = 0;
            c.result = fs_->GetTimeStamp(p, t);
            if (!c.result.ok() && IsProgram(p)) c.result = kernel::result::Success;
            if (!c.result.ok()) return kOk;
            u8 out[0x20] = {};
            for (int i = 0; i < 3; ++i) std::memcpy(out + 8 * i, &t, 8); // the host keeps one time; NEXUS reports it for all three
            out[0x18] = 1;
            c.out.insert(c.out.end(), out, out + sizeof out);
            return kOk;
        }
        case 15: { // QueryEntry(u32 query) + path + A + B: 0 the archive bit for concatenated files (a hint for large files)
            u32 query = 0;
            c.In(0, query);
            if (query != 0) return c.Gap("QueryEntry: query " + std::to_string(query));
            return kOk;
        }
        case 16: { // GetFileSystemAttribute -> 0xC0 bytes: no limits declared
            c.out.insert(c.out.end(), 0xC0, u8{0});
            return kOk;
        }
        default: return HandlerStatus::NotImplemented;
        }
    }

    Result Commit() { return save_ ? fs_->Commit(save_->dir) : kernel::result::Success; }

private:
    bool IsProgram(const std::string& p) const { return program_ && program_->program_file && p == program_->program_path; }
    std::shared_ptr<HostFileSystem> fs_;
    std::shared_ptr<SaveMount> save_;
    std::set<std::string> told_;
    std::string name_;
    std::shared_ptr<HostConfig> program_;
};

class IStorage final : public kernel::ServiceObject {
public:
    explicit IStorage(fs::StoragePtr s, std::shared_ptr<HostConfig> notes = nullptr) : s_(std::move(s)), notes_(std::move(notes)) {} // `notes`: of the program's own RomFS
    const char* Name() const override { return "fsp-srv:IStorage"; }
    HandlerStatus Dispatch(CmifContext& c) override {
        switch (c.command) {
        case 0: { // Read(i64 offset, u64 size) + B buffer
            i64 off = 0;
            u64 size = 0;
            if (!c.In(0, off) || !c.In(8, size)) return c.Gap("IStorage::Read: short input");
            if (off < 0) { c.result = R::InvalidOffset; return kOk; }
            if (static_cast<u64>(off) > s_->Size() || size > s_->Size() - static_cast<u64>(off)) { c.result = R::OutOfRange; return kOk; }
            if (c.request.b.empty() || c.request.b[0].size < size) return c.Gap("IStorage::Read: output buffer smaller than the read");
            if (notes_) { notes_->recent_reads.emplace_back(off, size); if (notes_->recent_reads.size() > 100) notes_->recent_reads.pop_front(); }
            if (c.kernel.core_threads() && (size > 0x10000 || (size && !s_->Ready(static_cast<u64>(off), static_cast<size_t>(size))))) {
                c.slow = {[s = s_, off](u64 at, void* to, size_t n) { return s->Read(static_cast<u64>(off) + at, to, n); }, c.request.b[0].address, size, "IStorage::Read: content unreadable (decryption or I/O)"};
                return kOk;
            }
            std::vector<u8> buf(static_cast<size_t>(size));
            bool read = true; // (without the kernel's lock: a storage that says it is ready can still wait for the disk. Ocarina of Time's small reads held every core up for 7.6 s in two minutes.)
            if (size) c.kernel.Outside(c.client_thread, [&, s = s_] { read = s->Read(static_cast<u64>(off), buf.data(), buf.size()); });
            if (!read) return c.Gap("IStorage::Read: content unreadable (decryption or I/O)");
            size_t written = 0;
            if (size && !c.WriteOutBuffer(0, buf.data(), buf.size(), &written)) return c.Gap("IStorage::Read: output buffer not writable");
            return kOk;
        }
        case 1: c.result = R::WriteNotPermitted; return kOk;      // Write: these storages are read-only
        case 2: return kOk;                                       // Flush
        case 3: c.result = R::WriteNotPermitted; return kOk;      // SetSize
        case 4: c.Out<i64>(static_cast<i64>(s_->Size())); return kOk; // GetSize
        case 5: return Operate(c);
        default: return HandlerStatus::NotImplemented;
        }
    }

private:
    fs::StoragePtr s_;
    std::shared_ptr<HostConfig> notes_;
};

// The saves in the save folder that a program may see: its own.
struct SaveEntry { u8 space; stdfs::path dir; u64 id, app, uid[2], system; u8 type; u16 index; };
std::vector<SaveEntry> ListSaves(const HostConfig& cfg, u64 app, int only_space) {
    std::vector<SaveEntry> out;
    std::error_code ec;
    for (u32 space = 0; space <= 4; ++space) {
        if (only_space >= 0 && static_cast<u32>(only_space) != space) continue;
        const stdfs::path base = PathOf(cfg.save_root) / std::to_string(space) / Hex64(app);
        if (cfg.save_root.empty() || !stdfs::is_directory(base, ec)) continue;
        for (stdfs::directory_iterator it(base, ec), end; !ec && it != end; it.increment(ec)) {
            if (!stdfs::is_directory(it->path() / "committed", ec)) continue;
            unsigned type = 0, index = 0;
            unsigned long long hi = 0, lo = 0, sys = 0;
            const std::string name = Utf8Of(it->path().filename());
            if (std::sscanf(name.c_str(), "%u_%16llx%16llx_%16llx_%u", &type, &hi, &lo, &sys, &index) != 5) continue;
            SaveEntry e{static_cast<u8>(space), it->path(), 0xCBF29CE484222325ull, app, {lo, hi}, sys, static_cast<u8>(type), static_cast<u16>(index)};
            for (char ch : std::to_string(space) + "/" + Hex64(app) + "/" + name) e.id = (e.id ^ static_cast<u8>(ch)) * 0x100000001B3ull; // always the same for a save
            out.push_back(std::move(e));
        }
    }
    std::sort(out.begin(), out.end(), [](const SaveEntry& a, const SaveEntry& b) { return a.id < b.id; });
    return out;
}
void AppendInfo(std::vector<u8>& out, const SaveEntry& e, const HostConfig& cfg) { // SaveDataInfo, 0x60 bytes
    u8 d[0x60] = {};
    i64 size = 0;
    if (const size_t at = e.type == 3 ? 0x3090 : e.type == 5 ? 0x3170 : 0x3080; at + 8 <= cfg.control.size()) std::memcpy(&size, cfg.control.data() + at, 8);
    if (size <= 0) size = 0x4000000;
    std::memcpy(d, &e.id, 8);
    d[8] = e.space;
    d[9] = e.type;
    std::memcpy(d + 0x10, e.uid, 16);
    std::memcpy(d + 0x20, &e.system, 8);
    std::memcpy(d + 0x28, &e.app, 8);
    std::memcpy(d + 0x30, &size, 8);
    std::memcpy(d + 0x38, &e.index, 2);
    out.insert(out.end(), d, d + sizeof d);
}
// SaveDataFilter, 0x48 bytes: which attributes count (application, type, user, system id, index), then a SaveDataAttribute.
bool Passes(const SaveEntry& e, const u8* f) {
    u64 app, uid[2], sys;
    u16 index;
    std::memcpy(&app, f + 8, 8);
    std::memcpy(uid, f + 0x10, 16);
    std::memcpy(&sys, f + 0x20, 8);
    std::memcpy(&index, f + 0x2A, 2);
    return !(f[0] && app != e.app) && !(f[1] && f[0x28] != e.type) && !(f[2] && (uid[0] != e.uid[0] || uid[1] != e.uid[1])) && !(f[3] && sys != e.system) &&
           !(f[4] && index != e.index);
}
class ISaveDataInfoReader final : public kernel::ServiceObject {
public:
    ISaveDataInfoReader(std::vector<SaveEntry> list, std::shared_ptr<HostConfig> cfg) : list_(std::move(list)), cfg_(std::move(cfg)) {}
    const char* Name() const override { return "fsp-srv:ISaveDataInfoReader"; }
    HandlerStatus Dispatch(CmifContext& c) override {
        if (c.command != 0) return HandlerStatus::NotImplemented; // Read + B buffer -> s64 entries
        if (c.request.b.empty()) return c.Gap("ISaveDataInfoReader::Read without a buffer");
        std::vector<u8> out;
        i64 n = 0;
        for (; at_ < list_.size() && out.size() + 0x60 <= c.request.b[0].size; ++at_, ++n) AppendInfo(out, list_[at_], *cfg_);
        if (!out.empty() && !c.WriteOutBuffer(0, out.data(), out.size(), nullptr)) return c.Gap("ISaveDataInfoReader::Read: buffer");
        c.Out<i64>(n);
        return kOk;
    }

private:
    std::vector<SaveEntry> list_;
    std::shared_ptr<HostConfig> cfg_;
    size_t at_ = 0;
};
// The console's record of a save (SaveDataExtraData, 0x200 bytes): its attribute, owner, flags, sizes and
// commit id. What a program writes there is kept beside the save.
std::vector<u8> ExtraData(const SaveEntry& e, const HostConfig& cfg) {
    std::vector<u8> x(0x200), info;
    AppendInfo(info, e, cfg);
    std::memcpy(x.data(), &e.app, 8);
    std::memcpy(x.data() + 8, e.uid, 16);
    std::memcpy(x.data() + 0x18, &e.system, 8);
    x[0x20] = e.type;
    std::memcpy(x.data() + 0x22, &e.index, 2);
    std::memcpy(x.data() + 0x40, &e.app, 8);         // the owner
    std::memcpy(x.data() + 0x58, info.data() + 0x30, 8); // the size
    const i64 journal = 0x1000000;
    std::memcpy(x.data() + 0x60, &journal, 8);
    if (std::ifstream f(e.dir / "extra", std::ios::binary); f) {
        std::vector<u8> kept((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (kept.size() == x.size()) return kept;
    }
    return x;
}
bool KeepExtraData(const SaveEntry& e, const std::vector<u8>& x) {
    std::ofstream f(e.dir / "extra", std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(x.data()), static_cast<std::streamsize>(x.size()));
    return static_cast<bool>(f);
}
// Several mounts committed together (each in turn; the first that cannot be ends it).
class IMultiCommitManager final : public kernel::ServiceObject {
public:
    const char* Name() const override { return "fsp-srv:IMultiCommitManager"; }
    HandlerStatus Dispatch(CmifContext& c) override {
        if (c.command == 1) { // Add(IFileSystem)
            std::shared_ptr<IFileSystem> fs;
            if (!c.in_objects.empty()) fs = std::dynamic_pointer_cast<IFileSystem>(c.in_objects[0]);
            else if (!c.in_move.empty())
                if (auto s = std::dynamic_pointer_cast<kernel::ClientSession>(c.in_move[0])) fs = std::dynamic_pointer_cast<IFileSystem>(s->service);
            if (!fs) return c.Gap("IMultiCommitManager::Add without a file system");
            all_.push_back(std::move(fs));
            return kOk;
        }
        if (c.command == 2) { // Commit
            for (const auto& fs : all_) if (c.result = fs->Commit(); !c.result.ok()) break;
            return kOk;
        }
        return HandlerStatus::NotImplemented;
    }

private:
    std::vector<std::shared_ptr<IFileSystem>> all_;
};
class ISaveDataTransferProhibiter final : public kernel::ServiceObject { // (an object that is only held)
public:
    const char* Name() const override { return "fsp-srv:ISaveDataTransferProhibiter"; }
    HandlerStatus Dispatch(CmifContext&) override { return HandlerStatus::NotImplemented; }
};
class IDeviceOperator final : public kernel::ServiceObject {
public:
    explicit IDeviceOperator(bool sd) : sd_(sd) {}
    const char* Name() const override { return "fsp-srv:IDeviceOperator"; }
    HandlerStatus Dispatch(CmifContext& c) override {
        switch (c.command) {
        case 0: c.Out<u8>(sd_); return kOk;   // IsSdCardInserted
        case 200: c.Out<u8>(0); return kOk;   // IsGameCardInserted: games run as if they were installed
        default: return HandlerStatus::NotImplemented;
        }
    }

private:
    bool sd_;
};

class FspSrv final : public kernel::ServiceObject {
public:
    explicit FspSrv(std::shared_ptr<HostConfig> cfg) : cfg_(std::move(cfg)) {}
    const char* Name() const override { return "fsp-srv"; }
    HandlerStatus Dispatch(CmifContext& c) override {
        switch (c.command) {
        case 1: return kOk; // SetCurrentProcess(u64 placeholder, pid)
        case 18: { // OpenSdCardFileSystem -> IFileSystem
            if (cfg_->sd_root.empty()) return c.Gap("no SD card folder configured");
            std::error_code ec;
            stdfs::create_directories(PathOf(cfg_->sd_root), ec);
            c.out_objects.push_back(std::make_shared<IFileSystem>(std::make_shared<HostFileSystem>(PathOf(cfg_->sd_root)), nullptr, "fsp-srv:IFileSystem(sdcard)", cfg_));
            return kOk;
        }
        case 22: { // CreateSaveDataFileSystem(SaveDataAttribute 0x40, SaveDataCreationInfo 0x40, SaveDataMetaInfo 0x10)
            u8 attr[0x40], info[0x40];
            if (c.in.size() < 0x90) return c.Gap("CreateSaveDataFileSystem: short input");
            std::memcpy(attr, c.in.data(), 0x40);
            std::memcpy(info, c.in.data() + 0x40, 0x40);
            const u8 space = info[0x24];
            stdfs::path dir;
            if (!SaveDir(c, space, attr, dir)) return kOk;
            std::error_code ec;
            if (stdfs::exists(dir / "committed", ec)) { c.result = R::PathAlreadyExists; return kOk; }
            stdfs::create_directories(dir / "committed", ec);
            if (ec) { c.result = R::NotEnoughFreeSpaceSdCard; return kOk; }
            c.kernel.Trace("fsp-srv: created save data " + Utf8Of(dir));
            return kOk;
        }
        case 25: { // DeleteSaveDataFileSystemBySaveDataSpaceId(u8 space, u64 id): set aside, not erased
            u64 id = 0;
            if (!c.In(8, id)) return c.Gap("DeleteSaveDataFileSystemBySaveDataSpaceId: short input");
            for (const SaveEntry& e : ListSaves(*cfg_, ApplicationOf(c.client.program_id), c.in[0])) {
                if (e.id != id) continue;
                if (cfg_->open_saves.count(Utf8Of(e.dir))) { c.result = R::TargetLocked; return kOk; }
                std::error_code ec;
                stdfs::path to = PathOf(cfg_->save_root) / "deleted" / Hex64(e.app);
                stdfs::create_directories(to, ec);
                u32 n = 0;
                while (stdfs::exists(to / (Utf8Of(e.dir.filename()) + "." + std::to_string(n)), ec)) ++n;
                stdfs::rename(e.dir, to / (Utf8Of(e.dir.filename()) + "." + std::to_string(n)), ec);
                if (ec) return c.Gap("cannot set aside the save " + Utf8Of(e.dir));
                c.kernel.Trace("fsp-srv: the program deleted its save " + Utf8Of(e.dir) + " (kept under " + Utf8Of(to) + ")");
                return kOk;
            }
            c.result = R::TargetNotFound;
            return kOk;
        }
        case 27: c.Out<u8>(1); return kOk; // IsExFatSupported
        case 32: return kOk;               // ExtendSaveDataFileSystem(u8 space, u64 id, s64 size, s64 journal): saves have no size limit here
        case 34: { // GetCacheStorageSize(u16 index) -> s64 size, s64 journal
            u16 index = 0;
            c.In(0, index);
            for (const SaveEntry& e : ListSaves(*cfg_, ApplicationOf(c.client.program_id), -1))
                if (e.type == 5 && e.index == index) { const std::vector<u8> x = ExtraData(e, *cfg_); c.out.insert(c.out.end(), x.begin() + 0x58, x.begin() + 0x68); return kOk; }
            c.result = R::TargetNotFound;
            return kOk;
        }
        // Read/WriteSaveDataFileSystemExtraData: 57 (space, id), 58 (id), 59 (space, id; writes), and by attribute:
        // 69, 70 (writes, with a mask), 71 (with a mask)
        case 57: case 58: case 59: case 69: case 70: case 71: {
            const bool by_id = c.command < 60, writes = c.command == 59 || c.command == 70;
            u64 id = 0;
            u8 attr[0x40] = {};
            if (by_id ? !c.In(c.command == 58 ? 0 : 8, id) : c.in.size() < 0x48) return c.Gap("a save's extra data: short input");
            if (!by_id) std::memcpy(attr, c.in.data() + 8, 0x40);
            stdfs::path dir;
            if (!by_id && !SaveDir(c, c.in[0], attr, dir)) return kOk;
            for (const SaveEntry& e : ListSaves(*cfg_, ApplicationOf(c.client.program_id), c.command == 58 ? -1 : c.in[0])) {
                if (by_id ? e.id != id : e.dir != dir) continue;
                std::vector<u8> x = ExtraData(e, *cfg_), in, mask;
                if (c.command >= 70 && !c.ReadInBuffer(c.command == 70 ? 1 : 0, mask, true)) return c.Gap("a save's extra data: the mask");
                if (writes) {
                    if (!c.ReadInBuffer(0, in, true)) return c.Gap("a save's extra data: the data");
                    for (size_t k = 0; k < x.size() && k < in.size(); ++k) {
                        const u8 m = c.command == 59 ? 0xFF : k < mask.size() ? mask[k] : 0;
                        x[k] = static_cast<u8>((x[k] & ~m) | (in[k] & m));
                    }
                    return KeepExtraData(e, x) ? kOk : c.Gap("a save's extra data cannot be written");
                }
                for (size_t k = 0; c.command == 71 && k < x.size(); ++k) x[k] &= k < mask.size() ? mask[k] : u8{0};
                const size_t room = c.request.b.empty() ? 0 : static_cast<size_t>(std::min<u64>(c.request.b[0].size, x.size()));
                if (!room || !c.WriteOutBuffer(0, x.data(), room, nullptr)) return c.Gap("a save's extra data: buffer");
                return kOk;
            }
            c.result = R::TargetNotFound;
            return kOk;
        }
        case 62: { // OpenSaveDataInfoReaderOnlyCacheStorage
            std::vector<SaveEntry> list = ListSaves(*cfg_, ApplicationOf(c.client.program_id), -1);
            std::erase_if(list, [](const SaveEntry& e) { return e.type != 5; });
            c.out_objects.push_back(std::make_shared<ISaveDataInfoReader>(std::move(list), cfg_));
            return kOk;
        }
        case 83: c.out_objects.push_back(std::make_shared<ISaveDataTransferProhibiter>()); return kOk; // OpenSaveDataTransferProhibiter(u64 application)
        case 60: case 61: // OpenSaveDataInfoReader, ...BySaveDataSpaceId(u8 space) -> ISaveDataInfoReader
            c.out_objects.push_back(std::make_shared<ISaveDataInfoReader>(ListSaves(*cfg_, ApplicationOf(c.client.program_id), c.command == 61 && !c.in.empty() ? c.in[0] : -1), cfg_));
            return kOk;
        case 67: case 68: { // FindSaveDataWithFilter(u8 space, SaveDataFilter) + B -> s64; OpenSaveDataInfoReaderWithFilter -> ISaveDataInfoReader
            if (c.in.size() < 0x50) return c.Gap("a save data filter: short input");
            std::vector<SaveEntry> list = ListSaves(*cfg_, ApplicationOf(c.client.program_id), c.in[0]);
            std::erase_if(list, [&](const SaveEntry& e) { return !Passes(e, c.in.data() + 8); });
            if (c.command == 68) { c.out_objects.push_back(std::make_shared<ISaveDataInfoReader>(std::move(list), cfg_)); return kOk; }
            std::vector<u8> out;
            if (!list.empty()) AppendInfo(out, list[0], *cfg_);
            if (!out.empty() && !c.WriteOutBuffer(0, out.data(), out.size(), nullptr)) return c.Gap("FindSaveDataWithFilter: buffer");
            c.Out<i64>(list.empty() ? 0 : 1);
            return kOk;
        }
        case 53: // OpenReadOnlySaveDataFileSystem (what is written goes to a working copy; without Commit it is dropped)
        case 51: { // OpenSaveDataFileSystem(u8 space, pad[7], SaveDataAttribute) -> IFileSystem
            if (c.in.size() < 0x48) return c.Gap("OpenSaveDataFileSystem: short input");
            u8 attr[0x40];
            std::memcpy(attr, c.in.data() + 8, 0x40);
            stdfs::path dir;
            if (!SaveDir(c, c.in[0], attr, dir)) return kOk;
            std::error_code ec;
            // an interrupted commit: "committed" was moved away but the new one not yet in place
            if (!stdfs::exists(dir / "committed", ec) && stdfs::exists(dir / "previous", ec)) stdfs::rename(dir / "previous", dir / "committed", ec);
            if (!stdfs::is_directory(dir / "committed", ec)) {
                // The console makes cache and temporary storage by itself, and a game's user and device saves when it starts
                // (Lichii: savedata_factory.cpp). The first Switch's games ask for theirs (EnsureSaveData); Ocarina of Time does not.
                const u8 type = attr[32];
                u64 app = 0, sys = 0;
                std::memcpy(&app, attr, 8);
                std::memcpy(&sys, attr + 24, 8);
                const bool own = c.client.switch2 && (app == 0 || ApplicationOf(app) == ApplicationOf(c.client.program_id));
                if (type != 4 && type != 5 && !(own && sys == 0 && c.in[0] == 1 && (type == 1 || type == 3))) {
                    c.kernel.Trace("fsp-srv: no save of type " + std::to_string(type) + " in space " + std::to_string(c.in[0]) + " of " + Hex64(app));
                    c.result = R::TargetNotFound;
                    return kOk;
                }
                stdfs::create_directories(dir / "committed", ec);
                if (ec) { c.result = R::NotEnoughFreeSpaceSdCard; return kOk; }
            }
            const std::string key = Utf8Of(dir);
            if (cfg_->open_saves.count(key)) { c.result = R::TargetLocked; return kOk; }
            stdfs::remove_all(dir / "working", ec);
            auto mount = std::shared_ptr<SaveMount>(new SaveMount{dir}, [cfg = cfg_, key](SaveMount* m) {
                cfg->open_saves.erase(key);
                delete m;
            });
            cfg_->open_saves.insert(key);
            c.out_objects.push_back(std::make_shared<IFileSystem>(std::make_shared<HostFileSystem>(dir / "working", dir / "committed"), mount, "fsp-srv:IFileSystem(save)"));
            return kOk;
        }
        case 200: { // OpenDataStorageByCurrentProcess -> IStorage (the program's RomFS)
            auto rom = cfg_->romfs ? cfg_->romfs(c.client.program_id) : nullptr;
            if (!rom) { c.kernel.Trace("fsp-srv: the program has no RomFS"); c.result = R::TargetNotFound; return kOk; }
            c.out_objects.push_back(std::make_shared<IStorage>(rom, cfg_));
            return kOk;
        }
        case 201: { // OpenDataStorageByProgramId(u64): the RomFS of a program that is there; the console's own applets are not
            u64 id = 0;
            c.In(0, id);
            auto rom = cfg_->romfs ? cfg_->romfs(id) : nullptr;
            if (!rom) { c.kernel.Trace("fsp-srv: no program " + Hex64(id)); c.result = R::TargetNotFound; return kOk; }
            c.out_objects.push_back(std::make_shared<IStorage>(rom));
            return kOk;
        }
        case 202: { // OpenDataStorageByDataId(u8 storage, u64 data id) -> IStorage: add-on content, system data
            u64 id = 0;
            c.In(8, id);
            auto data = cfg_->data_content ? cfg_->data_content(id) : nullptr;
            if (!data) { c.kernel.Trace("fsp-srv: no data content " + Hex64(id)); c.result = R::TargetNotFound; return kOk; }
            c.out_objects.push_back(std::make_shared<IStorage>(data));
            return kOk;
        }
        case 203: { // OpenPatchDataStorageByCurrentProcess: the program's own RomFS again (updates are merged when it is loaded)
            auto rom = cfg_->romfs ? cfg_->romfs(c.client.program_id) : nullptr;
            if (!rom) { c.result = R::TargetNotFound; return kOk; }
            c.out_objects.push_back(std::make_shared<IStorage>(rom));
            return kOk;
        }
        case 205: { // OpenDataStorageByProgramIndex(u8 index): this program's own, or another one of the application
            const u8 index = c.in.empty() ? 0 : c.in[0];
            auto rom = cfg_->romfs ? cfg_->romfs((c.client.program_id & ~u64{0xFF}) + index) : nullptr;
            if (!rom && index == (c.client.program_id & 0xFF)) rom = cfg_->romfs ? cfg_->romfs(c.client.program_id) : nullptr;
            if (!rom) return c.Gap("the data of program " + std::to_string(index) + " of the application (not loaded)");
            c.out_objects.push_back(std::make_shared<IStorage>(rom));
            return kOk;
        }
        case 631: c.Out<u8>(cfg_->sd_root.empty() ? 0 : 1); return kOk; // IsSdCardAccessible
        case 1014: case 1016: case 1017: return kOk;                    // the access log: OutputMultiProgramTag, Flush, OutputApplicationInfo
        case 1200: c.out_objects.push_back(std::make_shared<IMultiCommitManager>()); return kOk; // OpenMultiCommitManager
        case 400: c.out_objects.push_back(std::make_shared<IDeviceOperator>(!cfg_->sd_root.empty())); return kOk; // OpenDeviceOperator
        case 1008: return kOk;                                  // RegisterProgramIndexMapInfo
        case 1011: c.Out<u32>(static_cast<u32>(c.client.program_id - ApplicationOf(c.client.program_id))); c.Out<u32>(std::max<u32>(1, cfg_->programs)); return kOk; // GetProgramIndexForAccessLog -> index, programs
        case 1003: return kOk;                                  // DisableAutoSaveDataCreation
        case 1004: { u32 m = 0; c.In(0, m); log_mode_ = m; return kOk; } // SetGlobalAccessLogMode(u32)
        case 1005: c.Out<u32>(log_mode_); return kOk;           // GetGlobalAccessLogMode -> u32
        case 1006: { // OutputAccessLogToSdCard + A buffer (text)
            std::vector<u8> t;
            c.ReadInBuffer(0, t, true);
            c.kernel.Trace("fsp-srv access log: " + std::string(t.begin(), t.end()));
            return kOk;
        }
        default: return HandlerStatus::NotImplemented;
        }
    }

private:
    bool SaveDir(CmifContext& c, u8 space, const u8* attr, stdfs::path& out) {
        if (cfg_->save_root.empty()) { c.result = R::TargetNotFound; c.kernel.Trace("fsp-srv: no save folder configured"); return false; }
        u64 app, uid[2], sys;
        std::memcpy(&app, attr, 8);
        std::memcpy(uid, attr + 8, 16);
        std::memcpy(&sys, attr + 24, 8);
        u16 index;
        std::memcpy(&index, attr + 34, 2);
        if (app == 0) app = c.client.program_id; // the current application's save data
        app = ApplicationOf(app);                // (one application's programs share their saves)
        out = PathOf(SaveDataPath(*cfg_, space, app, uid, sys, attr[32], index));
        return true;
    }
    std::shared_ptr<HostConfig> cfg_;
    u32 log_mode_ = 0;
};
} // namespace

// <save root>/<space>/<application id>/<type>_<user id>_<system save id>_<index>
std::string SaveDataPath(const HostConfig& cfg, u8 space, u64 app, const u64 uid[2], u64 system_id, u8 type, u16 index) {
    char leaf[96];
    std::snprintf(leaf, sizeof leaf, "%u_%s%s_%s_%u", type, Hex64(uid[1]).c_str(), Hex64(uid[0]).c_str(), Hex64(system_id).c_str(), index);
    return Utf8Of(PathOf(cfg.save_root) / std::to_string(space) / Hex64(app) / leaf);
}

std::shared_ptr<kernel::ServiceObject> MakeFspSrv(std::shared_ptr<HostConfig> cfg) { return std::make_shared<FspSrv>(std::move(cfg)); }

} // namespace nexus::horizon
