// SPDX-License-Identifier: GPL-3.0-or-later
// The independent NEXUS engine as the NEXUS application loads engines: a shared library with the
// application's C interface (interface version 2; app/enginehost.go, app/NEXUS_ENGINE.md), JSON
// in and out. A session runs on a thread of its own: it loads the game with the user's keys,
// opens a window, runs the guest on NEXUS's CPU, kernel and services, draws with NEXUS's Vulkan
// renderer, presents what the display shows, plays guest audio on the host's output and reads the
// keyboard as player 1's controller, in real time.
//
// The independent engine keeps its own SD card and save data under <dataDir>/independent; it reads
// the user's keys (<dataDir>/keys) and never writes to the production engine's NAND, saves or
// settings. Optional interface functions it does not have are not exported, so the application
// treats them as absent. Original NEXUS code.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "abi/json.h"
#include "audio/core.h"
#include "fs/keys.h"
#include "fs/storage.h"
#include "gpu/vk/presenter.h"
#include "gpu/vk/renderer.h"
#include "host/window.h"
#include "runtime/runtime.h"

#ifdef _WIN32
#define NEXUS_EXPORT extern "C" __declspec(dllexport)
#else
#define NEXUS_EXPORT extern "C" __attribute__((visibility("default")))
#endif

#ifndef NEXUS_ENGINE_VERSION
#define NEXUS_ENGINE_VERSION "0.1.0"
#endif
#ifndef NEXUS_ENGINE_COMMIT
#define NEXUS_ENGINE_COMMIT "unknown"
#endif

using namespace nexus;

namespace {

// UTF-8 strings to and from paths (the application sends UTF-8; Windows paths are wide)
std::filesystem::path P(const std::string& utf8) { return std::filesystem::path(std::u8string(utf8.begin(), utf8.end())); }
std::string S(const std::filesystem::path& p) { const auto u = p.u8string(); return std::string(u.begin(), u.end()); }

struct Request {
    std::string game, data_dir, title, applet, screenshot_dir;
    std::vector<std::string> contents; // updates and add-ons for the game
    int volume = 100;
};

class Session {
public:
    explicit Session(Request r) : req_(std::move(r)) { volume_ = req_.volume; }
    ~Session() { Stop(); }
    void Start() { thread_ = std::thread([this] { Run(); }); }
    void Stop() {
        stop_ = true;
        if (thread_.joinable()) thread_.join();
    }
    std::string StatusJson() {
        std::lock_guard<std::mutex> g(m_);
        abi::JsonWriter w;
        w.Str("state", state_);
        w.Num("frames", frames_.load());
        if (program_id_) {
            char b[24];
            std::snprintf(b, sizeof b, "%016llX", static_cast<unsigned long long>(program_id_));
            w.Str("programId", b);
            w.Str("system", "switch1");
        }
        w.Bool("suspended", suspended_);
        if (!code_.empty()) w.Str("code", code_);
        if (!message_.empty()) w.Str("message", message_);
        if (!notes_.empty()) w.Str("notes", notes_); // files that could not be used
        w.Num("volume", volume_.load());
        w.Bool("shown", frames_ > 0);
        w.Bool("ready", frames_ > 0);
        return w.Done();
    }
    void SetVolume(int v) {
        volume_ = v;
        if (auto a = audio_) a->set_gain(v / 100.0f);
    }
    void Suspend(bool on) { suspended_ = on; }
    bool Finished() {
        std::lock_guard<std::mutex> g(m_);
        return state_ == "stopped" || state_ == "error";
    }

private:
    void SetState(const char* s, std::string code = {}, std::string message = {}) {
        std::lock_guard<std::mutex> g(m_);
        state_ = s;
        if (!code.empty()) code_ = std::move(code);
        if (!message.empty()) message_ = std::move(message);
    }
    void Fail(const std::string& code, const std::string& msg) { SetState("error", code, msg); }
    static bool ReadFile(const std::filesystem::path& p, std::string& out) {
        std::ifstream f(p, std::ios::binary);
        if (!f) return false;
        out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        return true;
    }

