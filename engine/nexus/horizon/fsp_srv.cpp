// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS "fsp-srv": the file-system service, written from switchbrew's "Filesystem services" page
// and cross-checked with libnx's fs.c (argument layouts). Original NEXUS code.
//
// fsp-srv commands: 1 SetCurrentProcess, 18 OpenSdCardFileSystem, 22 CreateSaveDataFileSystem,
// 51 OpenSaveDataFileSystem, 200 OpenDataStorageByCurrentProcess, 1003 DisableAutoSaveDataCreation,
// 1004 SetGlobalAccessLogMode, 1005 GetGlobalAccessLogMode, 1006 OutputAccessLogToSdCard.
// IFileSystem: 0-14 (CreateFile ... GetFileTimeStampRaw). IFile: 0 Read, 1 Write, 2 Flush,
// 3 SetSize, 4 GetSize. IDirectory: 0 Read, 1 GetEntryCount. IStorage: 0 Read, 4 GetSize.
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

class IFile final : public kernel::ServiceObject {
public:
    IFile(std::shared_ptr<HostFileSystem> fs, std::shared_ptr<void> keep, std::string path, u32 mode, std::FILE* f)
        : fs_(std::move(fs)), keep_(std::move(keep)), path_(std::move(path)), mode_(mode), f_(f) {}
    ~IFile() override {
        if (f_) std::fclose(f_);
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
            const u64 fsize = Size();
            if (static_cast<u64>(off) > fsize) { c.result = R::OutOfRange; return kOk; }
            if (c.request.b.empty()) return c.Gap("IFile::Read without an output buffer");
            const u64 n = std::min<u64>({size, fsize - static_cast<u64>(off), c.request.b[0].size});
            std::vector<u8> buf(static_cast<size_t>(n));
            if (n && (Seek(off) != 0 || std::fread(buf.data(), 1, buf.size(), f_) != buf.size())) return c.Gap("host read failed on " + path_);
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
            if (static_cast<u64>(off) + size > Size() && !(mode_ & 4)) { c.result = R::FileExtensionWithoutOpenModeAllowAppend; return kOk; }
            std::vector<u8> data;
            if (!c.ReadInBuffer(0, data, true) || data.size() < size) return c.Gap("IFile::Write: input buffer");
            if (size && (Seek(off) != 0 || std::fwrite(data.data(), 1, static_cast<size_t>(size), f_) != size)) { c.result = R::NotEnoughFreeSpaceSdCard; return kOk; }
            if (option & 1) std::fflush(f_);
            return kOk;
        }
        case 2: std::fflush(f_); return kOk; // Flush
        case 3: { // SetSize(i64)
            i64 sz = 0;
            if (!c.In(0, sz)) return c.Gap("IFile::SetSize: short input");
            if (!(mode_ & 2)) { c.result = R::WriteNotPermitted; return kOk; }
            if (sz < 0) { c.result = R::InvalidSize; return kOk; }
            std::fflush(f_);
            std::error_code ec;
            stdfs::resize_file(fs_->Host(path_), static_cast<u64>(sz), ec);
            if (ec) c.result = R::NotEnoughFreeSpaceSdCard;
            return kOk;
        }
        case 4: c.Out<i64>(static_cast<i64>(Size())); return kOk; // GetSize
        default: return HandlerStatus::NotImplemented;
        }
    }

private:
    int Seek(i64 off) {
#if defined(_WIN32)
        return _fseeki64(f_, off, SEEK_SET);
#else
        return fseeko(f_, static_cast<off_t>(off), SEEK_SET);
#endif
    }
    u64 Size() {
        std::fflush(f_);
        std::error_code ec;
        const auto s = stdfs::file_size(fs_->Host(path_), ec);
        return ec ? 0 : static_cast<u64>(s);
    }
    std::shared_ptr<HostFileSystem> fs_;
    std::shared_ptr<void> keep_;
    std::string path_;
    u32 mode_;
    std::FILE* f_;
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
    IFileSystem(std::shared_ptr<HostFileSystem> fs, std::shared_ptr<SaveMount> save, std::string name)
        : fs_(std::move(fs)), save_(std::move(save)), name_(std::move(name)) {}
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
            if (c.result.ok()) c.Out<u32>(t);
            return kOk;
        }
        case 8: { // OpenFile(u32 mode) + path -> IFile
            u32 mode = 0;
            if (!c.In(0, mode)) return c.Gap("OpenFile: short input");
            if (!PathArg(c, 0, p)) return kOk;
            if (!(mode & 3) || (mode & ~7u)) { c.result = R::InvalidOpenMode; return kOk; }
            u32 type = 0;
            if (Result r = fs_->GetEntryType(p, type); !r.ok() || type != 1) { c.result = R::PathNotFound; return kOk; }
            if (Result r = fs_->Acquire(p, mode & 2); !r.ok()) { c.result = r; return kOk; }
#if defined(_WIN32)
            std::FILE* f = _wfopen(fs_->Host(p).c_str(), (mode & 2) ? L"r+b" : L"rb");
#else
            std::FILE* f = std::fopen(fs_->Host(p).c_str(), (mode & 2) ? "r+b" : "rb");
#endif
            if (!f) { fs_->Release(p, mode & 2); c.result = R::PathNotFound; return kOk; }
            c.out_objects.push_back(std::make_shared<IFile>(fs_, save_, p, mode, f));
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
            if (save_) c.result = CommitSave();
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
            if (!c.result.ok()) return kOk;
            u8 out[0x20] = {};
            for (int i = 0; i < 3; ++i) std::memcpy(out + 8 * i, &t, 8); // the host keeps one time; NEXUS reports it for all three
            out[0x18] = 1;
            c.out.insert(c.out.end(), out, out + sizeof out);
            return kOk;
        }
        default: return HandlerStatus::NotImplemented;
        }
    }

