// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS "hid": controllers for applications. Written from switchbrew's HID services and HID Shared
// Memory pages; command ids, argument layouts and the shared-memory structures cross-checked with
// libnx's hid.c / hid.h (tests/test_hid_layout.c compares every offset NEXUS writes with libnx's
// struct definitions). Original NEXUS code.
//
// Shared memory (0x40000 bytes): NEXUS keeps the npad entries of the connected controller up to
// date every 5 ms of emulated time (sampling numbers advance, state lifos rotate). Which controller
// is connected follows the console state: handheld -> the Handheld npad (Joy-Con attached), docked
// -> a Pro Controller as player 1, provided the application supports that style and id. The
// buttons and sticks come from HostConfig's input callback (the NEXUS front end's controller
// mapping); without one, the controller is connected and idle. Touch screen, mouse, keyboard and
// debug pad lifos stay empty (no such input).
//
// Commands: 0 CreateAppletResource (IAppletResource 0 GetSharedMemoryHandle); 1, 11, 21, 31, 91
// Activate{DebugPad,TouchScreen,Mouse,Keyboard,Gesture}; 32 SendKeyboardLockKeyEvent; six-axis 66-69,
// 79-83 (fusion/zero-drift settings stored; the sensor reports rest); 100/101 Set/GetSupportedNpadStyleSet;
// 102 SetSupportedNpadIdType; 103/109 ActivateNpad(WithRevision); 104 DeactivateNpad;
// 106 AcquireNpadStyleSetUpdateEventHandle; 107 DisconnectNpad; 108 GetPlayerLedPattern;
// 120/121 Set/GetNpadJoyHoldType; 122-124 joy assignment modes; 128/129 handheld activation mode;
// 132 EnableUnintendedHomeButtonInputProtection; 200 GetVibrationDeviceInfo; 201 SendVibrationValue;
// 203 CreateActiveVibrationDeviceList (0 ActivateVibrationDevice); 206 SendVibrationValues;
// 1000/1001 Set/GetNpadCommunicationMode.
#include <algorithm>
#include <cstring>
#include <map>

#include "horizon/hid_layout.h"
#include "horizon/services.h"
#include "horizon/table_service.h"
#include "kernel/kernel.h"

namespace nexus::horizon {

namespace {
namespace L = hidlayout;

struct HidState {
    std::shared_ptr<HostConfig> cfg;
    kernel::Kernel* kernel = nullptr;
    std::shared_ptr<kernel::SharedMemory> shm;
    u32 supported_styles = 0;
    std::vector<u32> supported_ids;
    bool npad_active = false;
    int connected_index = -1; // entry index of the connected npad, -1 none
    u32 connected_style = 0;
    u64 sampling = 0;
    u64 hold_type = 1; // Horizontal (the console's default)
    u64 handheld_activation_mode = 0;
    u32 communication_mode = 0;
    std::map<u32, std::shared_ptr<kernel::ReadableEvent>> style_events;
    bool timer = false;

    u8* mem() { return shm->block->data(); }
    template <typename T> void Put(u64 off, T v) { std::memcpy(mem() + off, &v, sizeof v); }

    static int IndexOf(u32 id) { return id <= 7 ? static_cast<int>(id) : id == 0x20 ? 8 : id == 0x10 ? 9 : -1; }
    bool IdSupported(u32 id) const { return std::find(supported_ids.begin(), supported_ids.end(), id) != supported_ids.end(); }

