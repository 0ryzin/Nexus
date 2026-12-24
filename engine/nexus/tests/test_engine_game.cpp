// SPDX-License-Identifier: GPL-3.0-or-later
// A game played the way the NEXUS application plays one: the engine library is loaded, a window stands in
// for the NEXUS window, and guest/game_test.c runs inside it. Checked on the X server's own pixels:
// nothing shows before the reveal; the picture fills the window and follows its size; keyboard (with the
// application's own configuration file), mouse and shortcuts; screenshots; NEXUS Home paused and in the
// background; the end by the player and by NEXUS. Needs an X server and a Vulkan device with presentation:
// skipped (77) without, unless NEXUS_REQUIRE_DISPLAY=1. A software renderer in CI, no graphics card.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <thread>

#include <dlfcn.h>
#include <xcb/xcb.h>

static int g_checks = 0, g_failed = 0;
#define CHECK(c, ...) do { ++g_checks; if (!(c)) { ++g_failed; std::printf("FAIL line %d: %s ", __LINE__, #c); std::printf(" " __VA_ARGS__); std::printf("\n"); } } while (0)

static xcb_connection_t* c;
static xcb_window_t root, outer;
static int (*start)(const char*), (*status_)(char*, int), (*stop)(int), (*set_controllers)(const char*), (*controllers)(char*, int), (*feel)(const char*), (*pad_live)(const char*, char*, int);
static void (*reveal)(), (*suspend)(int), (*background)(int), (*screenshot)(), (*focus)();
static void* (*window)();
static int (*dialog_)(char*, int), (*answer)(const char*);

static std::string Status() { char b[4096]; return status_(b, sizeof b) > 0 ? b : "(no status)"; }
static std::string Dialog() { char b[8192]; return dialog_(b, sizeof b) >= 0 ? b : "(does not fit)"; }
static bool Has(const std::string& s, const char* what) { return s.find(what) != std::string::npos; }
static double Num(const char* name) {
    const std::string s = Status(), k = std::string("\"") + name + "\":";
    const size_t at = s.find(k);
    return at == std::string::npos ? -1 : std::atof(s.c_str() + at + k.size());
}
static bool Until(const std::function<bool()>& ok, int ms = 8000) {
    for (int i = 0; i < ms / 20; ++i) { if (ok()) return true; std::this_thread::sleep_for(std::chrono::milliseconds(20)); }
    return ok();
}
// The outer window as the screen shows it: 0xRRGGBB at a place, given in thousandths of its size.
static unsigned At(int px, int py) {
    xcb_get_geometry_reply_t* g = xcb_get_geometry_reply(c, xcb_get_geometry(c, outer), nullptr);
    if (!g) return 0x1000000;
    const int x = g->width * px / 1000, y = g->height * py / 1000;
    xcb_translate_coordinates_reply_t* t = xcb_translate_coordinates_reply(c, xcb_translate_coordinates(c, outer, root, static_cast<int16_t>(x), static_cast<int16_t>(y)), nullptr);
    unsigned v = 0x1000000;
    xcb_get_image_reply_t* i = xcb_get_image_reply(c, xcb_get_image(c, XCB_IMAGE_FORMAT_Z_PIXMAP, root, t->dst_x, t->dst_y, 1, 1, ~0u), nullptr);
    if (i && xcb_get_image_data_length(i) >= 4) { std::memcpy(&v, xcb_get_image_data(i), 4); v &= 0xFFFFFF; }
    std::free(i); std::free(t); std::free(g);
    return v;
}
static xcb_window_t Game() { return static_cast<xcb_window_t>(reinterpret_cast<uintptr_t>(window())); }
static void Key(unsigned char code, bool down) {
    xcb_key_press_event_t e{};
    e.response_type = down ? XCB_KEY_PRESS : XCB_KEY_RELEASE;
    e.detail = code;
    e.event = Game();
    e.root = root;
    e.same_screen = 1;
    xcb_send_event(c, 0, e.event, 0, reinterpret_cast<const char*>(&e));
    xcb_flush(c);
}
static void Button(bool down, short x, short y) {
    xcb_button_press_event_t e{};
    e.response_type = down ? XCB_BUTTON_PRESS : XCB_BUTTON_RELEASE;
    e.detail = 1;
    e.event = Game();
    e.root = root;
    e.event_x = x;
    e.event_y = y;
    xcb_send_event(c, 0, e.event, 0, reinterpret_cast<const char*>(&e));
    xcb_flush(c);
}
constexpr unsigned kBlue = 0x2040C0, kGreen = 0x20C040, kRed = 0xC02020, kOuter = 0x336699;
constexpr unsigned kYellow = 0xC0C020, kOrange = 0xFF8000;
constexpr unsigned char kSemicolon = 47, kQ = 24, kE = 26, kD = 40, kShift = 50, kH = 43, kAlt = 64, kF11 = 95, kF12 = 96, kReturn = 36, kTab = 23, kC = 54; // X key codes