    void Run() {
        namespace fsys = std::filesystem;
        if (!req_.applet.empty()) return Fail("unsupported", "the independent engine does not run system applets (" + req_.applet + ")");
        const fsys::path data = P(req_.data_dir), own = data / "independent";
        std::error_code ec;
        fsys::create_directories(own / "sdmc", ec);
        fsys::create_directories(own / "save", ec);
        if (ec) return Fail("data", "cannot create " + S(own / "save") + ": " + ec.message());

        // window, Vulkan device (with presentation), renderer, presenter
        std::string why;
        auto window = host::Window::Create(req_.title.empty() ? "NEXUS" : req_.title, 1280, 720, why);
        if (!window) return Fail("window", "the game window could not be created: " + why);
        gpu::vk::DeviceOptions dopt;
        if (const char* e = std::getenv("NEXUS_VK_DEVICE")) dopt.prefer = e;
        dopt.instance_extensions = host::Window::VulkanExtensions();
        dopt.swapchain = true;
        auto device = gpu::vk::Device::Create(dopt, why);
        if (!device) return Fail("vulkan", "no Vulkan device for the independent engine: " + why);
        auto renderer = std::make_unique<gpu::vk::VulkanRenderer>(*device);
        auto presenter = gpu::vk::Presenter::Create(*device, *window, why);
        if (!presenter) return Fail("vulkan", "cannot present to the game window: " + why);
        {
            std::string w;
            auto sink = audio::OpenDefaultSink(w);
            audio_ = std::make_shared<audio::AudioCore>(std::move(sink));
            audio_->set_gain(volume_ / 100.0f);
        }

        runtime::LaunchOptions opt;
        // the recompiler, unless NEXUS_CPU=interpreter
        const char* cpu = std::getenv("NEXUS_CPU");
        opt.use_jit = !(cpu && std::string(cpu) == "interpreter");
        opt.sd_root = S(own / "sdmc");
        opt.save_root = S(own / "save");
        opt.renderer = renderer.get();
        opt.audio = audio_;
        host::Window* win = window.get();
        opt.input = [win](u64& b, i32 st[4]) { win->Input(b, st); };
        std::string present_error;
        opt.present = [&](const horizon::PresentedFrame& f) {
            gpu::vk::GuestFrame g;
            g.width = f.width; g.height = f.height; g.pitch = f.pitch; g.format = f.format; g.layout = f.layout;
            g.block_height_log2 = f.block_height_log2; g.transform = f.transform;
            for (int i = 0; i < 4; ++i) g.crop[i] = f.crop[i];
            g.data = f.data.data(); g.size = f.data.size();
            if (std::string e = presenter->Present(g); !e.empty()) { if (present_error.empty()) present_error = e; return; }
            ++frames_;
        };
        runtime::Runtime rt(opt);
        rt.config().album_root = req_.screenshot_dir.empty() ? S(own / "album") : req_.screenshot_dir;

        // the game: packaged content with the user's keys, an ExeFS folder or an NRO
        const fsys::path game = P(req_.game);
        std::string ext = S(game.extension());
        for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        std::string load_error;
        if (ext == ".nsp" || ext == ".xci" || ext == ".nca") {
            fs::KeySet keys;
            std::string text;
            if (!ReadFile(data / "keys" / "prod.keys", text)) return Fail("no-keys", "the independent engine needs your prod.keys (NEXUS's Engine/keys folder)");
            if (std::string e = keys.LoadText(text); !e.empty()) return Fail("keys", "prod.keys: " + e);
            if (ReadFile(data / "keys" / "title.keys", text))
                if (std::string e = keys.LoadTitleKeysText(text); !e.empty()) return Fail("keys", "title.keys: " + e);
            rt.UseFirmware(S(data / "nand" / "system" / "Contents" / "registered"), keys); // the user's, read only
            std::vector<fs::StoragePtr> extra;
            for (const std::string& f : req_.contents) extra.push_back(fs::FileStorage::Open(f));
            load_error = rt.LoadContent(fs::FileStorage::Open(S(game)), keys, S(game.filename()), extra);
            std::lock_guard<std::mutex> g(m_);
            for (const std::string& n : rt.notes()) notes_ += (notes_.empty() ? "" : "\n") + n;
        } else if (ext == ".nro") {
            std::string bytes;
            if (!ReadFile(game, bytes)) return Fail("game", "cannot read " + S(game));
            load_error = rt.LoadNro(std::span<const u8>(reinterpret_cast<const u8*>(bytes.data()), bytes.size()), S(game.filename()));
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
            return Fail("format", "the independent engine opens NSP, XCI, NCA, NRO and ExeFS folders (" + S(game.filename()) + ")");
        }
        if (!load_error.empty()) return Fail("load", load_error);
        if (auto p = rt.process()) program_id_ = p->program_id;
        SetState("running");

        // real time: emulated time may run ahead of the wall clock by at most 2 ms; when it falls
        // more than 100 ms behind (the guest is slower than the console), the gap is not made up
        using clock = std::chrono::steady_clock;
        auto base_wall = clock::now();
        u64 base_ticks = rt.kernel().Ticks();
        rt.kernel().pacer = [&](u64 ticks) {
            if (stop_) return false;
            while (suspended_ && !stop_) { std::this_thread::sleep_for(std::chrono::milliseconds(20)); base_wall = clock::now(); base_ticks = ticks; }
            const double guest_ms = (ticks - base_ticks) / 19200.0;
            const double wall_ms = std::chrono::duration<double, std::milli>(clock::now() - base_wall).count();
            if (guest_ms > wall_ms + 2.0) std::this_thread::sleep_for(std::chrono::microseconds(static_cast<i64>((guest_ms - wall_ms) * 1000)));
            else if (wall_ms > guest_ms + 100.0) { base_wall = clock::now(); base_ticks = ticks; }
            if (!win->Poll()) stop_ = true;
            return !stop_;
        };
        while (!stop_) {
            const auto r = rt.Run(20'000'000);
            if (!present_error.empty()) return Fail("present", present_error);
            if (r.kind == kernel::RunResult::AllExited) { SetState("stopped"); return; }
            if (r.kind == kernel::RunResult::Stopped) return Fail("engine", r.message);       // a NEXUS gap or a guest fault
            if (r.kind == kernel::RunResult::Deadlock) return Fail("deadlock", r.message);
            if (!win->Poll()) break;
        }
        SetState("stopped");
    }

