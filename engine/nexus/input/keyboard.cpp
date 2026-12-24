// SPDX-License-Identifier: GPL-3.0-or-later
// Keyboard and mouse as a controller (input/keyboard.h). Original NEXUS code.
#include "input/keyboard.h"

#include "common/number.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <map>
#include <sstream>

namespace nexus::input {
namespace {
struct Name { const char* name; u32 key; };
constexpr Name kNames[] = {
#include "input/key_names.inc"
};
std::string Lower(std::string s) { for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return s; }
std::string Trim(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r\""), b = s.find_last_not_of(" \t\r\"");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}
// "name:value,name:value", where "$0", "$1" and "$2" stand for ":", "," and "$" (kbm.go paramEscape)
std::map<std::string, std::string> Params(const std::string& s) {
    std::map<std::string, std::string> out;
    std::stringstream all(s);
    for (std::string part; std::getline(all, part, ',');) {
        const size_t colon = part.find(':');
        if (colon == std::string::npos) continue;
        std::string v;
        for (size_t i = colon + 1; i < part.size(); ++i) {
            if (part[i] == '$' && i + 1 < part.size() && part[i + 1] >= '0' && part[i + 1] <= '2') v += ":,$"[part[++i] - '0'];
            else v += part[i];
        }
        out[part.substr(0, colon)] = v;
    }
    return out;
}
int Number(const std::map<std::string, std::string>& p, const char* name, int otherwise) {
    const auto it = p.find(name);
    return it == p.end() ? otherwise : std::atoi(it->second.c_str());
}
constexpr int kWheelLooks = 14; // 70 ms at 5 ms a look: long enough for a game to see it
constexpr int kWheelUp = 5, kWheelDown = 6;
} // namespace

u32 KeyFromName(const std::string& name) {
    const std::string want = Lower(Trim(name));
    for (const Name& n : kNames) if (want == n.name) return n.key;
    return 0;
}

Shortcut Shortcut::Parse(const std::string& text) {
    Shortcut s;
    std::string rest = Trim(text);
    for (size_t plus; (plus = rest.find('+')) != std::string::npos && plus > 0 && plus + 1 < rest.size(); rest = rest.substr(plus + 1)) {
        const std::string m = Lower(Trim(rest.substr(0, plus)));
        if (m == "ctrl" || m == "control") s.ctrl = true;
        else if (m == "shift") s.shift = true;
        else if (m == "alt") s.alt = true;
        else if (m == "gui" || m == "win" || m == "super" || m == "meta") s.gui = true;
        else return {};
    }
    s.key = KeyFromName(rest);
    return s.key ? s : Shortcut{};
}
Keyboard::Keyboard(KeyboardOptions o) : o_(std::move(o)) {
    // without the application's file: arrows for the D-pad, X A, Z B, S X, A Y, Q L, W R, 1 ZL, 2 ZR, Return
    // Plus, Backspace Minus, I J K L for the left stick
    auto k = [](const char* n) { return Source{static_cast<int>(KeyFromName(n)), -1}; };
    controls_ = {{"button_a", A, k("x")}, {"button_b", B, k("z")}, {"button_x", X, k("s")}, {"button_y", Y, k("a")},
                 {"button_l", L, k("q")}, {"button_r", R, k("w")}, {"button_zl", ZL, k("1")}, {"button_zr", ZR, k("2")},
                 {"button_plus", Plus, k("return")}, {"button_minus", Minus, k("backspace")}, {"button_lstick", StickL, {}}, {"button_rstick", StickR, {}},
                 {"button_dup", Up, k("up")}, {"button_ddown", Down, k("down")}, {"button_dleft", Left, k("left")}, {"button_dright", Right, k("right")}};
    sticks_[0] = {k("i"), k("k"), k("j"), k("l"), {}, 0.5f, false};
    sticks_[1].mouse = o_.mouse_camera;
}

