// SPDX-License-Identifier: GPL-3.0-or-later
// input::Pads on SDL 3. Original NEXUS code, written against SDL's public headers. SDL's gamepad
// interface names the buttons by position and already turns a single Joy-Con into a small sideways
// controller; Sideways() (input/state.h) turns that back into the Joy-Con's own directions.
#include "input/pads.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include <SDL3/SDL_events.h>
#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_hints.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_joystick.h>
#define SDL_MAIN_HANDLED // a library: the program's main function is not SDL's
#include <SDL3/SDL_main.h>

namespace nexus::input {
namespace {
using clock = std::chrono::steady_clock;
std::mutex g_sdl; // the controller library, shared by a session and by the application's listing
int g_users = 0;

// For tests of the whole application, where no controller can be plugged in: with NEXUS_TEST_PAD=<path> a virtual
// controller of SDL's is there while that file is. The file's text is its state: SDL's button bits, then the six
// axes from -32768 to 32767. What vibrates is written to <path>.rumble.
class TestPad {
public:
    void Update() {
        static const char* const path = std::getenv("NEXUS_TEST_PAD");
        if (!path) return;
        unsigned buttons = 0;
        int axis[6] = {0, 0, 0, 0, -32768, -32768};
        std::FILE* f = std::fopen(path, "r");
        const bool there = f != nullptr;
        if (f) {
            const int n = std::fscanf(f, "%u %d %d %d %d %d %d", &buttons, &axis[0], &axis[1], &axis[2], &axis[3], &axis[4], &axis[5]);
            std::fclose(f);
            if (n != 7) return; // (being written)
        }
        if (there && !joy_) {
            SDL_VirtualJoystickDesc d;
            SDL_INIT_INTERFACE(&d);
            d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
            d.vendor_id = 0x045E;
            d.product_id = 0x028E;
            d.naxes = SDL_GAMEPAD_AXIS_COUNT;
            d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
            d.name = "NEXUS test controller";
            d.Rumble = [](void*, Uint16 low, Uint16 high) {
                if (std::FILE* r = std::fopen((std::string(path) + ".rumble").c_str(), "w")) { std::fprintf(r, "%u %u\n", low, high); std::fclose(r); }
                return true;
            };
            id_ = SDL_AttachVirtualJoystick(&d);
            joy_ = SDL_OpenJoystick(id_);
        } else if (!there && joy_) {
            Remove();
        }
        if (!joy_) return;
        for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; ++b) SDL_SetJoystickVirtualButton(joy_, b, b < 32 && (buttons >> b & 1));
        for (int i = 0; i < 6; ++i) SDL_SetJoystickVirtualAxis(joy_, i, static_cast<Sint16>(axis[i]));
    }
    void Remove() {
        if (!joy_) return;
        SDL_CloseJoystick(joy_);
        SDL_DetachVirtualJoystick(id_);
        joy_ = nullptr;
    }
private:
    SDL_Joystick* joy_ = nullptr;
    SDL_JoystickID id_ = 0;
};
TestPad g_test_pad;
void UpdatePads() { // (g_sdl held)
    g_test_pad.Update();
    SDL_UpdateGamepads();
}

bool AddUser(std::string& why) { // (g_sdl held)
    if (g_users == 0) {
        SDL_SetMainReady();
        // As the production engine: on Windows an Xbox controller is taken through XInput alone, or it would
        // appear twice, the second copy without input while another window is in front
        SDL_SetHintWithPriority(SDL_HINT_JOYSTICK_WGI, "0", SDL_HINT_OVERRIDE);
        SDL_SetHintWithPriority(SDL_HINT_JOYSTICK_RAWINPUT, "0", SDL_HINT_OVERRIDE);
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_XBOX, "0");
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1"); // the window belongs to the application, not to SDL
        if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) { why = SDL_GetError(); return false; }
        SDL_SetGamepadEventsEnabled(false); // states are read directly
        SDL_SetJoystickEventsEnabled(false);
        g_test_pad.Update();
    }
    ++g_users;
    return true;
}
void RemoveUser() {
    if (--g_users) return;
    g_test_pad.Remove();
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
}

