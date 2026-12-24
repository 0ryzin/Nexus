// SPDX-License-Identifier: GPL-3.0-or-later
// The start-up services an application opens (appletOE, apm, set, acc:u0, lm), driven through
// libnx's IPC client code in the order libnx's appletInitialize / accountInitialize use them, with
// the argument layouts of libnx's applet.c, apm.c, set.c and acc.c. Runs against NEXUS's kernel
// and services in tests/test_ipc_harness.cpp (default HostConfig: en-US, region 1, handheld, one
// user "NEXUS").
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "switch/sf/service.h"
#include "switch/sf/tipc.h"

Handle nx_connect_sm(void);
u64 nx_buffer(void);
void nx_read(u64 addr, void* dst, size_t n);
int nx_host_exists(const char* rel);

int nx_shared_read(u32 handle, u64 off, void* dst, size_t n);
static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; printf("FAIL " __VA_ARGS__); printf("\n"); } } while (0)
static void* gbuf(u32 off) { return (void*)(uintptr_t)(nx_buffer() + 0x4000 + off); }

static TipcService g_sm;
static Result get(const char* name, Service* out) {
    u64 n = 0;
    memcpy(&n, name, strlen(name));
    Handle h = 0;
    Result rc = tipcDispatchIn(&g_sm, 1, n, .out_handle_attrs = { SfOutHandleAttr_HipcMove }, .out_handles = &h);
    if (rc == 0) serviceCreate(out, h);
    return rc;
}
static Result session(Service* s, u32 cmd, Service* out) { return serviceDispatch(s, cmd, .out_num_objects = 1, .out_objects = out); }

