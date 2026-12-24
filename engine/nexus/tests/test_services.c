// SPDX-License-Identifier: GPL-3.0-or-later
// The services of offline_services.cpp, content_services.cpp and applets.cpp through libnx's IPC client,
// with the argument layouts of libnx's sources: the network as a console in airplane mode shows it,
// sockets, friends, play reports, delivered content, parental controls; add-on content, shared fonts,
// modules loaded at run time (ldr:ro), the media clock, screenshots, NFC, a fatal error; the library
// applets (keyboard with the game's text check, error message, player and controller select), the rest of
// am, set:sys and acc. Kernel side: test_ipc_harness.cpp, whose configuration has two add-ons, fonts of
// known bytes and an album folder.
#include <stdio.h>
#include <string.h>

#include "switch/sf/service.h"
#include "switch/sf/tipc.h"

Handle nx_connect_sm(void);
u64 nx_buffer(void);
void nx_read(u64 addr, void* dst, size_t n);
void nx_write(u64 addr, const void* src, size_t n);
int nx_event_signaled(u32 handle);
int nx_shared_read(u32 handle, u64 off, void* dst, size_t n);
void nx_advance_ms(u64 ms);
int nx_host_count(const char* rel);
int nx_mapping(u64 addr, u32* perm, u32* state); // the page's permission (1 R, 2 W, 4 X) and memory state type; 0: not mapped
void nx_sha256(const void* p, size_t n, u8 out[32]);
u32 nx_transfer_memory_at(u64 heap_offset, u64 size);
u64 nx_heap(void);
void nx_dialogs(int on);                         // the front end shows dialogs (1) or not (0)
int nx_dialog(char* text, size_t n);             // the dialog waiting: 0 none, 1 keyboard, 2 error; its text
void nx_answer(int ok, const char* text);
int nx_exit_requested(void);
int nx_next_program(char* left, size_t n);
void nx_go_on(void);
int nx_dialog_closed(void);
u32 nx_code_memory(u64 heap_offset, u64 size);
size_t nx_jit_plugin(u64 heap_offset);
u64 nx_call(u64 function);
const void* nx_mii_slot(int i); // of the Mii database that the harness made

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
#define GAP 0xF601u
#define RES(m, d) ((u32)(m) | (u32)(d) << 9)
static u64 gaddr(u32 off) { return nx_buffer() + 0x10000 + off; }
static void* gbuf(u32 off) { return (void*)(uintptr_t)gaddr(off); }
#define OUTBUF SfBufferAttr_HipcAutoSelect | SfBufferAttr_Out
#define INBUF SfBufferAttr_HipcAutoSelect | SfBufferAttr_In
#define OUTMAP SfBufferAttr_HipcMapAlias | SfBufferAttr_Out
#define INMAP SfBufferAttr_HipcMapAlias | SfBufferAttr_In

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
static Result event(Service* s, u32 cmd, Handle* h) { return serviceDispatch(s, cmd, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = h); }
static Result out32(Service* s, u32 cmd, u32* v) { return serviceDispatchOut(s, cmd, *v); }
static Result out8(Service* s, u32 cmd, u8* v) { return serviceDispatchOut(s, cmd, *v); }

static void network(void) {
    Service nifm, general, req, bsd, dns, ssl, ctx, con;
    const u64 zero = 0;
    CHECK(get("nifm:u", &nifm) == 0 && serviceConvertToDomain(&nifm) == 0 && serviceDispatchIn(&nifm, 5, zero, .in_send_pid = true, .out_num_objects = 1, .out_objects = &general) == 0, "nifm:u CreateGeneralService");
    struct { u8 type, strength, state; } st;
    CHECK(serviceDispatchOut(&general, 18, st) == RES(110, 1111), "GetInternetConnectionStatus: no network");
    u8 on = 9;
    CHECK(out8(&general, 17, &on) == 0 && on == 0, "wireless communication is off");
    const s32 kind = 2;
    CHECK(serviceDispatchIn(&general, 4, kind, .out_num_objects = 1, .out_objects = &req) == 0, "CreateRequest");
    Handle ev[2] = {0, 0};
    CHECK(serviceDispatch(&req, 2, .out_handle_attrs = { SfOutHandleAttr_HipcCopy, SfOutHandleAttr_HipcCopy }, .out_handles = ev) == 0 && ev[0] && ev[1] && !nx_event_signaled(ev[0]), "GetSystemEventReadableHandles");
    u32 state = 9;
    CHECK(serviceDispatch(&req, 4) == 0 && nx_event_signaled(ev[0]) && out32(&req, 0, &state) == 0 && state == 1 && serviceDispatch(&req, 1) == RES(110, 1111), "a submitted request is refused at once (state %u)", state);

    // ---- sockets ----
    CHECK(get("bsd:u", &bsd) == 0, "bsd:u");
    struct { u32 config[8]; u64 pid, size; } init = {{1}, 0, 0x1000};
    u64 pid = 9;
    CHECK(serviceDispatchInOut(&bsd, 0, init, pid, .in_send_pid = true, .in_num_handles = 1, .in_handles = { 0xFFFF8001 }) == 0 && !pid, "RegisterClient: no error number");
    struct { s32 a, b, c; } in = {2, 1, 6};
    struct { s32 ret, err; } r;
    CHECK(serviceDispatchInOut(&bsd, 2, in, r) == 0 && r.ret == 0, "socket (%d, %d)", r.ret, r.err);
    CHECK(serviceDispatchInOut(&bsd, 2, in, r) == 0 && r.ret == 1, "another (%d)", r.ret);
    const u8 any[16] = {16, 2, 0x12, 0x34};
    nx_write(gaddr(0), any, 16);
    const s32 fd = 1, bad = 77;
    CHECK(serviceDispatchInOut(&bsd, 13, fd, r, .buffer_attrs = { INBUF }, .buffers = { { gbuf(0), 16 } }) == 0 && r.ret == 0, "bind");
    struct { s32 ret, err; u32 len; } rl;
    u8 back[16];
    CHECK(serviceDispatchInOut(&bsd, 16, fd, rl, .buffer_attrs = { OUTBUF }, .buffers = { { gbuf(0x100), 16 } }) == 0 && rl.ret == 0 && rl.len == 16, "getsockname");
    nx_read(gaddr(0x100), back, 16);
    CHECK(!memcmp(back, any, 16), "the bound address");
    CHECK(serviceDispatchInOut(&bsd, 14, fd, r, .buffer_attrs = { INBUF }, .buffers = { { gbuf(0), 16 } }) == 0 && r.ret == -1 && r.err == 101, "connect: the network is unreachable (%d, %d)", r.ret, r.err);
    struct { s32 fd, level, name; } opt = {1, 0xFFFF, 0x1002};
    const s32 value = 0x8000;
    s32 got = 0;
    nx_write(gaddr(0), &value, 4);
    CHECK(serviceDispatchInOut(&bsd, 21, opt, r, .buffer_attrs = { INBUF }, .buffers = { { gbuf(0), 4 } }) == 0 && r.ret == 0 &&
          serviceDispatchInOut(&bsd, 17, opt, rl, .buffer_attrs = { OUTBUF }, .buffers = { { gbuf(0x100), 4 } }) == 0 && rl.ret == 0 && rl.len == 4, "setsockopt, getsockopt");
    nx_read(gaddr(0x100), &got, 4);
    CHECK(got == value, "the option comes back (%x)", got);
    in.a = 1; in.b = 4; in.c = 0x800;
    CHECK(serviceDispatchInOut(&bsd, 20, in, r) == 0 && r.ret == 0, "fcntl F_SETFL");
    in.b = 3;
    CHECK(serviceDispatchInOut(&bsd, 20, in, r) == 0 && r.ret == 0x800, "fcntl F_GETFL (%x)", r.ret);
    CHECK(serviceDispatchInOut(&bsd, 26, fd, r) == 0 && r.ret == 0 && serviceDispatchInOut(&bsd, 26, fd, r) == 0 && r.ret == -1 && r.err == 9, "close, and once more");
    CHECK(serviceDispatchInOut(&bsd, 14, bad, r) == 0 && r.ret == -1 && r.err == 9, "a socket that is not open");
    // a counter that wakes a thread up (EventFd)
    const struct { u32 flags, pad; u64 start; } event = {4, 0, 0};
    CHECK(serviceDispatchInOut(&bsd, 31, event, r) == 0 && r.ret == 1 && r.err == 0, "EventFd (%d, %d)", r.ret, r.err);
    struct { s32 fd; s16 want, is; } wait[2] = {{0, 1, 9}, {1, 1, 9}};
    const struct { u32 count; s32 ms; } poll = {2, 0};
    u64 add = 5;
#define POLL() (nx_write(gaddr(0x100), wait, sizeof wait), serviceDispatchInOut(&bsd, 6, poll, r, .buffer_attrs = { INBUF, OUTBUF }, .buffers = { { gbuf(0x100), sizeof wait }, { gbuf(0x100), sizeof wait } }) == 0 ? (nx_read(gaddr(0x100), wait, sizeof wait), r.ret) : -9)
    CHECK(POLL() == 0 && !wait[1].is, "nothing yet");
    CHECK(serviceDispatchInOut(&bsd, 25, fd, r, .buffer_attrs = { OUTBUF }, .buffers = { { gbuf(0x100), 8 } }) == 0 && r.ret == -1 && r.err == 11, "an empty counter (%d, %d)", r.ret, r.err);
    nx_write(gaddr(0), &add, 8);
    CHECK(serviceDispatchInOut(&bsd, 24, fd, r, .buffer_attrs = { INBUF }, .buffers = { { gbuf(0), 8 } }) == 0 && r.ret == 8 && serviceDispatchInOut(&bsd, 24, fd, r, .buffer_attrs = { INBUF }, .buffers = { { gbuf(0), 8 } }) == 0 && r.ret == 8, "write");
    CHECK(POLL() == 1 && wait[1].is == 1 && !wait[0].is, "it can be read (%d)", r.ret);
    u8 set[0x80] = {3};
    const struct { s32 n, pad; u64 time[2]; u8 forever, pad2[7]; } sel = {2, 0, {0, 0}, 0, {0}};
    nx_write(gaddr(0x200), set, sizeof set);
    CHECK(serviceDispatchInOut(&bsd, 5, sel, r, .buffer_attrs = { INBUF, INBUF, INBUF, OUTBUF, OUTBUF, OUTBUF }, .buffers = { { gbuf(0x200), sizeof set }, { NULL, 0 }, { NULL, 0 }, { gbuf(0x200), sizeof set }, { NULL, 0 }, { NULL, 0 } }) == 0 && r.ret == 1, "select (%d)", r.ret);
    nx_read(gaddr(0x200), set, sizeof set);
    CHECK(set[0] == 2, "names it (%x)", set[0]);
    CHECK(serviceDispatchInOut(&bsd, 25, fd, r, .buffer_attrs = { OUTBUF }, .buffers = { { gbuf(0x100), 8 } }) == 0 && r.ret == 8, "read");
    nx_read(gaddr(0x100), &add, 8);
    CHECK(add == 10 && POLL() == 0, "both writes at once, and empty again (%llu)", (unsigned long long)add);
    CHECK(serviceDispatchInOut(&bsd, 26, fd, r) == 0 && r.ret == 0, "closed");
    struct { u32 nsd, cancel; u64 pid; } q = {0, 0, 0};
    struct { s32 v[3]; } a;
    CHECK(get("sfdnsres", &dns) == 0, "sfdnsres");
    static const char host[] = "example.com";
    nx_write(gaddr(0), host, sizeof host);
    CHECK(serviceDispatchInOut(&dns, 6, q, a, .in_send_pid = true, .buffer_attrs = { INMAP, INMAP, INMAP, OUTMAP }, .buffers = { { gbuf(0), sizeof host }, { NULL, 0 }, { NULL, 0 }, { gbuf(0x200), 0x100 } }) == 0 && a.v[0] == 0 && a.v[1] == 2 && a.v[2] == 0,
          "getaddrinfo: EAI_AGAIN (%d %d %d)", a.v[0], a.v[1], a.v[2]);
    CHECK(serviceDispatchInOut(&dns, 2, q, a, .in_send_pid = true, .buffer_attrs = { INMAP, OUTMAP }, .buffers = { { gbuf(0), sizeof host }, { gbuf(0x200), 0x100 } }) == 0 && a.v[0] == 2 && a.v[2] == 0, "gethostbyname: TRY_AGAIN");
    struct { u32 version; u64 pid; } sv = {0x10000, 0};
    CHECK(get("ssl", &ssl) == 0 && serviceDispatchIn(&ssl, 0, sv, .in_send_pid = true, .out_num_objects = 1, .out_objects = &ctx) == 0 && session(&ctx, 2, &con) == 0, "ssl: a context and a connection");
}

