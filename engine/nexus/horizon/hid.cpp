// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS "hid": controllers for applications. Written from switchbrew's HID services and HID Shared
// Memory pages; command ids, argument layouts and the shared-memory structures cross-checked with
// libnx's hid.c / hid.h (tests/test_hid_layout.c compares every offset NEXUS writes with libnx's
// struct definitions). Original NEXUS code.
//
// Shared memory (0x40000 bytes): every 5 ms of emulated time NEXUS writes what each player's controller
// (HostConfig::controllers, input/state.h) does into the entry of its npad: buttons and sticks in the
// style's lifo, the motion sensors in the style's sensor lifos, touches in the touch screen's lifo.
// Which npad and style a player gets follows the console and the application's choices: a single player
// in handheld mode is the Handheld npad (Joy-Con attached); otherwise players 1-8 are npads 1-8, as a
// Pro Controller, a pair of Joy-Con or one sideways Joy-Con, whichever the application supports and fits
// the controller best. Mouse, keyboard and debug pad lifos stay empty (no such input).
//
// Commands: 0 CreateAppletResource (IAppletResource 0 GetSharedMemoryHandle); 1, 11, 21, 31, 91
// Activate{DebugPad,TouchScreen,Mouse,Keyboard,Gesture}; 32 SendKeyboardLockKeyEvent; 66-72, 79-83 the
// six-axis sensors; 100/101 Set/GetSupportedNpadStyleSet; 102 SetSupportedNpadIdType; 103/109
// ActivateNpad(WithRevision); 104 DeactivateNpad; 106 AcquireNpadStyleSetUpdateEventHandle; 107
// DisconnectNpad; 108 GetPlayerLedPattern; 120/121 Set/GetNpadJoyHoldType; 122-127, 130, 133 joy
// assignment; 128/129 handheld activation mode; 132, 134-136 settings without effect here; 200-211
// vibration; 1000/1001 Set/GetNpadCommunicationMode.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>

#include "horizon/hid_layout.h"
#include "horizon/services.h"
#include "horizon/table_service.h"
#include "input/state.h"
#include "kernel/kernel.h"

namespace nexus::horizon {

namespace {
namespace L = hidlayout;

constexpr u32 kNone = ~0u;
constexpr u32 kEntries = 10; // npads 1-8, Handheld, Other
constexpr u32 kHandheld = 8;
constexpr float kStep = 0.005f; // seconds between two samples

// A sensor's orientation: turned by the gyroscope, held upright by the accelerometer.
struct Orientation {
    float q[4] = {1, 0, 0, 0}; // from the device's axes to the world's
    float angle[3] = {0, 0, 0}; // the turning added up, in revolutions