int nx_boot_tests(void) {
    tipcCreate(&g_sm, nx_connect_sm());
    tipcDispatch(&g_sm, 0, .in_send_pid = true);

    // ---- apm (libnx opens it first for applications) ----
    Service apm, apm_s;
    CHECK(get("apm", &apm) == 0 && session(&apm, 0, &apm_s) == 0, "apm OpenSession");
    u32 mode = 9;
    CHECK(serviceDispatchOut(&apm, 1, mode) == 0 && mode == 0, "apm GetPerformanceMode (handheld: normal)");
    u32 normal = 0, boost = 1, first = 0, second = 0;
    CHECK(serviceDispatchInOut(&apm_s, 1, normal, first) == 0 && first == 0x20003 && serviceDispatchInOut(&apm_s, 1, boost, second) == 0 && second == 0x10001, "the configurations before a program chooses one");
    const struct { u32 mode, conf; } pc = { 0, 0x92220008 };
    u32 conf = 0;
    CHECK(serviceDispatchIn(&apm_s, 0, pc) == 0 && serviceDispatchInOut(&apm_s, 1, pc.mode, conf) == 0 && conf == 0x92220008, "apm Set/GetPerformanceConfiguration");

    // ---- appletOE, as appletInitialize does it ----
    Service oe, proxy, funcs, creator, common, self, window, audio, display, debug;
    CHECK(get("appletOE", &oe) == 0 && serviceConvertToDomain(&oe) == 0, "appletOE as a domain");
    u64 pid_placeholder = 0;
    Result rc = serviceDispatchIn(&oe, 0, pid_placeholder, .in_send_pid = true, .in_num_handles = 1, .in_handles = { 0xFFFF8001 },
                                  .out_num_objects = 1, .out_objects = &proxy);
    CHECK(rc == 0, "OpenApplicationProxy (0x%x)", rc);
    CHECK(session(&proxy, 20, &funcs) == 0 && session(&proxy, 11, &creator) == 0 && session(&proxy, 0, &common) == 0 &&
          session(&proxy, 1, &self) == 0 && session(&proxy, 2, &window) == 0, "proxy sub-interfaces");
    u64 aruid = 0;
    CHECK(serviceDispatchOut(&window, 1, aruid) == 0 && aruid != 0, "GetAppletResourceUserId");
    CHECK(session(&proxy, 3, &audio) == 0 && session(&proxy, 4, &display) == 0 && session(&proxy, 1000, &debug) == 0, "audio/display/debug controllers");
    Handle tick_ev = 0, msg_ev = 0;
    CHECK(serviceDispatch(&self, 91, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &tick_ev) == 0 && tick_ev, "GetAccumulatedSuspendedTickChangedEvent");
    CHECK(serviceDispatch(&common, 0, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &msg_ev) == 0 && msg_ev, "GetEventHandle");
    u8 focus = 0;
    CHECK(serviceDispatchOut(&common, 9, focus) == 0 && focus == 1, "GetCurrentFocusState: in focus");
    u32 msg = 0;
    CHECK(serviceDispatchOut(&common, 1, msg) == 0 && msg == 15, "first message: FocusStateChanged (%u)", msg);
    CHECK(serviceDispatchOut(&common, 1, msg) == 0x680, "no more messages: 0x680 (as libnx expects)");
    u8 opmode = 9;
    CHECK(serviceDispatchOut(&common, 5, opmode) == 0 && opmode == 0, "GetOperationMode: handheld");
    struct { s32 w, h; } res = {0, 0};
    CHECK(serviceDispatchOut(&common, 60, res) == 0 && res.w == 1280 && res.h == 720, "GetDefaultDisplayResolution 1280x720 handheld");
    bool flag = true;
    CHECK(serviceDispatchIn(&self, 11, flag) == 0 && serviceDispatchIn(&self, 12, flag) == 0 && serviceDispatchIn(&self, 16, flag) == 0, "ISelfController notification settings");
    u64 lang = 0;
    CHECK(serviceDispatchOut(&funcs, 21, lang) == 0 && !memcmp(&lang, "en-US", 5), "GetDesiredLanguage en-US");
    float vol = 0;
    CHECK(serviceDispatchOut(&audio, 1, vol) == 0 && vol == 1.0f, "GetMainAppletExpectedMasterVolume");

    // ---- launch parameter: preselected user, read through IStorage / IStorageAccessor ----
    Service st, acc;
    u32 kind = 2;
    CHECK(serviceDispatchIn(&funcs, 1, kind, .out_num_objects = 1, .out_objects = &st) == 0, "PopLaunchParameter(PreselectedUser)");
    CHECK(session(&st, 0, &acc) == 0, "IStorage::Open");
    s64 ssize = 0;
    CHECK(serviceDispatchOut(&acc, 0, ssize) == 0 && ssize == 0x88, "IStorageAccessor::GetSize 0x88");
    s64 off = 0;
    rc = serviceDispatchIn(&acc, 11, off, .buffer_attrs = { SfBufferAttr_HipcAutoSelect | SfBufferAttr_Out }, .buffers = { { gbuf(0), 0x88 } });
    u8 sd[0x88];
    nx_read(nx_buffer() + 0x4000, sd, sizeof sd);
    u32 magic = 0;
    memcpy(&magic, sd, 4);
    u64 puid[2];
    memcpy(puid, sd + 8, 16);
    CHECK(rc == 0 && magic == 0xC79497CA && sd[4] == 1 && (puid[0] | puid[1]), "preselected-user storage (as libnx's accountInitialize reads it)");
    serviceClose(&acc);
    serviceClose(&st);
    CHECK(serviceDispatchIn(&funcs, 1, kind, .out_num_objects = 1, .out_objects = &st) == 0x480, "second pop: no data (0x480)");
    // a storage made by the application, written and read back through auto-select buffers
    Service mine, macc;
    s64 msize = 64;
    CHECK(serviceDispatchIn(&creator, 10, msize, .out_num_objects = 1, .out_objects = &mine) == 0 && session(&mine, 0, &macc) == 0, "CreateStorage");
    CHECK(serviceDispatchIn(&macc, 10, off, .buffer_attrs = { SfBufferAttr_HipcAutoSelect | SfBufferAttr_In }, .buffers = { { gbuf(0x200), 16 } }) == 0, "IStorageAccessor::Write");
    s64 last = 56;
    CHECK(serviceDispatchIn(&macc, 10, last, .buffer_attrs = { SfBufferAttr_HipcAutoSelect | SfBufferAttr_In }, .buffers = { { gbuf(0x200), 16 } }) == 0x3EE80, "writing past the end: 2128-0503");
    CHECK(serviceDispatchIn(&macc, 11, last, .buffer_attrs = { SfBufferAttr_HipcAutoSelect | SfBufferAttr_Out }, .buffers = { { gbuf(0x200), 16 } }) == 0x3EE80, "and reading");

    // ---- acc:u0 ----
    Service accs, prof;
    CHECK(get("acc:u0", &accs) == 0 && serviceDispatchIn(&accs, 140, pid_placeholder, .in_send_pid = true) == 0, "acc:u0 InitializeApplicationInfo");
    s32 count = 0;
    CHECK(serviceDispatchOut(&accs, 0, count) == 0 && count == 1, "GetUserCount");
    rc = serviceDispatch(&accs, 2, .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_Out }, .buffers = { { gbuf(0x400), 16 * 8 } });
    u64 users[16];
    nx_read(nx_buffer() + 0x4400, users, sizeof users);
    CHECK(rc == 0 && users[0] == puid[0] && users[1] == puid[1] && users[2] == 0 && users[3] == 0, "ListAllUsers: the preselected user, then empty slots");
    struct { u64 a, b; } uid = { puid[0], puid[1] };
    CHECK(serviceDispatchIn(&accs, 5, uid, .out_num_objects = 1, .out_objects = &prof) == 0, "GetProfile");
    struct { u64 uid[2]; u64 ts; char nick[0x20]; } base;
    memset(&base, 0, sizeof base);
    rc = serviceDispatchOut(&prof, 0, base, .buffer_attrs = { SfBufferAttr_FixedSize | SfBufferAttr_HipcPointer | SfBufferAttr_Out }, .buffers = { { gbuf(0x800), 0x80 } });
    CHECK(rc == 0 && base.uid[0] == puid[0] && !strcmp(base.nick, "NEXUS"), "IProfile::Get (ProfileBase + UserData)");
    u32 isz = 0, got = 0;
    CHECK(serviceDispatchOut(&prof, 10, isz) == 0 && isz == 1234, "IProfile::GetImageSize: the user's own picture");
    rc = serviceDispatchOut(&prof, 11, got, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out }, .buffers = { { gbuf(0x1000), 0x4000 } });
    u8 jpg[3];
    nx_read(nx_buffer() + 0x5000, jpg, 3);
    CHECK(rc == 0 && got == isz && jpg[0] == 0xFF && jpg[1] == 0xD8 && jpg[2] == 0xFF, "IProfile::LoadImage returns a JPEG");
    // EnsureSaveData creates the account save of the current program
    CHECK(serviceDispatchIn(&funcs, 20, uid) == 0, "EnsureSaveData");
    char path[200];
    snprintf(path, sizeof path, "save/1/0100000000001234/1_%016llx%016llx_0000000000000000_0/committed", (unsigned long long)puid[1], (unsigned long long)puid[0]);
    CHECK(nx_host_exists(path), "EnsureSaveData created %s", path);

    // ---- set / lm ----
    Service set, lm, logger;
    u64 code = 0;
    CHECK(get("set", &set) == 0 && serviceDispatchOut(&set, 0, code) == 0 && !memcmp(&code, "en-US", 5), "set GetLanguageCode");
    s32 total = 0;
    rc = serviceDispatchOut(&set, 5, total, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out }, .buffers = { { gbuf(0x2000), 8 * 18 } });
    u64 codes[18];
    nx_read(nx_buffer() + 0x6000, codes, sizeof codes);
    CHECK(rc == 0 && total == 18 && !memcmp(&codes[0], "ja", 2) && !memcmp(&codes[1], "en-US", 5) && !memcmp(&codes[17], "pt-BR", 5), "GetAvailableLanguageCodes2");
    u32 lid = 12;
    CHECK(serviceDispatchInOut(&set, 2, lid, code) == 0 && !memcmp(&code, "en-GB", 5), "MakeLanguageCode(12) en-GB");
    s32 region = 0;
    CHECK(serviceDispatchOut(&set, 4, region) == 0 && region == 1, "GetRegionCode");
    CHECK(get("lm", &lm) == 0 && serviceDispatchIn(&lm, 0, pid_placeholder, .in_send_pid = true, .out_num_objects = 1, .out_objects = &logger) == 0, "lm OpenLogger");
    CHECK(serviceDispatch(&logger, 0, .buffer_attrs = { SfBufferAttr_HipcAutoSelect | SfBufferAttr_In }, .buffers = { { gbuf(0), 32 } }) == 0, "ILogger::Log");

    // ---- time:u (UTC device; clocks follow the host's UTC clock) ----
    Service tm, uclock, steady, tz;
    CHECK(get("time:u", &tm) == 0 && session(&tm, 0, &uclock) == 0 && session(&tm, 2, &steady) == 0 && session(&tm, 3, &tz) == 0, "time:u clocks and time zone service");
    s64 now = 0;
    const s64 host_now = (s64)time(NULL);
    CHECK(serviceDispatchOut(&uclock, 0, now) == 0 && now >= host_now - 5 && now <= host_now + 5, "GetCurrentTime follows the host UTC clock");
    struct { s64 offset; s64 tp; u8 src[16]; } ctx;
    struct { s64 tp; u8 src[16]; } stp;
    CHECK(serviceDispatchOut(&uclock, 2, ctx) == 0 && serviceDispatchOut(&steady, 0, stp) == 0 && !memcmp(ctx.src, stp.src, 16) &&
          ctx.offset + stp.tp >= now - 5 && ctx.offset + stp.tp <= now + 5, "system clock context + steady time point = current time");
    char loc[0x24] = {0};
    CHECK(serviceDispatchOut(&tz, 0, loc) == 0 && !strcmp(loc, "UTC"), "GetDeviceLocationName UTC");
    struct { u16 year; u8 month, day, hour, minute, second, pad; } cal;
    struct { u32 wday, yday; char name[8]; u32 dst; s32 offset; } info;
    struct { u8 cal[8]; u8 info[0x18]; } co;
    s64 leap = 951782400 + 3723; // 2000-02-29 01:02:03 UTC
    CHECK(serviceDispatchInOut(&tz, 101, leap, co) == 0, "ToCalendarTimeWithMyRule");
    memcpy(&cal, co.cal, 8);
    memcpy(&info, co.info, sizeof info);
    CHECK(cal.year == 2000 && cal.month == 2 && cal.day == 29 && cal.hour == 1 && cal.minute == 2 && cal.second == 3 && info.wday == 2 && info.yday == 59 &&
          !strcmp(info.name, "UTC") && info.offset == 0, "2000-02-29 01:02:03 Tuesday, day 59 of the year");
    s64 epoch = -1;
    CHECK(serviceDispatchInOut(&tz, 101, epoch, co) == 0 && !memcmp(co.cal, "\xb1\x07\x0c\x1f\x17\x3b\x3b", 7), "1969-12-31 23:59:59 for -1");
    s32 cnt = 0;
    rc = serviceDispatchInOut(&tz, 202, cal, cnt, .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_Out }, .buffers = { { gbuf(0x3000), 8 } });
    s64 back = 0;
    nx_read(nx_buffer() + 0x7000, &back, 8);
    CHECK(rc == 0 && cnt == 1 && back == leap, "ToPosixTimeWithMyRule round trip (%lld)", (long long)back);
    char utc[0x24] = "UTC";
    rc = serviceDispatchIn(&tz, 4, utc, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out }, .buffers = { { gbuf(0x8000), 0x4000 } });
    CHECK(rc == 0, "LoadTimeZoneRule(UTC)");
    rc = serviceDispatchInOut(&tz, 100, leap, co, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In }, .buffers = { { gbuf(0x8000), 0x4000 } });
    CHECK(rc == 0 && !memcmp(co.cal, "\xd0\x07\x02\x1d\x01\x02\x03", 7), "ToCalendarTime with the loaded rule");

    // the shared memory that games read the clocks from (as libnx's time.c does), and a snapshot of all of them
    Handle shm = 0;
    u8 page[0x110];
    CHECK(serviceDispatch(&tm, 20, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &shm) == 0 && nx_shared_read(shm, 0, page, sizeof page), "GetSharedMemoryNativeHandle");
    struct { s64 base; u8 src[16]; } st0;
    struct { s64 offset; s64 tp; u8 src[16]; } local, network;
    memcpy(&st0, page + 8 + (*(u32*)page & 1) * sizeof st0, sizeof st0);
    memcpy(&local, page + 0x38 + 8 + (*(u32*)(page + 0x38) & 1) * sizeof local, sizeof local);
    memcpy(&network, page + 0x80 + 8 + (*(u32*)(page + 0x80) & 1) * sizeof network, sizeof network);
    CHECK(!memcmp(st0.src, local.src, 16) && !memcmp(st0.src, stp.src, 16) && !memcmp(&local, &ctx, sizeof local) && !memcmp(&local, &network, sizeof local), "one source, the same contexts");
    const s64 shared_now = local.offset + st0.base / 1000000000; // (a few ticks have passed since tick 0)
    CHECK(shared_now >= host_now - 60 && shared_now <= host_now + 60 && st0.base > 0, "the time from the shared memory (%lld)", (long long)shared_now);
    u8 type = 1, snap[0xD0], snap2[0xD0];
    for (int k = 0; k < 2; ++k)
        CHECK(serviceDispatchIn(&tm, 400, type, .buffer_attrs = { SfBufferAttr_FixedSize | SfBufferAttr_HipcPointer | SfBufferAttr_Out }, .buffers = { { gbuf(0x3000 + 0x100 * k), 0xD0 } }) == 0, "GetClockSnapshot");
    nx_read(nx_buffer() + 0x7000, snap, sizeof snap);
    nx_read(nx_buffer() + 0x7100, snap2, sizeof snap2);
    s64 snap_time = 0, span = -1, moved = -1;
    memcpy(&snap_time, snap + 0x40, 8);
    memcpy(&cal, snap + 0x50, 8);
    CHECK(snap_time >= host_now - 5 && snap_time <= host_now + 5 && !memcmp(snap, &ctx, 0x20) && !memcmp(snap + 0x98, stp.src, 16) && !strcmp((char*)snap + 0xA8, "UTC") && snap[0xCD] == 1, "the snapshot's fields");
    serviceDispatchInOut(&tz, 101, snap_time, co);
    CHECK(!memcmp(co.cal, snap + 0x50, 8) && !memcmp(co.cal, snap + 0x58, 8) && !memcmp(co.info, snap + 0x60, 0x18) && !memcmp(co.info, snap + 0x78, 0x18), "its calendars");
    for (u32 cmd = 500; cmd < 502; ++cmd)
        rc = serviceDispatchOut(&tm, cmd, *(cmd == 500 ? &moved : &span), .buffer_attrs = { SfBufferAttr_FixedSize | SfBufferAttr_HipcPointer | SfBufferAttr_In, SfBufferAttr_FixedSize | SfBufferAttr_HipcPointer | SfBufferAttr_In },
                                .buffers = { { gbuf(0x3000), 0xD0 }, { gbuf(0x3100), 0xD0 } });
    CHECK(rc == 0 && moved == 0 && span >= 0 && span <= 5000000000ll, "the time between two snapshots");
    char paris[0x24] = "Europe/Paris", nowhere[0x24] = "Europe/Atlantis";
    CHECK(serviceDispatchIn(&tz, 4, nowhere, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out }, .buffers = { { gbuf(0x8000), 0x4000 } }) == MAKERESULT(116, 989), "a zone that does not exist");
    if (access("/usr/share/zoneinfo/Europe/Paris", R_OK) == 0) {
        rc = serviceDispatchIn(&tz, 4, paris, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out }, .buffers = { { gbuf(0x8000), 0x4000 } });
        const s64 summer = 1783252800; // 2026-07-05 12:00:00 UTC
        rc |= serviceDispatchInOut(&tz, 100, summer, co, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In }, .buffers = { { gbuf(0x8000), 0x4000 } });
        memcpy(&cal, co.cal, 8); memcpy(&info, co.info, sizeof info);
        CHECK(rc == 0 && cal.hour == 14 && !strcmp(info.name, "CEST") && info.dst == 1 && info.offset == 7200, "a summer day in Paris");
    }

    printf("start-up services vs libnx client: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