static void online(void) {
    Service f, fs, fn, p, b, bs, bp, l, lu, pc, pcs;
    u32 n = 9;
    CHECK(get("friend:u", &f) == 0 && session(&f, 0, &fs) == 0, "friend:u");
    struct { s32 offset; u32 pad; u64 uid[2]; u64 filter[2]; u64 pid; } q = {0};
    CHECK(serviceDispatchInOut(&fs, 10101, q, n, .in_send_pid = true, .buffer_attrs = { OUTMAP }, .buffers = { { gbuf(0), 0x2000 } }) == 0 && n == 0, "GetFriendList: nobody (%u)", n);
    const u64 uid[2] = {1, 2};
    CHECK(serviceDispatchIn(&f, 1, uid, .out_num_objects = 1, .out_objects = &fn) == 0 && serviceDispatch(&fn, 2) == RES(124, 15), "no friend notification");
    CHECK(get("prepo:u", &p) == 0, "prepo:u");
    const u64 pid = 0;
    CHECK(serviceDispatchIn(&p, 10104, pid, .in_send_pid = true, .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_In, INMAP }, .buffers = { { gbuf(0), 16 }, { gbuf(0x100), 64 } }) == 0, "SaveReport");
    CHECK(get("bcat:u", &b) == 0 && serviceDispatchIn(&b, 0, pid, .in_send_pid = true, .out_num_objects = 1, .out_objects = &bs) == 0 && session(&bs, 10100, &bp) == 0, "bcat: RequestSyncDeliveryCache");
    Handle ev = 0;
    CHECK(event(&bp, 0, &ev) == 0 && nx_event_signaled(ev), "its progress event is signalled");
    CHECK(serviceDispatch(&bp, 1, .buffer_attrs = { SfBufferAttr_FixedSize | SfBufferAttr_HipcPointer | SfBufferAttr_Out }, .buffers = { { gbuf(0), 0x200 } }) == 0, "GetImpl");
    u32 im[2];
    nx_read(gaddr(0), im, 8);
    CHECK(im[0] == 9 && im[1] == RES(110, 1111), "done, without a connection (%u, %x)", im[0], im[1]);
    CHECK(serviceDispatchIn(&b, 1, pid, .in_send_pid = true, .out_num_objects = 1, .out_objects = &bs) == 0 &&
          serviceDispatchOut(&bs, 10, n, .buffer_attrs = { OUTMAP }, .buffers = { { gbuf(0), 0x100 } }) == 0 && n == 0, "no delivered directory");
    CHECK(get("ldn:u", &l) == 0 && session(&l, 0, &lu) == 0 && serviceDispatchIn(&lu, 400, pid, .in_send_pid = true) == RES(203, 23), "ldn: airplane mode");
    CHECK(get("pctl", &pc) == 0 && serviceDispatchIn(&pc, 0, pid, .in_send_pid = true, .out_num_objects = 1, .out_objects = &pcs) == 0, "pctl");
    u8 r = 9;
    CHECK(serviceDispatch(&pcs, 1001) == 0 && out8(&pcs, 1031, &r) == 0 && r == 0, "no parental restriction");
}

