// SPDX-License-Identifier: GPL-3.0-or-later
// nexus_run: runs a guest program on NEXUS's own CPU, kernel and services, with no upstream-derived
// code involved: an NRO file, an ExeFS directory (main.npdm + NSO modules), or packaged content
// (.nca, .nsp, .xci) decrypted with the user's own keys file (--keys prod.keys, optionally
// --title-keys title.keys). Prints the guest's debug output (svcOutputDebugString) and why the run
// ended. Keys are only read, never printed.
// Usage: nexus_run <file.nro | exefs-dir | file.nca/.nsp/.xci> [--keys F] [--title-keys F] [--extra UPDATE-OR-ADDON]... [--firmware DIR] [--sd DIR] [--saves DIR] [--trace] [--stats]
//                  [--seed N] [--max-instructions N] [--aarch32] [--jit] [--sd DIR] [--saves DIR]
//                  [--vulkan] [--frames DIR]
// --vulkan draws with NEXUS's Vulkan renderer (NEXUS_VK_DEVICE picks a device by name); without it
// the first draw stops the run with a gap. --window shows the frames the display presents in a host
// window (XCB or Win32; closing it ends the run). --frames writes each frame the display shows to DIR as
// a PPM image (RGBA/BGRA 8-bit buffers, pitch or block-linear), on this computer only.
// (--aarch32 applies to NROs; an ExeFS takes the execution state from its NPDM.)
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <iterator>
#include <vector>

#include "gpu/block_linear.h"
#include "audio/core.h"
#include "gpu/vk/disk_cache.h"
#include "gpu/vk/presenter.h"
#include "gpu/vk/renderer.h"
#include "horizon/present_vk.h"
#include "host/window.h"
#include "runtime/runtime.h"

namespace {

// One presented buffer as a PPM image: Android pixel formats 1 (RGBA_8888), 2 (RGBX_8888) and 5
// (BGRA_8888); NvLayout 1 (pitch) and 3 (block-linear, the buffer's block height). Others are
// reported and skipped.
void WriteFrame(const std::string& dir, const nexus::horizon::PresentedFrame& f) {
    if ((f.format != 1 && f.format != 2 && f.format != 4 && f.format != 5) || (f.layout != 1 && f.layout != 3) || f.Data().empty()) {
        std::fprintf(stderr, "nexus_run: frame %llu not written (format %u, layout %u)\n", (unsigned long long)f.frame, f.format, f.layout);
        return;
    }
    const nexus::u32 bpp = f.format == 4 ? 2 : 4; // (4: RGB_565)
    const nexus::gpu::BlockLinear bl{f.pitch ? f.pitch : f.width * bpp, f.height, 1, f.block_height_log2, 0};
    std::string out = "P6\n" + std::to_string(f.width) + " " + std::to_string(f.height) + "\n255\n";
    for (nexus::u32 y = 0; y < f.height; ++y)
        for (nexus::u32 x = 0; x < f.width; ++x) {
            const nexus::u64 o = f.layout == 3 ? bl.Offset(x * bpp, y) : nexus::u64{y} * f.pitch + x * bpp;
            if (o + bpp > f.Data().size()) { out.append(3, '\0'); continue; }
            const nexus::u8* p = &f.Data()[o];
            if (f.format == 4) { const nexus::u32 v = p[0] | p[1] << 8; out += char(v >> 11 << 3); out += char((v >> 5 & 63) << 2); out += char((v & 31) << 3); }
            else if (f.format == 5) { out += char(p[2]); out += char(p[1]); out += char(p[0]); }
            else { out += char(p[0]); out += char(p[1]); out += char(p[2]); }
        }
    const std::string path = dir + "/frame_" + std::to_string(f.frame) + ".ppm";
    std::ofstream(path, std::ios::binary).write(out.data(), static_cast<std::streamsize>(out.size()));
}

} // namespace