    void Axis(int i, float out[3]) const { // the device's axis i in the world
        const float w = q[0], x = q[1], y = q[2], z = q[3];
        if (i == 0) { out[0] = 1 - 2 * (y * y + z * z); out[1] = 2 * (x * y + w * z); out[2] = 2 * (x * z - w * y); }
        else if (i == 1) { out[0] = 2 * (x * y - w * z); out[1] = 1 - 2 * (x * x + z * z); out[2] = 2 * (y * z + w * x); }
        else { out[0] = 2 * (x * z + w * y); out[1] = 2 * (y * z - w * x); out[2] = 1 - 2 * (x * x + y * y); }
    }
    void Step(const input::Motion& m) {
        float w[3]; // radians per second
        for (int i = 0; i < 3; ++i) { angle[i] += m.gyro[i] * kStep; w[i] = m.gyro[i] * 6.28318531f; }
        const float len = std::sqrt(m.accel[0] * m.accel[0] + m.accel[1] * m.accel[1] + m.accel[2] * m.accel[2]);
        if (len > 0.8f && len < 1.2f) { // not being shaken: down is where the accelerometer says
            float down[3]; // the world's -z in the device's axes, as this orientation has it
            for (int i = 0; i < 3; ++i) { float a[3]; Axis(i, a); down[i] = -a[2]; }
            const float a[3] = {m.accel[0] / len, m.accel[1] / len, m.accel[2] / len};
            for (int i = 0; i < 3; ++i) w[i] += a[(i + 1) % 3] * down[(i + 2) % 3] - a[(i + 2) % 3] * down[(i + 1) % 3];
        }
        const float h = kStep / 2, d[4] = {-q[1] * w[0] - q[2] * w[1] - q[3] * w[2], q[0] * w[0] + q[2] * w[2] - q[3] * w[1],
                                           q[0] * w[1] - q[1] * w[2] + q[3] * w[0], q[0] * w[2] + q[1] * w[1] - q[2] * w[0]};
        float n = 0;
        for (int i = 0; i < 4; ++i) { q[i] += d[i] * h; n += q[i] * q[i]; }
        for (float& v : q) v /= std::sqrt(n);
    }
};

struct Npad { // one entry of the shared memory
    u32 player = kNone, style = 0; // the player whose controller it is, and how it appears
    Orientation orientation[2];
    bool fresh = false; // connected, nothing written yet
};

struct HidState {
    std::shared_ptr<HostConfig> cfg;
    kernel::Kernel* kernel = nullptr;
    std::shared_ptr<kernel::SharedMemory> shm;
    u32 supported_styles = 0;
    std::vector<u32> supported_ids;
    bool npad_active = false;
    Npad npads[kEntries];
    input::Frame frame;
    u32 place[input::kPlayers] = {0, 1, 2, 3, 4, 5, 6, 7}; // the npad (1-8) of each player (SwapNpadAssignment)
    u32 single[kEntries] = {};            // joy assignment mode: 0 dual, else 1 + the half chosen (1 left, 2 right)
    bool asleep[input::kPlayers] = {};    // disconnected by the application, until a button is pressed
    u64 pressed[input::kPlayers] = {};
    std::vector<input::Touch> touching;
    u64 sampling = 0, touch_sampling = 0;
    u64 hold_type = 1; // Horizontal (the console's default)
    u64 handheld_activation_mode = 0;
    u32 communication_mode = 0;
    float fusion[2] = {0.03f, 0.4f};
    bool fusion_on = true, vibration_permitted = true;
    u32 zero_drift = 1; // Standard
    float accelerometer[2] = {0.0f, 1.0f};
    u32 accelerometer_mode = 1;
    bool passthrough = false, usb_pads = false, home_protection = true;
    std::map<u32, input::Rumble> vibration; // what was last sent, by device handle
    std::map<u32, std::shared_ptr<kernel::ReadableEvent>> style_events;
    bool timer = false;

    u8* mem() { return shm->block->data(); }
    // Applications read this memory while it changes, on other cores: each value is stored whole, in program order.
    template <typename T> void Put(u64 off, T v) { HostStore(mem() + off, &v, sizeof v); }
    static u64 EntryAt(u32 i) { return L::kNpad + L::kNpadEntrySize * i; }

    static int IndexOf(u32 id) { return id <= 7 ? static_cast<int>(id) : id == 0x20 ? 8 : id == 0x10 ? 9 : -1; }
    static u32 IdOf(u32 index) { return index == kHandheld ? 0x20 : index == 9 ? 0x10 : index; }
    bool IdSupported(u32 id) const { return std::find(supported_ids.begin(), supported_ids.end(), id) != supported_ids.end(); }

    void ReadControllers() {
        frame = input::Frame{};
        if (cfg->controllers) cfg->controllers(frame);
        else { // one controller, always connected
            frame.pads[0].connected = true;
            if (cfg->input) cfg->input(frame.pads[0].buttons, frame.pads[0].sticks);
        }
        for (u32 p = 0; p < input::kPlayers; ++p) {
            input::PadState& s = frame.pads[p];
            if (asleep[p] && (!s.connected || (s.buttons & ~pressed[p]))) asleep[p] = false;
            pressed[p] = s.buttons;
            if (asleep[p]) s.connected = false;
        }
    }

    // The npad and style a player's controller gets; false: this application cannot use it.
    bool Choose(u32 player, u32 players, u32& index, u32& style) const {
        const input::PadState& s = frame.pads[player];
        const bool half = s.kind == input::PadKind::JoyLeft || s.kind == input::PadKind::JoyRight;
        const bool attached = player == 0 && !cfg->docked && !half && (supported_styles & L::kStyleHandheld) && IdSupported(0x20);
        const input::Present as = cfg->present_as;
        if (attached && players == 1 && (as == input::Present::Automatic || as == input::Present::Handheld)) { index = kHandheld; style = L::kStyleHandheld; return true; }
        index = place[player];
        if (IdSupported(index)) {
            u32 order[4] = {L::kStyleFullKey, L::kStyleJoyDual, L::kStyleJoyRight, L::kStyleJoyLeft};
            if (s.kind == input::PadKind::JoyLeft) { order[0] = L::kStyleJoyLeft; order[2] = L::kStyleFullKey; order[3] = 0; }
            else if (s.kind == input::PadKind::JoyRight) { order[0] = L::kStyleJoyRight; order[2] = L::kStyleFullKey; order[3] = 0; }
            else if (as == input::Present::JoyPair || (s.kind == input::PadKind::JoyPair && as != input::Present::Pro)) std::swap(order[0], order[1]);
            for (u32 o : order) {
                if (!(supported_styles & o)) continue;
                style = o;
                if (o == L::kStyleJoyDual && single[index] && !half) { // the application asked for half a pair
                    const u32 want = single[index] == 1 ? L::kStyleJoyLeft : L::kStyleJoyRight;
                    if (supported_styles & want) style = want;
                }
                return true;
            }
        }
        if (attached) { index = kHandheld; style = L::kStyleHandheld; return true; }
        return false;
    }