static void content(void) {
    Service a, pl, mm, su, nfp, u, fatal, audin, fsp, st;
    const u64 pid = 0;
    u32 n = 9;
    CHECK(get("aoc:u", &a) == 0 && serviceDispatchInOut(&a, 2, pid, n, .in_send_pid = true) == 0 && n == 2, "CountAddOnContent (%u)", n);
    struct { u32 offset, count; u64 pid; } q = {1, 8, 0};
    CHECK(serviceDispatchInOut(&a, 3, q, n, .in_send_pid = true, .buffer_attrs = { OUTMAP }, .buffers = { { gbuf(0), 32 } }) == 0 && n == 1, "ListAddOnContent from the second (%u)", n);
    u32 index = 0;
    nx_read(gaddr(0), &index, 4);
    CHECK(index == 5, "its index (%u)", index);
    u64 base = 0;
    CHECK(serviceDispatchInOut(&a, 5, pid, base, .in_send_pid = true) == 0 && base == 0x0100000000001000ull, "GetAddOnContentBaseId (%llx)", (unsigned long long)base);
    CHECK(get("fsp-srv", &fsp) == 0, "fsp-srv");
    struct { u8 storage; u8 pad[7]; u64 id; } data = {2, {0}, base + 5};
    CHECK(serviceDispatchIn(&fsp, 202, data, .out_num_objects = 1, .out_objects = &st) == 0, "OpenDataStorageByDataId: the add-on");
    s64 size = 0;
    CHECK(serviceDispatchOut(&st, 4, size) == 0 && size == 0x105, "its size (%llx)", (unsigned long long)size);
    data.id = base + 6;
    CHECK(serviceDispatchIn(&fsp, 202, data, .out_num_objects = 1, .out_objects = &st) == RES(2, 1002), "one that is not installed: not found");

    // ---- shared fonts: type t is 0x100 + t bytes of value 0x40 + t; type 2 is missing ----
    CHECK(get("pl:u", &pl) == 0, "pl:u");
    Handle h = 0;
    CHECK(serviceDispatch(&pl, 4, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &h) == 0 && h, "the shared memory");
    int wrong = 0;
    for (u32 t = 0; t < 6; ++t) {
        u32 state = 0, bytes = 0, at = 0;
        u8 px[0x106] = {0};
        const u32 real = t == 2 ? 0 : t;
        wrong += serviceDispatchIn(&pl, 0, t) != 0 || serviceDispatchInOut(&pl, 1, t, state) != 0 || state != 1 || serviceDispatchInOut(&pl, 2, t, bytes) != 0 || bytes != 0x100 + real ||
                 serviceDispatchInOut(&pl, 3, t, at) != 0 || !nx_shared_read(h, at, px, bytes) || px[0] != 0x40 + real || px[bytes - 1] != 0x40 + real;
    }
    CHECK(!wrong, "each font is where it is said to be (%d wrong)", wrong);
    u64 lang = 0;
    memcpy(&lang, "ko", 2);
    struct { u8 loaded; s32 count; } o = {0, 0};
    CHECK(serviceDispatchInOut(&pl, 5, lang, o, .buffer_attrs = { OUTMAP, OUTMAP, OUTMAP }, .buffers = { { gbuf(0), 24 }, { gbuf(0x40), 24 }, { gbuf(0x80), 24 } }) == 0 && o.loaded && o.count == 6, "GetSharedFontInOrderOfPriority (%u, %d)", o.loaded, o.count);
    nx_read(gaddr(0), &n, 4);
    CHECK(n == 4, "Korean first (%u)", n);

    // ---- the rest ----
    CHECK(get("mm:u", &mm) == 0, "mm:u");
    struct { u32 module, unknown, autoclear; } mi = {5, 8, 0};
    u32 id = 0, hz = 0;
    CHECK(serviceDispatchInOut(&mm, 4, mi, id) == 0 && id, "a clock request");
    struct { u32 id, hz; s32 timeout; } set = {id, 844800000, -1};
    CHECK(serviceDispatchIn(&mm, 6, set) == 0 && serviceDispatchInOut(&mm, 7, id, hz) == 0 && hz == 844800000, "SetAndWait, Get (%u)", hz);
    CHECK(get("caps:su", &su) == 0, "caps:su");
    struct { u32 attr[16]; u32 option; u64 pid; } shot = {{0}, 0, 0};
    u8 entry[0x20];
    CHECK(serviceDispatchInOut(&su, 203, shot, entry, .in_send_pid = true, .buffer_attrs = { INMAP }, .buffers = { { (void*)(uintptr_t)(nx_heap() + 0x300000), 1280 * 720 * 4 } }) == 0 && nx_host_count("album") == 1, "SaveScreenShotEx0 writes a picture (%d)", nx_host_count("album"));
    CHECK(get("nfp:user", &nfp) == 0 && session(&nfp, 0, &u) == 0 && serviceDispatch(&u, 0) == 0 && serviceDispatchOut(&u, 2, n, .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_Out }, .buffers = { { gbuf(0), 64 } }) == RES(115, 64), "nfp: no reader");
    CHECK(get("audin:u", &audin) == 0 && serviceDispatchOut(&audin, 0, n, .buffer_attrs = { OUTMAP }, .buffers = { { gbuf(0), 0x100 } }) == 0 && n == 0, "no microphone");
    struct { u32 result, type; u64 pid; } f = {RES(2, 1), 0, 0};
    CHECK(get("fatal:u", &fatal) == 0 && serviceDispatchIn(&fatal, 1, f, .in_send_pid = true) == GAP, "a fatal error stops the program");
}

// A module of one page each of code, constants and data, and a page of bss, and the NRR that allows it.
static void modules(void) {
    static u8 nro[0x3000], nrr[0x1000];
    Service ro;
    for (size_t i = 0; i < sizeof nro; ++i) nro[i] = (u8)(i * 7 + (i >> 8));
    memcpy(nro + 0x10, "NRO0", 4);
    const u32 h[] = {0x3000, 0, 0, 0x1000, 0x1000, 0x1000, 0x2000, 0x1000, 0x1000}; // size, flags, text, ro, data, bss
    memcpy(nro + 0x18, h, sizeof h);
    memcpy(nrr, "NRR0", 4);
    const u32 list[2] = {0x350, 1};
    memcpy(nrr + 0x340, list, 8);
    nx_sha256(nro, sizeof nro, nrr + 0x350);
    const u64 heap = nx_heap() + 0x680000, at = heap, bss = heap + 0x4000, reg = heap + 0x6000;
    nx_write(at, nro, sizeof nro);
    nx_write(reg, nrr, sizeof nrr);
    const u64 pid = 0;
    u64 base = 0;
    CHECK(get("ldr:ro", &ro) == 0, "ldr:ro");
    const struct { u64 pid, at, size, bss, bss_size; } load = {0, at, sizeof nro, bss, 0x1000};
    CHECK(serviceDispatchInOut(&ro, 0, load, base, .in_send_pid = true) == RES(22, 1031), "LoadNro before Initialize");
    CHECK(serviceDispatchIn(&ro, 4, pid, .in_send_pid = true, .in_num_handles = 1, .in_handles = { 0xFFFF8001 }) == 0, "Initialize");
    CHECK(serviceDispatchInOut(&ro, 0, load, base, .in_send_pid = true) == RES(22, 9), "a module no NRR allows: not authorised");
    const struct { u64 pid, at, size; } r = {0, reg, sizeof nrr};
    CHECK(serviceDispatchIn(&ro, 2, r, .in_send_pid = true) == 0, "LoadNrr");
    CHECK(serviceDispatchInOut(&ro, 0, load, base, .in_send_pid = true) == 0 && base && !(base & 0xFFF), "LoadNro (%llx)", (unsigned long long)base);
    u32 perm[5] = {0}, state[5] = {0};
    for (u32 k = 0; k < 4; ++k) nx_mapping(base + 0x1000 * k, &perm[k], &state[k]);
    nx_mapping(at, &perm[4], &state[4]);
    CHECK(perm[0] == 5 && perm[1] == 1 && perm[2] == 3 && perm[3] == 3 && perm[4] == 0, "code, constants, data, bss; the original is out of reach (%u %u %u %u, %u)", perm[0], perm[1], perm[2], perm[3], perm[4]);
    CHECK(state[0] == 8 && state[2] == 9 && !nx_mapping(base - 0x1000, &perm[0], &state[0]) && !nx_mapping(base + 0x4000, &perm[0], &state[0]), "module memory states (%u, %u), and unmapped pages around", state[0], state[2]);
    static u8 back[0x3000];
    nx_read(base, back, sizeof back);
    CHECK(!memcmp(back, nro, sizeof nro), "the module's bytes");
    u64 again = 0;
    CHECK(serviceDispatchInOut(&ro, 0, load, again, .in_send_pid = true) != 0, "the same module twice");
    const u32 marker = 0x12345678;
    nx_write(base + 0x2100, &marker, 4);
    const struct { u64 pid, at; } un = {0, base};
    CHECK(serviceDispatchIn(&ro, 1, un, .in_send_pid = true) == 0 && !nx_mapping(base, &perm[0], &state[0]) && nx_mapping(at, &perm[4], &state[4]) && perm[4] == 3, "UnloadNro gives the memory back");
    u32 seen = 0;
    nx_read(at + 0x2100, &seen, 4);
    CHECK(seen == marker, "with what the module wrote (%x)", seen);
    CHECK(serviceDispatchIn(&ro, 1, un, .in_send_pid = true) == RES(22, 1028), "UnloadNro twice: not loaded");
    const struct { u64 pid, at; } unr = {0, reg};
    CHECK(serviceDispatchIn(&ro, 3, unr, .in_send_pid = true) == 0 && serviceDispatchIn(&ro, 3, unr, .in_send_pid = true) == RES(22, 1029), "UnloadNrr, twice");
}

