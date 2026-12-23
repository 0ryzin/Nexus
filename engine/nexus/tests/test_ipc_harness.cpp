// SPDX-License-Identifier: GPL-3.0-or-later
// Host side of tests/test_ipc.c: a NEXUS kernel with one process and thread, NEXUS's services plus a
// test service ("nxtest"), and the two SVCs libnx's IPC headers call. A message libnx builds in the
// host "TLS" buffer is copied to the guest thread's TLS, handled by NEXUS's svcSendSyncRequest
// path (kernel/ipc.cpp), and the reply is copied back for libnx to parse.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <thread>
#include <filesystem>
#include <system_error>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>

#include "fs/storage.h"
#include "horizon/hid_layout.h"
#include "cpu/a64_interp.h"
#include "horizon/play_log.h"
#include "horizon/services.h"
#include "kernel/event.h"
#include "common/sha256.h"
#include "kernel/kernel.h"
#include "kernel/memory_state.h"
#include "audio/core.h"
#include "gpu/vk/presenter.h"
#include "gpu/vk/renderer.h"
#include "horizon/present_vk.h"
#include "host/window.h"
#include "runtime/runtime.h"
#include "shader_programs.h"

using namespace nexus;
using namespace nexus::kernel;

namespace nexus::kernel {
HandlerStatus SendSyncRequest(Kernel& k, Process& p, Thread& t, Handle h, std::string& gap, u64 at, u64 size); // ipc.cpp
}