    // Connects and disconnects npads so that every connected controller has the one it should have.
    void Reconnect() {
        Npad next[kEntries];
        if (npad_active) {
            u32 players = 0;
            for (const input::PadState& s : frame.pads) players += s.connected;
            for (u32 p = 0; p < input::kPlayers; ++p) {
                u32 index = 0, style = 0;
                if (!frame.pads[p].connected || !Choose(p, players, index, style) || next[index].player != kNone) continue;
                next[index].player = p;
                next[index].style = style;
            }
        }
        for (u32 i = 0; i < kEntries; ++i) {
            if (next[i].player == npads[i].player && next[i].style == npads[i].style) continue;
            const bool same = next[i].style == npads[i].style;
            npads[i] = next[i];
            if (same) continue; // another controller took the place: nothing the application sees
            std::memset(mem() + EntryAt(i), 0, L::kNpadEntrySize);
            if (npads[i].style) { Describe(i); npads[i].fresh = true; }
            auto it = style_events.find(IdOf(i));
            if (it != style_events.end() && kernel) kernel->SignalEvent(*it->second);
        }
    }
    // What a newly connected controller is.
    void Describe(u32 i) {
        const u64 e = EntryAt(i);
        const u32 style = npads[i].style;
        Put<u32>(e + L::kStyleSet, style);
        Put<u32>(e + L::kJoyAssignmentMode, style == L::kStyleJoyLeft || style == L::kStyleJoyRight ? 1 : 0); // Single or Dual
        const bool left = style & (L::kStyleHandheld | L::kStyleJoyDual | L::kStyleJoyLeft), right = style & (L::kStyleHandheld | L::kStyleJoyDual | L::kStyleJoyRight);
        Put<u32>(e + L::kFullKeyColor, style == L::kStyleFullKey ? 0 : 2); // attribute: Ok, or NoController
        Put<u32>(e + L::kJoyColor, left || right ? 0 : 2);
        if (style == L::kStyleFullKey) {
            Put<u32>(e + L::kFullKeyColor + 4, 0x2D2D2D);   // body (dark grey)
            Put<u32>(e + L::kFullKeyColor + 8, 0xE6E6E6);   // buttons
        }
        if (left) { Put<u32>(e + L::kJoyColor + 4, 0x828282); Put<u32>(e + L::kJoyColor + 8, 0x0F0F0F); }   // body, buttons
        if (right) { Put<u32>(e + L::kJoyColor + 12, 0x828282); Put<u32>(e + L::kJoyColor + 16, 0x0F0F0F); }
        Put<u32>(e + L::kDeviceType, style == L::kStyleFullKey ? L::kDeviceFullKey : style == L::kStyleHandheld ? L::kDeviceHandheldLeft | L::kDeviceHandheldRight
                                     : (left ? L::kDeviceJoyLeft : 0) | (right ? L::kDeviceJoyRight : 0));
        for (u64 lifo : {L::kFullKeyLifo, L::kHandheldLifo, L::kJoyDualLifo, L::kJoyLeftLifo, L::kJoyRightLifo, L::kPalmaLifo, L::kSystemExtLifo})
            Put<u64>(e + lifo + 8, L::kLifoEntries); // buffer_count
        for (u32 k = 0; k < 6; ++k) Put<u64>(e + L::kSixAxisLifos + k * L::kSixAxisLifoSize + 8, L::kLifoEntries);
    }

