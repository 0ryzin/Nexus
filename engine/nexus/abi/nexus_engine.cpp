// SPDX-License-Identifier: GPL-3.0-or-later
// The independent NEXUS engine as the NEXUS application loads engines: a shared library with the
// application's C interface (interface version 2; app/enginehost.go, app/NEXUS_ENGINE.md), JSON
// in and out. The game itself runs in abi/session.cpp.
//
// Optional interface functions it does not have are not exported, so the application treats them as
// absent. Original NEXUS code.
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "abi/json.h"
#include "abi/session.h"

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
std::mutex g_mutex;
#ifdef _WIN32
// Never destroyed: Windows ends a process's threads before a library's objects, and what those threads held or waited for can
// then not be cleaned up (GCC's condition variables wait for them for ever). The system takes everything back.
std::unique_ptr<abi::Session>& g_session = *new std::unique_ptr<abi::Session>;
std::unique_ptr<input::Pads>& g_looking = *new std::unique_ptr<input::Pads>; // controllers opened for nexus_engine_pad_live while no game runs
#else
std::unique_ptr<abi::Session> g_session;
std::unique_ptr<input::Pads> g_looking; // controllers opened for nexus_engine_pad_live while no game runs
#endif
std::vector<std::pair<input::PadChoice, input::PadFeel>> g_feel; // nexus_engine_set_pad_feel

// Text into the application's buffer: the length, or -1 when it does not fit.
int32_t Put(const std::string& s, char* buf, int32_t size) {
    if (!buf || size <= 0 || s.size() + 1 > static_cast<size_t>(size)) return -1;
    std::memcpy(buf, s.c_str(), s.size() + 1);
    return static_cast<int32_t>(s.size());
}
} // namespace

NEXUS_EXPORT int32_t nexus_engine_api_version(void) { return 2; }

NEXUS_EXPORT const char* nexus_engine_info(void) {
    static const std::string info = [] {
        abi::JsonWriter w;
        w.Str("name", "NEXUS independent engine");
        w.Str("version", NEXUS_ENGINE_VERSION);
        w.Num("api", 2);
        w.Raw("upstream", "{\"commit\":\"" NEXUS_ENGINE_COMMIT "\",\"base\":\"none (independently implemented)\"}");
        w.Raw("systems", "[{\"id\":\"switch1\",\"name\":\"Nintendo Switch\",\"status\":\"testing\"},{\"id\":\"switch2\",\"name\":\"Nintendo Switch 2\",\"status\":\"building\"}]");
        w.Raw("renderers", "[\"vulkan\"]");
        w.Raw("components", "[\"cpu\",\"kernel\",\"services\",\"gpu\",\"audio\",\"input\"]");
        return w.Done();
    }();
    return info.c_str();
}

NEXUS_EXPORT int32_t nexus_engine_start(const char* json) {
    std::lock_guard<std::mutex> g(g_mutex);
    if (g_session && !g_session->Finished()) return -1;
    abi::JsonValue o;
    abi::Request r;
    if (!json || !abi::JsonParser::Parse(json, o) || o.type != abi::JsonValue::Object || !abi::Request::Parse(o, r)) return -2;
    if (r.pads.feel.empty()) r.pads.feel = g_feel;
    g_looking.reset();
    g_session.reset(); // joins a finished session's thread
    g_session = std::make_unique<abi::Session>(std::move(r));
    g_session->Start();
    return 0;
}

NEXUS_EXPORT int32_t nexus_engine_status(char* buf, int32_t size) {
    std::lock_guard<std::mutex> g(g_mutex);
    return Put(g_session ? g_session->StatusJson() : std::string("{\"state\":\"idle\",\"frames\":0,\"volume\":100}"), buf, size);
}

// Asks the game to end and returns; the status says "stopping", then "stopped".
NEXUS_EXPORT int32_t nexus_engine_stop(int32_t /*force*/) {
    std::lock_guard<std::mutex> g(g_mutex);
    if (!g_session) return -1;
    g_session->Stop();
    return 0;
}

NEXUS_EXPORT void nexus_engine_set_volume(int32_t percent) {
    std::lock_guard<std::mutex> g(g_mutex);
    if (g_session) g_session->SetVolume(percent < 0 ? 0 : percent > 200 ? 200 : percent);
}
NEXUS_EXPORT void nexus_engine_focus(void) {
    std::lock_guard<std::mutex> g(g_mutex);
    if (g_session) g_session->Focus();
}
NEXUS_EXPORT void nexus_engine_suspend(int32_t on) {
    std::lock_guard<std::mutex> g(g_mutex);
    if (g_session) g_session->Suspend(on != 0);
}
NEXUS_EXPORT void nexus_engine_background(int32_t on) {
    std::lock_guard<std::mutex> g(g_mutex);
    if (g_session) g_session->Background(on != 0);
}
NEXUS_EXPORT void nexus_engine_reveal(void) {
    std::lock_guard<std::mutex> g(g_mutex);
    if (g_session) g_session->Reveal();
}
NEXUS_EXPORT void nexus_engine_screenshot(void) {
    std::lock_guard<std::mutex> g(g_mutex);
    if (g_session) g_session->Screenshot();
}
NEXUS_EXPORT void* nexus_engine_window(void) {
    std::lock_guard<std::mutex> g(g_mutex);
    return g_session ? reinterpret_cast<void*>(g_session->Window()) : nullptr;
}