std::optional<Keyboard::Source> Keyboard::ParseSource(const std::string& param) {
    if (param == "[empty]" || param.empty()) return Source{};
    const auto p = Params(param);
    const auto e = p.find("engine");
    if (e == p.end()) return std::nullopt;
    if (e->second == "keyboard") { const int c = Number(p, "code", -1); return c > 0 && c < 256 ? std::optional(Source{c, -1}) : std::nullopt; }
    if (e->second == "mouse") { const int b = Number(p, "button", -1); return b >= 0 && b <= kWheelDown ? std::optional(Source{-1, b}) : std::nullopt; }
    return std::nullopt; // a controller's button: input/pads.h has those
}
std::optional<Keyboard::Stick> Keyboard::ParseStick(const std::string& param) {
    const auto p = Params(param);
    const auto e = p.find("engine");
    if (e == p.end()) return std::nullopt;
    Stick s;
    if (e->second == "mouse") { s.mouse = true; return s; }
    if (e->second != "analog_from_button") return std::nullopt;
    const std::pair<const char*, Source*> parts[] = {{"up", &s.up}, {"down", &s.down}, {"left", &s.left}, {"right", &s.right}, {"modifier", &s.slow}};
    for (const auto& [name, to] : parts)
        if (const auto it = p.find(name); it != p.end()) if (const auto src = ParseSource(it->second)) *to = *src;
    if (const auto it = p.find("modifier_scale"); it != p.end()) s.slow_scale = std::clamp(static_cast<float>(ReadNumber(it->second.c_str())), 0.0f, 1.0f);
    return s;
}

u32 Keyboard::LoadConfig(const std::string& ini) {
    std::stringstream f(ini);
    bool controls = false;
    u32 set = 0;
    for (std::string line; std::getline(f, line);) {
        line = Trim(line);
        if (!line.empty() && line[0] == '[') { controls = line == "[Controls]"; continue; }
        const size_t eq = line.find('=');
        if (!controls || eq == std::string::npos) continue;
        const std::string name = line.substr(0, eq), value = Trim(line.substr(eq + 1));
        if (name == "mouse_panning_x_sensitivity") o_.sens_x = std::clamp(static_cast<float>(ReadNumber(value.c_str())), 1.0f, 100.0f);
        else if (name == "mouse_panning_y_sensitivity") o_.sens_y = std::clamp(static_cast<float>(ReadNumber(value.c_str())), 1.0f, 100.0f);
        else if (name == "mouse_panning_decay_strength") { const float v = static_cast<float>(ReadNumber(value.c_str())); o_.smoothing = v >= 100 ? 0 : v; } // (100 stands for "off")
        if (name.rfind("player_0_", 0) != 0) continue;
        const std::string what = name.substr(9);
        if (what == "lstick" || what == "rstick") {
            if (const auto s = ParseStick(value)) { sticks_[what == "rstick"] = *s; ++set; }
            continue;
        }
        for (Control& c : controls_)
            if (what == c.name) if (const auto s = ParseSource(value)) { c.source = *s; ++set; }
    }
    return set;
}

bool Keyboard::Held(const Source& s) const {
    if (s.key >= 0) return keys_[static_cast<size_t>(s.key)];
    if (s.button == kWheelUp || s.button == kWheelDown) return wheel_left_[s.button - kWheelUp] > 0;
    return s.button >= 0 && (mouse_ >> s.button & 1);
}