    // Starts a new sample of a lifo and returns where its state goes; Close makes it the newest. A reader takes a
    // state if its storage's sampling number is the same before and after, and, in the newer SDKs, even: the storage has twice
    // the state's own number, and one more while the state changes. (Seen in FINAL FANTASY RESONANCE, which read a motion
    // sensor's 16 newest states again and again for ever: every other number was odd.)
    u64 Slot(u64 lifo, u64 state_size) {
        u64 tail;
        std::memcpy(&tail, mem() + lifo + 16, 8);
        const u64 storage = lifo + L::kLifoHeaderSize + state_size * ((tail + 1) % L::kLifoEntries);
        u64 before;
        std::memcpy(&before, mem() + storage, 8);
        Put<u64>(storage, before | 1);
        HostFence();
        return storage + 8;
    }
    void Close(u64 lifo, u64 state_size, u64 number) {
        u64 tail, count;
        std::memcpy(&tail, mem() + lifo + 16, 8);
        std::memcpy(&count, mem() + lifo + 24, 8);
        tail = (tail + 1) % L::kLifoEntries;
        HostFence();
        Put<u64>(lifo + L::kLifoHeaderSize + state_size * tail, number << 1);
        Put<u64>(lifo + 16, tail);
        Put<u64>(lifo + 24, std::min<u64>(count + 1, L::kLifoEntries - 1)); // (one is always being written)
    }
    void PushButtons(u64 lifo, u64 buttons, const i32 sticks[4], u32 attributes) {
        const u64 s = Slot(lifo, L::kAtomicStateSize);
        Put<u64>(s, sampling);
        Put<u64>(s + 8, buttons);
        for (int i = 0; i < 4; ++i) Put<i32>(s + 16 + 4 * i, sticks[i]);
        Put<u32>(s + 32, attributes);
        Put<u32>(s + 36, 0);
        Close(lifo, L::kAtomicStateSize, sampling);
    }
    void PushMotion(u64 lifo, const input::Motion& m, const Orientation& o) {
        const u64 s = Slot(lifo, L::kSixAxisStateSize);
        Put<u64>(s, 5'000'000); // nanoseconds since the last sample
        Put<u64>(s + 8, sampling);
        for (int i = 0; i < 3; ++i) { Put<float>(s + 16 + 4 * i, m.accel[i]); Put<float>(s + 28 + 4 * i, m.gyro[i]); Put<float>(s + 40 + 4 * i, o.angle[i]); }
        for (int i = 0; i < 3; ++i) { float a[3]; o.Axis(i, a); for (int k = 0; k < 3; ++k) Put<float>(s + 52 + 12 * i + 4 * k, a[k]); }
        Put<u32>(s + 88, 1); // connected
        Put<u32>(s + 92, 0);
        Close(lifo, L::kSixAxisStateSize, sampling);
    }

    void Write(u32 i) {
        Npad& n = npads[i];
        n.fresh = false;
        const u64 e = EntryAt(i);
        input::PadState s = frame.pads[n.player];
        const bool half = n.style == L::kStyleJoyLeft || n.style == L::kStyleJoyRight;
        if (half && s.kind != input::PadKind::JoyLeft && s.kind != input::PadKind::JoyRight) s = input::Sideways(s, n.style == L::kStyleJoyLeft);
        if (n.style == L::kStyleJoyLeft) s.sticks[2] = s.sticks[3] = 0; // it has one stick
        if (n.style == L::kStyleJoyRight) s.sticks[0] = s.sticks[1] = 0;
        constexpr i32 t = 0x4000; // the sticks as buttons, from half way on
        const i32* k = s.sticks;
        const std::pair<bool, u64> as_buttons[] = {
            {k[0] < -t, input::StickLLeft}, {k[1] > t, input::StickLUp}, {k[0] > t, input::StickLRight}, {k[1] < -t, input::StickLDown},
            {k[2] < -t, input::StickRLeft}, {k[3] > t, input::StickRUp}, {k[2] > t, input::StickRRight}, {k[3] < -t, input::StickRDown}};
        for (const auto& [on, bit] : as_buttons) if (on) s.buttons |= bit;
        // power, and what the controller has (bit fields as in libnx's HidNpadSystemProperties)
        const bool handheld = n.style == L::kStyleHandheld;
        u64 props = 0;
        if (s.charging) props |= n.style == L::kStyleFullKey ? 1 : 6;
        if (handheld) props |= 7ull << 3; // (the console powers attached Joy-Con)
        else if (n.style == L::kStyleFullKey) props |= 1ull << 3;
        props |= half ? 1ull << 12 : 1ull << 11; // SL and SR, or A B X Y, are on top
        if (n.style != L::kStyleJoyLeft) props |= 1ull << 13;  // plus
        if (n.style != L::kStyleJoyRight) props |= 1ull << 14 | 1ull << 15; // minus, directional buttons
        Put<u64>(e + L::kSystemProperties, props);
        for (int b = 0; b < 3; ++b) Put<u32>(e + L::kBatteryLevel + 4 * b, s.battery);

        // the style's own lifo carries the input; the others say that they are not connected
        const u64 own = handheld ? L::kHandheldLifo : n.style == L::kStyleFullKey ? L::kFullKeyLifo : n.style == L::kStyleJoyDual ? L::kJoyDualLifo : n.style == L::kStyleJoyLeft ? L::kJoyLeftLifo : L::kJoyRightLifo;
        const u32 attr = handheld ? 1u | 2u | 4u | 16u : n.style == L::kStyleFullKey ? 1u | (s.wired ? 2u : 0) // connected, wired, left / right connected
                       : 1u | (n.style != L::kStyleJoyRight ? 4u : 0) | (n.style != L::kStyleJoyLeft ? 16u : 0);
        const i32 idle[4] = {0, 0, 0, 0};
        for (u64 lifo : {L::kFullKeyLifo, L::kHandheldLifo, L::kJoyDualLifo, L::kJoyLeftLifo, L::kJoyRightLifo, L::kPalmaLifo, L::kSystemExtLifo})
            PushButtons(e + lifo, lifo == own ? s.buttons : 0, lifo == own ? s.sticks : idle, lifo == own ? attr : 0);
        // the sensors (without one the controller lies still)
        const bool dual = n.style == L::kStyleJoyDual;
        const u32 first = n.style == L::kStyleFullKey ? 0 : handheld ? 1 : dual ? 2 : n.style == L::kStyleJoyLeft ? 4 : 5;
        for (u32 m = 0; m < (dual ? 2u : 1u); ++m) {
            n.orientation[m].Step(s.motion[m]);
            PushMotion(e + L::kSixAxisLifos + (first + m) * L::kSixAxisLifoSize, s.motion[m], n.orientation[m]);
        }
    }