static Service proxy, creator, functions, self;
static int storage(Service* out, const void* p, size_t n) {
    Service acc;
    const s64 size = (s64)n, off = 0;
    nx_write(gaddr(0x8000), p, n);
    return serviceDispatchIn(&creator, 10, size, .out_num_objects = 1, .out_objects = out) == 0 && session(out, 0, &acc) == 0 &&
           serviceDispatchIn(&acc, 10, off, .buffer_attrs = { INBUF }, .buffers = { { gbuf(0x8000), n } }) == 0;
}
static size_t storage_read(Service* s, void* p, size_t n) {
    Service acc;
    s64 size = 0;
    const s64 off = 0;
    if (session(s, 0, &acc) || serviceDispatchOut(&acc, 0, size)) return 0;
    if (n > (size_t)size) n = (size_t)size;
    if (serviceDispatchIn(&acc, 11, off, .buffer_attrs = { OUTBUF }, .buffers = { { gbuf(0x8000), n } })) return 0;
    nx_read(gaddr(0x8000), p, n);
    return (size_t)size;
}
static int applet(Service* a, u32 id) { const struct { u32 id, mode; } in = {id, 0}; return serviceDispatchIn(&creator, 0, in, .out_num_objects = 1, .out_objects = a) == 0; }
static int push(Service* a, u32 cmd, const void* p, size_t n) { Service s; return storage(&s, p, n) && serviceDispatch(a, cmd, .in_num_objects = 1, .in_objects = { &s }) == 0; }
static const u32 common[8] = {1, 0x20, 1, 0, 0, 0, 0, 0}; // LibAppletArgs
static void utf16(u8* at, const char* s) { while (*s) { *at++ = (u8)*s++; *at++ = 0; } }
static void ascii(char* out, const u8* u, size_t max) { size_t i = 0; for (; i + 1 < max && (u[2 * i] || u[2 * i + 1]); ++i) out[i] = (char)u[2 * i]; out[i] = 0; }

