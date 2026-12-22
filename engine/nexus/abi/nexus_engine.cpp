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
std::unique_ptr<abi::Session> g_session;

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
        w.Raw("systems", "[{\"id\":\"switch1\",\"name\":\"Nintendo Switch\",\"status\":\"testing\"}]");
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
