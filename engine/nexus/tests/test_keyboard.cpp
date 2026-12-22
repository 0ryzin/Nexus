// SPDX-License-Identifier: GPL-3.0-or-later
// input::Keyboard: the controls the application writes (tests/data/kbm_*.ini were made by its own code,
// app/kbm.go writeKbm, with a few controls changed), the mouse camera and when it has the cursor, the
// mouse as a finger, the wheel, the aim layer, shortcuts, and keyboard and controller together.
#include <cstdio>
#include <fstream>
#include <iterator>

#include "input/keyboard.h"

using namespace nexus;
using namespace nexus::input;

static int g_checks = 0, g_failed = 0;
#define CHECK(c, ...) do { ++g_checks; if (!(c)) { ++g_failed; std::printf("FAIL line %d: %s ", __LINE__, #c); std::printf(" " __VA_ARGS__); std::printf("\n"); } } while (0)

static std::string File(const std::string& p) { std::ifstream f(p, std::ios::binary); return {std::istreambuf_iterator<char>(f), {}}; }
static HostInput Keys(std::initializer_list<const char*> names) {
    HostInput in;
    in.focused = true;
    for (const char* n : names) in.keys[KeyFromName(n)] = true;
    return in;
}
static u32 g_touches; // of the last look
static Touch g_touch;
static PadState Look(Keyboard& k, HostInput in) {
    std::vector<Touch> t;
    const PadState s = k.Read(in, t);
    g_touches = static_cast<u32>(t.size());
    if (g_touches) g_touch = t[0];
    return s;
}

