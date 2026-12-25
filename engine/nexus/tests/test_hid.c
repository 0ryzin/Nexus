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
void nx_players_on(int on);
void nx_player(int p, int connected, int kind, u64 buttons, const s32* sticks); // kind: 0 complete, 1 a pair of Joy-Con, 2 left, 3 right
void nx_motion(int p, int half, const float* accel, const float* gyro);
void nx_touch(int n, const u32* id_x_y);
void nx_rumbled(int p, int right, float* out);
void nx_present_as(int how); // 0 automatic, 1 Pro Controller, 2 a pair of Joy-Con, 3 handheld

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
        {"style JoyDual", HidNpadStyleTag_NpadJoyDual}, {"style JoyLeft", HidNpadStyleTag_NpadJoyLeft}, {"style JoyRight", HidNpadStyleTag_NpadJoyRight},
        {"device JoyLeft", HidDeviceTypeBits_JoyLeft}, {"device JoyRight", HidDeviceTypeBits_JoyRight},
        {"six-axis lifos", offsetof(HidNpadInternalState, full_key_six_axis_sensor_lifo)}, {"six-axis lifo size", sizeof(HidNpadSixAxisSensorLifo)},
        {"six-axis state", sizeof(HidSixAxisSensorStateAtomicStorage)},
        {"touch screen", offsetof(HidSharedMemory, touchscreen)}, {"touch state", sizeof(HidTouchScreenStateAtomicStorage)},
    };
    for (int i = 0; i < (int)(sizeof want / sizeof want[0]); ++i)
        CHECK(nx_hid_const(i) == want[i].libnx, "HID layout %s: NEXUS 0x%llx, libnx 0x%llx", want[i].what, (unsigned long long)nx_hid_const(i), (unsigned long long)want[i].libnx);
    CHECK(offsetof(HidNpadCommonStateAtomicStorage, state) == 8 && offsetof(HidNpadCommonState, buttons) == 8 &&
          offsetof(HidNpadCommonState, analog_stick_l) == 0x10 && offsetof(HidNpadCommonState, attributes) == 0x20, "npad state field offsets NEXUS writes");
}

static u64 Entry(int index) { return offsetof(HidSharedMemory, npad) + sizeof(HidNpadSharedMemoryEntry) * (u64)index; }

static Handle g_shm;
static u32 Style(int entry) { u32 s = 0; nx_shared_read(g_shm, Entry(entry), &s, 4); return s; }
static HidNpadCommonState Newest(int entry, u64 lifo) {
    HidNpadCommonLifo l;
    nx_shared_read(g_shm, Entry(entry) + lifo, &l, sizeof l);
    return l.storage[l.header.tail].state;
}
static HidSixAxisSensorState Sensor(int entry, int k) {
    HidNpadSixAxisSensorLifo l;
    nx_shared_read(g_shm, Entry(entry) + offsetof(HidNpadInternalState, full_key_six_axis_sensor_lifo) + sizeof l * (u64)k, &l, sizeof l);
    return l.storage[l.header.tail].state;
}
static int Near(float a, float b) { return a - b < 0.01f && b - a < 0.01f; }
#define LIFO(name) offsetof(HidNpadInternalState, name)

