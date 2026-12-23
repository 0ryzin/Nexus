// SPDX-License-Identifier: GPL-3.0-or-later
// The NEXUS test plug-in for jit:u (tests/test_services.c). It "translates" a list of numbers into a function that returns
// their sum. Original NEXUS code; no part of a game.
typedef unsigned char u8;
typedef unsigned int u32;
typedef unsigned long u64;
typedef struct { u64 offset, size; } Range;
typedef struct { Range user_rx, user_ro, transfer, sys_rx, sys_ro; } Config;
typedef void* (*Copy)(void*, const void*, u64);
#define EXPORT __attribute__((visibility("default"), used))

static Copy copy;
static u32 started, prepared, made;
static const char* const names[] = {"memcpy", "a function that nobody has"}; // (needs relocations)
static void (*missing)(void);

EXPORT void _init(void) { started = 7; }
EXPORT u64 nnjitpluginGetVersion(void) { return 1; }
EXPORT void nnjitpluginResolveBasicSymbols(void* (*resolve)(const char*)) { copy = (Copy)resolve(names[0]); missing = (void (*)(void))resolve(names[1]); }
EXPORT void nnjitpluginSetupDiagnostics(u32 on, void* (**resolve)(const char*)) { (void)on; (void)resolve; }
EXPORT void nnjitpluginConfigure(u32* flags) { (void)flags; }
EXPORT void nnjitpluginOnPrepared(const Config* c) { prepared = c->transfer.size && c->sys_rx.size ? 1 : 0; }
EXPORT u64 nnjitpluginControl(int* ret, const Config* c, u64 command, const u8* in, u64 in_size, u8* out, u64 out_size) {
    if (command == 9) missing();
    if (command == 8) *(volatile u32*)(c->sys_rx.offset + c->sys_rx.size) = 1; // memory of the game that was not lent
    *ret = command == 7 ? 5 : 0;
    for (u64 i = 0; i < out_size; ++i) out[i] = i < in_size ? in[i] ^ 0x55 : (u8)(started + prepared);
    return 0;
}
EXPORT void nnjitpluginGenerateCode(int* ret, Range* made_code, Range* made_data, const Config* c, u64 command, const u8* in, u64 in_size, const Range* code,
                                    const Range* data, const u64* extra, u64 extra_size, u8* out, u64 out_size) {
    u32 sum = (u32)command;
    for (u64 i = 0; i < in_size; ++i) sum += in[i];
    const u32 text[2] = {0x52800000u | (sum & 0xFFFF) << 5, 0xD65F03C0u}; // MOV W0, #sum; RET
    copy((void*)(c->sys_rx.offset + code->offset), text, sizeof text);
    *(volatile u32*)(c->sys_ro.offset + data->offset) = sum;
    *(volatile u32*)c->transfer.offset = ++made;
    made_code->offset = code->offset; made_code->size = sizeof text;
    made_data->offset = data->offset; made_data->size = 4;
    if (out_size) out[0] = (u8)(extra[0] + extra_size);
    *ret = 0;
}
