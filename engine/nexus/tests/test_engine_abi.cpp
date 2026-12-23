// SPDX-License-Identifier: GPL-3.0-or-later
// The independent engine through the NEXUS application's C interface, loaded the way the
// application loads it (dlopen / LoadLibrary): the interface version, the info JSON, refused
// requests, and a session with NEXUS's guest test program. With a display, the session runs the
// program to its exit ("stopped"). Without one it must end in "error", with the reason in the
// status, rather than hang or crash. NEXUS_REQUIRE_DISPLAY=1 requires the first.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dlfcn.h>
#endif

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } while (0)

using I32Void = int (*)();
using StrVoid = const char* (*)();
using I32Str = int (*)(const char*);
using I32Buf = int (*)(char*, int);
using I32I32 = int (*)(int);

static void* Open(const char* p) {
#ifdef _WIN32
    return reinterpret_cast<void*>(LoadLibraryA(p));
#else
    return dlopen(p, RTLD_NOW | RTLD_LOCAL);
#endif
}
static void* Sym(void* h, const char* n) {
#ifdef _WIN32
    return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(h), n));
#else
    return dlsym(h, n);
#endif
}

static std::string JsonEscape(const std::string& s) {
    std::string o;
    for (char c : s) { if (c == '\\' || c == '"') o += '\\'; o += c; }
    return o;
}

int main(int argc, char**) {
    const bool leave = argc > 1; // any argument: the program ends while the game runs, and must really end
    void* h = Open(NEXUS_ENGINE_PATH);
    if (!h) { std::printf("FAIL cannot load %s\n", NEXUS_ENGINE_PATH); return 1; }
    auto api = reinterpret_cast<I32Void>(Sym(h, "nexus_engine_api_version"));
    auto info = reinterpret_cast<StrVoid>(Sym(h, "nexus_engine_info"));
    auto start = reinterpret_cast<I32Str>(Sym(h, "nexus_engine_start"));
    auto status = reinterpret_cast<I32Buf>(Sym(h, "nexus_engine_status"));
    auto stop = reinterpret_cast<I32I32>(Sym(h, "nexus_engine_stop"));
    for (const char* n : {"nexus_engine_api_version", "nexus_engine_info", "nexus_engine_start", "nexus_engine_status", "nexus_engine_stop",
                          "nexus_engine_set_volume", "nexus_engine_focus", "nexus_engine_suspend"})
        CHECK(Sym(h, n) != nullptr, "the application's required function %s is exported", n);
    CHECK(Sym(h, "RegisterServices") == nullptr && Sym(h, "_ZN5nexus7horizon16RegisterServicesERNS_6kernel6KernelESt10shared_ptrINS0_10HostConfigEE") == nullptr,
          "engine internals are not exported");
    if (!api || !info || !start || !status || !stop) { std::printf("engine abi: %d checks, %d failures\n", checks, failures); return 1; }
    CHECK(api() == 2, "interface version 2 (%d)", api());
    const std::string i = info();
    CHECK(i.find("\"name\":\"NEXUS independent engine\"") != std::string::npos && i.find("\"api\":2") != std::string::npos, "info JSON: %s", i.c_str());
    char buf[4096];
    CHECK(status(buf, sizeof buf) > 0 && std::string(buf).find("\"state\":\"idle\"") != std::string::npos, "idle before a start: %s", buf);
    CHECK(start("{not json") == -2 && start("{\"title\":\"x\"}") == -2, "bad requests refused (-2)");

    const char* need = std::getenv("NEXUS_REQUIRE_DISPLAY");
    if (!std::filesystem::exists(NEXUS_GUEST_NRO)) { // the guest programs need clang and ld.lld for AArch64
        std::printf("%s: the guest test program was not built (%s)\n", need && *need == '1' ? "FAIL" : "skipped", NEXUS_GUEST_NRO);
        std::printf("engine abi: %d checks, %d failures\n", checks, failures);
        return need && *need == '1' ? 1 : (failures ? 1 : 77);
    }
    const auto data = std::filesystem::temp_directory_path() / "nexus-engine-abi-test";
    std::error_code ec;
    std::filesystem::remove_all(data, ec);
    std::filesystem::create_directories(data, ec);
    const std::string req = "{\"game\":\"" + JsonEscape(NEXUS_GUEST_NRO) + "\",\"dataDir\":\"" + JsonEscape(data.string()) +
                            "\",\"title\":\"NEXUS engine test\",\"volume\":80,\"saveFolders\":{\"a\":{\"b\":\"c\"}},\"controllers\":[]}";
    CHECK(start(req.c_str()) == 0, "a session starts");
    if (leave) {
        for (int k = 0; k < 300; ++k) {
            status(buf, sizeof buf);
            if (std::string(buf).find("\"state\":\"starting\"") == std::string::npos) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        std::printf("leaving: %.60s\n", buf);
        return failures ? 1 : 0;
    }
    std::string st;
    for (int k = 0; k < 600; ++k) { // up to a minute
        status(buf, sizeof buf);
        st = buf;
        if (st.find("\"state\":\"stopped\"") != std::string::npos || st.find("\"state\":\"error\"") != std::string::npos) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    const bool stopped = st.find("\"state\":\"stopped\"") != std::string::npos, error = st.find("\"state\":\"error\"") != std::string::npos;
    std::printf("session status: %s\n", st.c_str());
    if (need && *need == '1') CHECK(stopped, "with a display, the guest test program runs to its exit");
    else CHECK(stopped || (error && st.find("\"message\":") != std::string::npos), "the session ends, stopped or with its reason");
    CHECK(std::filesystem::is_directory(data / "independent" / "save") && !std::filesystem::exists(data / "nand"),
          "the session's own save folder; nothing written to the production engine's NAND");
    CHECK(stop(0) == 0, "stop after the session ended");
    std::filesystem::remove_all(data, ec);
    std::printf("engine abi: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