// Several players, Joy-Con, motion, vibration and touch.
static void Players(Service* hid, u64 aruid) {
    enum { Full = 1, Hand = 2, Dual = 4, JoyL = 8, JoyR = 16 };
    const struct { u32 v; u32 pad; u64 aruid; } all = { Full | Hand | Dual | JoyL | JoyR, 0, aruid }, joys = { JoyL | JoyR, 0, aruid }, dual = { Dual, 0, aruid };
    const u32 ids[9] = { 0, 1, 2, 3, 4, 5, 6, 7, HidNpadIdType_Handheld };
    nx_write(nx_buffer() + 0xF000, ids, sizeof ids);
    nx_players_on(1);
    nx_player(0, 1, 0, 0, 0);
#define IDS(n) serviceDispatchIn(hid, 102, aruid, .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_In }, .buffers = { { (void*)(uintptr_t)(nx_buffer() + 0xF000), (n) * 4 } }, .in_send_pid = true)
#define SUPPORT(s) serviceDispatchIn(hid, 100, s, .in_send_pid = true)
    CHECK(SUPPORT(all) == 0 && IDS(9) == 0 && Style(8) == Hand && Style(0) == 0, "one player, not docked: handheld");
    const struct { u32 id; u32 pad; u64 aruid; u64 ptr; } evin = { 2, 0, aruid, 0 };
    Handle ev = 0;
    CHECK(serviceDispatchIn(hid, 106, evin, .in_send_pid = true, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &ev) == 0 && !nx_event_signaled(ev), "player 3's event, not connected yet");

    // four players with four kinds of controllers
    const s32 stick[4] = { 1000, 20000, -300, -30000 };
    nx_player(0, 1, 0, HidNpadButton_X, stick);
    nx_player(1, 1, 1, HidNpadButton_Left | HidNpadButton_B, 0);
    nx_player(2, 1, 2, HidNpadButton_LeftSL | HidNpadButton_Up, stick);
    nx_player(3, 1, 3, HidNpadButton_RightSR | HidNpadButton_A, 0);
    nx_advance_ms(10);
    CHECK(Style(8) == 0 && Style(0) == Full && Style(1) == Dual && Style(2) == JoyL && Style(3) == JoyR && Style(4) == 0, "four players: a Pro Controller, a pair and two single Joy-Con (%x %x %x %x)", Style(0), Style(1), Style(2), Style(3));
    CHECK(nx_event_signaled(ev), "player 3's event");
    HidNpadCommonState s = Newest(0, LIFO(full_key_lifo));
    CHECK(s.buttons == (HidNpadButton_X | HidNpadButton_StickLUp | HidNpadButton_StickRDown) && s.analog_stick_l.y == 20000 && s.analog_stick_r.y == -30000 && s.attributes == HidNpadAttribute_IsConnected, "player 1's state");
    s = Newest(1, LIFO(joy_dual_lifo));
    CHECK(s.buttons == (HidNpadButton_Left | HidNpadButton_B) && s.attributes == (HidNpadAttribute_IsConnected | HidNpadAttribute_IsLeftConnected | HidNpadAttribute_IsRightConnected), "player 2's: both halves connected");
    s = Newest(2, LIFO(joy_left_lifo));
    CHECK(s.buttons == (HidNpadButton_LeftSL | HidNpadButton_Up | HidNpadButton_StickLUp) && s.analog_stick_l.x == 1000 && s.attributes == (HidNpadAttribute_IsConnected | HidNpadAttribute_IsLeftConnected), "player 3's, not turned");
    s = Newest(3, LIFO(joy_right_lifo));
    CHECK(s.buttons == (HidNpadButton_RightSR | HidNpadButton_A), "player 4's");
    HidNpadInternalState st;
    nx_shared_read(g_shm, Entry(2), &st, sizeof st);
    CHECK(st.device_type == HidDeviceTypeBits_JoyLeft && st.joy_assignment_mode == HidNpadJoyAssignmentMode_Single && st.system_properties.is_sl_sr_button_oriented &&
          !st.system_properties.is_plus_available && st.system_properties.is_minus_available && st.full_key_color.attribute == HidColorAttribute_NoController, "what a left Joy-Con is");

    // unplugged and plugged in again
    nx_player(2, 0, 2, 0, 0);
    nx_advance_ms(10);
    CHECK(Style(2) == 0 && Style(3) == JoyR, "player 3 left; the others stay");
    nx_player(2, 1, 0, 0, 0);
    nx_advance_ms(10);
    CHECK(Style(2) == Full, "player 3 came back with another controller");

    // DisconnectNpad, until a button is pressed
    const struct { u32 id, pad; u64 aruid; } one = { 1, 0, aruid };
    CHECK(serviceDispatchIn(hid, 107, one, .in_send_pid = true) == 0 && Style(1) == 0, "DisconnectNpad");
    nx_advance_ms(10);
    CHECK(Style(1) == 0, "stays away while its buttons do not change");
    nx_player(1, 1, 1, HidNpadButton_A, 0);
    nx_advance_ms(10);
    CHECK(Style(1) == Dual, "comes back when one is pressed");

    // a game for single Joy-Con with complete controllers: held sideways
    const s32 up[4] = { 0, 30000, 0, 0 }, right[4] = { 30000, 0, 0, 0 };
    nx_player(0, 1, 0, HidNpadButton_A | HidNpadButton_L | HidNpadButton_Plus, up);
    CHECK(SUPPORT(joys) == 0 && Style(0) == JoyR, "a complete controller as one right Joy-Con");
    s = Newest(0, LIFO(joy_right_lifo));
    CHECK(s.buttons == (HidNpadButton_X | HidNpadButton_RightSL | HidNpadButton_Plus | HidNpadButton_StickRLeft) && s.analog_stick_r.x == -30000 && s.analog_stick_r.y == 0, "east is X, L is SL, up is the Joy-Con's left (%llx)", (unsigned long long)s.buttons);
    const struct { u32 id, pad; u64 aruid; u64 half; } left_half = { 0, 0, aruid, 0 };
    CHECK(SUPPORT(all) == 0 && serviceDispatchIn(hid, 123, left_half, .in_send_pid = true) == 0 && Style(0) == Full, "assignment modes do not change a Pro Controller");
    nx_player(0, 1, 1, HidNpadButton_A, right);
    nx_advance_ms(10);
    s = Newest(0, LIFO(joy_left_lifo));
    CHECK(Style(0) == JoyL && s.buttons == (HidNpadButton_Down | HidNpadButton_StickLDown) && s.analog_stick_l.y == -30000, "half a pair (Single): the left one, sideways");
    const struct { u32 id, pad; u64 aruid; } zero = { 0, 0, aruid };
    CHECK(serviceDispatchIn(hid, 124, zero, .in_send_pid = true) == 0 && Style(0) == Dual, "and the pair again (Dual)");
    const struct { u32 a, b; u64 aruid; } swap = { 0, 3, aruid };
    CHECK(serviceDispatchIn(hid, 130, swap, .in_send_pid = true) == 0 && Style(0) == JoyR && Style(3) == Dual, "SwapNpadAssignment");
    serviceDispatchIn(hid, 130, swap, .in_send_pid = true);

    // the user's choice of how the controller appears
    nx_player(0, 1, 0, 0, 0);
    nx_present_as(2);
    nx_advance_ms(10);
    CHECK(Style(0) == Dual, "shown as a pair of Joy-Con");
    nx_present_as(0);
    CHECK(SUPPORT(dual) == 0 && Style(0) == Dual, "or because the game knows nothing else");
    SUPPORT(all);

    // motion: at rest, then half a turn in a second around z
    const float rest[3] = { 0, 0, -1 }, still[3] = { 0, 0, 0 }, spin[3] = { 0, 0, 0.25f };
    nx_motion(0, 0, rest, still);
    nx_motion(1, 0, rest, still);
    nx_motion(1, 1, rest, spin);
    nx_advance_ms(1000);
    HidSixAxisSensorState m = Sensor(0, 0);
    CHECK(m.attributes == HidSixAxisSensorAttribute_IsConnected && Near(m.acceleration.z, -1) && m.delta_time == 5000000 && Near(m.direction.direction[0][0], 1) && Near(m.direction.direction[2][2], 1), "a controller lying still");
    m = Sensor(1, 3);
    CHECK(Near(m.angular_velocity.z, 0.25f) && Near(m.angle.z, 0.25f) && Near(m.direction.direction[0][1], 1) && Near(m.direction.direction[1][0], -1) && Near(m.direction.direction[2][2], 1), "the right Joy-Con of a pair, a quarter turned to the left (%f, %f %f)", m.angle.z, m.direction.direction[0][0], m.direction.direction[0][1]);
    m = Sensor(1, 2);
    CHECK(Near(m.angle.z, 0) && Near(m.direction.direction[0][0], 1), "its left one did not move");
    u8 at_rest = 9;
    const struct { u32 handle, pad; u64 aruid; } right_sensor = { 5 | 1 << 8 | 1 << 16, 0, aruid }, left_sensor = { 4 | 1 << 8, 0, aruid };
    CHECK(serviceDispatchInOut(hid, 82, right_sensor, at_rest, .in_send_pid = true) == 0 && !at_rest && serviceDispatchInOut(hid, 82, left_sensor, at_rest, .in_send_pid = true) == 0 && at_rest, "IsSixAxisSensorAtRest");
    const float tilt[3] = { 0, 1, 0 }; // standing on its lower edge: the sensor's down is y
    nx_motion(0, 0, tilt, still);
    nx_advance_ms(12000);
    m = Sensor(0, 0);
    CHECK(Near(m.direction.direction[1][2], -1), "the accelerometer sets it upright in time (%f)", m.direction.direction[1][2]);

    // vibration
    const struct { u32 handle; HidVibrationValue v; u32 pad; u64 aruid; } vib = { 3 | 0 << 8 | 1 << 16, { 0.5f, 160, 0.25f, 320 }, 0, aruid };
    CHECK(sizeof vib == 32 && serviceDispatchIn(hid, 201, vib, .in_send_pid = true) == 0, "SendVibrationValue");
    float r[4] = { 0 };
    nx_rumbled(0, 1, r);
    CHECK(r[0] == 0.5f && r[2] == 0.25f && r[3] == 320, "reaches player 1's right half");
    HidVibrationValue back = { 0 };
    const struct { u32 handle, pad; u64 aruid; } which = { vib.handle, 0, aruid };
    CHECK(serviceDispatchInOut(hid, 202, which, back, .in_send_pid = true) == 0 && back.amp_low == 0.5f, "GetActualVibrationValue");
    const u32 handles[2] = { 4 | 1 << 8, 4 | 1 << 8 | 1 << 16 };
    const HidVibrationValue values[2] = { { 0.1f, 160, 0.2f, 320 }, { 3.0f, 160, 0, 320 } };
    nx_write(nx_buffer() + 0xF100, handles, sizeof handles);
    nx_write(nx_buffer() + 0xF200, values, sizeof values);
    CHECK(serviceDispatchIn(hid, 206, aruid, .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_In, SfBufferAttr_HipcPointer | SfBufferAttr_In },
                            .buffers = { { (void*)(uintptr_t)(nx_buffer() + 0xF100), sizeof handles }, { (void*)(uintptr_t)(nx_buffer() + 0xF200), sizeof values } }) == 0, "SendVibrationValues");
    nx_rumbled(1, 0, r);
    CHECK(r[0] == 0.1f && r[2] == 0.2f, "player 2's left half");
    nx_rumbled(1, 1, r);
    CHECK(r[0] == 1.0f, "too strong a value is cut to the strongest");
    u8 flag = 0, permitted = 9;
    CHECK(serviceDispatchIn(hid, 204, flag) == 0 && serviceDispatchOut(hid, 205, permitted) == 0 && !permitted, "PermitVibration(false)");
    nx_rumbled(1, 1, r);
    CHECK(r[0] == 0, "stops the motors");
    flag = 1;
    serviceDispatchIn(hid, 204, flag);
    u8 mounted = 9;
    const struct { u32 handle, pad; u64 aruid; } nobody = { 3 | 6 << 8, 0, aruid };
    CHECK(serviceDispatchInOut(hid, 211, which, mounted, .in_send_pid = true) == 0 && mounted == 1 && serviceDispatchInOut(hid, 211, nobody, mounted, .in_send_pid = true) == 0 && mounted == 0, "IsVibrationDeviceMounted");
    const struct { u32 handle; } info = { vib.handle };
    HidVibrationDeviceInfo di = { 0 };
    CHECK(serviceDispatchInOut(hid, 200, info, di) == 0 && di.type == HidVibrationDeviceType_LinearResonantActuator && di.position == HidVibrationDevicePosition_Right, "GetVibrationDeviceInfo");

    // touch: a finger down, moved, a second one, the first lifted
    HidTouchScreenLifo tl;