const char* TypeName(SDL_GamepadType t) { // the names the application knows
    switch (t) {
    case SDL_GAMEPAD_TYPE_XBOX360: return "xbox360";
    case SDL_GAMEPAD_TYPE_XBOXONE: return "xboxone";
    case SDL_GAMEPAD_TYPE_PS3: return "ps3";
    case SDL_GAMEPAD_TYPE_PS4: return "ps4";
    case SDL_GAMEPAD_TYPE_PS5: return "ps5";
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO: return "switch-pro";
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT: return "joycon-left";
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT: return "joycon-right";
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR: return "joycon-pair";
    default: return "standard";
    }
}
std::string GuidOf(SDL_JoystickID id) {
    char b[33] = {};
    SDL_GUIDToString(SDL_GetJoystickGUIDForID(id), b, sizeof b);
    return b;
}
struct Id { SDL_JoystickID id; std::string guid; int port; };
std::vector<Id> Connected() {
    std::vector<Id> out;
    std::map<std::string, int> ports;
    int n = 0;
    if (SDL_JoystickID* ids = SDL_GetGamepads(&n)) {
        for (int i = 0; i < n; ++i) {
            const std::string g = GuidOf(ids[i]);
            const int port = ports[g]++;
            out.push_back({ids[i], g, port});
        }
        SDL_free(ids);
    }
    return out;
}

// Where a stick rests: measured once it has been still near the middle for a while.
struct Centre {
    int still = 0;
    float sum[2] = {0, 0}, first[2] = {0, 0}, at[2] = {0, 0};
    bool done = false;
    void See(float x, float y) {
        if (done) return;
        if (std::abs(x) > 0.25f || std::abs(y) > 0.25f || (still && (std::abs(x - first[0]) > 0.03f || std::abs(y - first[1]) > 0.03f))) { still = 0; sum[0] = sum[1] = 0; return; }
        if (!still) { first[0] = x; first[1] = y; }
        sum[0] += x; sum[1] += y;
        if (++still == 40) { at[0] = sum[0] / 40; at[1] = sum[1] / 40; done = true; }
    }
};

struct Pad {
    Id id;
    SDL_Gamepad* handle = nullptr;
    SDL_GamepadType type = SDL_GAMEPAD_TYPE_UNKNOWN;
    std::string name;
    Centre centre[2];
    PadFeel feel;
    bool home = false, capture = false; // held at the last poll
    Rumble want[2];
    u16 sent[2] = {0, 0};
    clock::time_point sent_at{};
    ~Pad() { if (handle) SDL_CloseGamepad(handle); }
};

struct Position { const char* name; int button; int axis; }; // app/controls.go PhysicalPositions
constexpr Position kPositions[] = {
    {"east", SDL_GAMEPAD_BUTTON_EAST, -1}, {"south", SDL_GAMEPAD_BUTTON_SOUTH, -1}, {"north", SDL_GAMEPAD_BUTTON_NORTH, -1}, {"west", SDL_GAMEPAD_BUTTON_WEST, -1},
    {"lshoulder", SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, -1}, {"rshoulder", SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, -1},
    {"ltrigger", -1, SDL_GAMEPAD_AXIS_LEFT_TRIGGER}, {"rtrigger", -1, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER},
    {"start", SDL_GAMEPAD_BUTTON_START, -1}, {"back", SDL_GAMEPAD_BUTTON_BACK, -1},
    {"lstick", SDL_GAMEPAD_BUTTON_LEFT_STICK, -1}, {"rstick", SDL_GAMEPAD_BUTTON_RIGHT_STICK, -1}};
struct ButtonAt { const char* name; u64 bit; const char* position; };
constexpr ButtonAt kButtons[] = {
    {"a", A, "east"}, {"b", B, "south"}, {"x", X, "north"}, {"y", Y, "west"}, {"l", L, "lshoulder"}, {"r", R, "rshoulder"},
    {"zl", ZL, "ltrigger"}, {"zr", ZR, "rtrigger"}, {"plus", Plus, "start"}, {"minus", Minus, "back"}, {"lstick", StickL, "lstick"}, {"rstick", StickR, "rstick"}};

class SdlPads final : public Pads {
public:
    explicit SdlPads(PadOptions o) : opt_(std::move(o)) {}
    ~SdlPads() override {
        std::lock_guard<std::mutex> g(g_sdl);
        for (auto& p : pads_) if (p->sent[0] || p->sent[1]) SDL_RumbleGamepad(p->handle, 0, 0, 0);
        pads_.clear();
        RemoveUser();
    }

