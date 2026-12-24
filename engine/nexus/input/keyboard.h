// SPDX-License-Identifier: GPL-3.0-or-later
// Keyboard and mouse as player 1's controller, with the controls the user set in the NEXUS application
// (app/kbm.go writes them into the session's configuration file in the production engine's parameter
// format; the request's "kbm" object has the rest): keys and mouse buttons for buttons and sticks, the
// mouse as the camera stick while the cursor is captured, or as a finger on the touch screen while it
// is free. Knows nothing about windows: host/window.h supplies the keys. Original NEXUS code.
#pragma once
#include <bitset>
#include <optional>
#include <string>
#include <vector>

#include "input/state.h"

namespace nexus::input {

// Keys by their USB keyboard usage, which is also SDL's scancode (app/sdl_scancodes.go).
namespace key {
constexpr u32 Escape = 41, F8 = 65, F11 = 68, F12 = 69, LeftCtrl = 224, LeftShift = 225, LeftAlt = 226, LeftGui = 227, RightCtrl = 228, RightShift = 229, RightAlt = 230, RightGui = 231;
}

// A key that went down, with the modifiers held at that moment (either side counts).
struct KeyPress {
    u32 key = 0;
    bool ctrl = false, shift = false, alt = false, gui = false;
    KeyPress() = default;
    KeyPress(u32 k, const std::bitset<256>& held = {})
        : key(k), ctrl(held[key::LeftCtrl] || held[key::RightCtrl]), shift(held[key::LeftShift] || held[key::RightShift]), alt(held[key::LeftAlt] || held[key::RightAlt]),
          gui(held[key::LeftGui] || held[key::RightGui]) {}
};

// What the window saw since the last look (host::Window::TakeInput).
struct HostInput {
    std::bitset<256> keys;                  // held
    std::vector<KeyPress> pressed;          // keys that went down, in order (not repeats), also ones already up again
    u32 mouse = 0;                          // buttons held: bit 0 left, 1 right, 2 middle, 3 back, 4 forward
    u32 clicked = 0;                        // buttons that went down
    std::bitset<256> again;                 // of the held keys: let go and pressed again since the last look, so up for this one
    u32 mouse_again = 0;                    // ... and buttons
    float x = 0, y = 0;                     // the cursor in the game's picture, 0..1; outside: not in 0..1
    int dx = 0, dy = 0;                     // how far the mouse moved
    int wheel = 0;                          // steps, up positive
    bool focused = false;
};

// A shortcut such as "F11", "Shift+H" or "Alt+F12" (app/settings.go): modifiers and one key.
struct Shortcut {
    u32 key = 0; // 0: none
    bool ctrl = false, shift = false, alt = false, gui = false;
    static Shortcut Parse(const std::string& text);
    bool Matches(const KeyPress& p) const { return key && p.key == key && p.ctrl == ctrl && p.shift == shift && p.alt == alt && p.gui == gui; }
};
u32 KeyFromName(const std::string& name); // SDL's key name, any case; 0: unknown

struct KeyboardOptions {
    bool mouse_camera = false;     // the mouse turns the right stick
    std::string look = "always";   // when the cursor is captured: always | toggle | hold
    bool invert_x = false, invert_y = false;
    bool pointer = true;           // the free cursor touches the screen
    bool player1 = false;          // stays player 1 when controllers play
    int look_button = 3, toggle_key = key::F8;      // SDL's mouse button numbers (1 left, 2 middle, 3 right, 4 back, 5 forward)
    int aim_button = -1, aim_fire_key = -1, aim_fire_mouse = -1; // while aiming, the left button presses this instead
    float sens_x = 50, sens_y = 50;  // 1-100
    float smoothing = 18;            // 0 off .. 100
};

class Keyboard {
public:
    explicit Keyboard(KeyboardOptions o = {});
    // Player 1's controls from the application's configuration file (its text); what it does not name keeps
    // NEXUS's default. Returns how many controls it set.
    u32 LoadConfig(const std::string& ini);
    // One look at the devices, every few milliseconds: the controller they make up and the touches.
    PadState Read(const HostInput& in, std::vector<Touch>& touches);
    // Whether the cursor belongs to the game now (the window hides it and reports only movement).
    bool Captured() const { return captured_; }
    const KeyboardOptions& options() const { return o_; }
    // Keys the shortcuts take: they do nothing for the game.
    void Reserve(std::vector<Shortcut> shortcuts) { reserved_ = std::move(shortcuts); }

private:
    struct Source { // a key, a mouse button or nothing
        int key = -1, button = -1;
    };
    struct Stick { Source up, down, left, right, slow; float slow_scale = 0.5f; bool mouse = false; };
    static std::optional<Source> ParseSource(const std::string& param);
    static std::optional<Stick> ParseStick(const std::string& param);
    bool Held(const Source& s) const;

    KeyboardOptions o_;
    struct Control { const char* name; u64 bit; Source source; };
    std::vector<Control> controls_;
    Stick sticks_[2];
    std::vector<Shortcut> reserved_;
    std::bitset<256> keys_;
    u32 mouse_ = 0;
    int wheel_left_[2] = {0, 0}; // looks for which a wheel step is still held: up, down
    float camera_[2] = {0, 0};
    bool freed_ = false, toggled_ = false, captured_ = false, touching_ = false;
    u32 touch_x_ = 0, touch_y_ = 0;
};

// Both at once on player 1: buttons add up, the stick pushed further wins, the controller has the sensors.
void Combine(PadState& pad, const PadState& keyboard);

} // namespace nexus::input
