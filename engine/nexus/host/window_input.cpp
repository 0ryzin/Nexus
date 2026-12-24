// SPDX-License-Identifier: GPL-3.0-or-later
// The parts of host::Window the window systems share: what the keyboard and mouse did. Original NEXUS code.
#include "host/window.h"

namespace nexus::host {

// Key numbers from the Linux kernel's input-event-codes.h and the USB HID usage tables (keyboard page).
u32 Window::UsageOfEvdev(u32 code) {
    static constexpr u8 kUsage[128] = {
        0, 41, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 45, 46, 42, 43,           // - Esc 1..0 - = Backspace Tab
        20, 26, 8, 21, 23, 28, 24, 12, 18, 19, 47, 48, 40, 224, 4, 22,           // Q..P [ ] Enter LCtrl A S
        7, 9, 10, 11, 13, 14, 15, 51, 52, 53, 225, 49, 29, 27, 6, 25,            // D..L ; ' ` LShift backslash Z X C V
        5, 17, 16, 54, 55, 56, 229, 85, 226, 44, 57, 58, 59, 60, 61, 62,         // B N M , . / RShift KP* LAlt Space Caps F1-F5
        63, 64, 65, 66, 67, 83, 71, 95, 96, 97, 86, 92, 93, 94, 87, 89,          // F6-F10 Num Scroll KP7 8 9 - 4 5 6 + 1
        90, 91, 98, 99, 0, 0, 100, 68, 69, 135, 146, 147, 138, 136, 139, 0,      // KP2 3 0 . - - 102nd F11 F12 Ro Katakana Hiragana Henkan Kana Muhenkan
        88, 228, 84, 70, 230, 0, 74, 82, 75, 80, 79, 77, 81, 78, 73, 76,         // KPEnter RCtrl KP/ PrtSc RAlt - Home Up PgUp Left Right End Down PgDn Ins Del
        0, 127, 129, 128, 102, 103, 0, 72, 0, 133, 144, 145, 137, 227, 231, 101, // - Mute VolDown VolUp Power KP= - Pause - KP, Hangul Hanja Yen LGui RGui Menu
    };
    return code < 128 ? kUsage[code] : 0;
}

void Window::Key(u32 usage, bool down) {
    if (!usage || usage > 255) return;
    if (down && !seen_.keys[usage]) seen_.pressed.emplace_back(usage, seen_.keys);
    if (!down) seen_.again[usage] = false;
    else if (!seen_.keys[usage] && looked_[usage]) seen_.again[usage] = true;
    seen_.keys[usage] = down;
}
void Window::Button(u32 bit, bool down) {
    const u32 m = 1u << bit;
    if (down) seen_.clicked |= m & ~seen_.mouse;
    if (!down) seen_.mouse_again &= ~m;
    else if (!(seen_.mouse & m) && (looked_mouse_ & m)) seen_.mouse_again |= m;
    seen_.mouse = down ? seen_.mouse | m : seen_.mouse & ~m;
}
void Window::Focus(bool on) {
    seen_.focused = on;
    if (!on) { seen_.keys.reset(); seen_.mouse = 0; seen_.again.reset(); seen_.mouse_again = 0; } // their releases go to another window
}

input::HostInput Window::TakeInput() {
    u32 w = 0, h = 0;
    Size(w, h);
    const i32 pic[4] = {pic_[0], pic_[1], pic_[2], pic_[3]};
    const i32 pw = pic[2] ? pic[2] : static_cast<i32>(w), ph = pic[3] ? pic[3] : static_cast<i32>(h);
    seen_.x = pw > 0 ? static_cast<float>(cursor_[0] - pic[0]) / static_cast<float>(pw) : -1;
    seen_.y = ph > 0 ? static_cast<float>(cursor_[1] - pic[1]) / static_cast<float>(ph) : -1;
    input::HostInput out = seen_;
    looked_ = out.keys & ~out.again;
    looked_mouse_ = out.mouse & ~out.mouse_again;
    seen_.again.reset();
    seen_.mouse_again = 0;
    seen_.pressed.clear();
    seen_.clicked = 0;
    seen_.dx = seen_.dy = seen_.wheel = 0;
    return out;
}

} // namespace nexus::host