    void Poll(Frame& out) override {
        std::lock_guard<std::mutex> g(g_sdl);
        UpdatePads();
        SDL_FlushEvents(SDL_EVENT_FIRST, SDL_EVENT_LAST); // (devices coming and going are read from the list)
        Refresh();
        for (auto& p : pads_) Shortcuts(*p);
        for (u32 i = 0; i < kPlayers; ++i) {
            Pad* p = players_[i];
            if (!p) { out.pads[i] = PadState{}; continue; }
            out.pads[i] = Read(*p, i);
        }
        for (auto& p : pads_) SendRumble(*p);
    }
    std::vector<PadInfo> List() override;
    std::vector<MappedPad> Mapped() override {
        std::lock_guard<std::mutex> g(g_sdl);
        std::vector<MappedPad> out;
        for (u32 i = 0; i < kPlayers; ++i) if (players_[i]) out.push_back({static_cast<int>(i) + 1, players_[i]->id.guid, players_[i]->name, players_[i]->id.port});
        return out;
    }
    void SetPlayers(std::vector<PadChoice> players) override {
        std::lock_guard<std::mutex> g(g_sdl);
        opt_.players = std::move(players);
        Assign();
    }
    void SetFeel(std::vector<std::pair<PadChoice, PadFeel>> feel) override {
        std::lock_guard<std::mutex> g(g_sdl);
        opt_.feel = std::move(feel);
        Feel();
    }
    bool Live(const PadChoice& which, bool buzz, PadLive& out) override {
        std::lock_guard<std::mutex> g(g_sdl);
        UpdatePads();
        SDL_FlushEvents(SDL_EVENT_FIRST, SDL_EVENT_LAST);
        Refresh();
        for (auto& p : pads_) {
            if (p->id.guid != which.guid || p->id.port != which.port) continue;
            for (int i = 0; i < 2; ++i) {
                i32 x, y;
                Raw(*p, i, &out.raw[i * 2]);
                Stick(*p, i, x, y);
                out.sticks[i * 2] = x / 32767.0f;
                out.sticks[i * 2 + 1] = y / 32767.0f;
                out.triggers[i] = std::max(0.0f, SDL_GetGamepadAxis(p->handle, i ? SDL_GAMEPAD_AXIS_RIGHT_TRIGGER : SDL_GAMEPAD_AXIS_LEFT_TRIGGER) / 32767.0f);
            }
            out.buttons = Buttons(*p, false);
            if (buzz) SDL_RumbleGamepad(p->handle, Level(0.6f * p->feel.rumble), Level(0.6f * p->feel.rumble), 400);
            return true;
        }
        return false;
    }
    void SetRumble(u32 player, bool right, const Rumble& r) override {
        std::lock_guard<std::mutex> g(g_sdl);
        if (player < kPlayers && players_[player]) players_[player]->want[right] = r;
    }
    u64 HomePresses() const override { return home_; }
    u64 CapturePresses() const override { return capture_; }

private:
    // Opens new controllers, closes the ones that went away.
    void Refresh() {
        const std::vector<Id> now = Connected();
        bool changed = std::erase_if(pads_, [&](const std::unique_ptr<Pad>& p) {
            const auto it = std::find_if(now.begin(), now.end(), [&](const Id& i) { return i.id == p->id.id; });
            if (it != now.end()) { p->id.port = it->port; return false; }
            for (Pad*& q : players_) if (q == p.get()) q = nullptr;
            if (last_used_ == p.get()) last_used_ = nullptr;
            return true;
        }) > 0;
        for (const Id& i : now) {
            if (std::any_of(pads_.begin(), pads_.end(), [&](const auto& p) { return p->id.id == i.id; })) continue;
            auto p = std::make_unique<Pad>();
            p->id = i;
            p->handle = SDL_OpenGamepad(i.id);
            if (!p->handle) continue; // (not permitted, or gone again: tried at the next poll)
            p->type = SDL_GetGamepadType(p->handle);
            if (const char* n = SDL_GetGamepadName(p->handle)) p->name = n;
            if (opt_.motion)
                for (SDL_SensorType s : {SDL_SENSOR_ACCEL, SDL_SENSOR_GYRO, SDL_SENSOR_ACCEL_L, SDL_SENSOR_GYRO_L, SDL_SENSOR_ACCEL_R, SDL_SENSOR_GYRO_R})
                    if (SDL_GamepadHasSensor(p->handle, s)) SDL_SetGamepadSensorEnabled(p->handle, s, true);
            pads_.push_back(std::move(p));
            changed = true;
        }
        if (opt_.players.empty()) { // nobody chose: player 1 is whichever controller was used last
            for (auto& p : pads_) if (p.get() != last_used_ && AnyPressed(*p)) { last_used_ = p.get(); changed = true; }
        }
        if (changed) { Feel(); Assign(); }
    }
    // The user's settings of each controller: by the exact controller, else by its model.
    void Feel() {
        for (auto& p : pads_) {
            p->feel = {};
            for (bool any_port : {true, false})
                for (const auto& [which, feel] : opt_.feel)
                    if (which.guid == p->id.guid && (any_port || which.port == p->id.port)) p->feel = feel;
        }
    }
    // Gives each chosen controller its player; one controller plays one player.
    void Assign() {
        std::array<Pad*, kPlayers> next{};
        std::vector<Pad*> taken;
        auto take = [&](u32 slot, Pad* p) { next[slot] = p; taken.push_back(p); };
        auto free_pad = [&](const Pad* p) { return std::find(taken.begin(), taken.end(), p) == taken.end(); };
        if (opt_.players.empty()) {
            if (last_used_) take(0, last_used_);
            else if (!pads_.empty()) take(0, pads_.front().get());
        }
        const u32 n = static_cast<u32>(std::min<size_t>(opt_.players.size(), kPlayers));
        for (bool any_port : {false, true}) // the exact controller first, then any of the same model (it may come back in another place)
            for (u32 i = 0; i < n; ++i) {
                if (next[i]) continue;
                for (auto& p : pads_)
                    if (free_pad(p.get()) && p->id.guid == opt_.players[i].guid && (any_port || p->id.port == opt_.players[i].port)) { take(i, p.get()); break; }
            }
        for (Pad* p : players_) if (p && std::find(next.begin(), next.end(), p) == next.end()) p->want[0] = p->want[1] = Rumble{};
        players_ = next;
        for (u32 i = 0; i < kPlayers; ++i) if (players_[i]) SDL_SetGamepadPlayerIndex(players_[i]->handle, static_cast<int>(i)); // its lights
    }
    static bool AnyPressed(Pad& p) {
        for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; ++b) if (SDL_GetGamepadButton(p.handle, static_cast<SDL_GamepadButton>(b))) return true;
        return false;
    }
    static bool Paddle(Pad& p, const std::vector<std::string>& names) {
        for (const std::string& n : names) { // SDL: the Steam Deck's L4/R4 are the first paddles, L5/R5 the second
            const SDL_GamepadButton b = n == "l4" ? SDL_GAMEPAD_BUTTON_LEFT_PADDLE1 : n == "r4" ? SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1
                                      : n == "l5" ? SDL_GAMEPAD_BUTTON_LEFT_PADDLE2 : n == "r5" ? SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2 : SDL_GAMEPAD_BUTTON_INVALID;
            if (b != SDL_GAMEPAD_BUTTON_INVALID && SDL_GetGamepadButton(p.handle, b)) return true;
        }
        return false;
    }
    void Shortcuts(Pad& p) {
        const bool home = SDL_GetGamepadButton(p.handle, SDL_GAMEPAD_BUTTON_GUIDE) || Paddle(p, opt_.home_paddles);
        const bool capture = SDL_GetGamepadButton(p.handle, SDL_GAMEPAD_BUTTON_MISC1) || Paddle(p, opt_.capture_paddles);
        home_ += home && !p.home;
        capture_ += capture && !p.capture;
        p.home = home;
        p.capture = capture;
    }
    bool Pressed(Pad& p, const char* position) const {
        for (const Position& q : kPositions) {
            if (std::strcmp(q.name, position) != 0) continue;
            if (q.button >= 0) return SDL_GetGamepadButton(p.handle, static_cast<SDL_GamepadButton>(q.button));
            return SDL_GetGamepadAxis(p.handle, static_cast<SDL_GamepadAxis>(q.axis)) > static_cast<int>(p.feel.trigger * 32767);
        }
        return false;
    }
    static bool Sensor(Pad& p, SDL_SensorType accel, SDL_SensorType gyro, Motion& m) {
        float a[3], r[3];
        if (!SDL_GamepadHasSensor(p.handle, accel) || !SDL_GamepadHasSensor(p.handle, gyro)) return false;
        if (!SDL_GetGamepadSensorData(p.handle, accel, a, 3) || !SDL_GetGamepadSensorData(p.handle, gyro, r, 3)) return false;
        if (a[0] == 0 && a[1] == 0 && a[2] == 0) return false; // no report yet
        // SDL: x right, y up, z towards the player; metres per second squared (what holds it up), radians per second
        constexpr float g = SDL_STANDARD_GRAVITY, turn = 6.28318530718f;
        m.present = true;
        m.accel[0] = -a[0] / g; m.accel[1] = a[2] / g; m.accel[2] = -a[1] / g;
        m.gyro[0] = r[0] / turn; m.gyro[1] = -r[2] / turn; m.gyro[2] = r[1] / turn;
        return true;
    }
    u64 Buttons(Pad& p, bool own_layout) const {
        u64 out = 0;
        for (const ButtonAt& b : kButtons) {
            const char* position = b.position;
            if (own_layout)
                if (const auto it = opt_.buttons.find(b.name); it != opt_.buttons.end()) position = it->second.c_str();
            if (Pressed(p, position)) out |= b.bit;
        }
        struct D { SDL_GamepadButton b; u64 bit; };
        for (const D& d : {D{SDL_GAMEPAD_BUTTON_DPAD_LEFT, Left}, D{SDL_GAMEPAD_BUTTON_DPAD_UP, Up}, D{SDL_GAMEPAD_BUTTON_DPAD_RIGHT, Right}, D{SDL_GAMEPAD_BUTTON_DPAD_DOWN, Down}})
            if (SDL_GetGamepadButton(p.handle, d.b)) out |= d.bit;
        return out;
    }
    static void Raw(Pad& p, int i, float v[2]) {
        v[0] = SDL_GetGamepadAxis(p.handle, i ? SDL_GAMEPAD_AXIS_RIGHTX : SDL_GAMEPAD_AXIS_LEFTX) / 32767.0f;
        v[1] = -SDL_GetGamepadAxis(p.handle, i ? SDL_GAMEPAD_AXIS_RIGHTY : SDL_GAMEPAD_AXIS_LEFTY) / 32767.0f;
    }
    static void Stick(Pad& p, int i, i32& x, i32& y) {
        const PadFeel::Stick& f = p.feel.stick[i];
        float v[2];
        Raw(p, i, v);
        p.centre[i].See(v[0], v[1]);
        i32* const out[2] = {&x, &y};
        for (int k = 0; k < 2; ++k) {
            v[k] -= f.calibrated ? f.centre[k] : p.centre[i].at[k];
            if (f.calibrated) v[k] /= std::max(0.2f, v[k] > 0 ? f.high[k] - f.centre[k] : f.centre[k] - f.low[k]);
            *out[k] = static_cast<i32>(std::lround(std::clamp(v[k], -1.0f, 1.0f) * 32767.0f));
        }
        DeadZone(x, y, f.inner, f.outer);
    }
    PadState Read(Pad& p, u32 player) {
        PadState s;
        s.connected = true;
        const bool single = p.type == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT || p.type == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT;
        s.buttons = Buttons(p, player == 0 && !single); // player 1's own layout; it does not suit a single Joy-Con, whose buttons are turned
        for (int i = 0; i < 2; ++i) Stick(p, i, s.sticks[i * 2], s.sticks[i * 2 + 1]);
        if (opt_.motion) {
            const bool left = Sensor(p, SDL_SENSOR_ACCEL_L, SDL_SENSOR_GYRO_L, s.motion[0]), right = Sensor(p, SDL_SENSOR_ACCEL_R, SDL_SENSOR_GYRO_R, s.motion[1]);
            if (!(left && right) && Sensor(p, SDL_SENSOR_ACCEL, SDL_SENSOR_GYRO, s.motion[0])) s.motion[1] = s.motion[0];
        }
        int percent = -1;
        const SDL_PowerState power = SDL_GetGamepadPowerInfo(p.handle, &percent);
        s.wired = SDL_GetGamepadConnectionState(p.handle) == SDL_JOYSTICK_CONNECTION_WIRED;
        s.charging = power == SDL_POWERSTATE_CHARGING;
        s.battery = percent < 0 ? 4 : static_cast<u32>(std::clamp((percent + 12) / 25, 0, 4));
        if (p.type == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR) s.kind = PadKind::JoyPair;
        else if (single) {
            // SDL has the small controller's own shoulder buttons (L, ZL or R, ZR) as paddles
            const bool left = p.type == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT;
            s.buttons &= ~(ZL | ZR);
            const SDL_GamepadButton one = left ? SDL_GAMEPAD_BUTTON_LEFT_PADDLE1 : SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1, two = left ? SDL_GAMEPAD_BUTTON_LEFT_PADDLE2 : SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2;
            if (SDL_GetGamepadButton(p.handle, one)) s.buttons |= ZL;
            if (SDL_GetGamepadButton(p.handle, two)) s.buttons |= ZR;
            s = Sideways(s, left);
        }
        return s;
    }
    static u16 Level(float v) { return static_cast<u16>(std::lround(std::clamp(v, 0.0f, 1.0f) * 65535.0f)); }
    void SendRumble(Pad& p) {
        if (!opt_.rumble) return;
        const float k = p.feel.rumble;
        const u16 low = Level(k * std::max(p.want[0].low_amp, p.want[1].low_amp)), high = Level(k * std::max(p.want[0].high_amp, p.want[1].high_amp));
        const auto now = clock::now();
        const auto since = now - p.sent_at;
        const bool changed = low != p.sent[0] || high != p.sent[1], on = low || high;
        // at most every 10 ms (a Bluetooth controller takes no more), and again before SDL's own end of it
        if (!(changed && (since > std::chrono::milliseconds(10) || !on)) && !(on && since > std::chrono::milliseconds(400))) return;
        SDL_RumbleGamepad(p.handle, low, high, on ? 1000 : 0);
        p.sent[0] = low;
        p.sent[1] = high;
        p.sent_at = now;
    }

    PadOptions opt_;
    std::vector<std::unique_ptr<Pad>> pads_;
    std::array<Pad*, kPlayers> players_{};
    Pad* last_used_ = nullptr;
    std::atomic<u64> home_{0}, capture_{0};
};

