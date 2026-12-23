// SPDX-License-Identifier: GPL-3.0-or-later
// fsp-srv through libnx's IPC client code (tests/third_party/libnx): every request is built with
// libnx's service.h dispatch, using the argument layouts of libnx's fs.c (referenced, not copied).
// Runs against NEXUS's kernel and fsp-srv in tests/test_ipc_harness.cpp, with a scratch SD card
// and save folder and a small in-memory RomFS image. Checks results, data and the console's
// error codes (fs module 2: switchbrew error table / Atmosphère fs_results numbers).
#include <stdio.h>
#include <string.h>

#include "switch/sf/service.h"
#include "switch/sf/tipc.h"

Handle nx_connect_sm(void);
u64 nx_buffer(void);
void nx_read(u64 addr, void* dst, size_t n);
void nx_write(u64 addr, const void* src, size_t n);
int nx_host_exists(const char* rel);
int nx_host_count(const char* rel);
int nx_host_rename(const char* a, const char* b);
int nx_host_mkdir(const char* rel);

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; printf("FAIL " __VA_ARGS__); printf("\n"); } } while (0)
#define FSRES(d) ((Result)(2 | ((d) << 9)))
#define FS_MAX_PATH 0x301

// guest scratch layout (in the harness's guest buffer): paths at +0x1000/+0x1400, data at +0x2000
static const char* gpath(int slot, const char* s) {
    const u64 a = nx_buffer() + 0x1000 + 0x400 * slot;
    char buf[FS_MAX_PATH];
    memset(buf, 0, sizeof buf);
    strncpy(buf, s, FS_MAX_PATH - 1);
    nx_write(a, buf, sizeof buf);
    return (const char*)(uintptr_t)a;
}
static void* gdata(void) { return (void*)(uintptr_t)(nx_buffer() + 0x2000); }

static Result fs_path_cmd(Service* fs, u32 cmd, const char* path) {
    return serviceDispatch(fs, cmd, .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_In }, .buffers = { { gpath(0, path), FS_MAX_PATH } });
}
static Result fs_create_file(Service* fs, const char* path, u64 size) {
    const struct { u32 option; u32 pad; u64 size; } in = { 0, 0, size };
    return serviceDispatchIn(fs, 0, in, .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_In }, .buffers = { { gpath(0, path), FS_MAX_PATH } });
}
static Result fs_entry_type(Service* fs, const char* path, u32* t) {
    return serviceDispatchOut(fs, 7, *t, .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_In }, .buffers = { { gpath(0, path), FS_MAX_PATH } });
}
static Result fs_open(Service* fs, u32 cmd, const char* path, u32 mode, Service* out) {
    return serviceDispatchIn(fs, cmd, mode, .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_In },
                             .buffers = { { gpath(0, path), FS_MAX_PATH } }, .out_num_objects = 1, .out_objects = out);
}
static Result fs_rename(Service* fs, u32 cmd, const char* a, const char* b) {
    return serviceDispatch(fs, cmd, .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_In, SfBufferAttr_HipcPointer | SfBufferAttr_In },
                           .buffers = { { gpath(0, a), FS_MAX_PATH }, { gpath(1, b), FS_MAX_PATH } });
}
static Result file_write(Service* f, s64 off, const void* data, u64 size) {
    nx_write(nx_buffer() + 0x2000, data, size);
    const struct { u32 option; u32 pad; s64 offset; u64 size; } in = { 1, 0, off, size };
    return serviceDispatchIn(f, 1, in, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In | SfBufferAttr_HipcMapTransferAllowsNonSecure },
                             .buffers = { { gdata(), size } });
}
static Result file_read(Service* f, s64 off, void* out, u64 size, u64* got) {
    const struct { u32 option; u32 pad; s64 offset; u64 size; } in = { 0, 0, off, size };
    Result rc = serviceDispatchInOut(f, 0, in, *got, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out | SfBufferAttr_HipcMapTransferAllowsNonSecure },
                                     .buffers = { { gdata(), size } });
    if (rc == 0) nx_read(nx_buffer() + 0x2000, out, *got);
    return rc;
}
static Result save_attr_cmd(Service* srv, u32 cmd, Service* out) {
    struct { u64 application_id, uid[2], system_save_data_id; u8 type, rank; u16 index; u32 pad; u64 unk[3]; } attr;
    memset(&attr, 0, sizeof attr);
    attr.uid[0] = 0x1111; attr.uid[1] = 0x2222; attr.type = 1; // account save of the current application
    if (cmd == 22) {
        struct { u8 attr[0x40]; u8 info[0x40]; u8 meta[0x10]; } in;
        memset(&in, 0, sizeof in);
        memcpy(in.attr, &attr, 0x40);
        in.info[0x24] = 1; // space: user
        return serviceDispatchIn(srv, 22, in);
    }
    struct { u8 space; u8 pad[7]; u8 attr[0x40]; } in;
    memset(&in, 0, sizeof in);
    in.space = 1;
    memcpy(in.attr, &attr, 0x40);
    return serviceDispatchIn(srv, 51, in, .out_num_objects = 1, .out_objects = out);
}

