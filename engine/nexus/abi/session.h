// SPDX-License-Identifier: GPL-3.0-or-later
// One game running for the NEXUS application (abi/nexus_engine.cpp has the interface): the game and its
// files, the window (inside NEXUS's own, or separate), the renderer, sound, the players' controllers and
// the shortcuts, on a thread of its own. Every other thread only asks for things and reads the status.
// Original NEXUS code.
#pragma once
#include <atomic>
#include <condition_variable>
#include <chrono>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "abi/json.h"
#include "abi/perf_log.h"
#include "abi/trail.h"
#include "horizon/play_log.h"
#include "input/keyboard.h"
#include "input/pads.h"

namespace nexus::audio { class AudioCore; }
namespace nexus::host { class Window; }
namespace nexus::gpu::shader { class ShaderCache; }
namespace nexus::gpu::vk { class DiskCache; }
namespace nexus::horizon { struct Dialog; }

namespace nexus::abi {

struct Request { // app/enginehost.go EngineRequest
    std::string game, data_dir, title, applet;
    std::vector<std::string> contents; // updates and add-ons for the game
    std::string config_file;           // the session's settings; the keyboard and mouse controls are read from it
    std::string shader_cache; // the production engine's shader log of this game ("" = none); only read
    std::string import_account, import_device; // this game's saves of the production engine, to be copied once ("" = none)
    std::string user_id, user_name;    // who plays: 32 hex digits (each user has saves of their own), the name games see
    std::string user_image;       // the user\'s picture: a JPEG file of 256x256 pixels ("": NEXUS\'s own)
    int volume = 100;
    uintptr_t owner_window = 0;
    bool embed = false, fullscreen = false;
    bool reveal_on_request = false;
    int reveal_timeout_ms = 1500;
    std::string home_key, fullscreen_key, screenshot_key, record_key;
    bool home_button = true, capture_button = true;
    std::string screenshot_dir, screenshot_name = "NEXUS";
    bool describe = false;   // describe single pictures in the report
    bool keep_going = false; // past what NEXUS does not have (kernel::KernelOptions)
    bool dialogs = false;              // the application shows the console's own dialogs (keyboard, error message)
    std::string controller_type;       // "" | pro | dual_joycon | handheld
    input::PadOptions pads; // (feel: also what the application shows of a controller while no game runs)
    input::KeyboardOptions keyboard;

    // Null fields keep their defaults; false when the request names no game or data folder.
    static bool Parse(const JsonValue& o, Request& out);
};
std::vector<input::PadChoice> ParsePlayers(const JsonValue& list);
// [{"guid","port","sticks":[{"inner","outer","centre":[x,y],"low":[x,y],"high":[x,y]},{...}],"trigger","rumble"}]
std::vector<std::pair<input::PadChoice, input::PadFeel>> ParseFeel(const JsonValue& list);

class Session {
public:
    explicit Session(Request r);
    ~Session(); // stops, and waits until the game has ended
    void Start();
    void Stop();    // asks; the state becomes "stopping", then "stopped"
    bool Finished();
    std::string StatusJson();

    void SetVolume(int percent);
    void Suspend(bool on) { background_ = false; suspended_ = on; }  // paused, the window hidden
    void Background(bool on) { suspended_ = false; background_ = on; } // the window hidden, no input, the game goes on
    void Reveal() { reveal_ = true; }
    void Focus() { focus_ = true; }
    void Screenshot() { ++shots_wanted_; }
    uintptr_t Window() const { return native_; }
    void SetPlayers(std::vector<input::PadChoice> players);
    void SetFeel(std::vector<std::pair<input::PadChoice, input::PadFeel>> feel);
    // -1: this session has no controllers to ask (yet)
    int LivePad(const input::PadChoice& which, bool buzz, input::PadLive& out);
    // The console dialog the game is waiting for ("" when none), and the user's answer to it: 0, -1 when it is not
    // open any more, -2 when the text's length is outside the dialog's limits.
    void DropClosedDialogs();
    std::string DialogJson();
    int AnswerDialog(u32 id, bool ok, const std::string& text);
    // The controllers as the running game's session knows them; false when it has none open.
    bool ListPads(std::vector<input::PadInfo>& out);

private:
    using clock = std::chrono::steady_clock;
    void Run();
    void Loop(); // once every few milliseconds: window, controllers, shortcuts
    void Shortcuts(const input::HostInput& in);
    void Stage(const char* what, u32 done = 0, u32 total = 0);
    Trail trail_;
    void KeepReport();
    bool kept_report_ = false;
    std::string ReportPath(const char* ending) const; // independent/reports/<title id><ending>
    void Missing(std::string_view what); // from the kernel's thread
    void SaveShot(const std::vector<u8>& rgba, u32 width, u32 height);
    void SetState(const char* s, std::string code = {}, std::string message = {});
    void Fail(const std::string& code, const std::string& message) { SetState("error", code, message); }