static void applets(void) {
    Service oe, a, s;
    const u64 pid = 0;
    CHECK(get("appletOE", &oe) == 0 && serviceConvertToDomain(&oe) == 0 && serviceDispatchIn(&oe, 0, pid, .in_send_pid = true, .in_num_handles = 1, .in_handles = { 0xFFFF8001 }, .out_num_objects = 1, .out_objects = &proxy) == 0 &&
          session(&proxy, 11, &creator) == 0 && session(&proxy, 20, &functions) == 0 && session(&proxy, 1, &self) == 0, "appletOE");
    Handle launchable = 0;
    CHECK(event(&self, 9, &launchable) == 0 && nx_event_signaled(launchable), "GetLibraryAppletLaunchableEvent: one may be opened (libnx waits for this first)");
    // ---- player select ----
    static u8 b[0x1100], out[0x2000];
    char text[256];
    memset(b, 0, sizeof b);
    CHECK(applet(&a, 0x10) && push(&a, 100, common, 32) && push(&a, 100, b, 0xA0), "player select, its input");
    Handle state = 0, ready = 0;
    CHECK(event(&a, 0, &state) == 0 && !nx_event_signaled(state) && serviceDispatch(&a, 101) == RES(128, 2), "not finished yet, nothing to pop");
    CHECK(serviceDispatch(&a, 10) == 0 && nx_event_signaled(state) && serviceDispatch(&a, 30) == 0, "started, and finished");
    u64 ret[3] = {9, 0, 0};
    CHECK(session(&a, 101, &s) == 0 && storage_read(&s, ret, sizeof ret) == 0x18 && (u32)ret[0] == 0 && (ret[1] | ret[2]), "it names the user");
    // ---- controller support: one player, handheld ----
    CHECK(applet(&a, 0x0C) && push(&a, 100, common, 32) && push(&a, 100, b, 0x14) && push(&a, 100, b, 0x43C) && serviceDispatch(&a, 10) == 0 && session(&a, 101, &s) == 0, "controller support");
    u32 cr[3] = {9, 9, 9};
    CHECK(storage_read(&s, cr, 12) == 12 && (cr[0] & 0xFF) == 1 && cr[1] == 0x20 && cr[2] == 0, "one player, handheld (%x %x %x)", cr[0], cr[1], cr[2]);
    // ---- keyboard without a front end: the initial text ----
    static u8 cfg[0x4C8], work[0x1000];
    utf16(cfg + 0x24, "Name your boat");
    const u32 max = 12, at = 0x14, n = 5;
    memcpy(cfg + 0x3AC, &max, 4);
    memcpy(cfg + 0x3C0, &at, 4);
    memcpy(cfg + 0x3C4, &n, 4);
    utf16(work + 0x14, "Swift");
    const u64 tmem_at = nx_heap() + 0x690000;
    nx_write(tmem_at, work, sizeof work);
    for (int ui = 0; ui < 2; ++ui) {
        nx_dialogs(ui);
        const Handle tm = nx_transfer_memory_at(0x690000, 0x1000);
        const struct { u8 writable; u8 pad[7]; s64 size; } lend = {1, {0}, 0x1000};
        CHECK(applet(&a, 0x11) && push(&a, 100, common, 32) && push(&a, 100, cfg, sizeof cfg) &&
              serviceDispatchIn(&creator, 11, lend, .in_num_handles = 1, .in_handles = { tm }, .out_num_objects = 1, .out_objects = &s) == 0 && serviceDispatch(&a, 100, .in_num_objects = 1, .in_objects = { &s }) == 0, "keyboard, its configuration and work buffer");
        CHECK(event(&a, 0, &state) == 0 && event(&a, 105, &ready) == 0 && serviceDispatch(&a, 10) == 0, "started");
        if (ui) {
            CHECK(nx_dialog(text, sizeof text) == 1 && !strcmp(text, "Name your boat|Swift|12"), "the front end is asked (%s)", text);
            nx_advance_ms(50);
            CHECK(!nx_event_signaled(state), "and the game goes on meanwhile");
            nx_answer(1, "Boaty \xC3\xA9");
            nx_advance_ms(20);
        }
        CHECK(nx_event_signaled(state) && nx_event_signaled(ready) && session(&a, 101, &s) == 0 && storage_read(&s, out, sizeof out) == 0x7D8, "the answer");
        ascii(text, out + 4, 64);
        CHECK(out[0] == 0 && (ui ? !memcmp(text, "Boaty ", 6) && out[4 + 12] == 0xE9 && out[4 + 13] == 0 : !strcmp(text, "Swift")), "its text (%s)", text);
        svcCloseHandle(tm);
        serviceClose(&s);
        serviceClose(&a);
    }
    // ---- the game checks the text: refused once, then accepted; and the user closing the keyboard ----
    cfg[0x3D0] = 1;
    Handle inter = 0;
    CHECK(applet(&a, 0x11) && push(&a, 100, common, 32) && push(&a, 100, cfg, sizeof cfg) && event(&a, 106, &inter) == 0 && event(&a, 0, &state) == 0 && serviceDispatch(&a, 10) == 0, "keyboard with a text check");
    nx_answer(1, "bad");
    nx_advance_ms(20);
    CHECK(nx_event_signaled(inter) && !nx_event_signaled(state) && session(&a, 104, &s) == 0 && storage_read(&s, out, sizeof out) > 14 && out[8] == 'b', "the game is shown the text");
    static u8 verdict[4 + 0x7D4];
    verdict[0] = 1;
    utf16(verdict + 4, "Too short");
    CHECK(push(&a, 103, verdict, sizeof verdict) && nx_dialog(text, sizeof text) == 1 && !strcmp(text, "Name your boat|bad|12"), "refused: asked again (%s)", text);
    nx_answer(1, "better");
    nx_advance_ms(20);
    verdict[0] = 0;
    CHECK(session(&a, 104, &s) == 0 && push(&a, 103, verdict, sizeof verdict) && nx_event_signaled(state) && session(&a, 101, &s) == 0 && storage_read(&s, out, sizeof out) && out[0] == 0 && out[4] == 'b' && out[6] == 'e', "accepted");
    cfg[0x3D0] = 0;
    CHECK(applet(&a, 0x11) && push(&a, 100, common, 32) && push(&a, 100, cfg, sizeof cfg) && serviceDispatch(&a, 10) == 0, "keyboard once more");
    nx_answer(0, "");
    nx_advance_ms(20);
    CHECK(session(&a, 101, &s) == 0 && storage_read(&s, out, sizeof out) && out[0] == 1, "closed: the answer says so");
    // ---- the keyboard beside the game (inline): requests and replies as libnx's swkbd.c has them ----
    const struct { u32 id, mode; } beside = {0x11, 1};
    static u8 calc[4 + 0x4A0];
    const u32 flags_at = 4 + 8, text_at = 4 + 0x68, size_of = 0x4A0;
    u64 f = 1 | 0x20;
    u32 reply[2] = {9, 9};
    u8 init[8] = {0};
#define REPLY(st, ty) (session(&a, 104, &s) == 0 && storage_read(&s, out, sizeof out) >= 8 && (memcpy(reply, out, 8), reply[0] == (st) && reply[1] == (ty)))
    nx_dialogs(1);
    CHECK(serviceDispatchIn(&creator, 0, beside, .out_num_objects = 1, .out_objects = &a) == 0 && push(&a, 100, common, 32) && push(&a, 100, init, 8) && event(&a, 106, &inter) == 0 && serviceDispatch(&a, 10) == 0 && serviceDispatch(&a, 104) == RES(128, 2), "inline keyboard started");
    memset(calc, 0, sizeof calc);
    calc[0] = 0xA;
    memcpy(calc + 8, &size_of, 2);
    memcpy(calc + flags_at, &f, 8);
    calc[4 + 0x45C] = 1; // UTF-8
    CHECK(push(&a, 103, calc, sizeof calc) && nx_event_signaled(inter) && REPLY(1, 0) && !nx_event_signaled(inter), "initialized (%u %u)", reply[0], reply[1]);
    f = 8 | 4;
    memcpy(calc + flags_at, &f, 8);
    utf16(calc + text_at, "Ship");
    const s32 most = 10, least = -1;
    memcpy(calc + 4 + 0x20 + 0x20, &most, 4);
    memcpy(calc + 4 + 0x20 + 0x24, &least, 4);
    CHECK(push(&a, 103, calc, sizeof calc) && REPLY(2, 1) && REPLY(3, 1) && nx_dialog(text, sizeof text) == 1 && !strcmp(text, "|Ship|10"), "it appears, with the game's text (%s)", text);
    nx_answer(1, "Ships \xC3\xA9");
    nx_advance_ms(20);
    s32 num[4];
    CHECK(REPLY(3, 7) && !strcmp((char*)out + 8, "Ships \xC3\xA9") && (memcpy(num, out + 8 + 0x7D4, 16), num[0] == 7 && num[1] == -1 && num[3] == 7), "ChangedString (%d)", num[0]);
    CHECK(REPLY(4, 9) && !strcmp((char*)out + 8, "Ships \xC3\xA9") && REPLY(1, 1) && !nx_event_signaled(inter), "DecidedEnter, then hidden");
    f = 4;
    memcpy(calc + flags_at, &f, 8);
    CHECK(push(&a, 103, calc, sizeof calc) && REPLY(2, 1) && REPLY(3, 1), "again");
    f = 0x80;
    memcpy(calc + flags_at, &f, 8);
    CHECK(push(&a, 103, calc, sizeof calc) && REPLY(4, 1) && REPLY(1, 1) && nx_dialog_closed(), "and taken away by the game");
    nx_answer(1, "late");
    nx_advance_ms(20);
    CHECK(serviceDispatch(&a, 104) == RES(128, 2) && event(&a, 0, &state) == 0 && !nx_event_signaled(state), "a late answer goes nowhere");
    const u32 finalize = 4;
    CHECK(push(&a, 103, &finalize, 4) && nx_event_signaled(state) && serviceDispatch(&a, 30) == 0, "Finalize");
    // ---- an application's error message ----
    memset(b, 0, sizeof b);
    b[0] = 2;
    b[8] = 42;
    strcpy((char*)b + 0x14, "The boat sank.");
    CHECK(applet(&a, 0x0E) && push(&a, 100, common, 32) && push(&a, 100, b, 0x1014) && event(&a, 0, &state) == 0 && serviceDispatch(&a, 10) == 0 && nx_dialog(text, sizeof text) == 2 && !strcmp(text, "0042|The boat sank.|0"), "error message (%s)", text);
    nx_answer(1, "");
    nx_advance_ms(20);
    CHECK(nx_event_signaled(state) && serviceDispatch(&a, 30) == 0, "closed by the user");
    nx_dialogs(0);
    CHECK(applet(&a, 0x99) && serviceDispatch(&a, 10) == GAP, "an applet that does not exist: a gap");
    // ---- the rest of am ----
    char version[0x10] = {0};
    CHECK(serviceDispatchOut(&functions, 23, version) == 0 && !strcmp(version, "3.2.1"), "GetDisplayVersion from the control data (%s)", version);
    const u32 channel = 1;
    CHECK(serviceDispatchIn(&functions, 1, channel, .out_num_objects = 1, .out_objects = &s) == RES(128, 2), "an empty user channel");
    CHECK(storage(&s, "parcel", 7) && serviceDispatch(&functions, 122, .in_num_objects = 1, .in_objects = { &s }) == 0 && serviceDispatchIn(&functions, 1, channel, .out_num_objects = 1, .out_objects = &s) == 0 && storage_read(&s, text, 7) == 7 && !strcmp(text, "parcel"), "and one with a storage");
    // a program of a game starts another one of it, which finds what was left for it
    s32 before = 0;
    CHECK(serviceDispatchOut(&functions, 123, before) == 0 && before == -1 && nx_next_program(0, 0) == -1, "started by no other program");
    const struct { u32 kind, pad; u64 value; } other = {0, 0, 3}, far = {0, 0, 0x1000};
    CHECK(storage(&s, "first", 6) && serviceDispatch(&functions, 122, .in_num_objects = 1, .in_objects = { &s }) == 0 && storage(&s, "second", 7) && serviceDispatch(&functions, 122, .in_num_objects = 1, .in_objects = { &s }) == 0, "two storages");
    CHECK(serviceDispatchIn(&functions, 120, far) == GAP && !nx_exit_requested(), "ExecuteProgram: no such program");
    CHECK(serviceDispatchIn(&functions, 120, other) == 0 && nx_exit_requested() && nx_next_program(text, sizeof text) == 3 && !strcmp(text, "second"), "ExecuteProgram ends this one (%s)", text);
    nx_go_on();
    // the system's buttons: free to take, once
    Service common_state, lock;
    u8 got = 9;
    const u8 with = 1;
    Handle freed = 0;
    CHECK(session(&proxy, 0, &common_state) == 0 && session(&common_state, 30, &lock) == 0, "GetHomeButtonReaderLockAccessor");
    CHECK(serviceDispatchInOut(&lock, 1, with, got, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &freed) == 0 && got == 1 && freed && serviceDispatchOut(&lock, 4, got) == 0 && got == 1, "TryLock");
    const u8 without = 0;
    CHECK(serviceDispatchInOut(&lock, 1, without, got) == 0 && got == 0 && serviceDispatch(&lock, 2) == 0 && serviceDispatchOut(&lock, 4, got) == 0 && got == 0, "held, then freed");
    CHECK(!nx_exit_requested() && serviceDispatch(&self, 0) == 0 && nx_exit_requested(), "Exit ends the program");
}

static void system_services(void) {
    Service set, acc, m, as;
    CHECK(get("set:sys", &set) == 0 && serviceDispatch(&set, 3, .buffer_attrs = { SfBufferAttr_FixedSize | SfBufferAttr_HipcPointer | SfBufferAttr_Out }, .buffers = { { gbuf(0), 0x100 } }) == 0, "set:sys GetFirmwareVersion");
    char v[0x100];
    nx_read(gaddr(0), v, sizeof v);
    CHECK(v[0] == 19 && v[1] == 0 && v[2] == 1 && !strcmp(v + 0x68, "19.0.1"), "19.0.1 (%s)", v + 0x68);
    const u64 uid[2] = {1, 2};
    u8 done = 0;
    CHECK(get("acc:u0", &acc) == 0 && serviceDispatchIn(&acc, 101, uid, .out_num_objects = 1, .out_objects = &m) == 0 && serviceDispatch(&m, 0) == RES(124, 200), "no Nintendo account is linked");
    CHECK(session(&acc, 103, &as) == 0 && out8(&as, 2, &done) == 0 && done == 1 && serviceDispatch(&as, 3) == RES(110, 1111), "the network service check: finished, offline");
}

