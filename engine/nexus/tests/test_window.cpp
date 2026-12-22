// SPDX-License-Identifier: GPL-3.0-or-later
// host::Window on a real X server (Xvfb in CI): a window inside another program's window, as the game is
// inside NEXUS: hidden until shown, following the outer window's size, taking the keyboard, keys and
// mouse buttons, the cursor's place in the picture, the captured mouse, and the outer window going away.
// Events are sent by a second connection. Skipped (77) without a display unless NEXUS_REQUIRE_DISPLAY=1.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#include <xcb/xcb.h>

#include "host/window.h"

using namespace nexus;
namespace key = input::key;

static int g_checks = 0, g_failed = 0;
#define CHECK(c, ...) do { ++g_checks; if (!(c)) { ++g_failed; std::printf("FAIL line %d: %s ", __LINE__, #c); std::printf(" " __VA_ARGS__); std::printf("\n"); } } while (0)

static xcb_connection_t* c;
static xcb_window_t root;
static host::Window* win;
static bool alive = true;
static void Settle(int polls = 40) { xcb_flush(c); for (int i = 0; i < polls && alive; ++i) { alive = win->Poll(); std::this_thread::sleep_for(std::chrono::milliseconds(2)); } }
static xcb_window_t Outer(u16 w, u16 h) {
    const xcb_window_t id = xcb_generate_id(c);
    xcb_create_window(c, XCB_COPY_FROM_PARENT, id, root, 30, 20, w, h, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT, 0, nullptr);
    xcb_map_window(c, id);
    xcb_set_input_focus(c, XCB_INPUT_FOCUS_PARENT, id, XCB_CURRENT_TIME);
    xcb_flush(c);
    return id;
}
static void SendKey(u8 type, u8 code, u32 time) {
    xcb_key_press_event_t e{};
    e.response_type = type;
    e.detail = code;
    e.time = time;
    e.event = static_cast<xcb_window_t>(win->Native());
    e.root = root;
    e.same_screen = 1;
    xcb_send_event(c, 0, e.event, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char*>(&e));
}
static void SendButton(u8 type, u8 button, i16 x, i16 y) {
    xcb_button_press_event_t e{};
    e.response_type = type;
    e.detail = button;
    e.event = static_cast<xcb_window_t>(win->Native());
    e.root = root;
    e.event_x = x;
    e.event_y = y;
    xcb_send_event(c, 0, e.event, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char*>(&e));
}
static bool Viewable() {
    xcb_get_window_attributes_reply_t* a = xcb_get_window_attributes_reply(c, xcb_get_window_attributes(c, static_cast<xcb_window_t>(win->Native())), nullptr);
    const bool v = a && a->map_state == XCB_MAP_STATE_VIEWABLE;
    std::free(a);
    return v;
}
static xcb_window_t ParentOf(xcb_window_t w) {
    xcb_query_tree_reply_t* t = xcb_query_tree_reply(c, xcb_query_tree(c, w), nullptr);
    const xcb_window_t p = t ? t->parent : 0;
    std::free(t);
    return p;
}
static xcb_window_t FocusNow() {
    xcb_get_input_focus_reply_t* f = xcb_get_input_focus_reply(c, xcb_get_input_focus(c), nullptr);
    const xcb_window_t w = f ? f->focus : 0;
    std::free(f);
    return w;
}

