// SPDX-License-Identifier: GPL-3.0-or-later
// The host's game controllers, through SDL 3 (zlib licence; the same version the production engine uses,
// so NEXUS's saved controllers, which are named by SDL's GUID and serial number, fit both): Xbox,
// DualShock, DualSense, Pro Controller, Joy-Con (single and as a pair), Steam Deck and other USB or
// Bluetooth controllers, plugged in and out at any time. Players, button layouts, dead zones, the sticks'
// rest position, motion, vibration and player lights are handled here. Original NEXUS code.
#pragma once
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "input/state.h"

namespace nexus::input {

struct PadInfo { // as the application lists controllers (app/enginehost.go PadInfo)
    std::string guid, name, type, path, serial;
    int port = 0; // among controllers of the same GUID
    u32 vendor = 0, product = 0;
};
struct PadChoice { std::string guid; int port = 0; };
struct MappedPad { int player = 0; std::string guid, name; int port = 0; };

struct PadOptions {
    std::vector<PadChoice> players;               // controllers in player order; empty: the first connected one plays
    std::map<std::string, std::string> buttons;   // player 1: Switch button -> position ("a": "east"); empty: by position
    float dead_zone = 0.10f, outer_zone = 0.95f;  // of the sticks' full way
    float trigger = 0.30f;                        // how far a trigger is pulled to count as pressed
    bool rumble = true, motion = true;
    std::vector<std::string> home_paddles, capture_paddles; // back buttons (l4, r4, l5, r5) used as Home or Capture
};

class Pads {
public:
    // Null with `why` when the controller library cannot start. One instance at a time.
    static std::unique_ptr<Pads> Open(PadOptions options, std::string& why);
    virtual ~Pads() = default;

    // Takes the controllers' news and writes the connected players' states (motion included).
    virtual void Poll(Frame& out) = 0;
    virtual std::vector<PadInfo> List() = 0;
    virtual std::vector<MappedPad> Mapped() = 0;
    // Players from now on (a running game sees them leave and join).
    virtual void SetPlayers(std::vector<PadChoice> players) = 0;
    // Vibrates a player's controller until told otherwise; `right` chooses the half (both share the motors
    // of a controller that has no halves).
    virtual void SetRumble(u32 player, bool right, const Rumble& r) = 0;
    // Presses of the Home (Guide) and Capture (Share) buttons since the start.
    virtual u64 HomePresses() const = 0;
    virtual u64 CapturePresses() const = 0;
};

} // namespace nexus::input