    Request req_;
    std::thread thread_;
    std::atomic<bool> stop_{false}, suspended_{false};
    std::atomic<u64> frames_{0};
    std::atomic<int> volume_{100};
    std::shared_ptr<audio::AudioCore> audio_;
    std::mutex m_;
    std::string state_ = "starting", code_, message_, notes_;
    u64 program_id_ = 0;
};

std::mutex g_mutex;
std::unique_ptr<Session> g_session;

} // namespace

NEXUS_EXPORT int32_t nexus_engine_api_version(void) { return 2; }

NEXUS_EXPORT const char* nexus_engine_info(void) {
    static const std::string info = [] {
        abi::JsonWriter w;
        w.Str("name", "NEXUS independent engine");
        w.Str("version", NEXUS_ENGINE_VERSION);
        w.Num("api", 2);
        w.Raw("upstream", "{\"commit\":\"" NEXUS_ENGINE_COMMIT "\",\"base\":\"none (independently implemented)\"}");
        w.Raw("systems", "[{\"id\":\"switch1\",\"name\":\"Nintendo Switch\",\"status\":\"testing\"}]");
        w.Raw("renderers", "[\"vulkan\"]");
        w.Raw("components", "[\"cpu\",\"kernel\",\"services\",\"gpu\",\"audio\"]");
        return w.Done();
    }();
    return info.c_str();
}

NEXUS_EXPORT int32_t nexus_engine_start(const char* json) {
    std::lock_guard<std::mutex> g(g_mutex);
    if (g_session && !g_session->Finished()) return -1;
    abi::JsonValue o;
    if (!json || !abi::JsonParser::Parse(json, o) || o.type != abi::JsonValue::Object) return -2;
    Request r;
    r.game = o.Str("game");
    r.data_dir = o.Str("dataDir");
    r.title = o.Str("title");
    r.applet = o.Str("applet");
    r.contents = o.Strings("contents");
    r.screenshot_dir = o.Str("screenshotDir");
    r.volume = static_cast<int>(o.Num("volume", 100));
    if ((r.game.empty() && r.applet.empty()) || r.data_dir.empty()) return -2;
    g_session.reset(); // joins a finished session's thread
    g_session = std::make_unique<Session>(r);
    g_session->Start();
    return 0;
}

NEXUS_EXPORT int32_t nexus_engine_status(char* buf, int32_t size) {
    std::string s;
    {
        std::lock_guard<std::mutex> g(g_mutex);
        s = g_session ? g_session->StatusJson() : std::string("{\"state\":\"idle\",\"frames\":0,\"volume\":100}");
    }
    if (!buf || size <= 0) return -1;
    if (s.size() + 1 > static_cast<size_t>(size)) return -1;
    std::memcpy(buf, s.c_str(), s.size() + 1);
    return static_cast<int32_t>(s.size());
}

NEXUS_EXPORT int32_t nexus_engine_stop(int32_t /*force*/) {
    {
        std::lock_guard<std::mutex> g(g_mutex);
        if (!g_session) return -1;
        g_session->Stop();
    }
    return 0;
}

NEXUS_EXPORT void nexus_engine_set_volume(int32_t percent) {
    std::lock_guard<std::mutex> g(g_mutex);
    if (g_session) g_session->SetVolume(percent < 0 ? 0 : percent > 200 ? 200 : percent);
}

NEXUS_EXPORT void nexus_engine_focus(void) {}

NEXUS_EXPORT void nexus_engine_suspend(int32_t on) {
    std::lock_guard<std::mutex> g(g_mutex);
    if (g_session) g_session->Suspend(on != 0);
}