    // (Re)connects the controller that fits the console state and the application's choices.
    void Reconnect() {
        int index = -1;
        u32 style = 0;
        if (npad_active) {
            if (!cfg->docked && (supported_styles & L::kStyleHandheld) && IdSupported(0x20)) { index = 8; style = L::kStyleHandheld; }
            else if ((supported_styles & L::kStyleFullKey) && IdSupported(0)) { index = 0; style = L::kStyleFullKey; }
        }
        if (index == connected_index && style == connected_style) return;
        if (connected_index >= 0) { // disconnect
            const u64 e = L::kNpad + L::kNpadEntrySize * static_cast<u64>(connected_index);
            std::memset(mem() + e, 0, L::kNpadEntrySize);
            Signal(connected_index == 8 ? 0x20u : static_cast<u32>(connected_index));
        }
        connected_index = index;
        connected_style = style;
        if (index < 0) return;
        const u64 e = L::kNpad + L::kNpadEntrySize * static_cast<u64>(index);
        std::memset(mem() + e, 0, L::kNpadEntrySize);
        Put<u32>(e + L::kStyleSet, style);
        Put<u32>(e + L::kJoyAssignmentMode, 0); // Dual
        if (style == L::kStyleFullKey) {
            Put<u32>(e + L::kFullKeyColor, 0);              // attribute Ok
            Put<u32>(e + L::kFullKeyColor + 4, 0x2D2D2D);   // body (dark grey)
            Put<u32>(e + L::kFullKeyColor + 8, 0xE6E6E6);   // buttons
            Put<u32>(e + L::kDeviceType, L::kDeviceFullKey);
        } else {
            Put<u32>(e + L::kJoyColor, 0);
            Put<u32>(e + L::kJoyColor + 4, 0x828282); Put<u32>(e + L::kJoyColor + 8, 0x0F0F0F);   // left body, buttons
            Put<u32>(e + L::kJoyColor + 12, 0x828282); Put<u32>(e + L::kJoyColor + 16, 0x0F0F0F); // right
            Put<u32>(e + L::kDeviceType, L::kDeviceHandheldLeft | L::kDeviceHandheldRight);
        }
        // system properties (bit fields as in libnx's HidNpadSystemProperties): powered (all three
        // power bits in handheld, where the console powers the Joy-Con), ABXY oriented, + and -
        // available, directional buttons available
        u64 props = (1ull << 3) | (1ull << 11) | (1ull << 13) | (1ull << 14) | (1ull << 15);
        if (style == L::kStyleHandheld) props |= 0x7ull << 3;
        Put<u64>(e + L::kSystemProperties, props);
        for (int i = 0; i < 3; ++i) Put<u32>(e + L::kBatteryLevel + 4 * i, 4);
        for (u64 lifo : {L::kFullKeyLifo, L::kHandheldLifo, L::kJoyDualLifo, L::kJoyLeftLifo, L::kJoyRightLifo, L::kPalmaLifo, L::kSystemExtLifo})
            Put<u64>(e + lifo + 8, L::kLifoEntries); // buffer_count
        Update();
        Signal(index == 8 ? 0x20u : static_cast<u32>(index));
    }

    void Signal(u32 id) {
        auto it = style_events.find(id);
        if (it != style_events.end()) kernel->SignalEvent(*it->second);
    }

    void PushState(u64 e, u64 lifo, u64 buttons, const i32 sticks[4], u32 attributes) {
        const u64 h = e + lifo;
        u64 tail, count;
        std::memcpy(&tail, mem() + h + 16, 8);
        std::memcpy(&count, mem() + h + 24, 8);
        tail = (tail + 1) % L::kLifoEntries;
        const u64 s = h + L::kLifoHeaderSize + L::kAtomicStateSize * tail;
        Put<u64>(s + 8, sampling);      // state.sampling_number
        Put<u64>(s + 16, buttons);
        for (int i = 0; i < 4; ++i) Put<i32>(s + 24 + 4 * i, sticks[i]);
        Put<u32>(s + 40, attributes);
        Put<u32>(s + 44, 0);
        Put<u64>(s, sampling);          // the storage's sampling number last (readers compare the two)
        Put<u64>(h + 16, tail);
        Put<u64>(h + 24, std::min<u64>(count + 1, L::kLifoEntries));
    }

