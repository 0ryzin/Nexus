// SPDX-License-Identifier: GPL-3.0-or-later
// hid: NEXUS's shared-memory layout against libnx's hid.h structures (offsetof), then the service
// through libnx's IPC client code with hid.c's argument layouts: applet resource and shared memory,
// npad activation, the connected controller (handheld vs docked), lifo updates over emulated time,
// input from the host, style-set events. Kernel side: tests/test_ipc_harness.cpp.
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "switch/services/hid.h"
#include "switch/sf/service.h"
#include "switch/sf/tipc.h"

Handle nx_connect_sm(void);
u64 nx_buffer(void);
void nx_write(u64 addr, const void* src, size_t n);
u64 nx_hid_const(int i);
int nx_shared_read(u32 handle, u64 off, void* dst, size_t n);
int nx_event_signaled(u32 handle);
void nx_advance_ms(u64 ms);
void nx_set_docked(int docked);
void nx_set_input(u64 buttons, s32 lx, s32 ly);

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; printf("FAIL " __VA_ARGS__); printf("\n"); } } while (0)

static void Layout(void) {
    const HidNpadInternalState* n = 0;
    const struct { const char* what; u64 libnx; } want[] = {
        {"shared memory size", sizeof(HidSharedMemory)},
        {"npad", offsetof(HidSharedMemory, npad)},
        {"npad entry size", sizeof(HidNpadSharedMemoryEntry)},
        {"style_set", offsetof(HidNpadInternalState, style_set)},
        {"joy_assignment_mode", offsetof(HidNpadInternalState, joy_assignment_mode)},
        {"full_key_color", offsetof(HidNpadInternalState, full_key_color)},
        {"joy_color", offsetof(HidNpadInternalState, joy_color)},
        {"full_key_lifo", offsetof(HidNpadInternalState, full_key_lifo)},
        {"handheld_lifo", offsetof(HidNpadInternalState, handheld_lifo)},
        {"joy_dual_lifo", offsetof(HidNpadInternalState, joy_dual_lifo)},
        {"joy_left_lifo", offsetof(HidNpadInternalState, joy_left_lifo)},
        {"joy_right_lifo", offsetof(HidNpadInternalState, joy_right_lifo)},
        {"palma_lifo", offsetof(HidNpadInternalState, palma_lifo)},
        {"system_ext_lifo", offsetof(HidNpadInternalState, system_ext_lifo)},
        {"device_type", offsetof(HidNpadInternalState, device_type)},
        {"system_properties", offsetof(HidNpadInternalState, system_properties)},
        {"battery_level", offsetof(HidNpadInternalState, battery_level)},
        {"lifo header", sizeof(HidCommonLifoHeader)},
        {"atomic state", sizeof(HidNpadCommonStateAtomicStorage)},
        {"lifo entries", sizeof(n->full_key_lifo.storage) / sizeof(n->full_key_lifo.storage[0])},
        {"style FullKey", HidNpadStyleTag_NpadFullKey},
        {"style Handheld", HidNpadStyleTag_NpadHandheld},
        {"device FullKey", HidDeviceTypeBits_FullKey},
        {"device HandheldLeft", HidDeviceTypeBits_HandheldLeft},
        {"device HandheldRight", HidDeviceTypeBits_HandheldRight},
    };
    for (int i = 0; i < (int)(sizeof want / sizeof want[0]); ++i)
        CHECK(nx_hid_const(i) == want[i].libnx, "HID layout %s: NEXUS 0x%llx, libnx 0x%llx", want[i].what, (unsigned long long)nx_hid_const(i), (unsigned long long)want[i].libnx);
    CHECK(offsetof(HidNpadCommonStateAtomicStorage, state) == 8 && offsetof(HidNpadCommonState, buttons) == 8 &&
          offsetof(HidNpadCommonState, analog_stick_l) == 0x10 && offsetof(HidNpadCommonState, attributes) == 0x20, "npad state field offsets NEXUS writes");
}

static u64 Entry(int index) { return offsetof(HidSharedMemory, npad) + sizeof(HidNpadSharedMemoryEntry) * (u64)index; }