#define TOUCH() (nx_shared_read(g_shm, offsetof(HidSharedMemory, touchscreen), &tl, sizeof tl), tl.storage[tl.header.tail].state)
    const u32 first[3] = { 7, 100, 200 }, both[6] = { 7, 110, 210, 8, 5000, 700 }, second[3] = { 8, 640, 360 };
    nx_touch(1, first);
    nx_advance_ms(5);
    HidTouchScreenState t = TOUCH();
    CHECK(t.count == 1 && t.touches[0].finger_id == 7 && t.touches[0].x == 100 && t.touches[0].y == 200 && t.touches[0].attributes == HidTouchAttribute_Start && t.touches[0].diameter_x, "a finger touches the screen (%d)", t.count);
    nx_touch(2, both);
    nx_advance_ms(5);
    t = TOUCH();
    CHECK(t.count == 2 && t.touches[0].attributes == 0 && t.touches[0].x == 110 && t.touches[1].attributes == HidTouchAttribute_Start && t.touches[1].x == 1279, "it moves, a second one follows (kept on the screen)");
    nx_touch(1, second);
    nx_advance_ms(5);
    t = TOUCH();
    CHECK(t.count == 2 && t.touches[0].finger_id == 8 && t.touches[1].finger_id == 7 && t.touches[1].attributes == HidTouchAttribute_End, "the first is lifted");
    nx_touch(0, 0);
    nx_advance_ms(10);
    t = TOUCH();
    CHECK(t.count == 0 && tl.header.buffer_count == 17, "no finger left");
    nx_players_on(0);
}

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
    CHECK(l->header.buffer_count == 17 && l->header.count == 11 && newest->sampling_number == 2 * newest->state.sampling_number &&
          newest->state.sampling_number == 11, "lifo: 17 slots, 11 states (activation + 10 updates in 50 ms), consistent sampling numbers");
    CHECK(newest->state.buttons == (HidNpadButton_A | HidNpadButton_Plus | HidNpadButton_StickLDown) && newest->state.analog_stick_l.x == 12345 && newest->state.analog_stick_l.y == -32768 &&
          (newest->state.attributes & HidNpadAttribute_IsConnected), "host input reaches the newest handheld state, the stick as a button too");
    const HidNpadCommonStateAtomicStorage* prev = &l->storage[(l->header.tail + 16) % 17];
    CHECK(prev->state.sampling_number == 10, "previous state one sample older");
    CHECK(st.full_key_lifo.storage[st.full_key_lifo.header.tail].state.buttons == 0, "other styles' lifos carry no input");
    nx_advance_ms(200);
    nx_shared_read(shm, Entry(8), &st, sizeof st);
    int even = 1; // the newer SDKs take an odd number for a state that is being written, and look again
    for (int k = 0; k < 17; ++k) even &= !(st.handheld_lifo.storage[k].sampling_number & 1);
    CHECK(even, "the sampling numbers of finished states are even");
    CHECK(st.handheld_lifo.header.count == 16 && st.handheld_lifo.storage[st.handheld_lifo.header.tail].state.sampling_number == 51, "lifo wraps at 17 entries, 16 of them to be read");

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
    g_shm = shm;
    Players(&hid, aruid);
    serviceClose(&res);
    serviceClose(&hid);
    tipcClose(&sm);
    printf("hid vs libnx: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