int nx_fsp_tests(void) {
    TipcService sm;
    tipcCreate(&sm, nx_connect_sm());
    tipcDispatch(&sm, 0, .in_send_pid = true);
    u64 name = 0;
    memcpy(&name, "fsp-srv", 7);
    Handle h = 0;
    Result rc = tipcDispatchIn(&sm, 1, name, .out_handle_attrs = { SfOutHandleAttr_HipcMove }, .out_handles = &h);
    CHECK(rc == 0, "fsp-srv from sm: (0x%x)", rc);
    Service fsp;
    serviceCreate(&fsp, h);
    u64 pid_placeholder = 0;
    CHECK(serviceDispatchIn(&fsp, 1, pid_placeholder, .in_send_pid = true) == 0, "SetCurrentProcess");
    rc = serviceConvertToDomain(&fsp); // as nn::fs does
    CHECK(rc == 0, "fsp-srv as a domain (0x%x)", rc);

    // ---- SD card ----
    Service sd;
    rc = serviceDispatch(&fsp, 18, .out_num_objects = 1, .out_objects = &sd);
    CHECK(rc == 0, "OpenSdCardFileSystem (0x%x)", rc);
    CHECK(fs_path_cmd(&sd, 2, "/saves") == 0, "CreateDirectory");
    CHECK(fs_path_cmd(&sd, 2, "/saves") == FSRES(2), "CreateDirectory twice: PathAlreadyExists");
    CHECK(fs_create_file(&sd, "/saves/a.bin", 0x100) == 0, "CreateFile");
    CHECK(fs_create_file(&sd, "/saves/a.bin", 0x100) == FSRES(2), "CreateFile twice: PathAlreadyExists");
    CHECK(fs_create_file(&sd, "/nodir/a.bin", 1) == FSRES(1), "CreateFile in a missing directory: PathNotFound");
    u32 t = 9;
    CHECK(fs_entry_type(&sd, "/saves/a.bin", &t) == 0 && t == 1, "GetEntryType file");
    CHECK(fs_entry_type(&sd, "/saves/./x/../", &t) == 0 && t == 0, "GetEntryType directory (normalised path)");
    CHECK(fs_entry_type(&sd, "/missing", &t) == FSRES(1), "GetEntryType missing: PathNotFound");
    CHECK(fs_entry_type(&sd, "/../outside", &t) == FSRES(6006), "path above the root refused (DirectoryUnobtainable)");
    CHECK(fs_entry_type(&sd, "relative", &t) == FSRES(6005), "relative path refused (InvalidPathFormat)");
    CHECK(fs_entry_type(&sd, "/a:b", &t) == FSRES(6004), "':' refused (InvalidCharacter)");
    CHECK(nx_host_exists("sd/saves/a.bin") && !nx_host_exists("outside"), "SD files land in the SD folder only");

    Service f, f2;
    CHECK(fs_open(&sd, 8, "/saves/a.bin", 1 | 2 | 4, &f) == 0, "OpenFile read/write/append");
    CHECK(fs_open(&sd, 8, "/saves/a.bin", 1, &f2) == FSRES(7), "second open of a file open for writing: TargetLocked");
    CHECK(fs_path_cmd(&sd, 1, "/saves/a.bin") == FSRES(7), "deleting an open file: TargetLocked");
    CHECK(file_write(&f, 0x100, "hello", 5) == 0, "Write past the end with append");
    s64 size = 0;
    CHECK(serviceDispatchOut(&f, 4, size) == 0 && size == 0x105, "GetSize after append (0x%llx)", (unsigned long long)size);
    char buf[16] = {0};
    u64 got = 0;
    CHECK(file_read(&f, 0x100, buf, 16, &got) == 0 && got == 5 && !memcmp(buf, "hello", 5), "Read is clamped to the end of the file (%llu)", (unsigned long long)got);
    CHECK(file_read(&f, 0x200, buf, 4, &got) == FSRES(3005), "Read past the end: OutOfRange");
    CHECK(file_read(&f, -1, buf, 4, &got) == FSRES(6061), "negative offset: InvalidOffset");
    s64 newsize = 0x10;
    CHECK(serviceDispatchIn(&f, 3, newsize) == 0 && serviceDispatchOut(&f, 4, size) == 0 && size == 0x10, "SetSize");
    serviceClose(&f);
    CHECK(fs_open(&sd, 8, "/saves/a.bin", 2, &f) == 0, "OpenFile write only");
    CHECK(file_write(&f, 0x10, "x", 1) == FSRES(6201), "extending without append: FileExtensionWithoutOpenModeAllowAppend");
    CHECK(file_read(&f, 0, buf, 1, &got) == FSRES(6202), "reading a write-only file: ReadNotPermitted");
    serviceClose(&f);
    CHECK(fs_open(&sd, 8, "/saves/a.bin", 0, &f) == FSRES(6072), "open mode 0: InvalidOpenMode");
    CHECK(fs_rename(&sd, 5, "/saves/a.bin", "/saves/b.bin") == 0 && fs_entry_type(&sd, "/saves/b.bin", &t) == 0, "RenameFile");
    CHECK(fs_create_file(&sd, "/saves/c.bin", 0) == 0 && fs_rename(&sd, 5, "/saves/b.bin", "/saves/c.bin") == FSRES(2), "RenameFile onto a file: PathAlreadyExists");
    Service d;
    CHECK(fs_open(&sd, 9, "/saves", 3, &d) == 0, "OpenDirectory");
    s64 count = 0;
    CHECK(serviceDispatchOut(&d, 1, count) == 0 && count == 2, "GetEntryCount (%lld)", (long long)count);
    s64 n = 0;
    rc = serviceDispatchOut(&d, 0, n, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out }, .buffers = { { gdata(), 0x310 * 4 } });
    u8 ent[0x310 * 2];
    nx_read(nx_buffer() + 0x2000, ent, sizeof ent);
    s64 fsize0 = 0;
    memcpy(&fsize0, ent + 0x308, 8);
    CHECK(rc == 0 && n == 2 && !strcmp((char*)ent, "b.bin") && ent[0x304] == 1 && fsize0 == 0x10 && !strcmp((char*)ent + 0x310, "c.bin"),
          "IDirectory::Read entries (name, type, size)");
    serviceClose(&d);
    CHECK(fs_path_cmd(&sd, 3, "/saves") == FSRES(8), "DeleteDirectory of a non-empty directory: DirectoryNotEmpty");
    CHECK(fs_path_cmd(&sd, 4, "/saves") == 0 && fs_entry_type(&sd, "/saves", &t) == FSRES(1), "DeleteDirectoryRecursively");
    serviceClose(&sd);

    // ---- save data: create, then changes only persist when committed ----
    Service sv, sv2;
    CHECK(save_attr_cmd(&fsp, 51, &sv) == FSRES(1002), "OpenSaveDataFileSystem before it exists: TargetNotFound");
    CHECK(save_attr_cmd(&fsp, 22, NULL) == 0, "CreateSaveDataFileSystem");
    CHECK(save_attr_cmd(&fsp, 22, NULL) == FSRES(2), "CreateSaveDataFileSystem twice: PathAlreadyExists");
    CHECK(save_attr_cmd(&fsp, 51, &sv) == 0, "OpenSaveDataFileSystem");
    CHECK(save_attr_cmd(&fsp, 51, &sv2) == FSRES(7), "save data mounted twice: TargetLocked");
    CHECK(fs_create_file(&sv, "/uncommitted", 4) == 0, "file created in save data");
    serviceClose(&sv);
    CHECK(save_attr_cmd(&fsp, 51, &sv) == 0 && fs_entry_type(&sv, "/uncommitted", &t) == FSRES(1), "uncommitted change discarded on close");
    CHECK(fs_create_file(&sv, "/slot0.sav", 0) == 0 && fs_open(&sv, 8, "/slot0.sav", 6, &f) == 0 && file_write(&f, 0, "SAVE", 4) == 0, "save written");
    serviceClose(&f);
    CHECK(serviceDispatch(&sv, 10) == 0, "Commit");
    CHECK(nx_host_exists("save/1/0100000000001234/1_00000000000022220000000000001111_0000000000000000_0/committed/slot0.sav"),
          "committed save on disk under <space>/<program>/<type>_<user>_<system id>_<index>");
    serviceClose(&sv);
    CHECK(!nx_host_exists("save/1/0100000000001234/1_00000000000022220000000000001111_0000000000000000_0/working"), "working copy removed on close");
    CHECK(save_attr_cmd(&fsp, 51, &sv) == 0 && fs_open(&sv, 8, "/slot0.sav", 1, &f) == 0, "committed save reopens");
    memset(buf, 0, sizeof buf);
    CHECK(file_read(&f, 0, buf, 4, &got) == 0 && got == 4 && !memcmp(buf, "SAVE", 4), "committed save data intact");
    serviceClose(&f);
    serviceClose(&sv);
    // a commit interrupted after "committed" was moved to "previous" (power loss) is recovered, and
    // a stale working copy left by a crash is not taken as the save's contents