    void WriteTouches() {
        ++touch_sampling;
        Put<u64>(L::kTouch + 8, L::kLifoEntries);
        const u64 s = Slot(L::kTouch, L::kTouchStateSize);
        u32 count = 0;
        auto put = [&](const input::Touch& t, u32 attributes) {
            if (count == 16) return;
            const u64 at = s + 16 + 0x28 * count++;
            Put<u64>(at, 0);
            Put<u32>(at + 8, attributes);
            Put<u32>(at + 12, t.id);
            Put<u32>(at + 16, std::min(t.x, 1279u));
            Put<u32>(at + 20, std::min(t.y, 719u));
            Put<u32>(at + 24, 15); // a fingertip
            Put<u32>(at + 28, 15);
            Put<u64>(at + 32, 0);
        };
        auto among = [](const std::vector<input::Touch>& v, u32 id) { return std::any_of(v.begin(), v.end(), [&](const input::Touch& t) { return t.id == id; }); };
        for (const input::Touch& t : frame.touches) put(t, among(touching, t.id) ? 0 : 1); // Start
        for (const input::Touch& t : touching) if (!among(frame.touches, t.id)) put(t, 2); // End, once
        touching = frame.touches;
        Put<u64>(s, touch_sampling);
        Put<u32>(s + 8, count);
        Put<u32>(s + 12, 0);
        Close(L::kTouch, L::kTouchStateSize, touch_sampling);
    }

    void Update() {
        ReadControllers();
        ++sampling;
        Reconnect();
        for (u32 i = 0; i < kEntries; ++i) if (npads[i].style) Write(i);
        WriteTouches();
    }

    // After a command changed what is supported: a controller that connects has its first state at once.
    void Refresh() {
        ReadControllers();
        Reconnect();
        if (std::any_of(std::begin(npads), std::end(npads), [](const Npad& n) { return n.fresh; })) ++sampling;
        for (u32 i = 0; i < kEntries; ++i) if (npads[i].fresh) Write(i);
    }