// The console dialog the game waits for (status "dialog": its id), for an application that starts games with
// "dialogs": {"id","kind":"keyboard"|"error","title"|"code","detail","guide","text","min","max","password",
// "multiLine"}. The length, 0 when none is open, -1 when the buffer is too small.
NEXUS_EXPORT int32_t nexus_engine_dialog(char* buf, int32_t size) {
    std::lock_guard<std::mutex> g(g_mutex);
    return Put(g_session && !g_session->Finished() ? g_session->DialogJson() : std::string(), buf, size);
}
// The user's answer: {"id","ok","text"}. 0, -1 when that dialog is not open, -2 when the text is too short or too
// long, -3 for bad JSON.
NEXUS_EXPORT int32_t nexus_engine_dialog_answer(const char* json) {
    std::lock_guard<std::mutex> g(g_mutex);
    abi::JsonValue o;
    if (!json || !abi::JsonParser::Parse(json, o) || o.type != abi::JsonValue::Object) return -3;
    if (!g_session || g_session->Finished()) return -1;
    return g_session->AnswerDialog(static_cast<uint32_t>(o.Num("id")), o.Flag("ok"), o.Str("text"));
}

// The connected controllers as a JSON array (app/enginehost.go PadInfo), also while no game runs.
NEXUS_EXPORT int32_t nexus_engine_controllers(char* buf, int32_t size) {
    std::lock_guard<std::mutex> g(g_mutex);
    std::vector<input::PadInfo> list;
    if (!g_session || !g_session->ListPads(list)) {
        std::string why;
        auto pads = input::Pads::Open({}, why);
        if (!pads) return -1;
        for (int i = 0; i < 3; ++i) { // some controllers answer a little after the library has started
            input::Frame f;
            pads->Poll(f);
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        list = pads->List();
    }
    std::string out;
    for (const input::PadInfo& p : list) {
        abi::JsonWriter w;
        w.Str("guid", p.guid);
        w.Num("port", p.port);
        w.Str("name", p.name);
        w.Str("type", p.type);
        w.Num("vendor", p.vendor);
        w.Num("product", p.product);
        if (!p.path.empty()) w.Str("path", p.path);
        if (!p.serial.empty()) w.Str("serial", p.serial);
        out += (out.empty() ? "" : ",") + w.Done();
    }
    return Put("[" + out + "]", buf, size);
}

// Which controllers play players 1, 2, ... from now on: [{"guid","port"}]. 0, -1 without a game, -2 for bad JSON.
NEXUS_EXPORT int32_t nexus_engine_set_controllers(const char* json) {
    std::lock_guard<std::mutex> g(g_mutex);
    if (!g_session || g_session->Finished()) return -1;
    abi::JsonValue o;
    if (!abi::JsonParser::Parse(json ? json : "[]", o) || o.type != abi::JsonValue::Array) return -2;
    g_session->SetPlayers(abi::ParsePlayers(o));
    return 0;
}

// How each controller feels (abi/session.h ParseFeel): dead zones, calibration, triggers, vibration. For a running game from
// now on, and for nexus_engine_pad_live. 0, or -2 for bad JSON.
NEXUS_EXPORT int32_t nexus_engine_set_pad_feel(const char* json) {
    std::lock_guard<std::mutex> g(g_mutex);
    abi::JsonValue o;
    if (!abi::JsonParser::Parse(json ? json : "[]", o) || o.type != abi::JsonValue::Array) return -2;
    g_feel = abi::ParseFeel(o);
    if (g_looking) g_looking->SetFeel(g_feel);
    if (g_session && !g_session->Finished()) g_session->SetFeel(g_feel);
    return 0;
}

// What one controller does at this moment, for the application's calibration page: {"guid","port","buzz":bool} ->
// {"connected","raw":[4],"sticks":[4],"triggers":[2],"buttons"}. Without a game the controllers are kept open between
// calls, until one with no guid.
NEXUS_EXPORT int32_t nexus_engine_pad_live(const char* json, char* buf, int32_t size) {
    std::lock_guard<std::mutex> g(g_mutex);
    abi::JsonValue o;
    if (!json || !abi::JsonParser::Parse(json, o) || o.type != abi::JsonValue::Object) return -2;
    const input::PadChoice which{o.Str("guid"), static_cast<int>(o.Num("port"))};
    if (which.guid.empty()) { g_looking.reset(); return Put("{}", buf, size); }
    input::PadLive v;
    int got = g_session && !g_session->Finished() ? g_session->LivePad(which, o.Flag("buzz"), v) : -1;
    if (got >= 0) g_looking.reset();
    else {
        if (!g_looking) {
            input::PadOptions po;
            po.feel = g_feel;
            std::string why;
            if (!(g_looking = input::Pads::Open(std::move(po), why))) return -1;
        }
        got = g_looking->Live(which, o.Flag("buzz"), v);
    }
    const auto list = [](const float* f, int n) {
        std::string s = "[";
        for (int i = 0; i < n; ++i) s += (i ? "," : "") + NumberText(f[i], 4);
        return s + "]";
    };
    return Put(std::string("{\"connected\":") + (got ? "true" : "false") + ",\"raw\":" + list(v.raw, 4) + ",\"sticks\":" + list(v.sticks, 4) + ",\"triggers\":" +
               list(v.triggers, 2) + ",\"buttons\":" + std::to_string(v.buttons) + "}", buf, size);
}