typedef struct { u8 id[16]; u16 name[11]; u8 f[50]; } Mii; // libnx's MiiCharInfo
static int mii_valid(const Mii* m) { // the features' documented ranges, by their place in the layout
    static const u8 max[50] = {3, 11, 1, 127, 127, 1, 3, 11, 9, 11, 11, 131, 99, 1, 59, 99, 7, 6, 7, 12, 18, 23, 99, 8, 6, 11, 12, 18,
                               17, 8, 18, 35, 99, 8, 6, 18, 99, 6, 6, 8, 16, 19, 99, 7, 20, 1, 8, 16, 30, 0};
    for (int i = 0; i < 50; ++i) if (m->f[i] > max[i]) return 0;
    return (m->id[8] & 0xC0) == 0x80 && m->name[0] && !m->name[10] && m->f[27] >= 3;
}
static void mii_and_irs(void) {
    Service st, db, irs;
    const u32 key = 0, all = 3, own = 1, ready = 2;
    CHECK(get("mii:u", &st) == 0 && serviceDispatchIn(&st, 0, key, .out_num_objects = 1, .out_objects = &db) == 0, "mii:u GetDatabaseService");
    u32 n = 99, none = 99;
    u8 full = 9, changed = 9;
    CHECK(serviceDispatchInOut(&db, 2, all, n) == 0 && n == 10 && serviceDispatchInOut(&db, 2, own, none) == 0 && none == 2, "two characters of the player's and eight ready-made ones (%u, %u)", n, none);
    CHECK(out8(&db, 1, &full) == 0 && !full && serviceDispatchInOut(&db, 0, all, changed) == 0 && !changed, "not full, not changed");
    static struct { Mii m; u32 source; } el[8], mine[2];
    u32 nm = 0;
    CHECK(serviceDispatchInOut(&db, 3, own, nm, .buffer_attrs = { OUTMAP }, .buffers = { { gbuf(0), sizeof mine } }) == 0 && nm == 2, "Get: the player's");
    nx_read(gaddr(0), mine, sizeof mine);
    // the second as app/mii.go encoded it, in the layout of libnx's MiiCharInfo (the eyebrows' height is stored less 3)
    static const u8 want[50] = {3, 8, 1, 127, 24, 0, 1, 3, 2, 5, 0, 3, 38, 1, 34, 52, 3, 3, 7, 10, 8, 16, 66, 2, 3, 9, 5, 10,
                                6, 3, 12, 0, 73, 1, 3, 7, 80, 6, 6, 8, 5, 1, 87, 1, 17, 1, 6, 16, 17, 0};
    CHECK(memcmp(mine[1].m.f, want, 50) == 0 && mine[1].source == 0 && mine[1].m.name[0] == 'P' && mine[1].m.name[9] == 'o' && mine[1].m.id[0] == 0xFF, "every feature of it");
    CHECK(mine[0].m.name[2] == 0xEB && mine[0].m.name[3] == 0 && mine[0].m.f[2] == 1 && mii_valid(&mine[0].m), "the first, with an accent in its name");
    s32 where = -1;
    CHECK(serviceDispatchInOut(&db, 21, mine[1].m, where) == 0 && where == 1, "GetIndex");
    const struct { u8 id[16]; u8 special; } find = {{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x46, 0x77, 0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF}, 0};
    CHECK(serviceDispatchInOut(&db, 11, find, where) == 0 && where == 0, "FindIndex");
    CHECK(sizeof(Mii) == 0x58 && sizeof el[0] == 0x5C, "libnx's sizes");
    u32 got = 0;
    CHECK(serviceDispatchInOut(&db, 3, ready, got, .buffer_attrs = { OUTMAP }, .buffers = { { gbuf(0), sizeof el } }) == 0 && got == 8, "Get");
    nx_read(gaddr(0), el, sizeof el);
    int good = 1;
    for (int i = 0; i < 8; ++i) { good &= mii_valid(&el[i].m) && el[i].source == 1; for (int k = 0; k < i; ++k) good &= memcmp(&el[i].m, &el[k].m, 16) != 0; }
    CHECK(good, "each is valid and has an id of its own");
    static Mii one[8];
    CHECK(serviceDispatchInOut(&db, 4, ready, got, .buffer_attrs = { OUTMAP }, .buffers = { { gbuf(0), sizeof one } }) == 0 && got == 8, "Get1");
    nx_read(gaddr(0), one, sizeof one);
    CHECK(memcmp(&one[5], &el[5].m, sizeof(Mii)) == 0, "gives the same characters");
    CHECK(serviceDispatchInOut(&db, 4, ready, got, .buffer_attrs = { OUTMAP }, .buffers = { { gbuf(0), sizeof(Mii) * 3 } }) == RES(126, 2), "a buffer for three of eight");
    Mii d;
    u32 index = 5;
    CHECK(serviceDispatchInOut(&db, 7, index, d) == 0 && memcmp(&d, &one[5], sizeof d) == 0, "BuildDefault");
    index = 8;
    CHECK(serviceDispatchInOut(&db, 7, index, d) == RES(126, 1), "BuildDefault past the last");
    int fits = 1, differ = 0;
    Mii last = {0};
    for (u32 i = 0; i < 300; ++i) {
        const struct { u32 age, gender, race; } q = {i % 4, i % 3, i % 4};
        fits &= serviceDispatchInOut(&db, 6, q, d) == 0 && mii_valid(&d) && (q.gender == 2 || d.f[2] == q.gender) && (q.gender != 1 || (!d.f[37] && !d.f[38]));
        differ += memcmp(&d, &last, sizeof d) != 0;
        last = d;
    }
    CHECK(fits && differ == 300, "BuildRandom: valid, as asked for, each time another");
    const struct { u32 age, gender, race; } wrong = {4, 0, 0};
    CHECK(serviceDispatchInOut(&db, 6, wrong, d) == RES(126, 1), "BuildRandom with an unknown age");
    struct { Mii m; u32 flag; } u = {one[2], 3};
    CHECK(serviceDispatchInOut(&db, 5, u, d) == RES(126, 3), "UpdateLatest: unchanged");
    u.m.f[3] = 7;
    CHECK(serviceDispatchInOut(&db, 5, u, d) == 0 && memcmp(&d, &one[2], sizeof d) == 0, "UpdateLatest: the current version");
    u.m = last;
    CHECK(serviceDispatchInOut(&db, 5, u, d) == RES(126, 4), "UpdateLatest: not in the database");
    s32 at = 5;
    CHECK(serviceDispatchInOut(&db, 21, last, at) == RES(126, 4), "GetIndex: not found");
    last.f[14] = 60;
    CHECK(serviceDispatchInOut(&db, 21, last, at) == RES(126, 100), "GetIndex: an eye that does not exist");
    { // the other forms of a character: packed (CoreData), stored (StoreData), and the 3DS's
        struct { u8 b[0x30]; } core;
        Mii back;
        CHECK(serviceDispatchInOut(&db, 25, mine[1].m, core) == 0 && serviceDispatchInOut(&db, 24, core, back) == 0 && !memcmp(back.name, mine[1].m.name, 22) && !memcmp(back.f, want, 50) &&
              memcmp(back.id, mine[1].m.id, 16) && mii_valid(&back), "CoreData and back: the same face and name, a new id");
        struct { u8 b[0x44]; } kept[2];
        CHECK(serviceDispatchInOut(&db, 9, own, nm, .buffer_attrs = { OUTMAP }, .buffers = { { gbuf(0), sizeof kept } }) == 0 && nm == 2, "Get3: as stored");
        nx_read(gaddr(0), kept, sizeof kept);
        CHECK(!memcmp(kept[1].b, core.b, 0x30) && !memcmp(kept[1].b + 0x30, mine[1].m.id, 16) && !memcmp(kept, nx_mii_slot(0), sizeof kept), "byte for byte the database's, checksums too");
        struct { u8 b[0x60]; } old = {{3}};
        static const u16 name[4] = {'O', 'l', 'd', 0};
        const u32 eye = 5 | 2 << 6 | 6u << 9 | 1u << 13 | 3u << 16 | 4u << 21 | 11u << 25, brow = 7 | 6 << 5 | 5u << 8 | 2u << 12 | 8u << 16 | 3u << 21 | 9u << 25;
        const u16 born = 1 | 12 << 1 | 31 << 5 | 7 << 10, nose = 4 | 5 << 5 | 6 << 9, mouth = 30 | 3 << 6 | 2 << 9 | 4 << 13, chin = 15 | 2 << 5, beard = 1 | 5 << 3 | 3 << 6 | 11 << 10, glass = 6 | 5 << 4 | 3 << 7 | 12 << 11, mole = 1 | 7 << 1 | 9 << 5 | 22 << 10;
        old.b[1] = 2 << 4;
        memcpy(old.b + 0x18, &born, 2); memcpy(old.b + 0x1A, name, 8);
        old.b[0x2E] = 100; old.b[0x2F] = 20; old.b[0x30] = 9 << 1 | 4 << 5; old.b[0x31] = 8 | 3 << 4; old.b[0x32] = 131; old.b[0x33] = 0 | 1 << 3;
        memcpy(old.b + 0x34, &eye, 4); memcpy(old.b + 0x38, &brow, 4); memcpy(old.b + 0x3C, &nose, 2); memcpy(old.b + 0x3E, &mouth, 2); memcpy(old.b + 0x40, &chin, 2);
        memcpy(old.b + 0x42, &beard, 2); memcpy(old.b + 0x44, &glass, 2); memcpy(old.b + 0x46, &mole, 2);
        static const u8 is[50] = {2, 7, 1, 100, 20, 0, 0, 9, 4, 8, 3, 131, 8, 1, 5, 10, 6, 1, 3, 4, 11, 7, 6, 5, 2, 8, 3, 9,
                                  4, 5, 6, 30, 22, 2, 4, 15, 5, 1, 2, 3, 11, 6, 18, 3, 12, 1, 7, 9, 22, 0};
        CHECK(serviceDispatchInOut(&db, 23, old, back) == 0 && !memcmp(back.f, is, 50) && !memcmp(back.name, name, 8) && mii_valid(&back), "Convert: a character of the 3DS");
        old.b[0x35] |= 1; old.b[0x34] |= 0xC0; // eye colour 7: there were six
        CHECK(serviceDispatchInOut(&db, 23, old, back) == RES(126, 100), "Convert refuses a colour that did not exist");
    }
    CHECK(serviceDispatch(&db, 17) == RES(126, 204) && serviceDispatch(&db, 20) == RES(126, 203), "Format and the editor's commands are refused");
    CHECK(serviceDispatchIn(&db, 23, all) == GAP, "Convert (3DS data) is a gap");

    CHECK(get("irs", &irs) == 0, "irs");
    const struct { u32 level, pad; u64 aruid; } act = {3, 0, 0x1234};
    CHECK(serviceDispatchIn(&irs, 319, act, .in_send_pid = true) == 0, "ActivateIrsensorWithFunctionLevel");
    Handle shm = 0;
    CHECK(event(&irs, 304, &shm) == 0 && shm, "GetIrsensorSharedMemoryHandle");
    u64 aruid = 0;
    u32 fg = 0, status = 9;
    CHECK(nx_shared_read(shm, 9 * 0xE30, &aruid, 8) && aruid == 0x1234 && nx_shared_read(shm, 9 * 0xE30 + 8, &fg, 4) && (fg & 1), "the program is in the foreground");
    u32 pad = 0x20, handle = 9;
    CHECK(serviceDispatchInOut(&irs, 311, pad, handle) == 0 && (handle & 0xFF) == 8 && nx_shared_read(shm, 8 * 0xE30, &status, 4) && status == 1, "handheld: a controller without the camera");
    pad = 9;
    CHECK(serviceDispatchInOut(&irs, 311, pad, handle) == RES(202, 709), "a controller number that does not exist");
    const struct { u32 handle, pad; u64 aruid; u8 config[0x18]; } run = {0, 0, 0x1234, {0}};
    CHECK(serviceDispatchIn(&irs, 306, run, .in_send_pid = true) == RES(205, 111), "RunMomentProcessor: unsupported");
    serviceClose(&db); serviceClose(&st); serviceClose(&irs);
}

