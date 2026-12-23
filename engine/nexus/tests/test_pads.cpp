// SPDX-License-Identifier: GPL-3.0-or-later
// input::Pads with controllers simulated by SDL's virtual joysticks (a real device's vendor and product
// numbers, buttons, sticks, sensors and motors, without the device): the list NEXUS shows, players and
// their order, plugging in and out, layouts, dead zones and rest positions, a single Joy-Con, motion axes,
// vibration, Home and Capture. This does not test any real controller or its driver.
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>

#define SDL_MAIN_HANDLED
#include <SDL3/SDL.h>

#include "input/pads.h"

using namespace nexus;
using namespace nexus::input;

static int g_checks = 0, g_failed = 0;
#define CHECK(c, ...) do { ++g_checks; if (!(c)) { ++g_failed; std::printf("FAIL line %d: %s ", __LINE__, #c); std::printf(" " __VA_ARGS__); std::printf("\n"); } } while (0)

struct Fake {
    SDL_JoystickID id = 0;
    SDL_Joystick* joy = nullptr;
    int player = -1;
    u16 low = 0, high = 0;
    int sent = 0;
    void Plug(const char* name, u16 vendor, u16 product, bool sensors = false) {
        SDL_VirtualJoystickDesc d;
        SDL_INIT_INTERFACE(&d);
        d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        d.vendor_id = vendor;
        d.product_id = product;
        d.naxes = SDL_GAMEPAD_AXIS_COUNT;
        d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
        d.name = name;
        static const SDL_VirtualJoystickSensorDesc s[2] = {{SDL_SENSOR_ACCEL, 200}, {SDL_SENSOR_GYRO, 200}};
        if (sensors) { d.nsensors = 2; d.sensors = s; }
        d.userdata = this;
        d.SetPlayerIndex = [](void* u, int p) { static_cast<Fake*>(u)->player = p; };
        d.Rumble = [](void* u, Uint16 l, Uint16 h) { auto* f = static_cast<Fake*>(u); f->low = l; f->high = h; ++f->sent; return true; };
        id = SDL_AttachVirtualJoystick(&d);
        joy = SDL_OpenJoystick(id);
        Axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER, -32768); // a trigger at rest
        Axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, -32768);
    }
    void Unplug() { SDL_CloseJoystick(joy); SDL_DetachVirtualJoystick(id); joy = nullptr; id = 0; }
    void Press(int b, bool down = true) { SDL_SetJoystickVirtualButton(joy, b, down); }
    void Axis(int a, int v) { SDL_SetJoystickVirtualAxis(joy, a, static_cast<Sint16>(v)); }
    void Sense(SDL_SensorType t, float x, float y, float z) { const float v[3] = {x, y, z}; SDL_SendJoystickVirtualSensorData(joy, t, SDL_GetTicksNS(), v, 3); }
};
static Frame Now(Pads& p) { Frame f; p.Poll(f); return f; }
static bool Close(float a, float b) { return std::abs(a - b) < 0.02f; }