namespace {
// "nxtest": 0 Add(u32, u32) -> u32; 1 OpenSub(u32 tag) -> object; 2 FillBuffer(u8 value) into B buffer 0
// "nxtest:sub": 0 GetTag -> u32; 1 AddTagOf(object) -> u32 (own tag + the input object's tag);
//               2 FailWithObject -> result 0x2A2 and an object that must not reach the client
class Sub final : public ServiceObject {
public:
    explicit Sub(u32 tag) : tag_(tag) {}
    const char* Name() const override { return "nxtest:sub"; }
    HandlerStatus Dispatch(CmifContext& c) override {
        switch (c.command) {
        case 0: c.Out<u32>(tag_); return HandlerStatus::Replied;
        case 1: {
            if (c.in_objects.size() != 1) return c.Gap("AddTagOf needs one input object");
            auto* o = dynamic_cast<Sub*>(c.in_objects[0].get());
            if (!o) return c.Gap("AddTagOf: input object is not a sub");
            c.Out<u32>(tag_ + o->tag_);
            return HandlerStatus::Replied;
        }
        case 2:
            c.out_objects.push_back(std::make_shared<Sub>(99));
            c.result = Result(0x2A2);
            return HandlerStatus::Replied;
        default: return HandlerStatus::NotImplemented;
        }
    }
    u32 tag_;
};
class Test final : public ServiceObject {
public:
    const char* Name() const override { return "nxtest"; }
    HandlerStatus Dispatch(CmifContext& c) override {
        switch (c.command) {
        case 0: {
            u32 a = 0, b = 0;
            if (!c.In(0, a) || !c.In(4, b)) return c.Gap("Add: short input");
            c.Out<u32>(a + b);
            return HandlerStatus::Replied;
        }
        case 1: {
            u32 tag = 0;
            if (!c.In(0, tag)) return c.Gap("OpenSub: short input");
            c.out_objects.push_back(std::make_shared<Sub>(tag));
            return HandlerStatus::Replied;
        }
        case 2: {
            u8 v = 0;
            if (!c.In(0, v) || c.request.b.empty()) return c.Gap("FillBuffer: input");
            std::string bytes(c.request.b[0].size, static_cast<char>(v));
            size_t n = 0;
            if (!c.WriteOutBuffer(0, bytes.data(), bytes.size(), &n)) return c.Gap("FillBuffer: not writable");
            return HandlerStatus::Replied;
        }
        default: return HandlerStatus::NotImplemented;
        }
    }
};

// A Vulkan renderer for the draw test, where the machine has a Vulkan device (else draws stay gaps)
std::unique_ptr<gpu::vk::Device> g_vk_device;
std::unique_ptr<gpu::vk::VulkanRenderer> g_vk_renderer;
// NEXUS_IPC_WINDOW=1: every frame vi shows also goes to a 64x16 host window through the presenter,
// and the window's pixels are read back and compared with the frame (the guest-to-screen path)
std::unique_ptr<host::Window> g_window;
std::unique_ptr<gpu::vk::Presenter> g_presenter;
u64 g_window_frames = 0, g_window_bad = 0;
std::string g_window_error;

void ShowInWindow(const horizon::PresentedFrame& f) {
    gpu::vk::GuestFrame gf = horizon::ForDisplay(f, g_vk_renderer.get()); // the way games' frames take
    std::vector<u8> want;
    u32 w = 0, h = 0;
    std::string why;
    if (!gpu::vk::ConvertFrame(horizon::WithPixels(f), want, w, h, why)) { g_window_error = why; ++g_window_bad; return; }
    // the window system shows a presented image a moment later (FIFO), so present again and read
    // back until it shows (at most about a second)
    std::string last;
    for (int attempt = 0; attempt < 50; ++attempt) {
        if (attempt % 10 == 0)
            if (std::string e = g_presenter->Present(attempt < 20 ? gf : horizon::WithPixels(f)); !e.empty()) { g_window_error = e; ++g_window_bad; return; }
        g_window->Poll();
        std::vector<u32> got;
        u32 gw = 0, gh = 0;
        last.clear();
        if (w != 64 || h != 16 || !g_window->ReadPixels(got, gw, gh) || gw != w || gh != h) last = "window size or readback";
        for (u32 i = 0; last.empty() && i < w * h; ++i) {
            const u32 px = (u32(want[i * 4]) << 16) | (u32(want[i * 4 + 1]) << 8) | want[i * 4 + 2];
            if ((got[i] & 0xFFFFFF) != px) {
                char m[160];
                std::snprintf(m, sizeof m, "window pixel %u is %06X, the frame's is %06X (format %u layout %u)", i, got[i] & 0xFFFFFF, px, f.format, f.layout);
                last = m;
            }
        }
        if (last.empty()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (!last.empty()) { g_window_error = last; ++g_window_bad; return; }
    ++g_window_frames;
}

struct World;
struct World {
    std::vector<horizon::Dialog> dialogs;
    Kernel k;
    std::shared_ptr<Process> p;
    std::shared_ptr<Thread> t;
    alignas(16) u8 tls[kIpcBufferSize] = {};
    std::string gap;
    u64 buffer = 0;
    std::filesystem::path dir;
    std::shared_ptr<horizon::HostConfig> cfg;
    std::vector<horizon::PresentedFrame> frames; // what vi showed
    audio::CaptureSink* audio_sink = nullptr;     // what the audio core sent to the host
    World() {
        // a private scratch folder for the SD card and save data
        dir = std::filesystem::temp_directory_path() / ("nexus-ipc-test-" + std::to_string(reinterpret_cast<uintptr_t>(this)));
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir, ec);
        cfg = std::make_shared<horizon::HostConfig>();
        cfg->time_zone = std::getenv("NEXUS_TEST_ZONE") ? std::getenv("NEXUS_TEST_ZONE") : "UTC";
        cfg->user_image.assign(1234, 0x5A); // (the user's own picture)
        cfg->user_image[0] = cfg->user_image[2] = 0xFF;
        cfg->user_image[1] = 0xD8;
        cfg->sd_root = (dir / "sd").string();
        cfg->save_root = (dir / "save").string();
        std::vector<u8> rom(0x3000);
        for (size_t i = 0; i < rom.size(); ++i) rom[i] = static_cast<u8>(i * 13 + 5);
        auto rom_storage = std::make_shared<fs::MemoryStorage>(std::move(rom));
        cfg->romfs = [rom_storage](u64 program_id) -> fs::StoragePtr { return program_id == 0x0100000000001234ull ? rom_storage : nullptr; };
        {
            auto sink = std::make_unique<audio::CaptureSink>();
            audio_sink = sink.get();
            cfg->audio = std::make_shared<audio::AudioCore>(std::move(sink));
        }
        // what test_services.c expects
        cfg->add_ons = {0x0100000000001005ull, 0x0100000000001001ull, 0x0100000000003001ull}; // (the last is another application's)
        cfg->data_content = [](u64 id) -> fs::StoragePtr { return id == 0x0100000000001005ull ? std::make_shared<fs::MemoryStorage>(std::vector<u8>(0x105, 5)) : nullptr; };
        cfg->shared_font = [](int t) { return t == 2 ? std::vector<u8>{} : std::vector<u8>(0x100 + static_cast<size_t>(t), static_cast<u8>(0x40 + t)); };
        // a Mii database with two characters, written by the application's own code (app/mii.go buildMiiDatabase)
        const std::string miis =
            "4e4644420c404001880113080804178c0001696d6a6a821400000020647244445a006f00eb00000000000000000000000000"
            "000000112233445546778899aabbccddeefff41fc8d603ff9826b44249505762c028d0c66c67e5717011013852a092751368"
            "50006c0061007900650072002000540077006f00ffeeddccbbaa498897665544332211004316c8d6";
        cfg->mii_database.assign(0x1A98, 0);
        auto hex = [&](const std::string& h, size_t at) { for (size_t i = 0; i < h.size(); i += 2) cfg->mii_database[at + i / 2] = static_cast<u8>(std::stoi(h.substr(i, 2), nullptr, 16)); };
        hex(miis, 0);
        hex("0102a40a", 0x1A94);
        cfg->album_root = (dir / "album").string();
        cfg->play_log = std::make_shared<horizon::PlayLog>();
        const u64 other[2] = {7, 8};
        cfg->play_log->Launched(0x0100000000001234ull, cfg->user_id, 1700000040);
        cfg->play_log->Launched(0x0100000000001234ull, cfg->user_id, 1700000100);
        cfg->play_log->Played(0x0100000000001234ull, cfg->user_id, 125'000'000'000, 1700000220);
        cfg->play_log->Launched(0x0100000000001234ull, other, 1700000400);
        cfg->play_log->Played(0x0100000000001234ull, other, 60'000'000'000, 1700000460);
        cfg->control.resize(0x4000);
        std::memcpy(cfg->control.data() + 0x3060, "3.2.1", 6);
        cfg->present = [this](const horizon::PresentedFrame& f) {
            if (g_presenter) ShowInWindow(f); // first: reading the pixels makes the renderer write them back
            f.Data();                         // (read now: the memory changes later)
            frames.push_back(f);
            frames.back().memory = nullptr;
        };
        std::string why;
        gpu::vk::DeviceOptions dopt;
        if (const char* e = std::getenv("NEXUS_IPC_WINDOW"); e && *e == '1') {
            g_window = host::Window::Create("NEXUS test_ipc", 64, 16, why);
            if (!g_window) { std::fprintf(stderr, "NEXUS_IPC_WINDOW: %s\n", why.c_str()); std::exit(1); }
            dopt.instance_extensions = host::Window::VulkanExtensions();
            dopt.swapchain = true;
        }
        g_vk_device = gpu::vk::Device::Create(dopt, why);
        if (g_window && !g_vk_device) { std::fprintf(stderr, "NEXUS_IPC_WINDOW: %s\n", why.c_str()); std::exit(1); }
        if (g_window) {
            g_presenter = gpu::vk::Presenter::Create(*g_vk_device, *g_window, why);
            if (!g_presenter) { std::fprintf(stderr, "NEXUS_IPC_WINDOW: %s\n", why.c_str()); std::exit(1); }
        }
        if (g_vk_device) {
            g_vk_renderer = std::make_unique<gpu::vk::VulkanRenderer>(*g_vk_device);
            cfg->renderer = g_vk_renderer.get();
        }
        if (const char* e = std::getenv("NEXUS_GPU_THREAD"); e && *e == '1') { // the GPU on its own thread
            cfg->gpu_thread = true;
            k.idler = [this](u64 until) { if (k.host_work) k.WaitForPost(std::chrono::milliseconds(20)); return until; };
        }
        horizon::RegisterServices(k, cfg);
        k.RegisterService("nxtest", [] { return std::make_shared<Test>(); });
        const Layout l = runtime::Runtime::DefaultLayout39();
        Capabilities caps;
        caps.allowed_svcs.set();
        p = k.CreateProcess("ipc-test", l, caps, 0x0100000000001234ull, 64u << 20);
        k.MapNew(*p, l.stack.base, 0x10000, kernel::memstate::Stack, mem::PermRW);
        buffer = l.heap.base;
        k.MapNew(*p, buffer, 0x100000, kernel::memstate::Normal, mem::PermRW);
        k.MapNew(*p, l.heap.base + 0x200000, 0x40000, kernel::memstate::Normal, mem::PermRW); // lent by nx_transfer_memory
        k.MapNew(*p, l.heap.base + 0x280000, 0x80000, kernel::memstate::Normal, mem::PermRW); // lent by nx_transfer_memory_at
        k.MapNew(*p, l.heap.base + 0x300000, 0x400000, kernel::memstate::Normal, mem::PermRW); // a picture, a module
        Handle h = 0;
        k.CreateThread(*p, l.code.base, 0, l.stack.base + 0x10000, 44, 0, &t, &h);
    }
};
World* g;
} // namespace

extern "C" {
void* armGetTls(void) { return g->tls; }
// NEXUS_GPU_THREAD=1: what a request queued is done when it returns, so that the tests can look at it.
static void SettleGpu() {
    if (!g->cfg->gpu_thread) return;
    while (g->k.host_work) std::this_thread::sleep_for(std::chrono::microseconds(50));
    g->k.AdvanceTime(0); // events it posted
}
int nx_gpu_thread(void) { return g->cfg->gpu_thread ? 1 : 0; }
u32 svcSendSyncRequest(Handle session) {
    struct After { ~After() { SettleGpu(); } } after;
    g->p->memory->Write(g->t->tls_address, g->tls, sizeof g->tls);
    g->gap.clear();
    if (SendSyncRequest(g->k, *g->p, *g->t, session, g->gap, 0, 0) == HandlerStatus::NotImplemented) {
        std::printf("  (NEXUS gap: %s)\n", g->gap.c_str());
        return 0xF601; // reported by the test as a failure
    }
    g->p->memory->Read(g->t->tls_address, g->tls, sizeof g->tls);
    return static_cast<u32>(g->t->context.x[0]);
}
u32 svcCloseHandle(Handle h) { return g->p->handles.Close(h).raw(); }
Handle nx_connect_sm(void) { return g->k.AddSessionHandle(*g->p, g->k.FindNamedPort("sm:")()); }
u64 nx_buffer(void) { return g->buffer; }
static u64 Runtime_heap() { return g->buffer; }
void nx_read(u64 addr, void* dst, size_t n) { g->p->memory->Read(addr, dst, n); }
u64 nx_process_id(void) { return g->p->process_id; }
void nx_write(u64 addr, const void* src, size_t n) { g->p->memory->Write(addr, src, n); }
// host view of the scratch folder, for checks the guest cannot make (what is on disk)
int nx_host_exists(const char* rel) { std::error_code ec; return std::filesystem::exists(g->dir / rel, ec) ? 1 : 0; }
int nx_host_rename(const char* a, const char* b) { std::error_code ec; std::filesystem::rename(g->dir / a, g->dir / b, ec); return ec ? 0 : 1; }
int nx_host_mkdir(const char* rel) { std::error_code ec; return std::filesystem::create_directories(g->dir / rel, ec) ? 1 : 0; }
int nx_host_count(const char* rel) {
    std::error_code ec;
    int n = 0;
    for (auto it = std::filesystem::recursive_directory_iterator(g->dir / rel, ec); !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) ++n;
    return n;
}
// HID: NEXUS's layout constants (in the order test_hid.c lists them), shared memory contents,
// emulated time
u64 nx_hid_const(int i) {
    namespace L = horizon::hidlayout;
    const u64 v[] = {L::kSize, L::kNpad, L::kNpadEntrySize, L::kStyleSet, L::kJoyAssignmentMode, L::kFullKeyColor, L::kJoyColor,
                     L::kFullKeyLifo, L::kHandheldLifo, L::kJoyDualLifo, L::kJoyLeftLifo, L::kJoyRightLifo, L::kPalmaLifo, L::kSystemExtLifo,
                     L::kDeviceType, L::kSystemProperties, L::kBatteryLevel, L::kLifoHeaderSize, L::kAtomicStateSize, L::kLifoEntries,
                     L::kStyleFullKey, L::kStyleHandheld, L::kDeviceFullKey, L::kDeviceHandheldLeft, L::kDeviceHandheldRight,
                     L::kStyleJoyDual, L::kStyleJoyLeft, L::kStyleJoyRight, L::kDeviceJoyLeft, L::kDeviceJoyRight, L::kSixAxisLifos, L::kSixAxisLifoSize, L::kSixAxisStateSize, L::kTouch, L::kTouchStateSize};
    return i >= 0 && i < static_cast<int>(sizeof v / sizeof v[0]) ? v[i] : ~0ull;
}
int nx_shared_read(u32 handle, u64 off, void* dst, size_t n) {
    auto shm = g->p->handles.GetAs<kernel::SharedMemory>(handle);
    if (!shm || off + n > shm->block->size()) return 0;
    std::memcpy(dst, shm->block->data() + off, n);
    return 1;
}
int nx_event_signaled(u32 handle) {
    auto e = g->p->handles.GetAs<kernel::ReadableEvent>(handle);
    return e && e->signaled ? 1 : 0;
}
void nx_event_clear(u32 handle) {
    if (auto e = g->p->handles.GetAs<kernel::ReadableEvent>(handle)) e->signaled = false;
}
// The display's shown frames: count, and the n-th one's description and first bytes.
unsigned nx_frame_format(unsigned long long i) { return i < g->frames.size() ? g->frames[static_cast<size_t>(i)].format : ~0u; }
const void* nx_mii_slot(int i) { return g->cfg->mii_database.data() + 4 + 0x44 * i; }
u64 nx_frame_count(void) { return g->frames.size(); }
int nx_has_renderer(void) { return g_vk_renderer ? 1 : 0; }
const char* nx_renderer_device(void) { return g_vk_device ? g_vk_device->caps().device_name.c_str() : ""; }
size_t nx_program(int which, u8* out, size_t cap) {
    const std::vector<unsigned char> p = which == 0 ? shader_programs::Vertex() : shader_programs::Pixel();
    if (p.size() > cap) return 0;
    std::memcpy(out, p.data(), p.size());
    return p.size();
}
int nx_frame(u64 i, u64* layer, u32* w, u32* h, u32* layout, u32* pitch, u8* first, size_t n) {
    if (i >= g->frames.size()) return 0;
    const auto& f = g->frames[i];
    *layer = f.layer; *w = f.width; *h = f.height; *layout = f.layout; *pitch = f.pitch;
    if (f.Data().size() < n) return 0;
    std::memcpy(first, f.Data().data(), n);
    return 1;
}
void nx_advance_ms(u64 ms) { g->k.AdvanceTime(ms * 19200); SettleGpu(); }
size_t nx_audio_take(i16* out, size_t max_samples) {
    std::vector<i16> got;
    g->audio_sink->Take(got);
    const size_t n = std::min(got.size(), max_samples);
    if (n) std::memcpy(out, got.data(), n * 2);
    return n;
}
void nx_set_docked(int docked) { g->cfg->docked = docked != 0; }
void nx_set_input(u64 buttons, i32 lx, i32 ly) {
    g->cfg->input = [buttons, lx, ly](u64& b, i32 st[4]) { b = buttons; st[0] = lx; st[1] = ly; st[2] = st[3] = 0; };
}
// Several players' controllers (tests/test_hid.c): the frame hid reads from now on.
static input::Frame g_players;
static input::Rumble g_rumbled[8][2];
void nx_players_on(int on) {
    if (!on) { g->cfg->controllers = nullptr; g->cfg->rumble = nullptr; return; }
    g_players = {};
    g->cfg->controllers = [](input::Frame& f) { f = g_players; };
    g->cfg->rumble = [](u32 p, bool right, const input::Rumble& r) { g_rumbled[p][right] = r; };
}
void nx_player(int p, int connected, int kind, u64 buttons, const i32* sticks) {
    input::PadState& s = g_players.pads[p];
    s.connected = connected != 0;
    s.kind = static_cast<input::PadKind>(kind);
    s.buttons = buttons;
    for (int i = 0; i < 4; ++i) s.sticks[i] = sticks ? sticks[i] : 0;
}
void nx_motion(int p, int half, const float* accel, const float* gyro) {
    input::Motion& m = g_players.pads[p].motion[half];
    m.present = true;
    for (int i = 0; i < 3; ++i) { m.accel[i] = accel[i]; m.gyro[i] = gyro[i]; }
}
void nx_touch(int n, const u32* id_x_y) {
    g_players.touches.clear();
    for (int i = 0; i < n; ++i) g_players.touches.push_back({id_x_y[i * 3], id_x_y[i * 3 + 1], id_x_y[i * 3 + 2]});
}
void nx_rumbled(int p, int right, float* out) { std::memcpy(out, &g_rumbled[p][right], 16); }
void nx_present_as(int how) { g->cfg->present_as = static_cast<input::Present>(how); }
// A transfer memory object over heap memory, as svcCreateTransferMemory makes it (the SVC itself is
// checked by the guest kernel test): the source is locked until the object goes away.
u32 nx_transfer_memory_at(u64 heap_offset, u64 size) {
    auto tm = std::make_shared<kernel::TransferMemory>();
    tm->owner = g->p;
    tm->address = Runtime_heap() + heap_offset;
    tm->size = size;
    tm->state = kernel::memstate::Normal;
    g->p->memory->Retag(tm->address, size, kernel::memstate::TagOf(kernel::memstate::Normal, kernel::memstate::AttrLocked));
    g->p->memory->Protect(tm->address, size, mem::PermNone);
    Handle h = 0;
    g->p->handles.Add(tm, &h);
    return h;
}
u32 nx_transfer_memory(u64 size) { return nx_transfer_memory_at(0x200000, size); }
u64 nx_heap(void) { return Runtime_heap(); }
// Code memory over heap memory, as svcCreateCodeMemory makes it.
u32 nx_code_memory(u64 heap_offset, u64 size) {
    auto cm = std::make_shared<kernel::CodeMemory>();
    cm->owner = g->p;
    cm->address = Runtime_heap() + heap_offset;
    cm->size = size;
    g->p->memory->Retag(cm->address, size, kernel::memstate::TagOf(kernel::memstate::Normal, kernel::memstate::AttrLocked));
    g->p->memory->Protect(cm->address, size, mem::PermNone);
    Handle h = 0;
    g->p->handles.Add(cm, &h);
    return h;
}
// The test plug-in for jit:u, into the heap: its size, 0 when it was not built.
size_t nx_jit_plugin(u64 heap_offset) {
    std::ifstream f("guest/jit_plugin.nro", std::ios::binary);
    const std::vector<char> b((std::istreambuf_iterator<char>(f)), {});
    if (!b.empty() && g->p->memory->Write(Runtime_heap() + heap_offset, b.data(), b.size()) != MemFault::None) return 0;
    return b.size();
}
// Calls a function of the emulated program: its result, or a number no function of the tests has.
u64 nx_call(u64 function) {
    cpu::Interpreter i(*g->p->memory);
    i.state().pc = function;
    i.state().x[30] = 0x10; // (nothing is there)
    const auto h = i.Run(1000);
    return h.reason == cpu::Halt::MemoryFault && h.addr == 0x10 ? i.state().x[0] : ~u64{0};
}
int nx_mapping(u64 addr, u32* perm, u32* state) {
    const auto r = g->p->memory->QueryRegion(addr);
    *perm = r.perm;
    *state = r.tag & 0xFF;
    return r.mapped;
}
void nx_sha256(const void* p, size_t n, u8 out[32]) { const auto h = Sha256::Hash({static_cast<const u8*>(p), n}); std::memcpy(out, h.data(), 32); }
void nx_dialogs(int on) {
    g->dialogs.clear();
    if (on) g->cfg->dialog = [](horizon::Dialog d) { g->dialogs.push_back(std::move(d)); };
    else g->cfg->dialog = nullptr;
}
int nx_dialog(char* text, size_t n) {
    if (g->dialogs.empty()) return 0;
    const auto& d = g->dialogs.back();
    std::snprintf(text, n, "%s|%s|%u", d.header.c_str(), d.text.c_str(), d.max);
    return d.kind == horizon::Dialog::Keyboard ? 1 : 2;
}
void nx_answer(int ok, const char* text) { // from another thread, as a front end would
    if (g->dialogs.empty()) return;
    std::thread([ok, t = std::string(text)] { g->dialogs.back().answer({ok != 0, t}); }).join();
}
int nx_next_program(char* left, size_t n) { // what ExecuteProgram asked for, and the last storage left for it
    if (n) std::snprintf(left, n, "%s", g->cfg->next_channel.empty() ? "" : reinterpret_cast<const char*>(g->cfg->next_channel.back().data()));
    return g->cfg->next_program;
}
int nx_dialog_closed(void) { return !g->dialogs.empty() && g->dialogs.back().closed->load(); }
void nx_go_on(void) { g->p->exit_requested = false; }
int nx_exit_requested(void) { return g->p->exit_requested ? 1 : 0; }
int nx_service_tests(void); // test_services.c
int nx_opus_tests(void); // test_opus.c
int nx_ipc_tests(void); // test_ipc.c
int nx_fsp_tests(void); // test_fsp.c
int nx_boot_tests(void); // test_boot.c
int nx_hid_tests(void);  // test_hid.c
int nx_nv_tests(void);   // test_nv.c
int nx_vi_tests(void);   // test_vi.c
int nx_draw_tests(void); // test_draw.c
int nx_audout_tests(void); // test_audout.c
int nx_audren_tests(void); // test_audren_ipc.c
}

int main() {
    World w;
    g = &w;
    const int a = nx_ipc_tests();
    int b = nx_fsp_tests() | nx_boot_tests() | nx_hid_tests() | nx_nv_tests() | nx_vi_tests() | nx_draw_tests() | nx_audout_tests() | nx_audren_tests() | nx_service_tests() | nx_opus_tests();
    if (g_window) {
        const bool ok = g_window_bad == 0 && g_window_frames >= 2 && g_window_frames == w.frames.size();
        std::printf("%s: window: %llu of %zu frames shown and read back exactly%s%s\n", ok ? "ok" : "FAIL",
                    (unsigned long long)g_window_frames, w.frames.size(), g_window_error.empty() ? "" : "; ", g_window_error.c_str());
        if (!ok) b = 1;
        g_presenter.reset();
    }
    std::error_code ec;
    std::filesystem::remove_all(w.dir, ec);
    return a | b;
}