private:
    Result CommitSave() {
        // committed -> previous, copy of working -> committed, remove previous
        std::error_code ec;
        const stdfs::path d = save_->dir, committed = d / "committed", previous = d / "previous", staging = d / "staging";
        stdfs::remove_all(staging, ec);
        stdfs::copy(d / "working", staging, stdfs::copy_options::recursive, ec);
        if (ec) return R::NotEnoughFreeSpaceSdCard;
        stdfs::remove_all(previous, ec);
        stdfs::rename(committed, previous, ec);
        if (ec) return R::TargetLocked;
        stdfs::rename(staging, committed, ec);
        if (ec) { stdfs::rename(previous, committed, ec); return R::TargetLocked; }
        stdfs::remove_all(previous, ec);
        return kernel::result::Success;
    }
    std::shared_ptr<HostFileSystem> fs_;
    std::shared_ptr<SaveMount> save_;
    std::string name_;
};

class IStorage final : public kernel::ServiceObject {
public:
    explicit IStorage(fs::StoragePtr s) : s_(std::move(s)) {}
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
            std::vector<u8> buf(static_cast<size_t>(size));
            if (size && !s_->Read(static_cast<u64>(off), buf.data(), buf.size())) return c.Gap("IStorage::Read: content unreadable (decryption or I/O)");
            size_t written = 0;
            if (size && !c.WriteOutBuffer(0, buf.data(), buf.size(), &written)) return c.Gap("IStorage::Read: output buffer not writable");
            return kOk;
        }
        case 4: c.Out<i64>(static_cast<i64>(s_->Size())); return kOk; // GetSize
        default: return HandlerStatus::NotImplemented;
        }
    }

private:
    fs::StoragePtr s_;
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
            c.out_objects.push_back(std::make_shared<IFileSystem>(std::make_shared<HostFileSystem>(PathOf(cfg_->sd_root)), nullptr, "fsp-srv:IFileSystem(sdcard)"));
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
        case 51: { // OpenSaveDataFileSystem(u8 space, pad[7], SaveDataAttribute) -> IFileSystem
            if (c.in.size() < 0x48) return c.Gap("OpenSaveDataFileSystem: short input");
            u8 attr[0x40];
            std::memcpy(attr, c.in.data() + 8, 0x40);
            stdfs::path dir;
            if (!SaveDir(c, c.in[0], attr, dir)) return kOk;
            std::error_code ec;
            // an interrupted commit: "committed" was moved away but the new one not yet in place
            if (!stdfs::exists(dir / "committed", ec) && stdfs::exists(dir / "previous", ec)) stdfs::rename(dir / "previous", dir / "committed", ec);
            if (!stdfs::is_directory(dir / "committed", ec)) { c.result = R::TargetNotFound; return kOk; }
            const std::string key = Utf8Of(dir);
            if (cfg_->open_saves.count(key)) { c.result = R::TargetLocked; return kOk; }
            stdfs::remove_all(dir / "working", ec);
            stdfs::copy(dir / "committed", dir / "working", stdfs::copy_options::recursive, ec);
            if (ec) { c.result = R::NotEnoughFreeSpaceSdCard; return kOk; }
            auto mount = std::shared_ptr<SaveMount>(new SaveMount{dir}, [cfg = cfg_, key](SaveMount* m) {
                cfg->open_saves.erase(key);
                delete m;
            });
            cfg_->open_saves.insert(key);
            c.out_objects.push_back(std::make_shared<IFileSystem>(std::make_shared<HostFileSystem>(dir / "working"), mount, "fsp-srv:IFileSystem(save)"));
            return kOk;
        }
        case 200: { // OpenDataStorageByCurrentProcess -> IStorage (the program's RomFS)
            auto rom = cfg_->romfs ? cfg_->romfs(c.client.program_id) : nullptr;
            if (!rom) return c.Gap("OpenDataStorageByCurrentProcess: the program has no RomFS loaded");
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