std::vector<PadInfo> ListLocked(const std::function<SDL_Gamepad*(SDL_JoystickID)>& opened) {
    std::vector<PadInfo> out;
    for (const Id& i : Connected()) {
        PadInfo p;
        p.guid = i.guid;
        p.port = i.port;
        if (const char* n = SDL_GetGamepadNameForID(i.id)) p.name = n;
        if (const char* n = SDL_GetGamepadPathForID(i.id)) p.path = n;
        p.type = TypeName(SDL_GetGamepadTypeForID(i.id));
        p.vendor = SDL_GetGamepadVendorForID(i.id);
        p.product = SDL_GetGamepadProductForID(i.id);
        SDL_Gamepad* open = opened(i.id);
        SDL_Gamepad* own = open ? nullptr : SDL_OpenGamepad(i.id); // the serial number needs it opened
        if (open || own) if (const char* s = SDL_GetGamepadSerial(open ? open : own)) p.serial = s;
        if (own) SDL_CloseGamepad(own);
        out.push_back(std::move(p));
    }
    return out;
}
std::vector<PadInfo> SdlPads::List() {
    std::lock_guard<std::mutex> g(g_sdl);
    return ListLocked([this](SDL_JoystickID id) -> SDL_Gamepad* { for (auto& p : pads_) if (p->id.id == id) return p->handle; return nullptr; });
}
} // namespace

std::unique_ptr<Pads> Pads::Open(PadOptions options, std::string& why) {
    std::lock_guard<std::mutex> g(g_sdl);
    if (!AddUser(why)) return nullptr;
    return std::make_unique<SdlPads>(std::move(options));
}

} // namespace nexus::input