static void smaller_services(void) {
    Service s, o;
    s32 v = -1, w = -1;
    u8 b = 9;
    u32 n = 9;
    const struct { u32 target; s32 volume; } set = {1, 9}, loud = {1, 99};
    const u32 one = 1, two = 2;
    CHECK(get("audctl", &s) == 0 && serviceDispatchInOut(&s, 0, two, v) == 0 && v == 15 && serviceDispatchIn(&s, 1, set) == 0 && serviceDispatchInOut(&s, 0, one, v) == 0 && v == 9, "audctl: volumes (%d)", v);
    CHECK(serviceDispatchIn(&s, 1, loud) == 0 && serviceDispatchInOut(&s, 0, one, v) == 0 && v == 15 && serviceDispatchOut(&s, 2, v) == 0 && v == 0 && serviceDispatchOut(&s, 3, w) == 0 && w == 15, "within their range");
    const struct { u32 mute, target; } mute = {1, 1};
    CHECK(serviceDispatchIn(&s, 5, mute) == 0 && serviceDispatchInOut(&s, 4, one, b) == 0 && b == 1 && serviceDispatchInOut(&s, 4, two, b) == 0 && b == 0, "mute");
    const struct { u32 npad, pad; u64 bus, aruid; } bus = {0, 0, 1, 0};
    struct { u8 flag, pad[7]; u64 handle; } rail = {9, {0}, 9};
    CHECK(get("hidbus", &s) == 0 && serviceDispatchInOut(&s, 1, bus, rail) == 0 && !rail.flag && !rail.handle, "hidbus: nothing on the rail");
    // ---- an alarm: set, listed, changed, gone ----
    u8 alarm[0x40] = {0}, back[0x80];
    alarm[0x20] = 0x34;
    alarm[0x30] = 7;
    nx_write(gaddr(0), alarm, sizeof alarm);
    nx_write(gaddr(0x100), "to do", 6);
    u16 id = 0;
    CHECK(get("notif:a", &s) == 0 && serviceDispatchOut(&s, 500, id, .buffer_attrs = { INMAP, INMAP }, .buffers = { { gbuf(0), 0x40 }, { gbuf(0x100), 6 } }) == 0 && id == 1, "RegisterAlarmSetting");
    CHECK(serviceDispatchOut(&s, 520, v, .buffer_attrs = { OUTMAP }, .buffers = { { gbuf(0x200), sizeof back } }) == 0 && v == 1, "ListAlarmSettings");
    nx_read(gaddr(0x200), back, 0x40);
    CHECK(back[0] == 1 && back[0x20] == 0x34 && back[0x30] == 7, "as it was set");
    CHECK(serviceDispatchInOut(&s, 530, id, n, .buffer_attrs = { OUTMAP }, .buffers = { { gbuf(0x200), 0x80 } }) == 0 && n == 6, "LoadApplicationParameter");
    nx_read(gaddr(0x200), back, 6);
    CHECK(!memcmp(back, "to do", 6) && serviceDispatchIn(&s, 540, id) == 0 && serviceDispatchOut(&s, 520, v, .buffer_attrs = { OUTMAP }, .buffers = { { gbuf(0x200), sizeof back } }) == 0 && v == 0, "and deleted");
    Handle h = 0;
    CHECK(get("btm:u", &s) == 0 && session(&s, 0, &o) == 0 && serviceDispatchOut(&o, 0, b, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &h) == 0 && b == 1 && h && !nx_event_signaled(h), "btm:u: a scan that finds nothing");
    CHECK(get("psm", &s) == 0 && out32(&s, 0, &n) == 0 && n == 100 && session(&s, 7, &o) == 0 && event(&o, 0, &h) == 0, "psm: a full battery");
    CHECK(get("ectx:aw", &s) == 0 && session(&s, 0, &o) == 0 && serviceDispatchInOut(&o, 0, one, n) == 0 && n == 0, "ectx:aw");
    const u64 other = 0x0100000000009999;
    struct { u64 id; u32 version; u8 base, update; u16 pad; } launch;
    CHECK(get("arp:r", &s) == 0 && serviceDispatchInOut(&s, 1, other, launch) != 0, "arp:r: a program that does not run");
    CHECK(get("nfc:mf:u", &s) == 0 && session(&s, 0, &o) == 0 && serviceDispatch(&o, 0) == 0 && out32(&o, 10, &n) == 0 && n == 1, "nfc:mf:u");
}