int nx_hid_tests(void) {
    Layout();
    TipcService sm;
    tipcCreate(&sm, nx_connect_sm());
    tipcDispatch(&sm, 0, .in_send_pid = true);
    u64 name = 0;
    memcpy(&name, "hid", 3);
    Handle h = 0;
    Service hid, res;
    CHECK(tipcDispatchIn(&sm, 1, name, .out_handle_attrs = { SfOutHandleAttr_HipcMove }, .out_handles = &h) == 0, "hid from sm:");
    serviceCreate(&hid, h);
    const u64 aruid = 0x100;
    CHECK(serviceDispatchIn(&hid, 0, aruid, .in_send_pid = true, .out_num_objects = 1, .out_objects = &res) == 0, "CreateAppletResource");
    Handle shm = 0;
    CHECK(serviceDispatch(&res, 0, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &shm) == 0 && shm, "GetSharedMemoryHandle");
    // as libnx's hidInitialize / an SDK application: style set, ids, activate
    const struct { u32 v; u32 pad; u64 aruid; } styles = { HidNpadStyleTag_NpadFullKey | HidNpadStyleTag_NpadHandheld, 0, aruid };
    CHECK(serviceDispatchIn(&hid, 100, styles, .in_send_pid = true) == 0, "SetSupportedNpadStyleSet");
    const u32 ids[2] = { HidNpadIdType_No1, HidNpadIdType_Handheld };
    nx_write(nx_buffer() + 0xF000, ids, sizeof ids);
    CHECK(serviceDispatchIn(&hid, 102, aruid, .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_In },
                            .buffers = { { (void*)(uintptr_t)(nx_buffer() + 0xF000), sizeof ids } }, .in_send_pid = true) == 0, "SetSupportedNpadIdType");
    const struct { u32 id; u32 pad; u64 aruid; u64 ptr; } evin = { HidNpadIdType_Handheld, 0, aruid, 0 };
    Handle ev = 0;
    CHECK(serviceDispatchIn(&hid, 106, evin, .in_send_pid = true, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &ev) == 0 && ev,
          "AcquireNpadStyleSetUpdateEventHandle(Handheld)");
    CHECK(!nx_event_signaled(ev), "no controller yet: event not signaled");
    const struct { u32 rev; u32 pad; u64 aruid; } act = { 3, 0, aruid };
    CHECK(serviceDispatchIn(&hid, 109, act, .in_send_pid = true) == 0, "ActivateNpadWithRevision");
    CHECK(nx_event_signaled(ev), "handheld controller connected: style-set event signaled");

    HidNpadInternalState st;
    nx_shared_read(shm, Entry(8), &st, sizeof st);
    CHECK(st.style_set == HidNpadStyleTag_NpadHandheld && st.device_type == (HidDeviceTypeBits_HandheldLeft | HidDeviceTypeBits_HandheldRight) &&
          st.joy_color.attribute == HidColorAttribute_Ok && st.battery_level[0] == 4 && st.system_properties.is_abxy_button_oriented &&
          st.system_properties.is_plus_available && st.system_properties.is_minus_available, "handheld npad entry (style, devices, colours, battery, properties)");
    HidNpadInternalState no1;
    nx_shared_read(shm, Entry(0), &no1, sizeof no1);
    CHECK(no1.style_set == 0, "player 1 not connected in handheld mode");

    // input over time: read the newest handheld state the way libnx's hidGetNpadStates does
    nx_set_input(HidNpadButton_A | HidNpadButton_Plus, 12345, -32768);
    nx_advance_ms(50); // 10 updates
    nx_shared_read(shm, Entry(8), &st, sizeof st);
    const HidNpadCommonLifo* l = &st.handheld_lifo;
    const HidNpadCommonStateAtomicStorage* newest = &l->storage[l->header.tail];
    CHECK(l->header.buffer_count == 17 && l->header.count == 11 && newest->sampling_number == newest->state.sampling_number &&
          newest->state.sampling_number == 11, "lifo: 17 slots, 11 states (activation + 10 updates in 50 ms), consistent sampling numbers");
    CHECK(newest->state.buttons == (HidNpadButton_A | HidNpadButton_Plus) && newest->state.analog_stick_l.x == 12345 && newest->state.analog_stick_l.y == -32768 &&
          (newest->state.attributes & HidNpadAttribute_IsConnected), "host input reaches the newest handheld state");
    const HidNpadCommonStateAtomicStorage* prev = &l->storage[(l->header.tail + 16) % 17];
    CHECK(prev->state.sampling_number == 10, "previous state one sample older");
    CHECK(st.full_key_lifo.storage[st.full_key_lifo.header.tail].state.buttons == 0, "other styles' lifos carry no input");
    nx_advance_ms(200);
    nx_shared_read(shm, Entry(8), &st, sizeof st);
    CHECK(st.handheld_lifo.header.count == 17 && st.handheld_lifo.storage[st.handheld_lifo.header.tail].state.sampling_number == 51, "lifo wraps at 17 entries");

    // docking moves the controller to player 1 as a Pro Controller (re-evaluated on the next
    // configuration change by the application)
    nx_set_docked(1);
    CHECK(serviceDispatchIn(&hid, 100, styles, .in_send_pid = true) == 0, "SetSupportedNpadStyleSet again");
    nx_shared_read(shm, Entry(0), &no1, sizeof no1);
    nx_shared_read(shm, Entry(8), &st, sizeof st);
    CHECK(no1.style_set == HidNpadStyleTag_NpadFullKey && no1.device_type == HidDeviceTypeBits_FullKey && st.style_set == 0, "docked: Pro Controller as player 1, handheld entry cleared");
    nx_set_docked(0);
    nx_set_input(0, 0, 0);

    u64 leds = 0;
    const struct { u32 id; } led = { 1 };
    CHECK(serviceDispatchInOut(&hid, 108, led, leds) == 0 && leds == 0x3, "GetPlayerLedPattern(player 2)");
    serviceClose(&res);
    serviceClose(&hid);
    tipcClose(&sm);
    printf("hid vs libnx: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