int main() {
    std::string why;
    PadOptions o;
    o.buttons = {{"a", "south"}, {"b", "east"}, {"zl", "lshoulder"}, {"l", "ltrigger"}};
    o.home_paddles = {"l4"};
    auto pads = Pads::Open(o, why);
    if (!pads) { std::printf("the controller library does not start here: %s\n", why.c_str()); return 1; }
    CHECK(!Now(*pads).pads[0].connected, "no controller");

    // the list, as the application stores it
    Fake xbox, ds5, pro;
    xbox.Plug("Xbox Series X Controller", 0x045E, 0x0B12);
    ds5.Plug("DualSense Wireless Controller", 0x054C, 0x0CE6, true);
    Now(*pads);
    std::vector<PadInfo> list = pads->List();
    CHECK(list.size() == 2, "(%zu)", list.size());
    if (list.size() != 2) return 1;
    CHECK(list[0].type == "xboxone" && list[0].vendor == 0x045E && list[0].product == 0x0B12 && list[0].guid.size() == 32 && list[0].port == 0, "%s", list[0].type.c_str());
    CHECK(list[1].type == "ps5" && !list[1].name.empty(), "%s", list[1].type.c_str());

    // nobody chose: the first one plays, then the one used last
    CHECK(pads->Mapped().size() == 1 && pads->Mapped()[0].guid == list[0].guid && pads->Mapped()[0].player == 1);
    ds5.Press(SDL_GAMEPAD_BUTTON_DPAD_UP);
    Frame f = Now(*pads);
    CHECK(pads->Mapped()[0].guid == list[1].guid && f.pads[0].buttons == Up && !f.pads[1].connected, "the DualSense was used last");
    ds5.Press(SDL_GAMEPAD_BUTTON_DPAD_UP, false);

    // chosen players; the layout is player 1's only
    pads->SetPlayers({{list[1].guid, 0}, {list[0].guid, 0}});
    for (Fake* p : {&xbox, &ds5}) { p->Press(SDL_GAMEPAD_BUTTON_SOUTH); p->Press(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER); p->Press(SDL_GAMEPAD_BUTTON_START); }
    f = Now(*pads);
    CHECK(f.pads[0].buttons == (A | ZL | Plus) && f.pads[1].buttons == (B | L | Plus), "%llx %llx", (unsigned long long)f.pads[0].buttons, (unsigned long long)f.pads[1].buttons);
    CHECK(ds5.player == 0 && xbox.player == 1, "player lights");
    for (Fake* p : {&xbox, &ds5}) for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; ++b) p->Press(b, false);
    ds5.Axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER, 32767);
    ds5.Axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, -20000); // barely pulled
    CHECK(Now(*pads).pads[0].buttons == L, "a trigger where the layout has L");
    ds5.Axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER, -32768);

    // sticks: up is positive, small movements are nothing, a stick that rests off its middle is corrected
    xbox.Axis(SDL_GAMEPAD_AXIS_LEFTY, -32768);
    xbox.Axis(SDL_GAMEPAD_AXIS_RIGHTX, 2500);
    f = Now(*pads);
    CHECK(f.pads[1].sticks[1] == 32767 && f.pads[1].sticks[0] == 0 && f.pads[1].sticks[2] == 0, "%d %d", f.pads[1].sticks[1], f.pads[1].sticks[2]);
    xbox.Axis(SDL_GAMEPAD_AXIS_LEFTX, 23170);
    xbox.Axis(SDL_GAMEPAD_AXIS_LEFTY, -23170);
    f = Now(*pads);
    CHECK(std::abs(f.pads[1].sticks[0] - f.pads[1].sticks[1]) < 3 && std::abs(f.pads[1].sticks[0] - 23170) < 40, "diagonal, all the way: round (%d)", f.pads[1].sticks[0]);
    ds5.Axis(SDL_GAMEPAD_AXIS_RIGHTX, 6000); // it drifts
    CHECK(Now(*pads).pads[0].sticks[2] > 1000, "a drifting stick at first");
    for (int i = 0; i < 45; ++i) f = Now(*pads);
    CHECK(f.pads[0].sticks[2] == 0, "its rest position is learnt (%d)", f.pads[0].sticks[2]);
    ds5.Axis(SDL_GAMEPAD_AXIS_RIGHTX, 32767);
    CHECK(Now(*pads).pads[0].sticks[2] > 25000);

    // motion, from SDL's axes to the console's
    ds5.Sense(SDL_SENSOR_ACCEL, 0, SDL_STANDARD_GRAVITY, 0);
    ds5.Sense(SDL_SENSOR_GYRO, 6.2831853f, 0, 0);
    f = Now(*pads);
    const Motion m = f.pads[0].motion[0];
    CHECK(m.present && Close(m.accel[2], -1) && Close(m.accel[1], 0) && Close(m.gyro[0], 1), "lying flat, a turn a second (%f %f)", m.accel[2], m.gyro[0]);
    ds5.Sense(SDL_SENSOR_ACCEL, 0, 0, SDL_STANDARD_GRAVITY); // standing on its lower edge, face to the player
    ds5.Sense(SDL_SENSOR_GYRO, 0, 6.2831853f, 0);
    f = Now(*pads);
    CHECK(Close(f.pads[0].motion[0].accel[1], 1) && Close(f.pads[0].motion[0].gyro[2], 1), "%f %f", f.pads[0].motion[0].accel[1], f.pads[0].motion[0].gyro[2]);
    CHECK(!f.pads[1].motion[0].present && f.pads[1].motion[0].accel[2] == -1, "an Xbox controller has no sensors: it lies still");

    // vibration
    pads->SetRumble(0, false, {0.5f, 160, 0, 320});
    pads->SetRumble(0, true, {0.25f, 160, 1.0f, 320});
    Now(*pads);
    CHECK(ds5.low == 32768 && ds5.high == 65535 && xbox.sent == 0, "%u %u", ds5.low, ds5.high);
    const int sent = ds5.sent;
    for (int i = 0; i < 5; ++i) Now(*pads);
    CHECK(ds5.sent == sent, "not sent again while it stays the same");
    std::this_thread::sleep_for(std::chrono::milliseconds(450));
    Now(*pads);
    CHECK(ds5.low == 32768, "kept going");
    pads->SetRumble(0, false, {});
    pads->SetRumble(0, true, {});
    Now(*pads);
    CHECK(ds5.low == 0 && ds5.high == 0, "stopped");

    // Home and Capture: counted once a press, and not given to the game
    ds5.Press(SDL_GAMEPAD_BUTTON_GUIDE);
    Now(*pads);
    CHECK(Now(*pads).pads[0].buttons == 0 && pads->HomePresses() == 1);
    ds5.Press(SDL_GAMEPAD_BUTTON_GUIDE, false);
    Now(*pads);
    xbox.Press(SDL_GAMEPAD_BUTTON_LEFT_PADDLE1);
    xbox.Press(SDL_GAMEPAD_BUTTON_MISC1);
    Now(*pads);
    CHECK(pads->HomePresses() == 2 && pads->CapturePresses() == 1, "a back button as Home; the share button");

    // the user's settings of one controller: a wide dead zone, a calibrated stick, a light trigger, half the vibration
    xbox.Press(SDL_GAMEPAD_BUTTON_LEFT_PADDLE1, false);
    xbox.Press(SDL_GAMEPAD_BUTTON_MISC1, false);
    PadFeel feel;
    feel.stick[0].inner = 0.5f;
    PadFeel::Stick& worn = feel.stick[1]; // rests at 0.2, 0 and goes from -0.6 to 0.7 and from -1 to 1
    worn.inner = 0; worn.outer = 1; worn.calibrated = true;
    worn.centre[0] = 0.2f; worn.low[0] = -0.6f; worn.high[0] = 0.7f;
    feel.trigger = 0.1f;
    feel.rumble = 0.5f;
    pads->SetFeel({{{list[1].guid, 0}, feel}});
    const auto at = [](float v) { return static_cast<int>(v * 32767); };
    ds5.Axis(SDL_GAMEPAD_AXIS_LEFTX, at(0.45f));
    ds5.Axis(SDL_GAMEPAD_AXIS_RIGHTX, at(0.2f));
    ds5.Axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, at(-0.7f)); // 15 % (a virtual trigger goes from -1 to 1)
    f = Now(*pads);
    CHECK(f.pads[0].sticks[0] == 0 && std::abs(f.pads[0].sticks[2]) < 10 && f.pads[0].buttons == ZR, "%d %d %llx", f.pads[0].sticks[0], f.pads[0].sticks[2], (unsigned long long)f.pads[0].buttons);
    for (const auto& [raw, want] : {std::pair{0.7f, 1.0f}, {-0.6f, -1.0f}, {0.45f, 0.5f}, {-0.2f, -0.5f}, {0.9f, 1.0f}}) {
        ds5.Axis(SDL_GAMEPAD_AXIS_RIGHTX, at(raw));
        f = Now(*pads);
        CHECK(Close(f.pads[0].sticks[2] / 32767.0f, want), "calibrated: %g is %g, not %g", raw, f.pads[0].sticks[2] / 32767.0f, want);
        PadLive live;
        CHECK(pads->Live({list[1].guid, 0}, false, live) && Close(live.raw[2], raw) && Close(live.sticks[2], want) && Close(live.triggers[1], 0.15f) && live.buttons == ZR, "as the calibration page sees it");
    }
    CHECK(f.pads[1].sticks[0] > 23000, "the other controller as before (%d)", f.pads[1].sticks[0]);
    std::this_thread::sleep_for(std::chrono::milliseconds(20)); // (sent at most every 10 ms)
    pads->SetRumble(0, false, {1.0f, 160, 0, 320});
    Now(*pads);
    CHECK(ds5.low == 32768, "half the strength (%u)", ds5.low);
    pads->SetRumble(0, false, {});
    Now(*pads);
    PadLive buzzed;
    CHECK(pads->Live({list[0].guid, 0}, true, buzzed) && xbox.low > 30000, "a try of the vibration (%u)", xbox.low);
    CHECK(!pads->Live({"none", 0}, false, buzzed), "no such controller");
    ds5.Axis(SDL_GAMEPAD_AXIS_LEFTX, 0); ds5.Axis(SDL_GAMEPAD_AXIS_RIGHTX, 0); ds5.Axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, -32768);

    // unplugged: the player's place stays empty, and the same controller gets it back
    ds5.Unplug();
    f = Now(*pads);
    CHECK(!f.pads[0].connected && f.pads[1].connected, "player 1 left, player 2 stays player 2");
    pads->SetRumble(0, false, {1, 160, 1, 320}); // (nobody there)
    ds5.Plug("DualSense Wireless Controller", 0x054C, 0x0CE6, true);
    ds5.Press(SDL_GAMEPAD_BUTTON_EAST);
    f = Now(*pads);
    CHECK(f.pads[0].connected && f.pads[0].buttons == B && ds5.player == 0, "back in its place");

    // two of the same model
    Fake twin;
    twin.Plug("DualSense Wireless Controller", 0x054C, 0x0CE6, true);
    Now(*pads);
    list = pads->List();
    CHECK(list.size() == 3 && list[1].guid == list[2].guid && list[1].port != list[2].port, "told apart by their place");
    pads->SetPlayers({{list[2].guid, 1}, {list[2].guid, 0}});
    twin.Press(SDL_GAMEPAD_BUTTON_DPAD_LEFT);
    f = Now(*pads);
    CHECK(f.pads[0].buttons == Left && f.pads[1].buttons == A, "%llx %llx", (unsigned long long)f.pads[0].buttons, (unsigned long long)f.pads[1].buttons);

    // Nintendo's controllers: the Pro Controller, and one Joy-Con with its own directions
    pro.Plug("Nintendo Switch Pro Controller", 0x057E, 0x2009);
    Fake joy;
    joy.Plug("Nintendo Switch Joy-Con (L)", 0x057E, 0x2006);
    Now(*pads);
    list = pads->List();
    CHECK(list.size() == 5 && list[3].type == "switch-pro" && list[4].type == "joycon-left", "%s %s", list[3].type.c_str(), list[4].type.c_str());
    pads->SetPlayers({{list[4].guid, 0}, {list[3].guid, 0}});
    joy.Press(SDL_GAMEPAD_BUTTON_SOUTH);         // held sideways, the lowest button: its Left
    joy.Press(SDL_GAMEPAD_BUTTON_LEFT_PADDLE1);  // its L
    joy.Press(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER); // its SR
    joy.Press(SDL_GAMEPAD_BUTTON_START);         // its Minus
    joy.Axis(SDL_GAMEPAD_AXIS_LEFTY, -32768);    // pushed away from the player: to its right
    f = Now(*pads);
    CHECK(f.pads[0].kind == PadKind::JoyLeft && f.pads[0].buttons == (Left | L | LeftSR | Minus) && f.pads[0].sticks[0] == 32767 && f.pads[0].sticks[1] == 0, "%llx %d", (unsigned long long)f.pads[0].buttons, f.pads[0].sticks[0]);
    CHECK(f.pads[1].kind == PadKind::Full && f.pads[1].connected);

    // the application lists controllers while a game runs, with a second instance
    {
        auto second = Pads::Open({}, why);
        CHECK(second && second->List().size() == 5, "a second user of the library");
    }
    CHECK(Now(*pads).pads[0].connected, "the first still works");
    for (Fake* p : {&xbox, &ds5, &twin, &pro, &joy}) p->Unplug();
    f = Now(*pads);
    CHECK(!f.pads[0].connected && !f.pads[1].connected && pads->List().empty(), "all gone");
    pads.reset();
    std::printf("pads: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed != 0;
}