PadState Keyboard::Read(const HostInput& in, std::vector<Touch>& touches) {
    PadState out;
    out.connected = true;
    keys_ = in.keys;
    for (const KeyPress& p : in.pressed) if (p.key < 256) keys_[p.key] = true; // a tap between two looks is still a press
    keys_ &= ~in.again;
    // a shortcut's key does nothing for the game while its modifiers are held (nor does F8 as the toggle, or Escape as the way out)
    for (const Shortcut& s : reserved_) {
        if (s.Matches(KeyPress(s.key, in.keys))) keys_[s.key] = false;
        for (const KeyPress& p : in.pressed) if (s.Matches(p)) keys_[s.key] = false;
    }

    // whose the cursor is
    auto sdl_button = [](int b) { return b == 1 ? 0 : b == 2 ? 2 : b == 3 ? 1 : b == 4 ? 3 : b == 5 ? 4 : -1; }; // to HostInput's bits
    u32 clicked = in.clicked;
    mouse_ = (in.mouse | in.clicked) & ~in.mouse_again;
    bool capture = false;
    if (o_.mouse_camera) {
        const bool alt = in.keys[key::LeftAlt] || in.keys[key::RightAlt];
        for (const KeyPress& p : in.pressed) {
            if (o_.look == "always" && p.key == key::Escape && captured_) freed_ = true;
            if (o_.look == "toggle" && static_cast<int>(p.key) == o_.toggle_key) toggled_ = !toggled_;
        }
        if (o_.look == "always" || captured_) keys_[key::Escape] = false;
        if (o_.look == "toggle") { capture = toggled_; if (o_.toggle_key > 0 && o_.toggle_key < 256) keys_[static_cast<size_t>(o_.toggle_key)] = false; }
        else if (o_.look == "hold") {
            const int b = sdl_button(o_.look_button);
            capture = b >= 0 && (in.mouse >> b & 1);
            if (b >= 0) mouse_ &= ~(1u << b); // (it is not a game button in this mode)
        } else {
            if (freed_ && clicked) { freed_ = false; mouse_ = 0; clicked = 0; } // a click takes the cursor again
            capture = !freed_;
        }
        capture = capture && in.focused && !alt;
    }
    captured_ = capture;

    // the wheel: a step is a short press
    if (in.wheel > 0) wheel_left_[0] = kWheelLooks; else if (in.wheel < 0) wheel_left_[1] = kWheelLooks;

    // the aim layer: while aiming, the left button is another control's input
    const int aim = sdl_button(o_.aim_button);
    if (captured_ && aim >= 0 && (mouse_ >> aim & 1) && (mouse_ & 1)) {
        mouse_ &= ~1u;
        if (o_.aim_fire_key > 0 && o_.aim_fire_key < 256) keys_[static_cast<size_t>(o_.aim_fire_key)] = true;
        else if (o_.aim_fire_mouse >= 0 && o_.aim_fire_mouse < 5) mouse_ |= 1u << o_.aim_fire_mouse;
    }
    const u32 game_buttons = mouse_;
    if (o_.mouse_camera && !captured_) mouse_ = 0; // the free cursor's clicks are touches

    for (const Control& c : controls_) if (Held(c.source)) out.buttons |= c.bit;
    for (int i = 0; i < 2; ++i) {
        const Stick& s = sticks_[i];
        float x = 0, y = 0;
        if (s.mouse) {
            // the camera follows the mouse's speed; a movement of 12 pixels in 5 ms at the middle setting is a full push
            const float a = o_.smoothing <= 0 ? 1.0f : std::clamp(0.15f + o_.smoothing / 120.0f, 0.15f, 0.95f);
            const float to[2] = {captured_ ? static_cast<float>(o_.invert_x ? -in.dx : in.dx) * o_.sens_x / 600.0f : 0,
                                 captured_ ? static_cast<float>(o_.invert_y ? in.dy : -in.dy) * o_.sens_y / 600.0f : 0};
            for (int k = 0; k < 2; ++k) { camera_[k] += (to[k] - camera_[k]) * a; if (std::abs(camera_[k]) < 0.004f) camera_[k] = 0; }
            x = camera_[0];
            y = camera_[1];
        } else {
            x = static_cast<float>(Held(s.right) - Held(s.left));
            y = static_cast<float>(Held(s.up) - Held(s.down));
        }
        const float len = std::sqrt(x * x + y * y);
        if (len > 1) { x /= len; y /= len; }
        if (!s.mouse && Held(s.slow)) { x *= s.slow_scale; y *= s.slow_scale; }
        out.sticks[i * 2] = static_cast<i32>(std::lround(x * 32767.0f));
        out.sticks[i * 2 + 1] = static_cast<i32>(std::lround(y * 32767.0f));
    }
    for (int& w : wheel_left_) if (w > 0) --w;

    // the free cursor as a finger: touches where it is pressed, and stays on the screen while it is held
    if (o_.pointer && !captured_ && in.focused && (game_buttons & 1)) {
        const bool inside = in.x >= 0 && in.x < 1 && in.y >= 0 && in.y < 1;
        if (touching_ || (inside && (clicked & 1))) {
            touch_x_ = static_cast<u32>(std::clamp(in.x, 0.0f, 0.9999f) * 1280);
            touch_y_ = static_cast<u32>(std::clamp(in.y, 0.0f, 0.9999f) * 720);
            touching_ = true;
        }
    } else touching_ = false;
    if (touching_) touches.push_back({0, touch_x_, touch_y_});
    return out;
}

void Combine(PadState& pad, const PadState& keyboard) {
    if (!pad.connected) { pad = keyboard; return; }
    if (pad.kind == PadKind::JoyLeft || pad.kind == PadKind::JoyRight) return; // (a single Joy-Con's buttons are another set)
    pad.buttons |= keyboard.buttons;
    for (int i = 0; i < 4; i += 2) {
        auto len = [i](const PadState& s) { return static_cast<i64>(s.sticks[i]) * s.sticks[i] + static_cast<i64>(s.sticks[i + 1]) * s.sticks[i + 1]; };
        if (len(keyboard) > len(pad)) { pad.sticks[i] = keyboard.sticks[i]; pad.sticks[i + 1] = keyboard.sticks[i + 1]; }
    }
}

} // namespace nexus::input
