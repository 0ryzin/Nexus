// SPDX-License-Identifier: GPL-3.0-or-later
// A running game (abi/session.h). It loads the game with the user's keys, runs the guest on NEXUS's CPU,
// kernel and services, draws with NEXUS's Vulkan renderer, presents what the display shows and plays its
// sound, in real time.
//
// The independent engine keeps its own SD card and save data under <dataDir>/independent; it reads the
// user's keys (<dataDir>/keys), firmware and Miis, and never writes to the production engine's NAND,
// saves or settings. Original NEXUS code.
#include "abi/session.h"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>

#include "abi/code_kept.h"
#include "audio/core.h"
#include "common/host_stats.h"
#include "common/png.h"
#include "fs/keys.h"
#include "fs/storage.h"
#include "fs/romfs.h"
#include "gpu/shader_survey.h"
#include "gpu/vk/disk_cache.h"
#include "gpu/vk/presenter.h"
#include "horizon/present_vk.h"
#include "jit/jit.h"
#include "gpu/vk/renderer.h"
#include "host/window.h"
#include "runtime/runtime.h"
#include "common/named_thread.h" // (last: it brings windows.h along, which has names of ours for its own)

#ifndef NEXUS_ENGINE_COMMIT
#define NEXUS_ENGINE_COMMIT "unknown"
#endif

