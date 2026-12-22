// SPDX-License-Identifier: GPL-3.0-or-later
// The keyboard as a Switch controller (host/window.h). Original NEXUS code.
#include "host/window.h"

namespace nexus::host {

void Window::Input(u64& buttons, i32 sticks[4]) const {
    // HidNpadButton bits (libnx hid.h): A 0, B 1, X 2, Y 3, L 6, R 7, ZL 8, ZR 9, Plus 10, Minus 11,
    // Left 12, Up 13, Right 14, Down 15
    static const u32 kBit[KStickUp] = {13, 15, 12, 14, 0, 1, 2, 3, 6, 7, 8, 9, 10, 11};
    buttons = 0;
    for (u32 k = 0; k < KStickUp; ++k)
        if (keys_[k]) buttons |= u64{1} << kBit[k];
    sticks[0] = (keys_[KStickRight] ? 32767 : 0) - (keys_[KStickLeft] ? 32767 : 0);
    sticks[1] = (keys_[KStickUp] ? 32767 : 0) - (keys_[KStickDown] ? 32767 : 0);
    sticks[2] = sticks[3] = 0;
}

} // namespace nexus::host