    void Update() {
        if (connected_index < 0) return;
        ++sampling;
        const u64 e = L::kNpad + L::kNpadEntrySize * static_cast<u64>(connected_index);
        u64 buttons = 0;
        i32 sticks[4] = {0, 0, 0, 0};
        if (cfg->input) cfg->input(buttons, sticks);
        // the connected style's lifo carries the input; the others report the controller as
        // connected with no input (as the console does for styles the controller also matches)
        const u32 base_attr = connected_style == L::kStyleHandheld ? (1u | 2u | 4u | 16u) : 1u; // connected (+ wired, left/right attached)
        const u64 own = connected_style == L::kStyleHandheld ? L::kHandheldLifo : L::kFullKeyLifo;
        const i32 idle[4] = {0, 0, 0, 0};
        for (u64 lifo : {L::kFullKeyLifo, L::kHandheldLifo, L::kJoyDualLifo, L::kJoyLeftLifo, L::kJoyRightLifo, L::kPalmaLifo, L::kSystemExtLifo})
            PushState(e, lifo, lifo == own ? buttons : 0, lifo == own ? sticks : idle, lifo == own ? base_attr : 0);
    }
};

std::shared_ptr<kernel::ServiceObject> MakeHidService(std::shared_ptr<HidState> st) {
    auto s = std::make_shared<TableService>("hid");
    s->On(0, [st](CmifContext& c) { // CreateAppletResource(aruid) -> IAppletResource
        if (!st->timer) {
            st->timer = true;
            st->kernel = &c.kernel;
            c.kernel.AddHostTimer(96'000, [st] { st->Update(); }); // 5 ms
        }
        auto r = std::make_shared<TableService>("hid:IAppletResource");
        r->On(0, [st](CmifContext& c2) { c2.out_copy.push_back(st->shm); return kReplied; });
        c.out_objects.push_back(r);
        return kReplied;
    });
    for (u32 cmd : {1u, 11u, 21u, 31u, 32u, 91u, 66u, 67u, 69u, 70u, 72u, 79u, 81u, 104u, 107u, 122u, 123u, 124u, 132u, 201u, 206u}) s->On(cmd, Ack());
    s->On(68, Returns<u8>(0));  // IsSixAxisSensorFusionEnabled: fusion not enabled until asked
    s->On(80, Returns<u32>(1)); // GetGyroscopeZeroDriftMode: Standard
    s->On(82, Returns<u8>(1));  // IsSixAxisSensorAtRest
    s->On(83, Returns<u8>(0));  // IsFirmwareUpdateAvailableForSixAxisSensor
    s->On(100, [st](CmifContext& c) {
        u32 styles = 0;
        if (!c.In(0, styles)) return c.Gap("SetSupportedNpadStyleSet: input");
        st->supported_styles = styles;
        st->Reconnect();
        return kReplied;
    });
    s->On(101, [st](CmifContext& c) { c.Out<u32>(st->supported_styles); return kReplied; });
    s->On(102, [st](CmifContext& c) {
        std::vector<u8> ids;
        if (!c.ReadInBuffer(0, ids)) return c.Gap("SetSupportedNpadIdType: no id buffer");
        st->supported_ids.clear();
        for (size_t i = 0; i + 4 <= ids.size(); i += 4) { u32 id; std::memcpy(&id, ids.data() + i, 4); st->supported_ids.push_back(id); }
        st->Reconnect();
        return kReplied;
    });
    auto activate = [st](CmifContext&) { st->npad_active = true; st->Reconnect(); return kReplied; };
    s->On(103, activate);
    s->On(109, activate);
    s->On(106, [st](CmifContext& c) { // AcquireNpadStyleSetUpdateEventHandle(u32 id, aruid, u64)
        u32 id = 0;
        c.In(0, id);
        if (HidState::IndexOf(id) < 0) return c.Gap("AcquireNpadStyleSetUpdateEventHandle: invalid npad id");
        auto& ev = st->style_events[id];
        if (!ev) ev = std::make_shared<kernel::ReadableEvent>();
        // a controller already connected on that id counts as an update the caller has not seen yet
        if (st->connected_index == HidState::IndexOf(id)) ev->signaled = true;
        c.out_copy.push_back(ev);
        return kReplied;
    });
    s->On(108, [](CmifContext& c) { // GetPlayerLedPattern(u32 id) -> u64: the player LEDs of npads 1-8
        u32 id = 0;
        c.In(0, id);
        static const u64 kLeds[8] = {0x1, 0x3, 0x7, 0xF, 0x9, 0x5, 0xD, 0x6};
        c.Out<u64>(id < 8 ? kLeds[id] : 0);
        return kReplied;
    });
    s->On(120, [st](CmifContext& c) { c.In(8, st->hold_type); return kReplied; }); // (aruid, u64 type)
    s->On(121, [st](CmifContext& c) { c.Out<u64>(st->hold_type); return kReplied; });
    s->On(128, [st](CmifContext& c) { c.In(8, st->handheld_activation_mode); return kReplied; });
    s->On(129, [st](CmifContext& c) { c.Out<u64>(st->handheld_activation_mode); return kReplied; });
    s->On(200, [](CmifContext& c) { // GetVibrationDeviceInfo(u32 handle) -> {u32 type, u32 position}
        u32 h = 0;
        c.In(0, h);
        const u32 type = 1;                            // LinearResonantActuator (Joy-Con and Pro Controller)
        const u32 position = (h >> 16) & 0xFF ? 2 : 1; // handle byte 2 is the device index: 0 -> Left (1), 1 -> Right (2)
        c.Out<u32>(type);
        c.Out<u32>(position);
        return kReplied;
    });
    s->On(203, [](CmifContext& c) {
        auto l = std::make_shared<TableService>("hid:IActiveVibrationDeviceList");
        l->On(0, Ack());
        c.out_objects.push_back(l);
        return kReplied;
    });
    s->On(1000, [st](CmifContext& c) { c.In(8, st->communication_mode); return kReplied; });
    s->On(1001, [st](CmifContext& c) { c.Out<u64>(st->communication_mode); return kReplied; });
    return s;
}
} // namespace

std::shared_ptr<kernel::ServiceObject> MakeHid(std::shared_ptr<HostConfig> cfg) {
    auto st = std::make_shared<HidState>();
    st->cfg = std::move(cfg);
    st->shm = std::make_shared<kernel::SharedMemory>();
    st->shm->block = std::make_shared<mem::MemoryBlock>(L::kSize);
    st->shm->user_perm = mem::PermR;
    return MakeHidService(st);
}

} // namespace nexus::horizon