int main() {
    const char* need = std::getenv("NEXUS_REQUIRE_DISPLAY");
    const bool must = need && *need == '1';
    c = xcb_connect(nullptr, nullptr);
    if (!c || xcb_connection_has_error(c)) { std::printf("%s: no display\n", must ? "FAIL" : "skipped"); return must ? 1 : 77; }
    root = xcb_setup_roots_iterator(xcb_get_setup(c)).data->root;
    std::string why;
    CHECK(!host::Window::Create({"x", 64, 64, 0x7FFFFFF, true}, why) && !why.empty(), "a window that does not exist cannot be drawn in");

    const xcb_window_t outer = Outer(400, 300);
    auto owned = host::Window::Create({"NEXUS \xE2\x80\x94 test", 1280, 720, outer, true}, why);
    CHECK(owned != nullptr, "%s", why.c_str());
    if (!owned) return 1;
    win = owned.get();
    Settle();
    u32 w = 0, h = 0;
    win->Size(w, h);
    CHECK(win->embedded() && ParentOf(static_cast<xcb_window_t>(win->Native())) == outer && w == 400 && h == 300, "inside, and as large (%ux%u)", w, h);
    CHECK(!Viewable() && FocusNow() == outer, "hidden, and the keyboard stays with NEXUS");
    win->Show(true);
    Settle();
    CHECK(Viewable() && FocusNow() == win->Native() && win->TakeInput().focused, "shown, with the keyboard");

    const u32 size[2] = {500, 260};
    xcb_configure_window(c, outer, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, size);
    Settle();
    win->Size(w, h);
    CHECK(w == 500 && h == 260, "it follows the outer window's size (%ux%u)", w, h);
    xcb_set_input_focus(c, XCB_INPUT_FOCUS_PARENT, outer, XCB_CURRENT_TIME); // as a window manager does
    Settle(60);
    CHECK(FocusNow() == win->Native(), "when the outer window gets the keyboard, the game does");

    // keys: X's codes are evdev's plus 8
    win->TakeInput();
    SendKey(XCB_KEY_PRESS, 25, 100);  // W
    SendKey(XCB_KEY_PRESS, 50, 101);  // left Shift
    SendKey(XCB_KEY_PRESS, 95, 102);  // F11
    Settle(5);
    input::HostInput in = win->TakeInput();
    CHECK(in.keys[26] && in.keys[key::LeftShift] && in.keys[key::F11] && in.keys.count() == 3 && in.pressed.size() == 3 && in.pressed[2].key == key::F11 && in.pressed[2].shift && !in.pressed[0].shift, "%zu", in.keys.count());
    SendKey(XCB_KEY_RELEASE, 25, 200); // a held key repeating
    SendKey(XCB_KEY_PRESS, 25, 200);
    Settle(5);
    in = win->TakeInput();
    CHECK(in.keys[26] && in.pressed.empty(), "a repeat is not a new press");
    SendKey(XCB_KEY_RELEASE, 25, 300);
    SendKey(XCB_KEY_RELEASE, 50, 301);
    Settle(5);
    in = win->TakeInput();
    CHECK(in.keys.count() == 1 && in.keys[key::F11], "released");

    // the mouse, in a picture with bars above and below
    win->SetPicture(0, 30, 500, 200);
    SendButton(XCB_BUTTON_PRESS, 1, 250, 130);
    SendButton(XCB_BUTTON_PRESS, 3, 250, 130);
    SendButton(XCB_BUTTON_PRESS, 4, 250, 130);
    SendButton(XCB_BUTTON_PRESS, 8, 250, 130);
    Settle(5);
    in = win->TakeInput();
    CHECK(in.mouse == (1 | 2 | 8) && in.clicked == in.mouse && in.wheel == 1 && in.x == 0.5f && in.y == 0.5f, "%x %d %f %f", in.mouse, in.wheel, in.x, in.y);
    for (u8 b : {1, 3, 8}) SendButton(XCB_BUTTON_RELEASE, b, 250, 10);
    Settle(5);
    in = win->TakeInput();
    CHECK(in.mouse == 0 && in.clicked == 0 && in.y < 0, "above the picture");

    // captured: hidden and held; only its movement counts, however far it goes
    win->CaptureMouse(true);
    Settle(10);
    win->TakeInput();
    int moved = 0;
    for (int i = 0; i < 40; ++i) { // 40 steps of 20 pixels: more than the window is wide
        xcb_warp_pointer(c, XCB_NONE, XCB_NONE, 0, 0, 0, 0, 20, -5);
        Settle(3);
        moved += win->TakeInput().dx;
    }
    CHECK(moved == 800, "(%d)", moved);
    xcb_query_pointer_reply_t* p = xcb_query_pointer_reply(c, xcb_query_pointer(c, static_cast<xcb_window_t>(win->Native())), nullptr);
    CHECK(p && p->win_x > 0 && p->win_x < 500 && p->win_y > 0 && p->win_y < 260, "it stayed inside");
    std::free(p);
    xcb_grab_pointer_reply_t* g = xcb_grab_pointer_reply(c, xcb_grab_pointer(c, 0, root, 0, XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC, 0, 0, XCB_CURRENT_TIME), nullptr);
    CHECK(g && g->status == XCB_GRAB_STATUS_ALREADY_GRABBED, "held by the game");
    std::free(g);
    win->CaptureMouse(false);
    Settle(5);
    g = xcb_grab_pointer_reply(c, xcb_grab_pointer(c, 0, root, 0, XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC, 0, 0, XCB_CURRENT_TIME), nullptr);
    CHECK(g && g->status == XCB_GRAB_STATUS_SUCCESS, "given back");
    std::free(g);
    xcb_ungrab_pointer(c, XCB_CURRENT_TIME);

    // hidden again (NEXUS Home): the keyboard goes back, and no key stays held
    win->Show(false);
    Settle();
    CHECK(!Viewable() && FocusNow() == outer && !win->TakeInput().focused && win->TakeInput().keys.none(), "back to NEXUS");
    Settle(60);
    CHECK(FocusNow() == outer, "a hidden game does not take it");

    // the NEXUS window closes
    xcb_destroy_window(c, outer);
    Settle();
    CHECK(!alive, "its window went away with it");
    owned.reset();

    // a window of its own
    alive = true;
    owned = host::Window::Create("NEXUS", 320, 200, why);
    CHECK(owned && !owned->embedded(), "%s", why.c_str());
    win = owned.get();
    Settle();
    CHECK(Viewable() && ParentOf(static_cast<xcb_window_t>(win->Native())) == root);
    win->SetFullscreen(true);
    Settle(5);
    xcb_intern_atom_reply_t* s = xcb_intern_atom_reply(c, xcb_intern_atom(c, 0, 13, "_NET_WM_STATE"), nullptr);
    xcb_get_property_reply_t* v = xcb_get_property_reply(c, xcb_get_property(c, 0, static_cast<xcb_window_t>(win->Native()), s->atom, XCB_ATOM_ATOM, 0, 4), nullptr);
    CHECK(win->fullscreen() && v && xcb_get_property_value_length(v) == 4, "asks the window manager for the whole screen");
    std::free(s);
    std::free(v);
    owned.reset();
    xcb_disconnect(c);
    std::printf("window: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed != 0;
}