#define SAVE_DIR "save/1/0100000000001234/1_00000000000022220000000000001111_0000000000000000_0/"
    CHECK(nx_host_rename(SAVE_DIR "committed", SAVE_DIR "previous") && nx_host_mkdir(SAVE_DIR "working/stale"), "simulated interrupted commit");
    CHECK(save_attr_cmd(&fsp, 51, &sv) == 0 && fs_entry_type(&sv, "/slot0.sav", &t) == 0 && t == 1 && fs_entry_type(&sv, "/stale", &t) == FSRES(1),
          "interrupted commit recovered from the previous tree; stale working copy ignored");
    serviceClose(&sv);

    // ---- the program's saves: listed, found by a filter, set aside when it deletes one ----
    {
        Service reader, dev;
        u8 info[0x60];
        s64 n = -1;
        const u8 user_space = 1;
        CHECK(serviceDispatchIn(&fsp, 61, user_space, .out_num_objects = 1, .out_objects = &reader) == 0, "OpenSaveDataInfoReaderBySaveDataSpaceId");
        CHECK(serviceDispatchOut(&reader, 0, n, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out }, .buffers = { { gdata(), 0x100 } }) == 0 && n == 1, "one save");
        nx_read(nx_buffer() + 0x2000, info, sizeof info);
        u64 id, uid0, app;
        memcpy(&id, info, 8); memcpy(&uid0, info + 0x10, 8); memcpy(&app, info + 0x28, 8);
        CHECK(info[8] == 1 && info[9] == 1 && uid0 == 0x1111 && app == 0x0100000000001234, "SaveDataInfo: space, type, user, application");
        CHECK(serviceDispatchOut(&reader, 0, n, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out }, .buffers = { { gdata(), 0x100 } }) == 0 && n == 0, "and no other");
        serviceClose(&reader);
        struct { u8 space, pad[7]; u8 by[8]; u8 attr[0x40]; } find;
        memset(&find, 0, sizeof find);
        find.space = 1;
        find.by[1] = 1;          // by type
        find.attr[0x20] = 5;     // cache storage
        CHECK(serviceDispatchInOut(&fsp, 67, find, n, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out }, .buffers = { { gdata(), 0x60 } }) == 0 && n == 0, "FindSaveDataWithFilter: no cache storage");
        find.attr[0x20] = 1;
        CHECK(serviceDispatchInOut(&fsp, 67, find, n, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out }, .buffers = { { gdata(), 0x60 } }) == 0 && n == 1, "FindSaveDataWithFilter: the account save");
        // the console's record of the save, by its id and by its attribute; what is written there stays
        const struct { u8 space, pad[7]; u64 id; } which = { 1, {0}, id };
        static u8 extra[0x200], mask[0x200];
        CHECK(serviceDispatchIn(&fsp, 57, which, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out }, .buffers = { { gdata(), sizeof extra } }) == 0, "ReadSaveDataFileSystemExtraDataBySaveDataSpaceId");
        nx_read(nx_buffer() + 0x2000, extra, sizeof extra);
        memcpy(&app, extra, 8); memcpy(&uid0, extra + 8, 8);
        CHECK(app == 0x0100000000001234 && uid0 == 0x1111 && extra[0x20] == 1 && extra[0x5B], "its attribute, and a size");
        extra[0x50] = 7;
        extra[0x40] = 0x99;
        nx_write(nx_buffer() + 0x2000, extra, sizeof extra);
        mask[0x50] = 0xFF;
        nx_write(nx_buffer() + 0x2800, mask, sizeof mask);
        struct { u8 space, pad[7]; u8 attr[0x40]; } by;
        memset(&by, 0, sizeof by);
        by.space = 1;
        memcpy(by.attr, extra, 0x40);
        CHECK(serviceDispatchIn(&fsp, 70, by, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In, SfBufferAttr_HipcMapAlias | SfBufferAttr_In }, .buffers = { { gdata(), sizeof extra }, { (char*)gdata() + 0x800, sizeof mask } }) == 0, "WriteSaveDataFileSystemExtraDataWithMaskBySaveDataAttribute");
        CHECK(serviceDispatchIn(&fsp, 69, by, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out }, .buffers = { { gdata(), sizeof extra } }) == 0, "ReadSaveDataFileSystemExtraDataBySaveDataAttribute");
        nx_read(nx_buffer() + 0x2000, extra, sizeof extra);
        CHECK(extra[0x50] == 7 && extra[0x40] == 0x34, "the flags were written, the owner not");
        // two mounts committed together (one here): what was written is there after closing
        Service many, sd;
        CHECK(serviceDispatch(&fsp, 1200, .out_num_objects = 1, .out_objects = &many) == 0 && save_attr_cmd(&fsp, 51, &sv) == 0 && serviceDispatch(&fsp, 18, .out_num_objects = 1, .out_objects = &sd) == 0 && fs_create_file(&sv, "/both", 4) == 0, "OpenMultiCommitManager");
        CHECK(serviceDispatch(&many, 1, .in_num_objects = 1, .in_objects = { &sv }) == 0 && serviceDispatch(&many, 1, .in_num_objects = 1, .in_objects = { &sd }) == 0 && serviceDispatch(&many, 2) == 0, "Add, Commit");
        serviceClose(&many); serviceClose(&sd); serviceClose(&sv);
        CHECK(save_attr_cmd(&fsp, 51, &sv) == 0 && fs_entry_type(&sv, "/both", &t) == 0, "committed");
        serviceClose(&sv);
        u8 there = 9;
        u16 first = 0;
        s64 sizes[2];
        CHECK(serviceDispatchOut(&fsp, 631, there) == 0 && there == 1 && serviceDispatchOut(&fsp, 27, there) == 0 && there == 1 && serviceDispatchInOut(&fsp, 34, first, sizes) == FSRES(1002), "an SD card, exFAT, no cache storage");
        const struct { u8 space, pad[7]; u64 id; } gone = { 1, {0}, id }, wrong = { 1, {0}, id + 1 };
        CHECK(serviceDispatchIn(&fsp, 25, wrong) == FSRES(1002), "deleting a save that is not there: TargetNotFound");
        CHECK(serviceDispatchIn(&fsp, 25, gone) == 0 && save_attr_cmd(&fsp, 51, &sv) == FSRES(1002), "DeleteSaveDataFileSystemBySaveDataSpaceId");
        CHECK(nx_host_exists("save/deleted/0100000000001234/1_00000000000022220000000000001111_0000000000000000_0.0/committed/slot0.sav"), "a deleted save is kept aside");
        CHECK(save_attr_cmd(&fsp, 22, NULL) == 0, "created again");
        u8 in = 9;
        CHECK(serviceDispatch(&fsp, 400, .out_num_objects = 1, .out_objects = &dev) == 0 && serviceDispatchOut(&dev, 0, in) == 0 && in == 1 && serviceDispatchOut(&dev, 200, in) == 0 && in == 0,
              "IDeviceOperator: an SD card, no game card");
        serviceClose(&dev);
        struct { u32 index, count; } programs;
        CHECK(serviceDispatchOut(&fsp, 1011, programs) == 0 && programs.count == 1, "GetProgramIndexForAccessLog");
    }

    // ---- RomFS ----
    Service st;
    rc = serviceDispatch(&fsp, 200, .out_num_objects = 1, .out_objects = &st);
    CHECK(rc == 0, "OpenDataStorageByCurrentProcess (0x%x)", rc);
    CHECK(serviceDispatchOut(&st, 4, size) == 0 && size == 0x3000, "IStorage::GetSize");
    {
        const struct { u32 op, pad; s64 off, size; } query = { 3, 0, 0, 0x3000 };
        struct { u8 b[0x40]; } range;
        memset(&range, 1, sizeof range);
        CHECK(serviceDispatchInOut(&st, 5, query, range) == 0 && !range.b[0] && !range.b[0x3F], "IStorage::OperateRange (QueryRange)");
    }
    const struct { s64 off; u64 size; } rin = { 0x1000, 0x20 };
    rc = serviceDispatchIn(&st, 0, rin, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out }, .buffers = { { gdata(), 0x20 } });
    u8 rb[0x20];
    nx_read(nx_buffer() + 0x2000, rb, sizeof rb);
    CHECK(rc == 0 && rb[0] == (u8)(0x1000 * 13 + 5) && rb[0x1F] == (u8)(0x101F * 13 + 5), "IStorage::Read returns the RomFS bytes");
    const struct { s64 off; u64 size; } bad = { 0x2FF0, 0x20 };
    CHECK(serviceDispatchIn(&st, 0, bad, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out }, .buffers = { { gdata(), 0x20 } }) == FSRES(3005),
          "IStorage::Read past the end: OutOfRange");
    serviceClose(&st);
    serviceClose(&fsp);
    tipcClose(&sm);
    printf("fsp-srv vs libnx client: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