int main(int argc, char** argv) {
    const std::string data = argc > 1 ? argv[1] : "tests/data";
    CHECK(KeyFromName("Left Shift") == key::LeftShift && KeyFromName("f11") == key::F11 && KeyFromName("no such key") == 0 && KeyFromName("W") == 26);

    { // without the application's file
        Keyboard k;
        CHECK(Look(k, Keys({"x", "up", "return"})).buttons == (A | Up | Plus) && Look(k, Keys({"i", "l"})).sticks[0] == 23170);
        CHECK(k.LoadConfig("") == 0 && k.LoadConfig("[Other]\nplayer_0_button_a=\"code:5,engine:keyboard\"\n") == 0, "other sections are not controls");
        CHECK(k.LoadConfig("[Controls]\nplayer_0_button_a=\"engine:sdl,guid:0,button:1\"\nplayer_0_lstick=\"rubbish\"\nplayer_0_button_b=\"code:9999,engine:keyboard\"\n") == 0 && Look(k, Keys({"x"})).buttons == A, "what is not understood leaves the control as it is");
    }
    const std::string mouse = File(data + "/kbm_mouse.ini"), keys = File(data + "/kbm_keys.ini");
    CHECK(!mouse.empty() && !keys.empty());

    KeyboardOptions o;
    o.mouse_camera = true;
    Keyboard k(o);
    CHECK(k.LoadConfig(mouse) == 18, "every control of the file (%u)", Keyboard(o).LoadConfig(mouse));
    CHECK(k.options().sens_x == 80 && k.options().sens_y == 50 && k.options().smoothing == 18);
    PadState s = Look(k, Keys({"W", "D", "E", ";", "Tab"}));
    CHECK(s.buttons == (A | Y | Minus) && s.sticks[0] == 23170 && s.sticks[1] == 23170, "%llx %d", (unsigned long long)s.buttons, s.sticks[0]);
    s = Look(k, Keys({"W", "Left Ctrl"}));
    CHECK(s.sticks[1] == 16384 && s.sticks[0] == 0, "walking (%d)", s.sticks[1]);
    CHECK(Look(k, Keys({"F"})).buttons == 0, "X was left without a key");

    // the camera, and the mouse buttons while the game has the cursor
    CHECK(k.Captured(), "with the focus the game has the cursor");
    HostInput m = Keys({});
    m.dx = 10; m.dy = -5; m.mouse = 1 | 4;
    for (int i = 0; i < 20; ++i) s = Look(k, m);
    CHECK(s.sticks[2] > 28000 && s.sticks[3] > 8000 && s.sticks[3] < 14500, "right and up (%d %d)", s.sticks[2], s.sticks[3]);
    CHECK(s.buttons == (ZR | StickR) && g_touches == 0, "%llx", (unsigned long long)s.buttons);
    m = Keys({});
    for (int i = 0; i < 40; ++i) s = Look(k, m);
    CHECK(s.sticks[2] == 0 && s.sticks[3] == 0, "it stops with the mouse");
    m.wheel = -1;
    CHECK(Look(k, m).buttons == B, "a wheel step is a press");
    m.wheel = 0;
    CHECK(Look(k, m).buttons == B);
    for (int i = 0; i < 20; ++i) s = Look(k, m);
    CHECK(s.buttons == 0, "that ends by itself");

    // Escape frees the cursor: then it is a finger; a click takes it back
    HostInput esc = Keys({"Escape"});
    esc.pressed = {key::Escape};
    s = Look(k, esc);
    CHECK(!k.Captured() && s.buttons == 0);
    HostInput click = Keys({});
    click.mouse = click.clicked = 1;
    click.x = 0.5f; click.y = 0.25f;
    s = Look(k, click);
    CHECK(k.Captured() && s.buttons == 0 && g_touches == 0, "the click that takes the cursor is not a shot");
    HostInput alt = Keys({"Left Alt"});
    alt.mouse = alt.clicked = 1;
    alt.x = 0.5f; alt.y = 0.25f;
    s = Look(k, alt);
    CHECK(!k.Captured() && s.buttons == 0 && g_touches == 1 && g_touch.x == 640 && g_touch.y == 180, "Alt held: a finger at the cursor (%u: %u %u)", g_touches, g_touch.x, g_touch.y);
    alt.clicked = 0;
    alt.x = 1.5f;
    Look(k, alt);
    CHECK(g_touches == 1 && g_touch.x == 1279, "dragged out of the picture: stays at its edge");
    alt.mouse = 0;
    Look(k, alt);
    CHECK(g_touches == 0);
    alt.mouse = alt.clicked = 1;
    Look(k, alt);
    CHECK(g_touches == 0, "a click beside the picture touches nothing");
    HostInput away = Keys({});
    away.focused = false;
    Look(k, away);
    CHECK(!k.Captured(), "another window has the focus");

    // toggle and hold
    o.look = "toggle";
    Keyboard t(o);
    t.LoadConfig(mouse);
    Look(t, Keys({}));
    CHECK(!t.Captured());
    HostInput f8 = Keys({"F8"});
    f8.pressed = {key::F8};
    Look(t, f8);
    CHECK(t.Captured());
    f8.pressed.clear();
    Look(t, f8);
    CHECK(t.Captured(), "holding the key does not switch again");
    o.look = "hold";
    Keyboard h(o);
    h.LoadConfig(mouse);
    HostInput right = Keys({});
    right.mouse = 2;
    s = Look(h, right);
    CHECK(h.Captured() && s.buttons == 0, "the look button is not ZL in this mode");

    // the aim layer: right aims (ZL), left fires with the key of R while aiming
    o.look = "always";
    o.aim_button = 3;
    o.aim_fire_key = static_cast<int>(KeyFromName("c"));
    Keyboard a(o);
    a.LoadConfig(mouse);
    HostInput fire = Keys({});
    fire.mouse = 1;
    CHECK(Look(a, fire).buttons == ZR, "left alone is ZR");
    fire.mouse = 3;
    CHECK(Look(a, fire).buttons == (ZL | R), "aiming: R");

    // keys for both sticks, no camera: the mouse is a finger and its buttons are buttons
    KeyboardOptions p;
    Keyboard q(p);
    q.LoadConfig(keys);
    s = Look(q, Keys({"I", "J"}));
    CHECK(s.sticks[2] == -23170 && s.sticks[3] == 23170 && !q.Captured());

    // shortcuts
    const Shortcut home = Shortcut::Parse("Shift+H"), full = Shortcut::Parse("F11"), shot = Shortcut::Parse("Alt+F12");
    CHECK(home.shift && home.key == KeyFromName("h") && !full.alt && full.key == key::F11 && shot.alt && shot.key == key::F12 && Shortcut::Parse("").key == 0 && Shortcut::Parse("Hyper+Q").key == 0);
    CHECK(home.Matches(KeyPress(home.key, Keys({"Right Shift"}).keys)) && !home.Matches(KeyPress(home.key)) && !full.Matches(KeyPress(key::F11, Keys({"Left Alt"}).keys)));
    q.Reserve({Shortcut::Parse("Shift+E")});
    CHECK(Look(q, Keys({"E"})).buttons == A && Look(q, Keys({"Left Shift", "E"})).buttons == StickL, "a shortcut's key is not the game's while its modifier is held");

    HostInput tap = Keys({});
    tap.pressed = {KeyPress(KeyFromName("e"))};
    CHECK(Look(q, tap).buttons == A && Look(q, Keys({})).buttons == 0, "a key pressed and released between two looks");
    tap.pressed = {KeyPress(KeyFromName("e"), Keys({"Left Shift"}).keys)};
    CHECK(Look(q, tap).buttons == 0, "but not a shortcut's");

    // with a controller
    PadState pad;
    Combine(pad, Look(q, Keys({"E"})));
    CHECK(pad.connected && pad.buttons == A, "no controller: the keyboard plays");
    pad = {};
    pad.connected = true;
    pad.buttons = B;
    pad.sticks[0] = -30000;
    pad.motion[0].present = true;
    Combine(pad, Look(q, Keys({"E", "W", "Left Ctrl"})));
    CHECK(pad.buttons == (A | B) && pad.sticks[0] == -30000 && pad.motion[0].present, "both: the stick pushed further wins");

    std::printf("keyboard: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed != 0;
}
