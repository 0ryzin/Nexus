// SPDX-License-Identifier: GPL-3.0-or-later
// What the players' controllers do at one moment, as the console's own hardware would report it: the
// boundary between the host's controllers (input/pads.h) or keyboard and the guest's hid service
// (horizon/hid.cpp). Original NEXUS code.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

#include "common/types.h"

namespace nexus::input {

// Buttons, with the bits of the console's HidNpadButton.
enum Button : u64 {
    A = 1ull << 0, B = 1ull << 1, X = 1ull << 2, Y = 1ull << 3, StickL = 1ull << 4, StickR = 1ull << 5,
    L = 1ull << 6, R = 1ull << 7, ZL = 1ull << 8, ZR = 1ull << 9, Plus = 1ull << 10, Minus = 1ull << 11,
    Left = 1ull << 12, Up = 1ull << 13, Right = 1ull << 14, Down = 1ull << 15,
    // the sticks as buttons (hid sets these from the sticks)
    StickLLeft = 1ull << 16, StickLUp = 1ull << 17, StickLRight = 1ull << 18, StickLDown = 1ull << 19,
    StickRLeft = 1ull << 20, StickRUp = 1ull << 21, StickRRight = 1ull << 22, StickRDown = 1ull << 23,
    LeftSL = 1ull << 24, LeftSR = 1ull << 25, RightSL = 1ull << 26, RightSR = 1ull << 27,
};

// One motion sensor, in the console's axes for the device lying flat: x to the right, y away from the
// player, z up. Acceleration in g (at rest z = -1), turning in revolutions per second.
struct Motion {
    bool present = false;
    float accel[3] = {0, 0, -1}, gyro[3] = {0, 0, 0};
};

enum class PadKind : u8 {
    Full,     // a complete controller (Pro Controller, Xbox, DualSense, Steam Deck, keyboard, ...)
    JoyPair,  // two Joy-Con used as one
    JoyLeft,  // one Joy-Con; its buttons and stick as printed on it held upright (not turned)
    JoyRight,
};

struct PadState {
    bool connected = false;
    PadKind kind = PadKind::Full;
    u64 buttons = 0;
    i32 sticks[4] = {0, 0, 0, 0}; // left x, y, right x, y; -32767..32767, right and up positive
    Motion motion[2];             // [0] the controller's or the left half's, [1] the right half's
    u32 battery = 4;              // 0 empty .. 4 full
    bool charging = false, wired = false;
};

struct Touch { u32 id = 0; u32 x = 0, y = 0; }; // on the console's 1280 x 720 screen

constexpr u32 kPlayers = 8;
struct Frame {
    std::array<PadState, kPlayers> pads;
    std::vector<Touch> touches;
};

struct Rumble { float low_amp = 0, low_hz = 160, high_amp = 0, high_hz = 320; };

// How a player's controller appears to the game.
enum class Present : u8 { Automatic, Pro, JoyPair, Handheld };

// A complete controller used like one Joy-Con held sideways: the face buttons become the four buttons
// under the right thumb, the left stick the Joy-Con's stick, L and R its SL and SR. The result has the
// Joy-Con's own, unturned directions, which is what a game expects (it turns them itself).
inline PadState Sideways(const PadState& s, bool left) {
    PadState o = s;
    o.kind = left ? PadKind::JoyLeft : PadKind::JoyRight;
    o.buttons = 0;
    auto map = [&](u64 from, u64 to) { if (s.buttons & from) o.buttons |= to; };
    for (i32& v : o.sticks) v = 0;
    if (left) { // turned a quarter to the left: its Up points left
        map(A, Down); map(B, Left); map(X, Right); map(Y, Up);
        map(L, LeftSL); map(R, LeftSR); map(Plus | Minus, Minus); map(StickL, StickL); map(ZL, L); map(ZR, ZL);
        o.sticks[0] = s.sticks[1];
        o.sticks[1] = -s.sticks[0];
    } else {
        map(A, X); map(B, A); map(X, Y); map(Y, B);
        map(L, RightSL); map(R, RightSR); map(Plus | Minus, Plus); map(StickL, StickR); map(ZL, R); map(ZR, ZR);
        o.sticks[2] = -s.sticks[1];
        o.sticks[3] = s.sticks[0];
    }
    // the sensor turns with it
    for (float* v : {o.motion[0].accel, o.motion[0].gyro}) {
        const float x = v[0], y = v[1];
        v[0] = left ? y : -y;
        v[1] = left ? -x : x;
    }
    return o;
}

// A stick without its dead zone: round, so a slow turn stays round; `inner` and `outer` are shares of the
// full way (below inner nothing, from outer on everything).
inline void DeadZone(i32& x, i32& y, float inner, float outer) {
    const float fx = static_cast<float>(x) / 32767.0f, fy = static_cast<float>(y) / 32767.0f, len = std::sqrt(fx * fx + fy * fy);
    if (len <= inner || len == 0) { x = y = 0; return; }
    const float want = std::min(1.0f, (len - inner) / std::max(0.001f, outer - inner));
    x = static_cast<i32>(std::lround(fx / len * want * 32767.0f));
    y = static_cast<i32>(std::lround(fy / len * want * 32767.0f));
}

} // namespace nexus::input