    Request req_;
    std::thread thread_;
    // The computer comes first: when its memory runs out for some seconds, the game is ended, before nothing answers any more.
    struct MemoryGuard {
        explicit MemoryGuard(Session& s);
        ~MemoryGuard();
        Session& session;
        std::mutex m;
        std::condition_variable wake;
        bool end = false;
        std::thread t;
    };
    std::atomic<bool> out_of_memory_{false};
    std::atomic<bool> stop_{false}, suspended_{false}, background_{false}, reveal_{false}, focus_{false}, shown_{false}, ready_{false};
    std::atomic<u64> frames_{0}, home_{0}, full_presses_{0}, record_{0}, shots_{0}, shot_failures_{0}, shots_wanted_{0};
    std::atomic<int> volume_{100};
    bool muted_ = false; // by the user's settings, whatever the volume (m_ held)
    std::atomic<uintptr_t> native_{0};
    std::atomic<bool> embedded_{false}, fullscreen_{false};
    std::atomic<u32> asked_min_{0}, asked_max_{0}, asks_{0};
    std::atomic<u32> dialog_{0}; // the id of the open dialog; the game's window is hidden and gets no input meanwhile
    std::atomic<u64> pipelines_{0}, prebuilt_{0};
    std::shared_ptr<audio::AudioCore> audio_;

    std::mutex m_; // below, for the status
    std::string stage_; // what is loading: "preparing", "shaders"
    u32 stage_done_ = 0, stage_total_ = 0;
    std::shared_ptr<gpu::shader::ShaderCache> shaders_;
    std::shared_ptr<gpu::vk::DiskCache> saved_; // (its counts, for the status)
    std::vector<std::string> missing_; // what the game asked for that NEXUS does not have (or could not show)
    std::string state_ = "starting", code_, message_, notes_, last_shot_;
    // what is played (the session's thread only)
    void CountPlay(bool save);
    PerfLog perf_;
    u64 scene_from_ = 0; // the frame after which one is described
    u32 scenes_ = 0;
    struct Sheets { u32 made = 0, heavy = 0, strange = 0, looks = 0; bool now = false; clock::time_point last{}; std::vector<std::future<void>> written; } sheets_; // pictures of a frame's passes
    // A picture that turns black in the middle of a game is told; the first times that it does although much is drawn, it is described.
    struct Dark { u64 looked = 0, draws = 0, frames = 0; u32 bright = 0, dark = 0, told = 0; bool is = false, seen = false; std::string why; clock::time_point since{}; } dark_;
    std::atomic<u64> perf_draws_{0};
    std::function<PerfLog::Counters()> perf_now_;
    clock::time_point perf_asked_{};
    std::function<void(double)> paused_; // no new picture for so many ms: what everyone waits for goes into the trail (under `locked_`)
    u64 pause_frame_ = 0; // the picture it was told about last
    u32 pause_told_ = 0, pauses_ = 0;
    std::function<void(const std::function<void()>&)> locked_; // runs something while no core is inside the kernel
    std::mutex rumble_lock_;
    std::vector<std::tuple<u32, bool, input::Rumble>> rumble_; // what services asked for, until the next look at the controllers
    std::shared_ptr<horizon::PlayLog> play_log_;
    std::chrono::steady_clock::time_point play_clock_{};
    std::chrono::steady_clock::duration play_new_{};
    u64 play_app_ = 0, play_user_[2] = {};
    u64 program_id_ = 0;
    bool switch2_ = false; // made for the Switch 2
    std::deque<std::pair<u32, std::shared_ptr<horizon::Dialog>>> dialogs_; // the first one is open
    u32 dialog_ids_ = 0;
    std::deque<float> frame_times_; // milliseconds, oldest first
    std::shared_ptr<input::Pads> pads_;

    // the session's thread only
    std::unique_ptr<host::Window> window_;
    std::unique_ptr<input::Keyboard> keyboard_;
    input::Shortcut home_key_, fullscreen_key_, screenshot_key_, record_key_;
    input::Frame players_;       // what the game sees
    u64 held_[input::kPlayers] = {}; // buttons held since before the game had the input: not its presses
    u64 pad_home_ = 0, pad_capture_ = 0;
    u64 shots_done_ = 0;
    clock::time_point last_loop_{}, ready_at_{}, last_frame_{};
    bool visible_ = false;
};

} // namespace nexus::abi