// (layouts of libnx's pdm.h, which is not among the vendored files)
typedef struct { u64 uid[2]; } AccountUid;
typedef struct { u64 application_id, playtime, total_launches; } PdmApplicationPlayStatistics;
typedef struct { u64 program_id; u32 first_entry_index, pad; u64 first_timestamp_user, first_timestamp_network; u32 last_entry_index, pad2; u64 last_timestamp_user, last_timestamp_network, playtime; u32 total_launches, pad3; } PdmPlayStatistics;
typedef struct { u64 application_id; u32 timestamp_user, timestamp_network, last_played_minutes; u8 flag, pad[3]; } PdmLastPlayTime;
static u64 pdmPlayTimestampToPosix(u32 t) { return (u64)t * 60 + 946598400; }

static void play_log(void) { // what test_ipc_harness.cpp put into the log: two users, one application
    Service s;
    const u64 ids[3] = {0x0100000000009999, 0x0100000000001234, 0x0100000000005678};
    const AccountUid other = {{7, 8}};
    const struct { u8 flag, pad[7]; AccountUid uid; } who = {0, {0}, other};
    const u64 flag = 0;
    PdmApplicationPlayStatistics st;
    s32 n = -1;
    nx_write(gaddr(0x100), ids, sizeof ids);
    CHECK(get("pdm:qry", &s) == 0 && serviceDispatchInOut(&s, 18, flag, n, .buffer_attrs = { OUTMAP, INMAP }, .buffers = { { gbuf(0), 3 * sizeof st }, { gbuf(0x100), sizeof ids } }) == 0 && n == 1, "pdm:qry: one of three was played (%d)", n);
    nx_read(gaddr(0), &st, sizeof st);
    CHECK(st.application_id == ids[1] && st.playtime == 185000000000ull && st.total_launches == 3, "by all users: %llu ns", (unsigned long long)st.playtime);
    CHECK(serviceDispatchInOut(&s, 19, who, n, .buffer_attrs = { OUTMAP, INMAP }, .buffers = { { gbuf(0), 3 * sizeof st }, { gbuf(0x100), sizeof ids } }) == 0 && n == 1, "by one user");
    nx_read(gaddr(0), &st, sizeof st);
    CHECK(st.playtime == 60000000000ull && st.total_launches == 1, "of one user: %llu ns", (unsigned long long)st.playtime);
    const struct { u8 flag, pad[7]; u64 id; AccountUid uid; } one = {0, {0}, ids[1], other}, never = {0, {0}, ids[0], other};
    PdmPlayStatistics p;
    CHECK(sizeof p == 0x48 && serviceDispatchInOut(&s, 5, one, p) == 0 && p.program_id == ids[1] && p.first_timestamp_user == 1700000400 && p.last_timestamp_network == 1700000460 && p.playtime == 60000000000ull && p.total_launches == 1, "QueryPlayStatisticsByApplicationIdAndUserAccountId");
    CHECK(serviceDispatchInOut(&s, 5, never, p) == 0 && !p.total_launches && !p.playtime, "never played");
    PdmLastPlayTime last;
    CHECK(serviceDispatchInOut(&s, 17, flag, n, .buffer_attrs = { OUTMAP, INMAP }, .buffers = { { gbuf(0), 3 * sizeof last }, { gbuf(0x100), sizeof ids } }) == 0 && n == 1, "QueryLastPlayTime");
    nx_read(gaddr(0), &last, sizeof last);
    CHECK(last.application_id == ids[1] && pdmPlayTimestampToPosix(last.timestamp_user) == 1700000460 / 60 * 60 && last.flag == 1 && last.last_played_minutes > 1000, "the last time");
    serviceClose(&s);
}

// jit:u with the plug-in of guest/jit_plugin.c, which makes a function that returns a sum.
static void jit(void) {
    enum { kPlugin = 0x300000, kRun = 0x340000, kRead = 0x350000, kLent = 0x360000 };
    const size_t size = nx_jit_plugin(kPlugin);
    if (!size) { printf("jit:u: skipped, the plug-in was not built\n"); return; }
    Service s, env;
    const struct { u64 run, read; } sizes = {0x2000, 0x1000};
    const Handle run = nx_code_memory(kRun, 0x2000), read = nx_code_memory(kRead, 0x1000), lent = nx_transfer_memory_at(kLent, 0x1000);
    CHECK(get("jit:u", &s) == 0 && serviceDispatchIn(&s, 0, sizes, .in_num_handles = 3, .in_handles = { 0xFFFF8001, run, read }, .out_num_objects = 1, .out_objects = &env) == 0, "CreateJitEnvironment");
    struct { u64 run, read; } at = {0, 0};
    u32 perm = 0, state = 0;
    CHECK(serviceDispatchOut(&env, 1001, at) == 0 && nx_mapping(at.run + 0x1000, &perm, &state) && perm == 5 && state == 0x14 && nx_mapping(at.read, &perm, &state) && perm == 1, "GetCodeAddress: %llx, %llx", (unsigned long long)at.run, (unsigned long long)at.read);
    const u64 most = 0x1000;
    void* const plugin = (void*)(uintptr_t)(nx_heap() + kPlugin);
    CHECK(serviceDispatchIn(&env, 1000, most, .in_num_handles = 1, .in_handles = { lent }, .buffer_attrs = { INMAP, INMAP }, .buffers = { { gbuf(0), 16 }, { plugin, size } }) == 0, "LoadPlugin");
    // Control: the bytes come back changed, and after them what _init and OnPrepared left
    u64 command = 0;
    s32 ret = 9;
    nx_write(gaddr(0), "ab", 2);
    CHECK(serviceDispatchInOut(&env, 1, command, ret, .buffer_attrs = { INMAP, OUTMAP }, .buffers = { { gbuf(0), 2 }, { gbuf(0x100), 3 } }) == 0 && ret == 0, "Control");
    u8 b[4] = {0};
    nx_read(gaddr(0x100), b, 3);
    CHECK(b[0] == ('a' ^ 0x55) && b[1] == ('b' ^ 0x55) && b[2] == 8, "its answer (%x %x %d)", b[0], b[1], b[2]);
    // GenerateCode, twice at the same place: the new code runs, not the old
    struct { u32 data_size, pad; u64 command, run, run_size, read, read_size, data[4]; } in = {3, 0, 1000, 0x1040, 0x100, 0x20, 0x10, {4, 0, 0, 0}};
    struct { s32 ret, pad; u64 run, run_size, read, read_size; } out;
    for (u32 k = 1; k <= 2; ++k) {
        const u8 list[3] = {(u8)k, 20, 200};
        nx_write(gaddr(0), list, 3);
        memset(&out, 9, sizeof out);
        CHECK(serviceDispatchInOut(&env, 0, in, out, .buffer_attrs = { OUTMAP, INMAP }, .buffers = { { gbuf(0x100), 1 }, { gbuf(0), 3 } }) == 0 && out.ret == 0 && out.run == 0x1040 && out.run_size == 8 && out.read == 0x20 && out.read_size == 4, "GenerateCode");
        const u64 got = nx_call(at.run + 0x1040);
        u32 kept = 0;
        nx_read(at.read + 0x20, &kept, 4);
        nx_read(gaddr(0x100), b, 1);
        CHECK(got == 1220 + k && kept == 1220 + k && b[0] == 7, "the code it made returns %llu (%u, %d)", (unsigned long long)got, kept, b[0]);
    }
    command = 7;
    CHECK(serviceDispatchInOut(&env, 1, command, ret) != 0, "a failure that the plug-in reports");
    command = 8;
    CHECK(serviceDispatchInOut(&env, 1, command, ret) == GAP, "it cannot write to what was not lent");
    command = 9;
    CHECK(serviceDispatchInOut(&env, 1, command, ret) == GAP, "it calls a function that nobody has");
    serviceClose(&env);
    CHECK(!nx_mapping(at.run, &perm, &state) && !nx_mapping(at.read, &perm, &state), "closed: the code is gone");
    serviceClose(&s);
}

int nx_service_tests(void) {
    tipcCreate(&g_sm, nx_connect_sm());
    tipcDispatch(&g_sm, 0, .in_send_pid = true);
    network();
    online();
    content();
    modules();
    system_services();
    applets();
    mii_and_irs();
    smaller_services();
    play_log();
    jit();
    printf("services: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