    // The npad entry a sensor or vibration device handle names: {style index, npad id, device, 0}.
    Npad* OfHandle(u32 h) { const int i = IndexOf(h >> 8 & 0xFF); return i < 0 || !npads[i].style ? nullptr : &npads[i]; }
    void Vibrate(u32 h, const input::Rumble& r) {
        vibration[h & 0xFFFFFF] = r;
        const Npad* n = OfHandle(h);
        if (!n || !cfg->rumble) return;
        auto sane = [](float v) { return std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.0f; };
        input::Rumble out = r;
        out.low_amp = vibration_permitted ? sane(r.low_amp) : 0;
        out.high_amp = vibration_permitted ? sane(r.high_amp) : 0;
        cfg->rumble(n->player, (h >> 16 & 0xFF) != 0, out);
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
    for (u32 cmd : {1u, 11u, 21u, 31u, 32u, 91u, 66u, 67u, 126u, 127u, 134u, 135u, 136u, 207u, 209u, 210u}) s->On(cmd, Ack());
    s->On(68, [st](CmifContext& c) { c.Out<u8>(st->fusion_on); return kReplied; }); // IsSixAxisSensorFusionEnabled
    s->On(69, [st](CmifContext& c) { u8 on = 1; c.In(0, on); st->fusion_on = on != 0; return kReplied; });
    s->On(70, [st](CmifContext& c) { c.In(4, st->fusion[0]); c.In(8, st->fusion[1]); return kReplied; });
    s->On(71, [st](CmifContext& c) { c.Out<float>(st->fusion[0]); c.Out<float>(st->fusion[1]); return kReplied; });
    s->On(72, [st](CmifContext&) { st->fusion[0] = 0.03f; st->fusion[1] = 0.4f; return kReplied; });
    s->On(79, [st](CmifContext& c) { c.In(4, st->zero_drift); return kReplied; }); // Set, Get, ResetGyroscopeZeroDriftMode
    s->On(80, [st](CmifContext& c) { c.Out<u32>(st->zero_drift); return kReplied; });
    s->On(81, [st](CmifContext&) { st->zero_drift = 1; return kReplied; });
    s->On(82, [st](CmifContext& c) { // IsSixAxisSensorAtRest
        u32 h = 0;
        c.In(0, h);
        const Npad* n = st->OfHandle(h);
        bool rest = true;
        if (n) for (float v : st->frame.pads[n->player].motion[(h >> 16 & 0xFF) != 0].gyro) rest = rest && std::abs(v) < 0.01f;
        c.Out<u8>(rest);
        return kReplied;
    });
    s->On(83, Returns<u8>(0));  // IsFirmwareUpdateAvailableForSixAxisSensor
    // Set, Get, ResetAccelerometerParameters and ...PlayMode: kept (motion is given to games as the controller reports it)
    s->On(73, [st](CmifContext& c) { c.In(4, st->accelerometer[0]); c.In(8, st->accelerometer[1]); return kReplied; });
    s->On(74, [st](CmifContext& c) { c.Out<float>(st->accelerometer[0]); c.Out<float>(st->accelerometer[1]); return kReplied; });
    s->On(75, [st](CmifContext&) { st->accelerometer[0] = 0.0f; st->accelerometer[1] = 1.0f; return kReplied; });
    s->On(76, [st](CmifContext& c) { c.In(4, st->accelerometer_mode); return kReplied; });
    s->On(77, [st](CmifContext& c) { c.Out<u32>(st->accelerometer_mode); return kReplied; });
    s->On(78, [st](CmifContext&) { st->accelerometer_mode = 1; return kReplied; });
    s->On(84, [st](CmifContext& c) { u8 on = 0; c.In(0, on); st->passthrough = on != 0; return kReplied; }); // EnableSixAxisSensorUnalteredPassthrough
    s->On(85, [st](CmifContext& c) { c.Out<u8>(st->passthrough); return kReplied; });
    // the old pad interface of the first games: it has no pads (they use npads, as every game must)
    s->On(40, GivesEvent(std::make_shared<kernel::ReadableEvent>())); // AcquireXpadIdEventHandle
    s->On(55, Returns<i64>(0));                                       // GetXpadIds
    // USB pads, batteries, how a controller is connected (NpadInterfaceType: 1 Bluetooth, 2 rail)
    s->On(26, Ack());               // ActivateDebugMouse
    s->On(59, Returns<i64>(0));     // GetJoyXpadIds: none
    for (u32 cmd : {60u, 61u, 63u, 86u, 92u, 1002u, 1004u}) s->On(cmd, Ack()); // Xpad motion, StoreSixAxisSensorCalibrationParameter, SetGestureOutputRanges, SetTouchScreenConfiguration, -Resolution
    s->On(1003, Returns<u8>(0));    // IsFirmwareUpdateNeededForNotification
    s->On(407, Returns<u32>(0));    // GetNpadOfHighestBatteryLevel
    // the Poke Ball Plus: none is connected, so there is no handle, and nothing to do with one
    for (u32 cmd = 500; cmd <= 528; ++cmd)
        if (cmd != 522 && cmd != 523 && cmd != 525) s->On(cmd, [](CmifContext& c) { c.result = kernel::Result{202, 3302}; return kReplied; });
    s->On(400, [st](CmifContext& c) { c.Out<u8>(st->usb_pads); return kReplied; });
    s->On(401, [st](CmifContext& c) { u8 on = 0; c.In(0, on); st->usb_pads = on != 0; return kReplied; });
    s->On(402, Returns<u8>(0));
    s->On(403, Returns<u8>(1)); // HasBattery
    s->On(404, [](CmifContext& c) { c.Out<u8>(1); c.Out<u8>(1); return kReplied; });
    s->On(405, [](CmifContext& c) { u32 id = 0; c.In(0, id); c.Out<u8>(id == 0x20 ? 2 : 1); return kReplied; }); // GetNpadInterfaceType
    s->On(406, [](CmifContext& c) { u32 id = 0; c.In(0, id); c.Out<u8>(id == 0x20 ? 2 : 1); c.Out<u8>(id == 0x20 ? 2 : 1); return kReplied; });
    s->On(131, [st](CmifContext& c) { c.Out<u8>(st->home_protection); return kReplied; }); // IsUnintendedHomeButtonInputProtectionEnabled
    s->On(132, [st](CmifContext& c) { u8 on = 0; c.In(0, on); st->home_protection = on != 0; return kReplied; });
    // 41, 51, 56-65: the old pads; 89, 137, 212 (a GameCube controller's motor); 300-310: the console's own motion sensor (it has no readings);
    // 522-525: Poke Ball Plus may be looked for (there is none)
    for (u32 cmd : {41u, 51u, 56u, 64u, 65u, 89u, 137u, 212u, 300u, 301u, 302u, 303u, 304u, 305u, 306u, 307u, 308u, 310u, 522u, 523u, 525u}) s->On(cmd, Ack());
    s->On(309, Returns<float>(1.0f)); // GetSevenSixAxisSensorFusionStrength
    s->On(100, [st](CmifContext& c) {
        u32 styles = 0;
        if (!c.In(0, styles)) return c.Gap("SetSupportedNpadStyleSet: input");
        st->supported_styles = styles;
        st->Refresh();
        return kReplied;
    });
    s->On(101, [st](CmifContext& c) { c.Out<u32>(st->supported_styles); return kReplied; });
    s->On(102, [st](CmifContext& c) {
        std::vector<u8> ids;
        if (!c.ReadInBuffer(0, ids)) return c.Gap("SetSupportedNpadIdType: no id buffer");
        st->supported_ids.clear();
        for (size_t i = 0; i + 4 <= ids.size(); i += 4) { u32 id; std::memcpy(&id, ids.data() + i, 4); st->supported_ids.push_back(id); }
        st->Refresh();
        return kReplied;
    });
    auto activate = [st](CmifContext&) { st->npad_active = true; st->Refresh(); return kReplied; };
    s->On(103, activate);
    s->On(109, activate);
    s->On(106, [st](CmifContext& c) { // AcquireNpadStyleSetUpdateEventHandle(u32 id, aruid, u64)
        u32 id = 0;
        c.In(0, id);
        if (HidState::IndexOf(id) < 0) return c.Gap("AcquireNpadStyleSetUpdateEventHandle: invalid npad id");
        auto& ev = st->style_events[id];
        if (!ev) ev = std::make_shared<kernel::ReadableEvent>();
        // a controller already connected on that id counts as an update the caller has not seen yet
        if (st->npads[HidState::IndexOf(id)].style) ev->signaled = true;
        c.out_copy.push_back(ev);
        return kReplied;
    });
    s->On(104, [st](CmifContext&) { st->npad_active = false; st->Refresh(); return kReplied; });
    s->On(107, [st](CmifContext& c) { // DisconnectNpad: until its player presses a button
        u32 id = 0;
        c.In(0, id);
        const int i = HidState::IndexOf(id);
        if (i >= 0 && st->npads[i].style) { const u32 p = st->npads[i].player; st->asleep[p] = true; st->Refresh(); }
        return kReplied;
    });
    auto assign = [st](CmifContext& c, u32 mode) { // the joy assignment mode of one npad
        u32 id = 0;
        c.In(0, id);
        if (const int i = HidState::IndexOf(id); i >= 0) { st->single[i] = mode; st->Refresh(); }
        return kReplied;
    };
    s->On(122, [assign](CmifContext& c) { return assign(c, 1); }); // SingleByDefault: the left one
    s->On(123, [assign](CmifContext& c) { u64 half = 0; c.In(16, half); return assign(c, half ? 2 : 1); });
    s->On(124, [assign](CmifContext& c) { return assign(c, 0); });
    s->On(125, [st, assign](CmifContext& c) { u32 other = 0; c.In(4, other); if (const int i = HidState::IndexOf(other); i >= 0) st->single[i] = 0; return assign(c, 0); });
    s->On(133, [assign](CmifContext& c) { // SingleWithDestination: the other half gets no npad of its own here
        u64 half = 0;
        c.In(16, half);
        assign(c, half ? 2 : 1);
        c.Out<u32>(0);
        c.Out<u32>(0);
        return kReplied;
    });
    s->On(130, [st](CmifContext& c) { // SwapNpadAssignment
        u32 a = 0, b = 0;
        c.In(0, a);
        c.In(4, b);
        if (a > 7 || b > 7) return c.Gap("SwapNpadAssignment of the handheld controller");
        for (u32& p : st->place) p = p == a ? b : p == b ? a : p;
        st->Refresh();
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
        l->On(0, Ack()); // ActivateVibrationDevice
        c.out_objects.push_back(l);
        return kReplied;
    });
    s->On(201, [st](CmifContext& c) { // SendVibrationValue(handle, value)
        u32 h = 0;
        input::Rumble r;
        if (!c.In(0, h) || !c.In(4, r)) return c.Gap("SendVibrationValue without its value");
        st->Vibrate(h, r);
        return kReplied;
    });
    s->On(202, [st](CmifContext& c) { u32 h = 0; c.In(0, h); const auto it = st->vibration.find(h & 0xFFFFFF); c.Out(it == st->vibration.end() ? input::Rumble{} : it->second); return kReplied; });
    s->On(204, [st](CmifContext& c) { u8 on = 1; c.In(0, on); st->vibration_permitted = on != 0; if (!on) for (const auto& [h, r] : std::map(st->vibration)) st->Vibrate(h, r); return kReplied; });
    s->On(205, [st](CmifContext& c) { c.Out<u8>(st->vibration_permitted); return kReplied; });
    for (u32 cmd : {137u, 138u, 139u, 140u, 150u, 151u, 160u, 311u, 312u, 320u, 321u, 322u, 323u, 324u, 3114u, 3134u, 3135u, 3136u, 3137u, 3138u, 3141u, 3142u, 3143u, 3144u, 3145u, 3146u, 3147u, 3148u, 3149u})
        if (!s->Has(cmd)) s->On(cmd, UnknownForSwitch2("hid"));
    s->On(3150, Ack()); // SetMouseLibraryVersion
    s->On(213, [st](CmifContext& c) { // SendVibrationValueInMode(mode, handle, value) (the first two in an order not known: a handle begins with a style, which is not 0 or 2)
        u32 a[2] = {};
        input::Rumble r;
        if (!c.In(0, a[0]) || !c.In(4, a[1]) || !c.In(8, r)) return c.Gap("SendVibrationValueInMode without its value");
        st->Vibrate(a[1] > 2 ? a[1] : a[0], r);
        return kReplied;
    });
    s->On(220, [st](CmifContext& c) { u32 h = 0; c.In(0, h); c.Out<u8>(st->OfHandle(h) != nullptr); return kReplied; }); // IsOunceVibrationDeviceMounted
    const TableService::Fn several = [st](CmifContext& c) { // SendVibrationValues: a list of handles and one of values
        std::vector<u8> handles, values;
        if (!c.ReadInBuffer(0, handles) || !c.ReadInBuffer(1, values)) return c.Gap("SendVibrationValues without its lists");
        for (size_t i = 0; i * 4 + 4 <= handles.size() && (i + 1) * sizeof(input::Rumble) <= values.size(); ++i) {
            u32 h;
            input::Rumble r;
            std::memcpy(&h, handles.data() + i * 4, 4);
            std::memcpy(&r, values.data() + i * sizeof r, sizeof r);
            st->Vibrate(h, r);
        }
        return kReplied;
    };
    s->On(206, several).On(214, several); // (214: the same in a mode)
    s->On(208, Returns<u64>(0)); // GetActualVibrationGcErmCommand: a GameCube controller's motor, stopped
    s->On(211, [st](CmifContext& c) { u32 h = 0; c.In(0, h); c.Out<u8>(st->OfHandle(h) != nullptr); return kReplied; }); // IsVibrationDeviceMounted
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