int main(int argc, char** argv) {
    bool aarch32 = false;
    if (argc < 2) {
        std::fprintf(stderr, "usage: nexus_run <file.nro | exefs-dir | file.nca/.nsp/.xci> [--keys F] [--title-keys F] [--extra UPDATE-OR-ADDON]... [--firmware DIR] [--sd DIR] [--saves DIR] [--trace] [--stats] [--seed N] [--max-instructions N] [--aarch32] [--jit] [--core-threads] [--gpu-thread] [--keep-going] [--vulkan] [--frames DIR] [--frame-every N] [--press BUTTONS@FRAME]... [--window]\n");
        return 2;
    }
    bool trace = false, stats = false, vulkan = false, show = false;
    std::string frames_dir;
    unsigned long long every = 1, shown = 0;
    std::vector<std::pair<nexus::u64, unsigned long long>> presses; // held for 12 frames each
    std::string keys_path, title_keys_path, firmware_dir;
    std::vector<std::string> extra_paths;
    nexus::runtime::LaunchOptions opt;
    unsigned long long max = 0; // (a guard against programs that never end)
    for (int i = 2; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--trace")) trace = true;
        else if (!std::strcmp(argv[i], "--stats")) stats = true;
        else if (!std::strcmp(argv[i], "--seed") && i + 1 < argc) opt.random_seed = std::strtoull(argv[++i], nullptr, 0);
        else if (!std::strcmp(argv[i], "--max-instructions") && i + 1 < argc) max = std::strtoull(argv[++i], nullptr, 0);
        else if (!std::strcmp(argv[i], "--aarch32")) aarch32 = true;
        else if (!std::strcmp(argv[i], "--jit")) opt.use_jit = true;
        else if (!std::strcmp(argv[i], "--core-threads")) opt.core_threads = true;
        else if (!std::strcmp(argv[i], "--gpu-thread")) opt.gpu_thread = true;
        else if (!std::strcmp(argv[i], "--keep-going")) opt.keep_going = true;
        else if (!std::strcmp(argv[i], "--keys") && i + 1 < argc) keys_path = argv[++i];
        else if (!std::strcmp(argv[i], "--sd") && i + 1 < argc) opt.sd_root = argv[++i];
        else if (!std::strcmp(argv[i], "--saves") && i + 1 < argc) opt.save_root = argv[++i];
        else if (!std::strcmp(argv[i], "--title-keys") && i + 1 < argc) title_keys_path = argv[++i];
        else if (!std::strcmp(argv[i], "--extra") && i + 1 < argc) extra_paths.push_back(argv[++i]);
        else if (!std::strcmp(argv[i], "--firmware") && i + 1 < argc) firmware_dir = argv[++i];
        else if (!std::strcmp(argv[i], "--vulkan")) vulkan = true;
        else if (!std::strcmp(argv[i], "--frames") && i + 1 < argc) frames_dir = argv[++i];
        else if (!std::strcmp(argv[i], "--frame-every") && i + 1 < argc) every = std::max(1ull, std::strtoull(argv[++i], nullptr, 0));
        else if (!std::strcmp(argv[i], "--press") && i + 1 < argc) {
            char* at = nullptr;
            const nexus::u64 buttons = std::strtoull(argv[++i], &at, 0);
            presses.emplace_back(buttons, *at == '@' ? std::strtoull(at + 1, nullptr, 0) : 0);
        }
        else if (!std::strcmp(argv[i], "--window")) show = true;
    }
    // With a host thread for each core, what waits by spinning counts for as long as the other threads take.
    if (!max) max = opt.core_threads ? 20'000'000'000ull : 2'000'000'000ull;
    // --window: the frames the display shows, in a host window (gpu/vk/presenter.h). Closing the
    // window ends the run at once (the runtime has no way to stop a guest from outside yet).
    std::unique_ptr<nexus::host::Window> window;
    if (show) {
        std::string why;
        window = nexus::host::Window::Create("NEXUS", 1280, 720, why);
        if (!window) { std::fprintf(stderr, "--window: %s\n", why.c_str()); return 2; }
    }
    std::unique_ptr<nexus::gpu::vk::Device> device;
    std::unique_ptr<nexus::gpu::vk::VulkanRenderer> renderer;
    if (vulkan || show) {
        std::string why;
        nexus::gpu::vk::DeviceOptions dopt;
        if (const char* e = std::getenv("NEXUS_VK_DEVICE")) dopt.prefer = e;
        if (show) {
            dopt.instance_extensions = nexus::host::Window::VulkanExtensions();
            dopt.swapchain = true;
        }
        device = nexus::gpu::vk::Device::Create(dopt, why);
        if (!device) { std::fprintf(stderr, "--vulkan: %s\n", why.c_str()); return 2; }
        const auto& caps = device->caps();
        std::fprintf(stderr, "nexus_run: Vulkan device %s (%s)%s\n", caps.device_name.c_str(), caps.driver_name.c_str(),
                     caps.cpu ? ", a software rasteriser" : "");
        if (vulkan) {
            renderer = std::make_unique<nexus::gpu::vk::VulkanRenderer>(*device);
            opt.renderer = renderer.get();
            opt.shader_cache = nexus::gpu::vk::DiskCache(*device).shaders(); // compiled for this device; not kept on disk
        }
    }
    std::unique_ptr<nexus::gpu::vk::Presenter> presenter;
    if (show) {
        std::string why;
        presenter = nexus::gpu::vk::Presenter::Create(*device, *window, why);
        if (!presenter) { std::fprintf(stderr, "--window: %s\n", why.c_str()); return 2; }
    }
    // guest audio to the host's default output (NEXUS_AUDIO=none: silent; audio/sink.h)
    {
        std::string why;
        auto sink = nexus::audio::OpenDefaultSink(why);
        std::fprintf(stderr, "nexus_run: audio to %s%s%s\n", sink->Name(), why.empty() ? "" : " - ", why.c_str());
        opt.audio = std::make_shared<nexus::audio::AudioCore>(std::move(sink));
    }
    if (!frames_dir.empty()) std::filesystem::create_directories(frames_dir);
    // A press's frame counts new pictures, and refreshes of the display too once there was none for a second (programs that
    // draw only when something happens).
    nexus::kernel::Kernel* clock = nullptr;
    struct { unsigned long long pictures = 0, idle = 0; nexus::u64 since = 0; } still;
    if (!presses.empty()) opt.input = [&presses, shown_now = &shown, &clock, &still](nexus::u64& buttons, nexus::i32 sticks[4]) {
        constexpr nexus::u64 kSecond = 19'200'000, kRefresh = kSecond / 60;
        const nexus::u64 now = clock ? clock->Ticks() : 0;
        if (still.pictures != *shown_now || !*shown_now) { still.pictures = *shown_now; still.since = now; }
        else while (now > still.since + kSecond) { ++still.idle; still.since += kRefresh; }
        const unsigned long long shown = *shown_now + still.idle;
        buttons = 0;
        for (int k = 0; k < 4; ++k) sticks[k] = 0;
        for (const auto& [b, at] : presses) if (shown >= at && shown < at + 12) buttons |= b;
    };
    if (!frames_dir.empty() || show || !presses.empty()) {
        opt.present = [frames_dir, every, &shown, &presenter, &renderer, &window](const nexus::horizon::PresentedFrame& f) {
            if (!frames_dir.empty() && shown % every == 0) WriteFrame(frames_dir, f);
            ++shown;
            if (!presenter) return;
            static std::string last;
            if (std::string e = presenter->Present(nexus::horizon::ForDisplay(f, renderer.get())); !e.empty() && e != last) { std::fprintf(stderr, "nexus_run: %s\n", e.c_str()); last = e; }
            if (!window->Poll()) {
                std::fprintf(stderr, "nexus_run: window closed after %llu frames\n", (unsigned long long)presenter->presented());
                std::fflush(stdout);
                std::fflush(stderr);
                std::_Exit(0);
            }
        };
    }
    auto read = [](const std::filesystem::path& p, std::vector<nexus::u8>& out) {
        std::ifstream f(p, std::ios::binary);
        if (!f) return false;
        out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        return true;
    };
    const bool exefs = std::filesystem::is_directory(argv[1]);
    std::string ext = std::filesystem::path(argv[1]).extension().string();
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const bool content = ext == ".nca" || ext == ".nsp" || ext == ".xci" || ext == ".nsz" || ext == ".xcz" || ext == ".nup";
    std::vector<nexus::u8> bytes;
    std::map<std::string, std::vector<nexus::u8>> files;
    if (exefs) {
        for (const auto& e : std::filesystem::directory_iterator(argv[1]))
            if (e.is_regular_file() && !read(e.path(), files[e.path().filename().string()])) { std::fprintf(stderr, "cannot read %s\n", e.path().string().c_str()); return 2; }
    } else if (!content && !read(argv[1], bytes)) {
        std::fprintf(stderr, "cannot open %s\n", argv[1]);
        return 2;
    }
    nexus::u32 program = 0;
    std::string homebrew; // an NRO on the SD card that another one started
    for (bool restart = false;;) { // the program, and after it the one it asks for (am ExecuteProgram)
    if (restart && renderer) {
        renderer = std::make_unique<nexus::gpu::vk::VulkanRenderer>(*device);
        opt.renderer = renderer.get();
    }
    clock = nullptr;
    nexus::runtime::Runtime rt(opt);
    clock = &rt.kernel();
    still.since = 0;
    rt.kernel().on_debug_output = [](const nexus::kernel::Process&, std::string_view s) {
        std::fwrite(s.data(), 1, s.size(), stdout);
        std::fflush(stdout);
    };
    rt.kernel().on_notice = [](std::string_view s) { std::fprintf(stderr, "nexus_run: notice: %.*s\n", (int)s.size(), s.data()); };
    if (trace) rt.kernel().on_trace = [](std::string_view s) { std::fprintf(stderr, "[trace] %.*s\n", (int)s.size(), s.data()); };
    nexus::fs::KeySet keys;
    if (content) {
        std::vector<nexus::u8> text;
        if (ext == ".nup" && keys_path.empty()) text.clear(); // (not encrypted)
        else if (keys_path.empty() || !read(keys_path, text)) { std::fprintf(stderr, "packaged content needs the user's keys file (--keys)\n"); return 2; }
        if (std::string e = keys.LoadText(std::string(text.begin(), text.end())); !e.empty()) { std::fprintf(stderr, "keys file: %s\n", e.c_str()); return 2; }
        if (!title_keys_path.empty()) {
            if (!read(title_keys_path, text)) { std::fprintf(stderr, "cannot read %s\n", title_keys_path.c_str()); return 2; }
            if (std::string e = keys.LoadTitleKeysText(std::string(text.begin(), text.end())); !e.empty()) { std::fprintf(stderr, "title keys file: %s\n", e.c_str()); return 2; }
        }
    }
    std::string load_error;
    if (content) {
        if (!firmware_dir.empty()) std::fprintf(stderr, "nexus_run: %zu firmware archives\n", rt.UseFirmware(firmware_dir, keys));
        std::vector<nexus::fs::StoragePtr> extra;
        for (const auto& p : extra_paths) extra.push_back(nexus::fs::FileStorage::Open(p));
        load_error = rt.LoadContent(nexus::fs::FileStorage::Open(argv[1]), keys, "", extra, program);
        for (const auto& n : rt.notes()) std::fprintf(stderr, "nexus_run: %s\n", n.c_str());
    }
    else if (program) load_error = "the program it asked for (" + std::to_string(program) + ") is not in this file";
    else if (ext == ".nso") load_error = rt.LoadNsoFile(argv[1], argv[1]);
    else load_error = exefs ? rt.LoadExeFs(files, "") : rt.LoadNro(bytes, homebrew.empty() ? argv[1] : homebrew, aarch32);
    if (const std::string& e = load_error; !e.empty()) { std::fprintf(stderr, "load failed: %s\n", e.c_str()); return 2; }
    const auto r = rt.Run(max);
    if (std::getenv("NEXUS_LOCK_USE")) std::printf("%s\n", rt.kernel().LockUse().c_str());
    if (r.kind == nexus::kernel::RunResult::AllExited && rt.next_program() >= 0) {
        program = static_cast<nexus::u32>(rt.next_program());
        std::fprintf(stderr, "nexus_run: on to program %u\n", program);
        rt.LeaveTo(opt);
        restart = true;
        continue;
    }
    opt.homebrew_arguments.clear();
    if (std::string f = r.kind == nexus::kernel::RunResult::AllExited ? rt.next_homebrew(&opt.homebrew_arguments) : ""; !f.empty()) {
        std::fprintf(stderr, "nexus_run: on to %s\n", f.c_str());
        if (!read(f, bytes)) { std::fprintf(stderr, "cannot read %s\n", f.c_str()); return 2; }
        homebrew = f;
        restart = true;
        continue;
    }
    if (stats) {
        const auto& n = rt.kernel().svc_counts();
        for (nexus::u32 i = 0; i < n.size(); ++i)
            if (n[i]) std::fprintf(stderr, "svc 0x%02x %-28s %llu\n", i, nexus::kernel::SvcName(i), (unsigned long long)n[i]);
    }
    const char* kinds[] = {"all processes exited", "stopped", "deadlock", "instruction limit reached"};
    std::fprintf(stderr, "nexus_run: %s after %llu guest instructions%s%s\n", kinds[r.kind], (unsigned long long)r.instructions,
                 r.message.empty() ? "" : ": ", r.message.c_str());
    return r.kind == nexus::kernel::RunResult::AllExited ? 0 : 1;
    }
}