namespace nexus::abi {
namespace {
// UTF-8 strings to and from paths (the application sends UTF-8; Windows paths are wide)
std::filesystem::path P(const std::string& utf8) { return std::filesystem::path(std::u8string(utf8.begin(), utf8.end())); }
std::string S(const std::filesystem::path& p) { const auto u = p.u8string(); return std::string(u.begin(), u.end()); }
bool ReadFile(const std::filesystem::path& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}
// The status has to fit the application's 4 KiB buffer whatever a message says.
std::string Short(const std::string& s, size_t n) {
    if (s.size() <= n) return s;
    while (n && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n; // not inside a character
    return s.substr(0, n) + "...";
}
constexpr size_t kFrameTimes = 60;
} // namespace

std::vector<input::PadChoice> ParsePlayers(const JsonValue& list) {
    std::vector<input::PadChoice> out;
    for (const JsonValue& c : list.items)
        if (c.type == JsonValue::Object && c.Find("guid")) out.push_back({c.Str("guid"), static_cast<int>(c.Num("port"))});
    return out;
}

std::vector<std::pair<input::PadChoice, input::PadFeel>> ParseFeel(const JsonValue& list) {
    std::vector<std::pair<input::PadChoice, input::PadFeel>> out;
    const auto share = [](const JsonValue& o, const char* name, float least, float most, float otherwise) {
        const double v = o.Num(name, otherwise);
        return v >= least && v <= most ? static_cast<float>(v) : otherwise;
    };
    for (const JsonValue& c : list.items) {
        if (c.type != JsonValue::Object || !c.Find("guid")) continue;
        input::PadFeel f;
        f.trigger = share(c, "trigger", 0.02f, 0.98f, f.trigger);
        f.rumble = share(c, "rumble", 0, 1, f.rumble);
        if (const JsonValue* sticks = c.Find("sticks"))
            for (size_t i = 0; i < 2 && i < sticks->items.size(); ++i) {
                const JsonValue& s = sticks->items[i];
                if (s.type != JsonValue::Object) continue;
                input::PadFeel::Stick& t = f.stick[i];
                t.inner = share(s, "inner", 0, 0.9f, t.inner);
                t.outer = share(s, "outer", 0.1f, 1, t.outer);
                if (t.outer < t.inner + 0.05f) t.outer = t.inner + 0.05f;
                int found = 0;
                for (auto& [name, v] : {std::pair<const char*, float*>{"centre", t.centre}, {"low", t.low}, {"high", t.high}})
                    if (const JsonValue* a = s.Find(name); a && a->items.size() == 2 && a->items[0].type == JsonValue::Number && a->items[1].type == JsonValue::Number) {
                        for (int k = 0; k < 2; ++k) v[k] = std::clamp(static_cast<float>(a->items[k].n), -1.0f, 1.0f);
                        ++found;
                    }
                t.calibrated = found == 3;
            }
        out.push_back({{c.Str("guid"), static_cast<int>(c.Num("port"))}, f});
    }
    return out;
}

// "0123...": the folder of a user's saves has the same digits (horizon SaveDataPath)
static bool ParseUserId(const std::string& s, u64 out[2]) {
    if (s.size() != 32 || s.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) return false;
    out[1] = std::strtoull(s.substr(0, 16).c_str(), nullptr, 16);
    out[0] = std::strtoull(s.substr(16).c_str(), nullptr, 16);
    return out[0] | out[1];
}

bool Request::Parse(const JsonValue& o, Request& r) {
    r.game = o.Str("game");
    r.data_dir = o.Str("dataDir");
    r.title = o.Str("title");
    r.applet = o.Str("applet");
    r.contents = o.Strings("contents");
    r.config_file = o.Str("configFile");
    r.user_id = o.Str("userId");
    r.user_name = o.Str("userName");
    if (const auto* s = o.Find("importSaves")) { r.import_account = s->Str("account"); r.import_device = s->Str("device"); }
    r.user_image = o.Str("userImage");
    r.shader_cache = o.Str("shaderCache");
    r.volume = static_cast<int>(o.Num("volume", 100));
    r.owner_window = static_cast<uintptr_t>(o.Num("ownerWindow"));
    r.embed = o.Flag("embed") && r.owner_window;
    r.fullscreen = o.Flag("fullscreen");
    r.reveal_on_request = o.Flag("revealOnRequest");
    r.reveal_timeout_ms = std::clamp(static_cast<int>(o.Num("revealTimeoutMs", 1500)), 0, 10000);
    r.home_key = o.Str("homeKey");
    r.fullscreen_key = o.Str("fullscreenKey", "F11");
    r.screenshot_key = o.Str("screenshotKey", "Alt+F12");
    r.record_key = o.Str("recordKey");
    r.home_button = o.Flag("homeButton", true);
    r.capture_button = o.Flag("captureButton", true);
    r.screenshot_dir = o.Str("screenshotDir");
    r.screenshot_name = o.Str("screenshotName", "NEXUS");
    r.dialogs = o.Flag("dialogs");
    r.keep_going = o.Flag("keepGoing");
    r.describe = o.Flag("describePictures");
    r.controller_type = o.Str("controllerType");
    if (const auto* c = o.Find("controllers")) r.pads.players = ParsePlayers(*c);
    if (const auto* c = o.Find("padFeel")) r.pads.feel = ParseFeel(*c);
    if (const auto* b = o.Find("buttonMap"); b && b->type == JsonValue::Object)
        for (size_t i = 0; i < b->names.size(); ++i) if (b->items[i].type == JsonValue::String) r.pads.buttons[b->names[i]] = b->items[i].s;
    r.pads.home_paddles = o.Strings("homePaddles");
    r.pads.capture_paddles = o.Strings("capturePaddles");
    if (const auto* k = o.Find("kbm"); k && k->type == JsonValue::Object) {
        input::KeyboardOptions& q = r.keyboard;
        q.mouse_camera = k->Flag("mouseCamera");
        q.look = k->Str("look", "always");
        q.invert_x = k->Flag("invertX");
        q.invert_y = k->Flag("invertY");
        q.pointer = k->Flag("pointer", true);
        q.player1 = k->Flag("player1");
        q.look_button = static_cast<int>(k->Num("lookButton", 3));
        q.toggle_key = static_cast<int>(k->Num("toggleKey", input::key::F8));
        q.aim_button = static_cast<int>(k->Num("aimButton", -1));
        q.aim_fire_key = static_cast<int>(k->Num("aimFireKey", -1));
        q.aim_fire_mouse = static_cast<int>(k->Num("aimFireMouse", -1));
    }
    return !((r.game.empty() && r.applet.empty()) || r.data_dir.empty());
}

Session::Session(Request r) : req_(std::move(r)) { volume_ = req_.volume; }
Session::~Session() {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
}
void Session::Start() { thread_ = std::thread([this] {
    {
        MemoryGuard guard(*this);
        Run();
    }
    CountPlay(true);
    play_log_.reset();
    perf_.Close();
    // what belongs to this thread ends with it
    window_.reset();
    native_ = 0;
    shown_ = embedded_ = false;
    std::lock_guard<std::mutex> g(m_);
    pads_.reset();
}); }
Session::MemoryGuard::MemoryGuard(Session& s) : session(s), t([this] {
    BeforeTheGame();
    constexpr auto kEach = std::chrono::milliseconds(250);
    constexpr double kLong = 5; // seconds: a large file that is read, or another program that starts, is no reason
    double low = 0;
    auto last = clock::now();
    std::unique_lock<std::mutex> l(m);
    while (!wake.wait_for(l, kEach, [this] { return end; })) {
        const auto now = clock::now();
        // (when the computer already stands still, this thread seldom gets its turn: the time counts, not the turns)
        low = HostStats::Exhausted() ? low + std::chrono::duration<double>(now - last).count() : 0;
        last = now;
        if (low < kLong || session.stop_) continue;
        session.out_of_memory_ = true;
        session.stop_ = true;
    }
}) {}
Session::MemoryGuard::~MemoryGuard() {
    { std::lock_guard<std::mutex> l(m); end = true; }
    wake.notify_all();
    t.join();
}
void Session::Stop() {
    std::lock_guard<std::mutex> g(m_);
    if (state_ == "starting" || state_ == "running") state_ = "stopping";
    stop_ = true;
}
bool Session::Finished() {
    std::lock_guard<std::mutex> g(m_);
    return state_ == "stopped" || state_ == "error";
}
void Session::SetState(const char* s, std::string code, std::string message) {
    std::lock_guard<std::mutex> g(m_);
    if (state_ == "stopping" && std::strcmp(s, "running") == 0) return; // closed while it was loading
    state_ = s;
    if (!code.empty()) code_ = std::move(code);
    if (!message.empty()) message_ = std::move(message);
}
void Session::Stage(const char* what, u32 done, u32 total) {
    std::lock_guard<std::mutex> g(m_);
    stage_ = what;
    stage_done_ = done;
    stage_total_ = total;
}
void Session::SetVolume(int v) {
    volume_ = v;
    std::lock_guard<std::mutex> g(m_);
    if (audio_ && !muted_) audio_->set_gain(static_cast<float>(v) / 100.0f);
}
void Session::SetPlayers(std::vector<input::PadChoice> players) {
    std::lock_guard<std::mutex> g(m_);
    if (pads_) pads_->SetPlayers(std::move(players)); else req_.pads.players = std::move(players);
}
void Session::SetFeel(std::vector<std::pair<input::PadChoice, input::PadFeel>> feel) {
    std::lock_guard<std::mutex> g(m_);
    if (pads_) pads_->SetFeel(std::move(feel)); else req_.pads.feel = std::move(feel);
}
int Session::LivePad(const input::PadChoice& which, bool buzz, input::PadLive& out) {
    std::shared_ptr<input::Pads> p;
    { std::lock_guard<std::mutex> g(m_); p = pads_; }
    return p ? p->Live(which, buzz, out) : -1;
}
bool Session::ListPads(std::vector<input::PadInfo>& out) {
    std::shared_ptr<input::Pads> p;
    { std::lock_guard<std::mutex> g(m_); p = pads_; }
    if (!p) return false;
    out = p->List();
    return true;
}

std::string Session::DialogJson() {
    std::lock_guard<std::mutex> g(m_);
    if (dialogs_.empty()) return {};
    const horizon::Dialog& d = *dialogs_.front().second;
    JsonWriter w;
    w.Num("id", dialogs_.front().first);
    const bool keyboard = d.kind == horizon::Dialog::Keyboard;
    w.Str("kind", keyboard ? "keyboard" : "error");
    if (!d.header.empty()) w.Str(keyboard ? "title" : "code", d.header);
    if (!d.sub.empty()) w.Str("detail", d.sub);
    if (!d.text.empty()) w.Str("text", d.text);
    if (keyboard) {
        if (!d.guide.empty()) w.Str("guide", d.guide);
        w.Num("min", d.min);
        w.Num("max", d.max);
        w.Bool("password", d.password);
        w.Bool("multiLine", d.multi_line);
    }
    return w.Done();
}
void Session::DropClosedDialogs() { // those the game took away itself
    if (!dialog_) return;
    std::lock_guard<std::mutex> g(m_);
    std::erase_if(dialogs_, [](const auto& d) { return d.second->closed->load(); });
    dialog_ = dialogs_.empty() ? 0 : dialogs_.front().first;
}
int Session::AnswerDialog(u32 id, bool ok, const std::string& text) {
    std::shared_ptr<horizon::Dialog> d;
    {
        std::lock_guard<std::mutex> g(m_);
        if (dialogs_.empty() || dialogs_.front().first != id) return -1;
        d = dialogs_.front().second;
        if (ok && d->kind == horizon::Dialog::Keyboard) {
            size_t units = 0; // of UTF-16, as the console counts
            for (const char c : text) units += (c & 0xC0) != 0x80 ? ((c & 0xF8) == 0xF0 ? 2 : 1) : 0;
            if (units < d->min || (d->max && units > d->max)) return -2;
        }
        dialogs_.pop_front();
        dialog_ = dialogs_.empty() ? 0 : dialogs_.front().first;
    }
    d->answer({ok, text});
    return 0;
}

std::string Session::StatusJson() {
    DropClosedDialogs();
    std::lock_guard<std::mutex> g(m_);
    JsonWriter w;
    w.Str("state", state_);
    w.Num("frames", static_cast<double>(frames_.load()));
    if (program_id_) {
        char b[24];
        std::snprintf(b, sizeof b, "%016llX", static_cast<unsigned long long>(program_id_));
        w.Str("programId", b);
        w.Str("system", switch2_ ? "switch2" : "switch1");
    }
    w.Bool("suspended", suspended_ || background_); // (NEXUS Home is showing in both)
    w.Bool("background", background_);
    if (dialog_) w.Num("dialog", dialog_.load());
    if (!code_.empty()) w.Str("code", code_);
    if (!message_.empty()) w.Str("message", Short(message_, 900));
    if (!missing_.empty()) {
        w.Num("missing", static_cast<double>(missing_.size()));
        w.Str("missingLast", Short(missing_.back(), 200));
    }
    if (!notes_.empty()) w.Str("notes", Short(notes_, 500)); // files that could not be used
    if (!stage_.empty()) { w.Str("loadStage", stage_); w.Num("loadDone", stage_done_); w.Num("loadTotal", stage_total_); }
    if (shaders_) {
        const auto s = shaders_->stats();
        JsonWriter j;
        j.Num("fromCache", 0); // (whether the driver had a pipeline ready is not known)
        j.Num("fromPrebuild", static_cast<double>(prebuilt_.load()));
        j.Num("compiled", static_cast<double>(pipelines_.load() - std::min<u64>(pipelines_, prebuilt_)));
        j.Num("programsReused", static_cast<double>(s.loaded));
        j.Num("programsTranslated", static_cast<double>(s.misses));
        if (saved_) { j.Num("saved", static_cast<double>(saved_->ready())); j.Num("savedBytes", static_cast<double>(saved_->bytes())); }
        w.Raw("shaders", j.Done());
    }
    w.Num("volume", volume_.load());
    w.Bool("shown", shown_);
    w.Bool("ready", ready_);
    w.Bool("embedded", embedded_);
    w.Bool("fullscreen", fullscreen_);
    w.Num("homePresses", static_cast<double>(home_.load()));
    w.Num("fullscreenPresses", static_cast<double>(full_presses_.load()));
    w.Num("recordPresses", static_cast<double>(record_.load()));
    w.Num("screenshots", static_cast<double>(shots_.load()));
    w.Num("screenshotFailures", static_cast<double>(shot_failures_.load()));
    if (!last_shot_.empty()) w.Str("lastScreenshot", Short(last_shot_, 900));
    if (pads_) {
        std::string mapped;
        for (const input::MappedPad& p : pads_->Mapped()) {
            JsonWriter j;
            j.Num("player", p.player + (req_.keyboard.player1 ? 1 : 0));
            j.Str("guid", p.guid);
            j.Num("port", p.port);
            j.Str("name", Short(p.name, 40));
            mapped += (mapped.empty() ? "" : ",") + j.Done();
        }
        JsonWriter j;
        j.Raw("mapped", "[" + mapped + "]");
        if (asks_) { j.Num("askedMin", asked_min_); j.Num("askedMax", asked_max_); j.Num("asks", asks_); }
        w.Raw("players", j.Done());
    }
    if (!frame_times_.empty()) {
        std::string t;
        for (float ms : frame_times_) t += (t.empty() ? "" : ",") + NumberText(ms, 1);
        w.Raw("frameTimes", "[" + t + "]");
        std::vector<float> sorted(frame_times_.begin(), frame_times_.end()); // the slowest of these frames
        const float worst = *std::max_element(sorted.begin(), sorted.end());
        if (worst > 0) w.Num("low1Fps", std::round(10000.0 / worst) / 10.0);
    }
    return w.Done();
}

// The shortcuts of the application (its settings) and the controllers' own buttons for them.
void Session::Shortcuts(const input::HostInput& in) {
    for (const input::KeyPress& k : in.pressed) {
        if (home_key_.Matches(k)) ++home_;
        if (record_key_.Matches(k)) ++record_;
        if (screenshot_key_.Matches(k)) ++shots_wanted_;
        if (fullscreen_key_.Matches(k)) {
            if (window_->embedded()) ++full_presses_; // the NEXUS window does it
            else { window_->SetFullscreen(!window_->fullscreen()); fullscreen_ = window_->fullscreen(); }
        }
    }
    const u64 home = pads_ ? pads_->HomePresses() : 0, capture = pads_ ? pads_->CapturePresses() : 0;
    if (req_.home_button) home_ += home - pad_home_;
    if (req_.capture_button) shots_wanted_ += capture - pad_capture_;
    pad_home_ = home;
    pad_capture_ = capture;
}

void Session::CountPlay(bool save) { // the time since the last call, unless the game was paused
    const auto now = clock::now();
    const auto since = std::exchange(play_clock_, now);
    if (!play_log_) return;
    if (!suspended_) play_new_ += std::min<clock::duration>(now - since, std::chrono::seconds(1)); // (more: the computer slept)
    if (!save && play_new_ < std::chrono::seconds(60)) return;
    play_log_->Played(play_app_, play_user_, static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(play_new_).count()), static_cast<i64>(std::time(nullptr)));
    play_new_ = {};
    if (const std::string e = play_log_->Save(); !e.empty()) std::fprintf(stderr, "nexus engine: %s\n", e.c_str());
}
void Session::Loop() {
    const auto now = clock::now();
    if (now - last_loop_ < std::chrono::milliseconds(3)) return;
    const auto locked = [this](const std::function<void()>& fn) { if (locked_) locked_(fn); else fn(); }; // (what services use too)
    locked([this] { CountPlay(false); });
    if (perf_now_ && now - perf_asked_ > std::chrono::milliseconds(200)) {
        perf_asked_ = now;
        perf_.Tick(perf_now_(), !suspended_);
    }
    if (paused_ && frames_ && !suspended_ && pauses_ < 24) { // a game that shows nothing for long though it is not done with anything: where it is
        clock::time_point last;
        { std::lock_guard<std::mutex> g(m_); last = last_frame_; }
        if (pause_frame_ != frames_) { pause_frame_ = frames_; pause_told_ = 0; }
        const double ms = std::chrono::duration<double, std::milli>(now - last).count();
        if ((!pause_told_ && ms > 1500) || (pause_told_ == 1 && ms > 4000)) { ++pause_told_; ++pauses_; locked([&] { paused_(ms); }); }
    }
    last_loop_ = now;
    if (!window_->Poll()) { stop_ = true; return; }

    // the window: after the first frame, when NEXUS has faded its loading screen out; hidden while NEXUS Home shows
    if (ready_ && !shown_ && (!req_.reveal_on_request || reveal_ || now - ready_at_ > std::chrono::milliseconds(req_.reveal_timeout_ms))) {
        if (req_.fullscreen && !window_->embedded()) window_->SetFullscreen(true);
        fullscreen_ = window_->fullscreen();
        shown_ = true;
    }
    DropClosedDialogs();
    const bool want = shown_ && !suspended_ && !background_ && !dialog_;
    if (want != visible_) {
        window_->Show(want);
        visible_ = want;
        if (!want && pads_) for (u32 p = 0; p < input::kPlayers; ++p) for (bool right : {false, true}) pads_->SetRumble(p, right, {});
    }
    else if (want && focus_) window_->Show(true);
    focus_ = false;

    // controllers, keyboard and mouse
    const input::HostInput in = window_->TakeInput();
    input::Frame f;
    if (pads_) pads_->Poll(f);
    Shortcuts(in);
    if (req_.keyboard.player1) { // keyboard and mouse stay player 1; the controllers follow
        for (size_t i = f.pads.size() - 1; i > 0; --i) f.pads[i] = f.pads[i - 1];
        f.pads[0] = {};
    }
    const input::PadState keys = keyboard_->Read(in, f.touches);
    input::Combine(f.pads[0], keys);
    window_->CaptureMouse(want && keyboard_->Captured());
    for (u32 i = 0; i < input::kPlayers; ++i) { // the press that closed NEXUS's screen is not one in the game
        input::PadState& p = f.pads[i];
        held_[i] = want ? held_[i] & p.buttons : p.buttons;
        p.buttons &= ~held_[i];
        if (!want) for (i32& v : p.sticks) v = 0; // NEXUS has the input
    }
    if (!want) f.touches.clear();
    locked([&] { players_ = std::move(f); });
    std::vector<std::tuple<u32, bool, input::Rumble>> feel;
    { std::lock_guard<std::mutex> g(rumble_lock_); feel.swap(rumble_); }
    if (pads_) for (const auto& [player, right, r] : feel) pads_->SetRumble(player, right, r);
}

void Session::SaveShot(const std::vector<u8>& rgba, u32 width, u32 height) {
    const std::filesystem::path dir = P(req_.screenshot_dir);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    char when[32];
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    std::strftime(when, sizeof when, "%Y-%m-%d %H-%M-%S", &tm);
    std::filesystem::path to;
    for (int n = 1; n < 1000; ++n) { // never over another file
        to = dir / P(req_.screenshot_name + " " + when + (n > 1 ? " (" + std::to_string(n) + ")" : "") + ".png");
        if (!std::filesystem::exists(to, ec)) break;
    }
    const std::vector<u8> png = EncodePng(rgba, width, height);
    std::ofstream f(to, std::ios::binary);
    f.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
    f.close();
    if (!f) { ++shot_failures_; return; }
    { std::lock_guard<std::mutex> g(m_); last_shot_ = S(to); }
    ++shots_;
}

std::string Session::ReportPath(const char* ending) const {
    std::error_code ec;
    const std::filesystem::path dir = P(req_.data_dir) / "independent" / "reports";
    std::filesystem::create_directories(dir, ec);
    char title[32];
    std::snprintf(title, sizeof title, "%016llX", static_cast<unsigned long long>(program_id_));
    return S(dir / P((program_id_ ? title : S(P(req_.game).stem())) + ending)); // (homebrew has no id)
}

// The report and trail of the session before stay as "….before.txt" and "….before.trail.txt": a second try must not
// take away what the first one showed.
void Session::KeepReport() {
    if (kept_report_ || !program_id_) return;
    kept_report_ = true;
    std::error_code ec;
    for (const char* ending : {".txt", ".trail.txt", ".scene.txt"}) std::filesystem::rename(P(ReportPath(ending)), P(ReportPath((std::string(".before") + ending).c_str())), ec);
}

// Kept for the status and written to independent/reports/<title id>.txt in NEXUS's data: one line each, the last
// session's only. Names of commands and formats, nothing of the game's own data.
void Session::Missing(std::string_view what) {
    std::vector<std::string> all;
    {
        std::lock_guard<std::mutex> g(m_);
        missing_.emplace_back(what);
        all = missing_;
    }
    KeepReport();
    std::ofstream f(P(ReportPath(".txt")), std::ios::trunc);
    for (std::string& s : all) {
        std::replace(s.begin(), s.end(), '\n', ' ');
        f << s << '\n';
    }
}

void Session::Run() {
    namespace fsys = std::filesystem;
    if (!req_.applet.empty()) return Fail("unsupported", "NEXUS's own engine does not run system applets (" + req_.applet + ")");
    const fsys::path data = P(req_.data_dir), own = data / "independent";
    std::error_code ec;
    fsys::create_directories(own / "sdmc", ec);
    fsys::create_directories(own / "save", ec);
    if (ec) return Fail("data", "cannot create " + S(own / "save") + ": " + ec.message());

    // window (hidden until there is a picture), Vulkan device with presentation, renderer, presenter
    std::string why;
    window_ = host::Window::Create({req_.title.empty() ? "NEXUS" : req_.title, 1280, 720, req_.embed ? req_.owner_window : 0, true}, why);
    if (!window_) return Fail("window", "the game's picture could not be put into the NEXUS window: " + why);
    embedded_ = window_->embedded();
    native_ = window_->Native();
    gpu::vk::DeviceOptions dopt;
    if (const char* e = std::getenv("NEXUS_VK_DEVICE")) dopt.prefer = e;
    dopt.instance_extensions = host::Window::VulkanExtensions();
    dopt.swapchain = true;
    // the user's settings for this game, which NEXUS has just written
    std::string settings;
    if (!req_.config_file.empty() && !ReadFile(P(req_.config_file), settings)) settings.clear();
    horizon::HostConfig unused;
    const horizon::ConsoleSettings shown = horizon::ReadConsoleSettings(settings, unused);
    dopt.least_anisotropy = shown.anisotropy;
    dopt.index = shown.device;
    auto device = gpu::vk::Device::Create(dopt, why);
    if (!device) return Fail("vulkan", "no Vulkan device for NEXUS: " + why);
    auto renderer = std::make_unique<gpu::vk::VulkanRenderer>(*device);
    renderer->pipeline_cache().background = shown.background_shaders;
    auto presenter = gpu::vk::Presenter::Create(*device, *window_, why);
    if (!presenter) return Fail("vulkan", "cannot present to the game window: " + why);
    // (more pictures than the computer's display may show: the newest at each of its refreshes, so that the game does not wait for it)
    presenter->Set({shown.vsync == 2 && unused.refresh_rate > 60 ? 1u : shown.vsync, shown.aspect, shown.filter, shown.antialiasing != 0});
    {
        std::string w;
        auto core = std::make_shared<audio::AudioCore>(shown.silent ? std::make_unique<audio::CaptureSink>(false) : audio::OpenDefaultSink(w));
        core->set_mono(shown.mono);
        std::lock_guard<std::mutex> g(m_);
        muted_ = shown.muted;
        core->set_gain(muted_ ? 0 : static_cast<float>(volume_) / 100.0f);
        audio_ = std::move(core);
    }

    // the shaders and pipelines of earlier runs, read once the game is known
    auto disk = std::make_shared<gpu::vk::DiskCache>(*device);
    { std::lock_guard<std::mutex> g(m_); shaders_ = disk->shaders(); }

    // controllers, keyboard and mouse, and the shortcuts
    {
        input::PadOptions po;
        { std::lock_guard<std::mutex> g(m_); po = req_.pads; }
        std::string w;
        std::shared_ptr<input::Pads> pads = input::Pads::Open(std::move(po), w);
        std::lock_guard<std::mutex> g(m_);
        if (!pads) notes_ += "controllers are not available: " + w; // (the keyboard still plays)
        pads_ = std::move(pads);
    }
    home_key_ = input::Shortcut::Parse(req_.home_key);
    fullscreen_key_ = input::Shortcut::Parse(req_.fullscreen_key);
    screenshot_key_ = input::Shortcut::Parse(req_.screenshot_key);
    record_key_ = input::Shortcut::Parse(req_.record_key);
    keyboard_ = std::make_unique<input::Keyboard>(req_.keyboard);
    if (std::string ini; !req_.config_file.empty() && ReadFile(P(req_.config_file), ini)) keyboard_->LoadConfig(ini);
    keyboard_->Reserve({home_key_, fullscreen_key_, screenshot_key_, record_key_});

    runtime::LaunchOptions opt;
    // the recompiler, unless NEXUS_CPU=interpreter
    const char* cpu = std::getenv("NEXUS_CPU");
    opt.use_jit = !(cpu && std::string(cpu) == "interpreter");
    // the GPU on a thread of its own, unless NEXUS_GPU_THREAD=0
    const char* gpu_thread = std::getenv("NEXUS_GPU_THREAD");
    opt.gpu_thread = !(gpu_thread && *gpu_thread == '0');
    // a host thread per emulated core where the host has at least as many processors: with fewer, handing work
    // from thread to thread costs more than running at the same time gains. NEXUS_CORE_THREADS=0 or 1 decides.
    const char* core_threads = std::getenv("NEXUS_CORE_THREADS");
    opt.core_threads = core_threads && *core_threads ? *core_threads != '0' : std::thread::hardware_concurrency() >= 4;
    opt.sd_root = S(own / "sdmc");
    opt.save_root = S(own / "save");
    opt.renderer = renderer.get();
    opt.shader_cache = disk->shaders();
    opt.shader_cache->background = shown.background_shaders;
    opt.audio = audio_;
    opt.keep_going = req_.keep_going;
    std::string present_error;
    opt.present = [&](const horizon::PresentedFrame& f) {
        if (std::string e = presenter->Present(horizon::ForDisplay(f, renderer.get()), opt.gpu_thread ? &renderer->lock : nullptr); !e.empty()) {
            std::lock_guard<std::mutex> l(m_);
            if (present_error.empty()) present_error = e;
            return;
        }
        const auto now = clock::now();
        if (!frames_) { ready_at_ = now; ready_ = true; }
        else {
            std::lock_guard<std::mutex> l(m_);
            frame_times_.push_back(std::chrono::duration<float, std::milli>(now - last_frame_).count());
            {
                const u64 drawn = renderer->draws() + renderer->dispatches(), before = perf_draws_; // (perf_draws_ is brought up to date below)
                perf_.Frame(std::chrono::duration<double, std::milli>(now - last_frame_).count(), drawn > before ? drawn - before : 0);
            }
            ++perf_.held[std::clamp(f.swap_interval, 1u, 4u) - 1];
            if (frame_times_.size() > kFrameTimes) frame_times_.pop_front();
        }
        { std::lock_guard<std::mutex> l(m_); last_frame_ = now; }
        ++frames_;
        // one frame in detail now and then (gpu/vk/scene_log.h), for pictures that are wrong with nothing refused; when asked for: each stops
        // the game for half a second and more
        if (scene_from_ && frames_ >= scene_from_ + 2) {
            scene_from_ = 0;
            std::ofstream f2(P(ReportPath(".scene.txt")), (scenes_++ ? std::ios::app : std::ios::trunc) | std::ios::binary);
            f2 << "== frame " << frames_.load() << ", " << std::chrono::duration_cast<std::chrono::seconds>(now - ready_at_).count() << " s" << std::exchange(dark_.why, {}) << "\n";
            for (const std::string& s : renderer->scene().Finish()) f2 << s << "\n";
            if (std::exchange(sheets_.now, false)) {
                std::vector<u8> px;
                u32 w = 0, h = 0;
                if (renderer->scene().Sheet(px, w, h)) {
                    const std::string to = ReportPath((".sheet" + std::to_string(sheets_.made) + ".png").c_str());
                    sheets_.written.push_back(std::async(std::launch::async, [to, w, h, px = std::move(px)] {
                        const std::vector<u8> png = EncodePng(px, w, h);
                        std::ofstream(P(to), std::ios::trunc | std::ios::binary).write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
                    }));
                    trail_.Add("a frame's passes as small pictures: sheet " + std::to_string(sheets_.made));
                }
            }
        } else if (static constexpr int kAt[] = {15, 30, 45, 60, 75, 90, 105, 120, 140, 160, 200, 260}; req_.describe && !scene_from_ && scenes_ < 12 && now - ready_at_ > std::chrono::seconds(kAt[scenes_])) {
            scene_from_ = frames_;
            renderer->scene().Start();
        }
        if (presenter->looked_at() != dark_.looked) {
            dark_.looked = presenter->looked_at();
            const bool black = presenter->brightest() >= 0 && presenter->brightest() <= 6;
            dark_.dark = black ? dark_.dark + 1 : 0;
            dark_.bright = black ? dark_.bright : std::min(dark_.bright + 1, 1000u);
            const u64 drawn = renderer->draws(), a_frame = frames_ > dark_.frames ? (drawn - dark_.draws) / (frames_ - dark_.frames) : 0;
            dark_.draws = drawn;
            dark_.frames = frames_;
            // What the passes of one frame left, as small pictures beside the report (on this computer only): once of a large scene, and of a
            // picture that is bright without green, which no game's is for long. Each costs the game a moment.
            ++sheets_.looks;
            sheets_.heavy += a_frame >= 900;
            sheets_.strange = a_frame >= 150 && presenter->strange() >= 12 ? sheets_.strange + 1 : 0;
            const bool strange = sheets_.strange == 3;
            if (!scene_from_ && !req_.describe && sheets_.made < 3 && (strange || (sheets_.heavy == 24 && !sheets_.made)) && now - sheets_.last > std::chrono::seconds(20)) {
                sheets_.last = now;
                ++sheets_.made;
                sheets_.now = true;
                dark_.why = std::string(strange ? ", a picture that is bright without green" : ", a large scene") + ", sheet " + std::to_string(sheets_.made);
                scene_from_ = frames_;
                renderer->scene().StartSheet();
            }
            if (black && !dark_.is && dark_.dark == 2 && dark_.bright >= 4) { // (after 32 pictures that were not; twice in a row)
                dark_.is = true;
                dark_.seen = false;
                dark_.since = now;
                trail_.Add("picture: black, " + std::to_string(a_frame) + " draws each");
            }
            // (Only when asked for: a game turns black on the way into a battle, and to describe that picture stopped Final Fantasy
            // Resonance for seconds just there, in test builds up to 30.)
            if (req_.describe && black && dark_.is && !dark_.seen && a_frame >= 150 && dark_.told < 4 && !scene_from_) {
                dark_.seen = true;
                ++dark_.told;
                dark_.why = ", after the picture turned black";
                scene_from_ = frames_;
                renderer->scene().Start();
            } else if (!black && dark_.is) {
                dark_.is = false;
                dark_.bright = 1;
                trail_.Add("picture: not black any more, after " + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(now - dark_.since).count()) + " ms");
            }
        }
        pipelines_ = renderer->pipelines();
        perf_draws_ = renderer->draws() + renderer->dispatches();
        if (shots_done_ != shots_wanted_) { // one picture for all that was asked for since the last frame
            shots_done_ = shots_wanted_;
            std::vector<u8> rgba;
            u32 w = 0, h = 0;
            std::string e;
            if (req_.screenshot_dir.empty() || !gpu::vk::ConvertFrame(horizon::WithPixels(f), rgba, w, h, e)) ++shot_failures_; else SaveShot(rgba, w, h);
        }
    };
    // new shaders are written now and then, so that a crash does not lose them
    struct Saver {
        gpu::vk::DiskCache& disk;
        std::mutex m;
        std::condition_variable wake;
        bool end = false;
        explicit Saver(gpu::vk::DiskCache& d) : disk(d) {}
        std::thread t{[this] {
            std::unique_lock<std::mutex> l(m);
            while (!wake.wait_for(l, std::chrono::seconds(30), [this] { return end; })) { l.unlock(); disk.Save(); l.lock(); }
        }};
        ~Saver() {
            { std::lock_guard<std::mutex> l(m); end = true; }
            wake.notify_all();
            t.join();
            if (const std::string e = disk.Save(); !e.empty()) std::fprintf(stderr, "nexus engine: %s\n", e.c_str());
        }
    };
    std::unique_ptr<Saver> saver;
    // The shaders the user's NEXUS Engine has collected of this game are looked through, once for each version of the compiler:
    // the report then says what of the whole game this engine cannot translate yet, not only of the scenes that were reached.
    struct Survey {
        std::atomic<bool> end{false};
        std::thread t;
        ~Survey() { end = true; if (t.joinable()) t.join(); }
    } survey;
    fsys::path making; // there while the driver makes the pipelines of earlier runs
    std::shared_ptr<horizon::PlayLog> play_log;
    // the game, and after it any program of its own it asks for, or itself again (am ExecuteProgram)
    bool fresh = false;
    std::string homebrew; // an NRO on the SD card that another one started
    for (i32 program = 0; !stop_;) {
        i32 next = -1;
        if (fresh) { // nothing of the last program's memory is known to the new one's renderer
            renderer = std::make_unique<gpu::vk::VulkanRenderer>(*device);
            opt.renderer = renderer.get();
            fresh = false;
        }
        Stage("preparing");
        runtime::Runtime rt(opt);
        trail_.Clear();
        rt.kernel().on_trace = [this](std::string_view s) { trail_.Add(s); };
        rt.kernel().on_debug_output = [this](const kernel::Process&, std::string_view s) { trail_.Add("program: " + std::string(s)); };
        struct AtEnd { std::function<void()> fn; ~AtEnd() { fn(); } } write_trail{[this, &rt] { // however it ends
            if (const auto& reads = rt.config().recent_reads; !reads.empty() && Finished()) { // (only when it stopped by itself)
                fs::RomFs names;
                if (const auto image = rt.config().romfs ? rt.config().romfs(program_id_) : nullptr; image && names.Open(image).empty())
                    for (const auto& [at, size] : reads) {
                        u64 within = 0;
                        const std::string path = names.FileAt(at, &within);
                        trail_.Add("read: " + std::to_string(size) + " bytes of " + (path.empty() ? "the list of files" : path + " at " + std::to_string(within)));
                    }
            }
            rt.kernel().on_trace = nullptr;
            std::string why;
            { std::lock_guard<std::mutex> l(m_); why = missing_.empty() ? "" : "\n" + missing_.back(); }
            KeepReport();
            std::ofstream(P(ReportPath(".trail.txt")), std::ios::trunc | std::ios::binary) << trail_.Text("NEXUS " NEXUS_ENGINE_VERSION ", " + S(P(req_.game).filename()) + why, [&] { auto t = rt.kernel().DescribeThreads(); for (std::string& w : rt.kernel().DescribeWork()) t.push_back(std::move(w)); return t; }());
        }};
        horizon::HostConfig& cfg = rt.config();
        // the console as NEXUS's settings have it, and who plays
        horizon::ReadConsoleSettings(settings, cfg);
        if (u64 id[2] = {}; ParseUserId(req_.user_id, id)) std::memcpy(cfg.user_id, id, sizeof id);
        if (!req_.user_name.empty()) { // at most 31 bytes, whole characters
            size_t n = std::min<size_t>(req_.user_name.size(), 31);
            while (n < req_.user_name.size() && n && (req_.user_name[n] & 0xC0) == 0x80) --n;
            cfg.user_nickname = req_.user_name.substr(0, n);
        }
        if (std::string jpeg; !req_.user_image.empty() && ReadFile(P(req_.user_image), jpeg) && jpeg.size() <= 0x20000 && jpeg.rfind("\xFF\xD8\xFF", 0) == 0)
            cfg.user_image.assign(jpeg.begin(), jpeg.end());
        cfg.album_root = req_.screenshot_dir.empty() ? S(own / "album") : req_.screenshot_dir;
        cfg.present_as = req_.controller_type == "pro" ? input::Present::Pro : req_.controller_type == "dual_joycon" ? input::Present::JoyPair
                       : req_.controller_type == "handheld" ? input::Present::Handheld : input::Present::Automatic;
        // (with a thread per core this runs on any of them; the window belongs to this one, whose pacer calls Loop)
        cfg.controllers = [this, own = std::this_thread::get_id()](input::Frame& f) { if (std::this_thread::get_id() == own) Loop(); f = players_; };
        cfg.rumble = [this](u32 player, bool right, const input::Rumble& r) {
            if (req_.keyboard.player1) { if (!player) return; --player; }
            std::lock_guard<std::mutex> g(rumble_lock_); // (the controllers are read by another thread, which can take a while)
            for (auto& [p, side, was] : rumble_) if (p == player && side == right) { was = r; return; }
            rumble_.emplace_back(player, right, r);
        };
        cfg.players = [this] { u32 n = 0; for (const input::PadState& p : players_.pads) n += p.connected; return n; };
        if (req_.dialogs) cfg.dialog = [this](horizon::Dialog d) {
            std::lock_guard<std::mutex> g(m_);
            if (!++dialog_ids_) ++dialog_ids_;
            dialogs_.emplace_back(dialog_ids_, std::make_shared<horizon::Dialog>(std::move(d)));
            dialog_ = dialogs_.front().first;
        };
        cfg.controllers_asked = [this](u32 min, u32 max) { asked_min_ = min; asked_max_ = max; ++asks_; };

        // the user's Miis, which NEXUS writes before each game (app/mii.go); read only
        std::string miis;
        if (ReadFile(data / "nand" / "system" / "save" / "8000000000000030" / "MiiDatabase.dat", miis)) rt.config().mii_database.assign(miis.begin(), miis.end());

        // the game: packaged content with the user's keys, an ExeFS folder or an NRO
        const fsys::path game = P(homebrew.empty() ? req_.game : homebrew);
        std::string ext = S(game.extension());
        for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        std::string load_error;
        const auto loading = std::make_shared<std::atomic<bool>>(true);
        if (ext == ".nsp" || ext == ".xci" || ext == ".nca" || ext == ".nsz" || ext == ".xcz" || ext == ".nup") {
            fs::KeySet keys;
            std::string text;
            if (!ReadFile(data / "keys" / "prod.keys", text)) { if (ext != ".nup") return Fail("no-keys", "NEXUS needs your prod.keys (NEXUS's Engine/keys folder)"); }
            else if (std::string e = keys.LoadText(text); !e.empty()) return Fail("keys", "prod.keys: " + e);
            if (ReadFile(data / "keys" / "title.keys", text))
                if (std::string e = keys.LoadTitleKeysText(text); !e.empty()) return Fail("keys", "title.keys: " + e);
            rt.UseFirmware(S(data / "nand" / "system" / "Contents" / "registered"), keys); // the user's, read only
            fs::Unpack unpack; // of compressed packages, in the engine's own folder
            unpack.folder = S(own / "unpacked");
            unpack.progress = [this, loading](u64 done, u64 total) { if (*loading) Stage("unpacking", static_cast<u32>(done >> 20), static_cast<u32>(total >> 20)); return !stop_; };
            unpack.failed = [this, loading](const std::string& e) { if (!stop_ && !*loading) Missing("(the compressed game cannot be read) " + e); };
            std::vector<fs::StoragePtr> extra;
            const auto open = [reads = S(own / "reads")](const std::string& f) { // (what the runs before needed of it is read again now)
                auto s = fs::FileStorage::Open(f);
                if (s) s->Remember(reads);
                return s;
            };
            for (const std::string& f : req_.contents) extra.push_back(open(f));
            load_error = rt.LoadContent(open(S(game)), keys, S(game.filename()), extra, static_cast<u32>(program), unpack);
            if (stop_) return SetState("stopped");
            std::lock_guard<std::mutex> g(m_);
            for (const std::string& n : rt.notes()) notes_ += (notes_.empty() ? "" : "\n") + n;
        } else if (program) {
            load_error = "it is not in this file";
        } else if (ext == ".nro") {
            std::string bytes;
            if (!ReadFile(game, bytes)) return Fail("game", "cannot read " + S(game));
            load_error = rt.LoadNro(std::span<const u8>(reinterpret_cast<const u8*>(bytes.data()), bytes.size()), S(game.filename()));
        } else if (ext == ".nso") {
            load_error = rt.LoadNsoFile(S(game), S(game.filename()));
        } else if (fsys::is_directory(game)) {
            std::map<std::string, std::vector<u8>> files;
            for (const auto& e : fsys::directory_iterator(game)) {
                if (!e.is_regular_file()) continue;
                std::string b;
                if (!ReadFile(e.path(), b)) return Fail("game", "cannot read " + S(e.path()));
                files[S(e.path().filename())].assign(b.begin(), b.end());
            }
            load_error = rt.LoadExeFs(files, S(game.filename()));
        } else {
            return Fail("format", "NEXUS opens NSP, NSZ, XCI, XCZ, NUP, NCA, NRO and NSO files and ExeFS folders (" + S(game.filename()) + ")");
        }
        if (!load_error.empty()) return Fail("load", program ? "the game went on to its program " + std::to_string(program) + ": " + load_error : load_error);
        if (stop_) return SetState("stopped");
        if (auto p = rt.process()) { std::lock_guard<std::mutex> g(m_); program_id_ = p->program_id; switch2_ = p->switch2; }
        // A Switch 2 game starts as one (its processor, clock and memory), and stops where the first thing is missing. What
        // that was is in the report; the player is told that such games do not run here yet.
        const auto fail2 = [this](const std::string& at) {
            return Fail("unsupported-file", "This is a Nintendo Switch 2 game, and NEXUS's own engine cannot run those yet. It stopped at: " + Short(at, 200) +
                                                "\nThe NEXUS Engine is made for it: switch NEXUS's own engine off in Settings, NEXUS Engine, and restart NEXUS.");
        };
        if (switch2_) { std::lock_guard<std::mutex> g(m_); notes_ += std::string(notes_.empty() ? "" : "\n") + "Switch 2 game: support for these is being built and is not complete"; }
        if (program_id_) { // the progress the player has, before the game looks for it
            const u64 nobody[2] = {}, app = horizon::ApplicationOf(program_id_);
            for (const std::string& said : {horizon::ImportSave(cfg, app, cfg.user_id, 1, req_.import_account), horizon::ImportSave(cfg, app, nobody, 3, req_.import_device)}) {
                if (said.empty()) continue;
                trail_.Add("saves: " + said);
                std::lock_guard<std::mutex> g(m_);
                notes_ += (notes_.empty() ? "" : "\n") + said;
            }
        }
        const auto started = clock::now();
        // (homebrew has no id, and no record)
        cfg.play_log = play_log ? play_log : (play_log = std::make_shared<horizon::PlayLog>());
        if (!play_log_ && program_id_) {
            play_log->Open(S(own / "play_log.txt"));
            play_app_ = horizon::ApplicationOf(program_id_);
            std::memcpy(play_user_, cfg.user_id, sizeof play_user_);
            play_log->Launched(play_app_, play_user_, static_cast<i64>(std::time(nullptr)));
            play_clock_ = clock::now();
            play_log_ = play_log;
            CountPlay(true); // (the start is in the log even when the game crashes)
        }
        if (!saver) { // (one application's programs share a cache)
            char title[24];
            std::snprintf(title, sizeof title, "%016llx", static_cast<unsigned long long>(program_id_ ? program_id_ : std::hash<std::string>{}(req_.game))); // (homebrew has no id)
            const std::string found = disk->Load(S(own / "shaders"), title, [this](u32 done, u32 total) { if (total) Stage("shaders-update", done, total); });
            { std::lock_guard<std::mutex> g(m_); saved_ = disk; }
            trail_.Add("shaders: " + found);
            making = own / "shaders" / (std::string(title) + ".making");
            std::fprintf(stderr, "nexus engine: %s\n", found.c_str());
            // The shaders in which the graphics card was lost: left out from then on (and named in the report), in later builds
            // as well; kSuspects is raised when a cause is found, and they are tried again. A line each: key, compiler version, what was known.
            constexpr const char* kSuspects = "suspects 2"; // (2: compute programs with more than 32 textures had them in the place of their memory table)
            const fsys::path list = own / "shaders" / (std::string(title) + ".suspects");
            std::string kind, line, keep = std::string(kSuspects) + "\n";
            if (std::ifstream f(list); std::getline(f, kind))
                while (std::getline(f, line)) {
                    char* end = nullptr;
                    const u64 key = std::strtoull(line.c_str(), &end, 16);
                    const u32 version = kind == kSuspects ? static_cast<u32>(std::strtoul(end, &end, 16)) : 0;
                    if (!key || !version) continue;
                    const std::string why = *end == ' ' ? end + 1 : end;
                    disk->shaders()->Suspect(key, version, why);
                    char b[40];
                    std::snprintf(b, sizeof b, "%016llx %08x ", static_cast<unsigned long long>(key), version);
                    keep += b + why + "\n";
                }
            device->on_suspect = [list, keep, version = disk->shaders()->version()](u64 key, const std::string& what) {
                char b[40];
                std::snprintf(b, sizeof b, "%016llx %08x ", static_cast<unsigned long long>(key), version);
                std::string text = what;
                std::replace(text.begin(), text.end(), '\n', ' ');
                std::ofstream(list, std::ios::trunc) << keep << b << text << "\n";
            };
        }
        // the pipelines earlier runs used, made now instead of at their first draws
        renderer->pipeline_cache().list = disk->pipelines();
        // A start that ended while the driver made them (it can bring the program down) is not repeated: the next one makes each
        // when it is needed, and tells.
        std::error_code guard;
        const bool stopped_there = !making.empty() && fsys::exists(making, guard);
        if (stopped_there) {
            fsys::remove(making, guard);
            trail_.Add("shaders: the last start ended while it prepared them; this one makes each when it is needed");
            std::lock_guard<std::mutex> g(m_);
            notes_ += std::string(notes_.empty() ? "" : "\n") + "shaders: the last start ended while it prepared them, so this one makes each when it is needed";
        } else if (!making.empty()) std::ofstream(making) << "preparing\n";
        struct Made { const fsys::path& p; ~Made() { std::error_code e; if (!p.empty()) fsys::remove(p, e); } } made_guard{making};
        if (const size_t n = stopped_there ? 0 : renderer->pipeline_cache().Prebuild(disk->pipelines()->All(), *disk->shaders(), [this](u32 done, u32 total) { if (total) Stage("shaders", done, total); return !stop_; }))
            trail_.Add("shaders: " + std::to_string(n) + " pipelines made before the start");
        if (!making.empty()) fsys::remove(making, guard); // (they are made)
        prebuilt_ = pipelines_ = renderer->pipelines();
        if (stop_) return SetState("stopped");
        // The game's code that earlier runs came to is translated a little before this one comes to it (jit/ahead.h).
        std::unique_ptr<CodeKept> code_kept;
        if (opt.use_jit && opt.core_threads) {
            char name[48];
            std::snprintf(name, sizeof name, "%016llx.%d.code", static_cast<unsigned long long>(program_id_ ? program_id_ : std::hash<std::string>{}(req_.game)), program);
            code_kept = std::make_unique<CodeKept>(rt.kernel(), rt.process(), own / "code" / name);
            trail_.Add("code: " + std::to_string(code_kept->before()) + " blocks of earlier runs are known");
        }
        *loading = false;
        Stage("");
        if (!saver) saver = std::make_unique<Saver>(*disk);
        rt.kernel().on_notice = [this](std::string_view s) { Missing(s); };
        SetState("running");
        if (!req_.shader_cache.empty() && !survey.t.joinable() && fsys::exists(P(req_.shader_cache), guard)) {
            const std::string build = "compiler " + std::to_string(disk->shaders()->version()) + ", " + std::to_string(fsys::file_size(P(req_.shader_cache), guard) >> 10) + " KiB";
            const fsys::path file = own / "reports" / (making.stem().string() + ".shaders.txt");
            std::string before;
            { std::ifstream f(file); std::getline(f, before); }
            if (before != build) survey.t = std::thread([&survey, file, build, path = req_.shader_cache, config = disk->shaders()->config()] {
                gpu::OnlyWhenIdle();
                for (int k = 0; k < 200 && !survey.end; ++k) std::this_thread::sleep_for(std::chrono::milliseconds(100)); // the game's start comes first
                const gpu::ShaderSurvey s = gpu::SurveyShaders(path, config, survey.end);
                if (!s.error.empty() || s.programs) {
                    std::error_code e;
                    fsys::create_directories(file.parent_path(), e);
                    std::ofstream(file, std::ios::trunc) << (s.finished || !s.error.empty() ? build : "not finished") << "\nThe programs the NEXUS Engine has collected of this game, as this engine takes them:\n" << s.Text();
                }
            });
        }
        if (!perf_now_) { // (one application's programs share a log)
            char head[400], log_name[64]; // one for each game: the next game's would take its place
            std::snprintf(log_name, sizeof log_name, "independent_performance_%016llx.txt", static_cast<unsigned long long>(program_id_));
            std::snprintf(head, sizeof head, "NEXUS %s, %s, game %016llx, %s, %u processors, a thread for each core: %s", NEXUS_ENGINE_VERSION, device->caps().device_name.c_str(),
                          static_cast<unsigned long long>(program_id_), opt.use_jit ? "recompiler" : "interpreter", std::thread::hardware_concurrency(), opt.core_threads ? "yes" : "no");
            if (const std::string e = perf_.Open(S(data / "log" / log_name), head); !e.empty()) std::fprintf(stderr, "nexus engine: %s\n", e.c_str());
        }
        perf_.NewCounters();
        perf_now_ = [this, &rt, &device, &renderer, shaders = disk->shaders(), base = disk->shaders()->stats()] {
            PerfLog::Counters c;
            c.gpu_wait_ns = device->wait_ns();
            c.gpu_waits = device->waits();
            const auto& w = renderer->waits();
            if (static thread_local clock::time_point told{}; clock::now() - told > std::chrono::seconds(1)) { told = clock::now(); perf_.waits = rt.kernel().LockUse() + "\n" + "waited for the graphics card: at synchronisation points " + std::to_string(w.sync.load()) + ", to read what it wrote " + std::to_string(w.read.load()) + ", to write what it used " +
                          std::to_string(w.write.load()) + ", for reports " + std::to_string(w.report.load()) + ", all " + std::to_string(device->waits()) + "; pipelines made without optimisation first " + std::to_string(renderer->pipeline_cache().quick()) + " (" + std::to_string(renderer->pipeline_cache().quick_ns() / 1000000) + " ms); batches " + std::to_string(device->batches()) + ", signals that shared one " + std::to_string(renderer->signals_held()) + ", sent because the card was idle " + std::to_string(renderer->kept_busy()) + "; pictures put in order there: " + std::to_string(renderer->tiler().moved) + "; reads in place that would have waited: " + std::to_string(renderer->spared.load()) + "; draws whose counts only the card knows " + std::to_string(renderer->counts_on_card.load()) + ", read here " + std::to_string(renderer->counts_read.load()) + renderer->WaitedMostFor() + "\nwritten back to the game's memory through the processor:" + renderer->BackMostFor() + "\nbrought into the graphics card's memory for programs:" + renderer->FilledMost() +
                "\nthe graphics card's time, by the program at work:" + device->BusyMostFor() +
                "\nimages in the card's memory: used " + std::to_string(renderer->surface_cache().mirrored) + ", filled " + std::to_string(renderer->surface_cache().mirror_uploads) + ", sent to the processor ahead " + std::to_string(renderer->surface_cache().sent_ahead) + ", not held " + std::to_string(renderer->surface_cache().unheld) + "; guest memory for programs: " +
                std::to_string(renderer->guest_view().late()) + " parts asked for late" + (renderer->guest_view().all_for() ? ", all of it asked for because of a program that writes anywhere" : "") + ", " +
                std::to_string(renderer->guest_view().given_back()) + " parts given back for others, at most " + std::to_string(renderer->guest_view().budget() >> 20) + " MiB";
                if (const std::string slow = jit::OneByOne(24); !slow.empty()) perf_.waits += "\ninstructions run one by one: " + slow;
                if (const auto* pool = renderer->texture_pool()) perf_.waits += "\ntextures by handles from memory: " + std::to_string(pool->size()) + " there, " + std::to_string(pool->asked) + " asked for by programs, looked through " + std::to_string(pool->renewed) + " times, no room " + std::to_string(pool->full) + " times"; }
            c.gpu_busy_ns = device->busy_ns();
            c.batches = device->batches();
            c.draws = perf_draws_;
            const auto s = shaders->stats();
            c.programs = s.misses - base.misses;
            c.program_ns = s.compile_ns - base.compile_ns;
            const gpu::vk::Pipelines& p = renderer->pipeline_cache();
            c.pipelines = p.made_in_draws();
            pipelines_ = std::max<u64>(pipelines_, prebuilt_ + c.pipelines); // (during a picture that takes long too)
            c.pipeline_ns = p.made_ns();
            c.read_bytes = rt.kernel().read_stats().bytes;
            c.read_ns = rt.kernel().read_stats().ns;
            c.read_worst_ns = rt.kernel().read_stats().worst_ns;
            c.left_out = renderer->left_out() + shaders->left_out;
            c.pipeline_worst_ns = p.worst_ns();
            c.video_memory = device->VideoMemoryInUse();
            return c;
        };
        struct PerfEnd { Session& s; ~PerfEnd() { s.perf_now_ = nullptr; } } perf_end{*this};

        // real time: emulated time may run ahead of the wall clock by at most 2 ms; when it falls
        // more than 100 ms behind (the guest is slower than the console), the gap is not made up
        auto base_wall = clock::now();
        u64 base_ticks = rt.kernel().Ticks();
        paused_ = [this, &rt](double ms) {
            trail_.Add("pause: no new picture for " + std::to_string(static_cast<u64>(ms)) + " ms" + (rt.kernel().gpu_waits ? "; " + rt.kernel().gpu_waits() : ""));
            for (const std::string& t : rt.kernel().DescribeThreads()) trail_.Add("pause: " + t);
        };
        struct PausedEnd { Session& s; ~PausedEnd() { s.paused_ = nullptr; } } paused_end{*this};
        if (opt.core_threads) locked_ = [&rt](const std::function<void()>& fn) { rt.kernel().Locked(fn); };
        struct LockedEnd { Session& s; ~LockedEnd() { s.locked_ = nullptr; } } locked_end{*this};
        if (opt.core_threads) rt.kernel().pacer = [&](u64) { // emulated time is the wall clock; Run stops it when it ends
            Loop();
            std::lock_guard<std::mutex> l(m_);
            return !stop_ && !suspended_ && present_error.empty();
        };
        else rt.kernel().pacer = [&](u64 ticks) {
            Loop();
            while (suspended_ && !stop_) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                Loop();
                base_wall = clock::now();
                { std::lock_guard<std::mutex> l(m_); last_frame_ = base_wall; }
                base_ticks = ticks;
            }
            if (stop_) return false;
            const double guest_ms = static_cast<double>(ticks - base_ticks) / 19200.0;
            const double wall_ms = std::chrono::duration<double, std::milli>(clock::now() - base_wall).count();
            if (guest_ms > wall_ms + 2.0) std::this_thread::sleep_for(std::chrono::microseconds(static_cast<i64>((guest_ms - wall_ms) * 1000)));
            else if (wall_ms > guest_ms + 100.0) { base_wall = clock::now(); base_ticks = ticks; }
            return !stop_;
        };
        if (opt.gpu_thread && !opt.core_threads) rt.kernel().idler = [&](u64 until) -> u64 { // no guest thread can run: wait for the clock, or the GPU
            for (;;) {
                Loop();
                const u64 ticks = rt.kernel().Ticks();
                if (stop_ || suspended_) return ticks;
                const auto wall = std::chrono::duration<double, std::milli>(clock::now() - base_wall).count();
                const u64 now = base_ticks + static_cast<u64>(std::max(wall, 0.0) * 19200.0);
                if (now >= until) return until;
                if (rt.kernel().WaitForPost(std::chrono::microseconds(std::min<u64>((until - now) * 10 / 192 + 1, 3000)))) return std::max(now, ticks);
            }
        };
        while (!stop_) {
            const auto r = rt.Run(opt.core_threads ? ~u64{0} : 20'000'000);
            if (stop_) break;
            std::string shown_error;
            { std::lock_guard<std::mutex> l(m_); shown_error = present_error; }
            if (!shown_error.empty()) { // a window that is going away takes no pictures: its message may come after the error
                for (int i = 0; i < 50 && !stop_; ++i) {
                    if (!window_->Poll()) stop_ = true;
                    else std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                if (stop_) break;
                return Fail("present", shown_error);
            }
            if (r.kind == kernel::RunResult::AllExited) {
                next = rt.next_program();
                opt.homebrew_arguments.clear();
                if (std::string f = next < 0 ? rt.next_homebrew(&opt.homebrew_arguments) : ""; !f.empty()) { homebrew = std::move(f); next = 0; }
                break;
            }
            if (r.kind == kernel::RunResult::Stopped) { // a NEXUS gap or a guest fault
                Missing("(the game stopped here) " + r.message);
                if (switch2_) return fail2(r.message);
                return Fail("engine", r.message);
            }
            if (r.kind == kernel::RunResult::Deadlock) return switch2_ ? fail2("every part of the game waits for something that does not come") : Fail("deadlock", r.message);
            if (switch2_ && !frames_ && clock::now() - started > std::chrono::minutes(2)) return fail2("two minutes without a picture");
            Loop();
            while (opt.core_threads && suspended_ && !stop_) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                Loop();
                std::lock_guard<std::mutex> l(m_);
                last_frame_ = clock::now();
            }
        }
        if (stop_ || next < 0) break;
        std::fprintf(stderr, "nexus engine: the game goes on to its program %d\n", next);
        rt.LeaveTo(opt);
        program = next;
        fresh = true;
    }
    if (out_of_memory_) {
        Missing("(the game was ended) the computer's memory ran out");
        return Fail("memory", "your computer ran out of memory, so NEXUS ended the game before the whole computer could stop responding. Close other programs and start it again.");
    }
    SetState("stopped");
}

} // namespace nexus::abi