int main() {
    const char* need = std::getenv("NEXUS_REQUIRE_DISPLAY");
    const bool must = need && *need == '1';
    auto skip = [&](const char* why) { std::printf("%s: %s\n", must ? "FAIL" : "skipped", why); return must ? 1 : 77; };
    if (!std::filesystem::exists(NEXUS_GAME_NRO)) return skip("the guest program was not built");
    c = xcb_connect(nullptr, nullptr);
    if (!c || xcb_connection_has_error(c)) return skip("no display");
    void* h = dlopen(NEXUS_ENGINE_PATH, RTLD_NOW | RTLD_LOCAL);
    if (!h) { std::printf("FAIL: %s\n", dlerror()); return 1; }
    auto sym = [&](const char* n, auto& f) { f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(dlsym(h, n)); if (!f) { std::printf("FAIL: %s is missing\n", n); std::exit(1); } };
    sym("nexus_engine_start", start); sym("nexus_engine_status", status_); sym("nexus_engine_stop", stop); sym("nexus_engine_reveal", reveal);
    sym("nexus_engine_suspend", suspend); sym("nexus_engine_background", background); sym("nexus_engine_screenshot", screenshot); sym("nexus_engine_focus", focus);
    sym("nexus_engine_window", window); sym("nexus_engine_controllers", controllers); sym("nexus_engine_set_pad_feel", feel); sym("nexus_engine_pad_live", pad_live); sym("nexus_engine_set_controllers", set_controllers);
    sym("nexus_engine_dialog", dialog_); sym("nexus_engine_dialog_answer", answer);

    const xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(c)).data;
    root = screen->root;
    outer = xcb_generate_id(c);
    const unsigned colour = kOuter;
    xcb_create_window(c, XCB_COPY_FROM_PARENT, outer, root, 40, 30, 640, 360, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT, XCB_CW_BACK_PIXEL, &colour);
    xcb_map_window(c, outer);
    xcb_set_input_focus(c, XCB_INPUT_FOCUS_PARENT, outer, XCB_CURRENT_TIME);
    xcb_flush(c);

    const auto data = std::filesystem::temp_directory_path() / "nexus-engine-game-test";
    std::error_code ec;
    std::filesystem::remove_all(data, ec);
    std::filesystem::create_directories(data / "shots", ec);
    char json[64];
    CHECK(controllers(json, sizeof json) == 2 && std::string(json) == "[]", "no controllers here: %s", json);
    CHECK(set_controllers("[]") == -1, "no game yet");
    {
        char b[512] = {};
        CHECK(feel("[{\"guid\":\"x\",\"port\":0,\"sticks\":[{\"inner\":0.2}],\"rumble\":0}]") == 0 && feel("{") == -2, "the settings of controllers");
        CHECK(pad_live("{\"guid\":\"x\",\"port\":0}", b, sizeof b) > 0 && std::strstr(b, "\"connected\":false") && pad_live("{}", b, sizeof b) == 2, "a controller that is not there: %s", b);
    }
    const std::string request = std::string("{\"game\":\"") + NEXUS_GAME_NRO + "\",\"dataDir\":\"" + data.string() + "\",\"title\":\"NEXUS — test\",\"volume\":100,\"ownerWindow\":" + std::to_string(outer) +
                                ",\"embed\":true,\"dialogs\":true,\"revealOnRequest\":true,\"revealTimeoutMs\":10000,\"homeKey\":\"Shift+H\",\"fullscreenKey\":\"F11\",\"screenshotKey\":\"Alt+F12\",\"recordKey\":\"F12\",\"screenshotDir\":\"" +
                                (data / "shots").string() + "\",\"screenshotName\":\"Game\",\"autoMapController\":true,\"configFile\":\"" + NEXUS_KBM_INI + "\",\"kbm\":{\"mouseCamera\":true,\"look\":\"toggle\",\"pointer\":true}}";
    CHECK(start(request.c_str()) == 0);
    if (!Until([] { return Has(Status(), "\"ready\":true") || Has(Status(), "\"state\":\"error\""); }, 30000) || Has(Status(), "\"state\":\"error\"")) {
        const std::string s = Status();
        if (!must && Has(s, "\"code\":\"vulkan\"")) return skip(s.c_str());
        std::printf("FAIL: the game did not start: %s\n", s.c_str());
        return 1;
    }

    // the loading screen stays until NEXUS reveals the game
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    std::string s = Status();
    CHECK(Has(s, "\"embedded\":true") && Has(s, "\"shown\":false") && Num("frames") > 0 && At(500, 700) == kOuter, "%s %06x", s.c_str(), At(500, 700));
    reveal();
    CHECK(Until([] { return At(500, 700) == kBlue; }), "the game's picture in the NEXUS window (%06x)", At(500, 700));
    CHECK(Has(Status(), "\"shown\":true") && At(5, 5) == kBlue && At(995, 995) == kBlue && At(500, 250) == 0, "from corner to corner, the square in its place");
    const double f0 = Num("frames");
    CHECK(Until([&] { return Num("frames") > f0 + 5; }), "it goes on");

    // the application's key bindings: E is A, D the stick to the right (kbm_mouse.ini)
    Key(kE, true);
    CHECK(Until([] { return At(500, 700) == kGreen; }), "A by key (%06x)", At(500, 700));
    Key(kE, false);
    CHECK(Until([] { return At(500, 700) == kBlue; }));
    Key(kD, true);
    CHECK(Until([] { return At(930, 250) == 0 && At(500, 250) == kBlue; }), "the stick by key");
    Key(kD, false);
    // the free cursor is a finger
    Button(true, 320, 250);
    CHECK(Until([] { return At(500, 700) == kRed; }), "a touch (%06x)", At(500, 700));
    Button(false, 320, 250);
    CHECK(Until([] { return At(500, 700) == kBlue; }));

    // shortcuts
    Key(kShift, true); Key(kH, true); Key(kH, false); Key(kShift, false);
    Key(kF11, true); Key(kF11, false);
    Key(kF12, true); Key(kF12, false);
    CHECK(Until([] { return Num("homePresses") == 1 && Num("fullscreenPresses") == 1 && Num("recordPresses") == 1; }) && Num("screenshots") == 0, "%s", Status().c_str());
    Key(kAlt, true); Key(kF12, true); Key(kF12, false); Key(kAlt, false);
    CHECK(Until([] { return Num("screenshots") == 1; }) && Num("recordPresses") == 1, "Alt+F12");
    screenshot();
    CHECK(Until([] { return Num("screenshots") == 2; }), "asked for by NEXUS");
    int pngs = 0;
    for (const auto& e : std::filesystem::directory_iterator(data / "shots")) {
        std::ifstream f(e.path(), std::ios::binary);
        const std::string b{std::istreambuf_iterator<char>(f), {}};
        pngs += b.size() > 100 && b.compare(1, 3, "PNG") == 0 && e.path().filename().string().rfind("Game 2", 0) == 0;
        CHECK(static_cast<unsigned char>(b[18]) == 1 && static_cast<unsigned char>(b[19]) == 0x40 && static_cast<unsigned char>(b[23]) == 180, "320 x 180");
    }
    CHECK(pngs == 2, "two files, neither over the other (%d)", pngs);

    // the console's keyboard, shown by NEXUS: the game runs on behind it, without the input
    CHECK(Dialog().empty() && Num("dialog") == -1 && answer("{\"id\":1,\"ok\":true}") == -1, "no dialog yet");
    Key(kSemicolon, true); // Y
    CHECK(Until([] { return Num("dialog") == 1; }) && Until([] { return At(500, 700) == kOuter; }), "NEXUS's window shows");
    std::string d = Dialog();
    CHECK(d == "{\"id\":1,\"kind\":\"keyboard\",\"title\":\"Your name\",\"min\":2,\"max\":8,\"password\":false,\"multiLine\":false}", "%s", d.c_str());
    char small[20];
    CHECK(dialog_(small, sizeof small) == -1, "a buffer too small for it");
    const double behind = Num("frames");
    Key(kE, true); // the key that confirms in NEXUS, still held when the game is back
    CHECK(Until([&] { return Num("frames") > behind + 10; }) && Has(Status(), "\"suspended\":false"), "the game goes on");
    CHECK(answer("{\"id\":1,\"ok\":true,\"text\":\"Z\"}") == -2 && answer("{\"id\":1,\"ok\":true,\"text\":\"123456789\"}") == -2 && answer("{") == -3 && answer("{\"id\":2,\"ok\":true,\"text\":\"Zoe\"}") == -1 && Num("dialog") == 1, "answers that do not fit");
    CHECK(answer("{\"id\":1,\"ok\":true,\"text\":\"Zo\\u00eb\"}") == 0 && Num("dialog") == -1 && Dialog().empty(), "answered");
    CHECK(Until([] { return At(500, 700) == kYellow; }), "the game has the text (%06x)", At(500, 700));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(At(500, 700) == kYellow, "the confirming press is not one in the game (%06x)", At(500, 700));
    Key(kE, false); Key(kE, true); // let go and pressed between two looks of the engine
    CHECK(Until([] { return At(500, 700) == kGreen; }, 3000), "pressed again at once, it is one (%06x)", At(500, 700));
    Key(kE, false); Key(kSemicolon, false);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    Key(kE, true);
    CHECK(Until([] { return At(500, 700) == kGreen; }), "the next one is");
    Key(kE, false);
    Key(kSemicolon, true); std::this_thread::sleep_for(std::chrono::milliseconds(80)); Key(kSemicolon, false);
    CHECK(Until([] { return Num("dialog") == 2; }) && answer("{\"id\":2,\"ok\":false}") == 0 && Until([] { return At(500, 700) == 0x808080; }), "closed without a text");
    Key(kQ, true); std::this_thread::sleep_for(std::chrono::milliseconds(80)); Key(kQ, false); // L
    CHECK(Until([] { return Num("dialog") == 3; }), "%s", Status().c_str());
    d = Dialog();
    CHECK(d == "{\"id\":3,\"kind\":\"error\",\"code\":\"0042\",\"text\":\"The boat sank.\"}" && answer("{\"id\":3,\"ok\":true}") == 0 && Until([] { return At(500, 700) == kBlue; }), "%s", d.c_str());

    // the NEXUS window changes its size; another shape gets bars
    const unsigned size[2] = {600, 500};
    xcb_configure_window(c, outer, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, size);
    xcb_flush(c);
    CHECK(Until([] { return At(5, 500) == kBlue && At(990, 500) == kBlue && At(500, 5) == 0 && At(500, 990) == 0; }), "%06x %06x", At(990, 500), At(500, 5));

    // NEXUS Home, the game paused
    suspend(1);
    CHECK(Until([] { return At(500, 500) == kOuter; }) && Has(Status(), "\"suspended\":true"), "NEXUS shows again");
    std::this_thread::sleep_for(std::chrono::milliseconds(150)); // (a picture that was on its way)
    const double f1 = Num("frames");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(Num("frames") == f1, "paused");
    suspend(0);
    focus();
    CHECK(Until([&] { return At(500, 600) == kBlue && Num("frames") > f1 + 3; }) && Has(Status(), "\"suspended\":false"), "and back");
    // ... or running on behind NEXUS, without the input
    background(1);
    CHECK(Until([] { return At(500, 500) == kOuter; }) && Has(Status(), "\"background\":true") && Has(Status(), "\"suspended\":true"));
    const double f2 = Num("frames");
    Key(kReturn, true); // Plus would end it
    CHECK(Until([&] { return Num("frames") > f2 + 10; }) && Has(Status(), "\"state\":\"running\""), "it runs on, and does not see the keyboard");
    Key(kReturn, false);
    background(0);
    CHECK(Until([] { return At(500, 600) == kBlue; }));
    CHECK(set_controllers("[{\"guid\":\"x\",\"port\":0}]") == 0 && set_controllers("{") == -2 && Has(Status(), "\"players\":{\"mapped\":[]}"));
    CHECK(Has(Status(), "\"frameTimes\":["));

    // the player ends the game
    Key(kReturn, true);
    CHECK(Until([] { return Has(Status(), "\"state\":\"stopped\""); }), "%s", Status().c_str());
    CHECK(Until([] { return At(500, 500) == kOuter && Game() == 0; }, 4000), "its picture is gone");
    int cache_files = 0;
    for (const auto& e : std::filesystem::directory_iterator(data / "independent" / "shaders", ec)) cache_files += e.path().extension() == ".pipelines" || e.path().extension() == ".shaders";
    CHECK(Has(Status(), "\"shaders\":{") && !Has(Status(), "loadStage") && std::filesystem::is_directory(data / "independent" / "shaders"), "%d files", cache_files);
    // the game starts itself over, with a word for its next run (am ExecuteProgram): still the same session
    Key(kReturn, false);
    CHECK(start(request.c_str()) == 0 && Until([] { return Has(Status(), "\"ready\":true"); }, 30000));
    reveal();
    CHECK(Until([] { return At(500, 500) == kBlue; }));
    Key(kTab, true);
    CHECK(Until([] { return At(500, 700) == kOrange; }, 10000), "%06x %s", At(500, 700), Status().c_str());
    Key(kTab, false);
    CHECK(Has(Status(), "\"state\":\"running\"") && Has(Status(), "\"shown\":true"), "%s", Status().c_str());
    const double f3 = Num("frames");
    CHECK(Until([&] { return Num("frames") > f3 + 10; }), "and plays on");
    CHECK(stop(0) == 0 && Until([] { return Has(Status(), "\"state\":\"stopped\""); }, 4000), "%s", Status().c_str());
    // again, ended by NEXUS while it plays
    CHECK(start(request.c_str()) == 0 && start(request.c_str()) == -1, "one game at a time");
    CHECK(Until([] { return Has(Status(), "\"ready\":true"); }, 30000));
    reveal();
    CHECK(Until([] { return At(500, 500) == kBlue; }));
    CHECK(stop(0) == 0 && !Has(Status(), "\"state\":\"running\"") && Until([] { return Has(Status(), "\"state\":\"stopped\""); }, 4000), "%s", Status().c_str());
    // something NEXUS does not have (R asks for a command that no service has): the game stops, and the message says what ...
    const auto report = [&] {
        std::ifstream f(data / "independent" / "reports" / (std::filesystem::path(NEXUS_GAME_NRO).stem().string() + ".txt"));
        return std::string(std::istreambuf_iterator<char>(f), {});
    };
    CHECK(start(request.c_str()) == 0 && Until([] { return Has(Status(), "\"ready\":true"); }, 30000));
    reveal();
    CHECK(Until([] { return At(500, 500) == kBlue; }) && !Has(Status(), "\"missing\""));
    Key(kC, true);
    CHECK(Until([] { return Has(Status(), "\"state\":\"error\""); }) && Has(Status(), "hid command 9999 is not implemented") && Has(Status(), "\"missing\":1"), "%s", Status().c_str());
    CHECK(Has(report(), "(the game stopped here) ") && Has(report(), "hid command 9999"), "%s", report().c_str());
    // ... or, when NEXUS asks for it, goes on: told once, though asked for in every picture
    const std::string going = request.substr(0, request.size() - 1) + ",\"keepGoing\":true}";
    CHECK(start(going.c_str()) == 0 && Until([] { return Has(Status(), "\"ready\":true"); }, 30000));
    reveal();
    CHECK(Until([] { return At(500, 500) == kBlue; }));
    Key(kC, true);
    CHECK(Until([] { return At(500, 700) == kYellow; }), "%06x %s", At(500, 700), Status().c_str());
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    Key(kC, false);
    CHECK(Num("missing") == 1 && Has(Status(), "\"missingLast\":\"hid command 9999") && Has(Status(), "\"state\":\"running\"") && report().find('\n') == report().size() - 1, "%s", Status().c_str());
    Key(kReturn, true);
    CHECK(Until([] { return Has(Status(), "\"state\":\"stopped\""); }), "%s", Status().c_str());
    Key(kReturn, false);
    // the NEXUS window closes with a game in it
    CHECK(start(request.c_str()) == 0 && Until([] { return Has(Status(), "\"ready\":true"); }, 30000));
    xcb_destroy_window(c, outer);
    xcb_flush(c);
    CHECK(Until([] { return Has(Status(), "\"state\":\"stopped\""); }), "%s", Status().c_str());
    std::filesystem::remove_all(data, ec);
    std::printf("a game inside NEXUS: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed != 0;
}
