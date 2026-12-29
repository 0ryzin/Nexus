// SPDX-License-Identifier: GPL-3.0-or-later
// Presentation (gpu/vk/presenter.h): frame conversion with no device, then guest frames presented
// into a real host window and read back from the window system (X11: what the X server shows).
// Skipped (77) without a display or a Vulkan device, unless NEXUS_REQUIRE_DISPLAY=1 (CI under Xvfb).
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "gpu/block_linear.h"
#include "gpu/gpu.h"
#include "gpu/vk/presenter.h"
#include "gpu/vk/renderer.h"
#include "host/window.h"
#include "memory/address_space.h"

using namespace nexus;
using namespace nexus::gpu;

static int checks = 0, failures = 0;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } while (0)

static u32 Pattern(u32 x, u32 y) { return 0xFF000000u | ((x * 4) & 0xFF) | (((y * 8) & 0xFF) << 8) | (0x40u << 16); } // R, G, B=0x40 (RGBA bytes)

int main() {
    // ---- conversion ----
    const u32 W = 64, H = 32;
    std::vector<u8> pitch(W * H * 4), bl_bytes;
    for (u32 y = 0; y < H; ++y)
        for (u32 x = 0; x < W; ++x) { const u32 v = Pattern(x, y); std::memcpy(&pitch[(y * W + x) * 4], &v, 4); }
    const BlockLinear bl{W * 4, H, 1, 2, 0};
    bl_bytes.resize(bl.size());
    for (u32 y = 0; y < H; ++y)
        for (u32 x = 0; x < W; ++x) std::memcpy(&bl_bytes[bl.Offset(x * 4, y)], &pitch[(y * W + x) * 4], 4);
    std::vector<u8> out;
    u32 ow = 0, oh = 0;
    std::string why;
    vk::GuestFrame f;
    f.width = W; f.height = H; f.pitch = W * 4; f.format = 1; f.layout = 3; f.block_height_log2 = 2;
    f.data = bl_bytes.data(); f.size = bl_bytes.size();
    CHECK(vk::ConvertFrame(f, out, ow, oh, why) && ow == W && oh == H && out == pitch, "a block-linear RGBA frame converted: %s", why.c_str());
    f.layout = 1; f.data = pitch.data(); f.size = pitch.size();
    f.crop[0] = 8; f.crop[1] = 4; f.crop[2] = 24; f.crop[3] = 12;
    bool ok = vk::ConvertFrame(f, out, ow, oh, why) && ow == 16 && oh == 8;
    for (u32 y = 0; ok && y < 8; ++y)
        for (u32 x = 0; x < 16; ++x) { u32 v; std::memcpy(&v, &out[(y * 16 + x) * 4], 4); ok &= v == Pattern(x + 8, y + 4); }
    CHECK(ok, "a cropped frame: %s", why.c_str());
    std::memset(f.crop, 0, sizeof f.crop);
    f.format = 5; // BGRA_8888: R and B swapped
    ok = vk::ConvertFrame(f, out, ow, oh, why) && out[0] == pitch[2] && out[2] == pitch[0] && out[1] == pitch[1];
    CHECK(ok, "a BGRA frame converted");
    f.format = 2; pitch[3] = 0x10; // RGBX: alpha 1
    ok = vk::ConvertFrame(f, out, ow, oh, why) && out[3] == 0xFF;
    pitch[3] = 0xFF;
    CHECK(ok, "an RGBX frame converted with alpha 1");
    // transforms: mirrored left-right (1), top-bottom (2), a quarter turn clockwise after them (4), of a cropped frame
    f.format = 1;
    f.crop[0] = 8; f.crop[1] = 4; f.crop[2] = 24; f.crop[3] = 12; // 16x8
    for (u32 tr = 0; tr < 8; ++tr) {
        f.transform = tr;
        ok = vk::ConvertFrame(f, out, ow, oh, why) && ow == (tr & 4 ? 8u : 16u) && oh == (tr & 4 ? 16u : 8u);
        for (u32 y = 0; ok && y < 8; ++y)
            for (u32 x = 0; x < 16; ++x) { // where the buffer's (x, y) must have gone
                const u32 mx = tr & 1 ? 15 - x : x, my = tr & 2 ? 7 - y : y;
                const u32 ox = tr & 4 ? 7 - my : mx, oy = tr & 4 ? mx : my; // clockwise: the top row becomes the right column
                u32 v;
                std::memcpy(&v, &out[(oy * ow + ox) * 4], 4);
                ok &= v == Pattern(x + 8, y + 4);
            }
        CHECK(ok, "transform %u: %s", tr, why.c_str());
    }
    std::memset(f.crop, 0, sizeof f.crop);
    f.transform = 8;
    CHECK(!vk::ConvertFrame(f, out, ow, oh, why) && why.find("transform") != std::string::npos, "an unknown transform refused: %s", why.c_str());
    f.transform = 0;
    { // 16-bit pixels, pitch and block-linear alike
        const u16 texels[4] = {0xF800, 0x07E0, 0x001F, 0x8410};
        std::vector<u8> small(64);
        std::memcpy(small.data(), texels, 8);
        vk::GuestFrame g;
        g.width = 4; g.height = 1; g.pitch = 64; g.format = 4; g.layout = 1; g.data = small.data(); g.size = small.size();
        const u8 want[16] = {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 131, 129, 131, 255};
        CHECK(vk::ConvertFrame(g, out, ow, oh, why) && ow == 4 && oh == 1 && !std::memcmp(out.data(), want, 16), "RGB_565: %u %u %u %s", out[12], out[13], out[14], why.c_str());
    }
    f.format = 3;
    CHECK(!vk::ConvertFrame(f, out, ow, oh, why) && why.find("pixel format") != std::string::npos, "an unsupported pixel format refused");
    f.format = 1;

    { // the weights of the scaling filters: they add up to 1, are the same both ways round, and leave a picture of the same size alone
        for (const vk::ScaleFilter sf : {vk::ScaleFilter::Nearest, vk::ScaleFilter::Bilinear, vk::ScaleFilter::Bicubic, vk::ScaleFilter::Gaussian, vk::ScaleFilter::Lanczos, vk::ScaleFilter::Area})
            for (const auto [from, to] : {std::pair(64u, 64u), std::pair(64u, 150u), std::pair(150u, 64u), std::pair(1280u, 1920u), std::pair(1920u, 300u)}) {
                u32 taps = 0, taps2 = 0;
                const std::vector<float> w = vk::ScaleWeights(sf, from, to, false, taps), m = vk::ScaleWeights(sf, from, to, true, taps2);
                double worst = 0, lopsided = 0, moved = 0;
                for (u32 k = 0; k < to; ++k) {
                    double sum = 0, at = 0;
                    for (u32 t = 0; t < taps; ++t) { sum += w[k * (taps + 1) + 1 + t]; at += w[k * (taps + 1) + 1 + t] * (w[k * (taps + 1)] + t); }
                    worst = std::max(worst, std::fabs(sum - 1));
                    moved = std::max(moved, std::fabs(at - ((k + 0.5) * from / to - 0.5)));
                    for (u32 t = 0; t <= taps; ++t) lopsided += std::fabs(w[k * (taps + 1) + t] - m[(to - 1 - k) * (taps + 1) + t]);
                }
                CHECK(worst < 1e-5 && lopsided == 0 && taps == taps2 && moved < (sf == vk::ScaleFilter::Nearest ? 0.51 * std::max(1.0, double(from) / to) : sf == vk::ScaleFilter::Area || sf == vk::ScaleFilter::Gaussian ? 0.51 : 0.05),
                      "filter %u, %u to %u: sum off by %g, off its place by %g", u32(sf), from, to, worst, moved);
            }
    }

    // ---- a real window ----
    const char* require = std::getenv("NEXUS_REQUIRE_DISPLAY");
    const bool must = require && require[0] == '1';
    auto window = host::Window::Create("NEXUS presentation test", W, H, why);
    if (!window) {
        std::printf("%s: no host window (%s)\n", must ? "FAIL" : "skipped", why.c_str());
        if (must) return 1;
        std::printf("present: %d checks, %d failures\n", checks, failures);
        return failures ? 1 : 77;
    }
    vk::DeviceOptions opt;
    opt.instance_extensions = host::Window::VulkanExtensions();
    opt.swapchain = true;
    auto dev = vk::Device::Create(opt, why);
    if (!dev) {
        std::printf("%s: no Vulkan device with presentation (%s)\n", must ? "FAIL" : "skipped", why.c_str());
        return must ? 1 : 77;
    }
    std::printf("device: %s\n", dev->caps().device_name.c_str());
    auto presenter = vk::Presenter::Create(*dev, *window, why);
    CHECK(presenter != nullptr, "presenter created: %s", why.c_str());
    if (!presenter) { std::printf("present: %d checks, %d failures\n", checks, failures); return 1; }
    // what the window shows, as RGBA words like the frame (the X server gives 0x00RRGGBB)
    auto shown = [&](std::vector<u32>& px) {
        u32 w = 0, h = 0;
        std::vector<u32> raw;
        for (int i = 0; i < 50; ++i) { // the window system may show the image a moment later
            window->Poll();
            if (window->ReadPixels(raw, w, h) && w == W && h == H) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (raw.size() != W * H) return false;
        px.resize(raw.size());
        for (size_t i = 0; i < raw.size(); ++i) {
            const u32 v = raw[i];
            px[i] = 0xFF000000u | ((v >> 16) & 0xFF) | (v & 0xFF00) | ((v & 0xFF) << 16);
        }
        return true;
    };
    auto settle = [&](const vk::GuestFrame& fr, std::vector<u32>& px, auto&& good) {
        for (int i = 0; i < 20; ++i) { // FIFO: a few presents until the frame is on screen
            if (std::string e = presenter->Present(fr); !e.empty()) { why = e; return false; }
            if (shown(px) && good(px)) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return false;
    };
    std::vector<u32> px;
    f.layout = 3; f.data = bl_bytes.data(); f.size = bl_bytes.size(); f.format = 1;
    auto exact = [&](const std::vector<u32>& p) {
        for (u32 y = 0; y < H; ++y)
            for (u32 x = 0; x < W; ++x) if (p[y * W + x] != Pattern(x, y)) return false;
        return true;
    };
    const bool can_read = shown(px);
    if (!can_read) std::printf("note: this window system cannot be read back; only presentation without errors is checked\n");
    if (can_read) {
        CHECK(settle(f, px, exact), "a block-linear 64x32 frame shown 1:1 in the window (%s; pixel (5, 3) %08x, want %08x)", why.c_str(), px.empty() ? 0 : px[3 * W + 5], Pattern(5, 3));
        // a 64x16 frame: the same width, so shown 1:1 between black bars of 8 rows
        vk::GuestFrame half;
        half.width = W; half.height = 16; half.pitch = W * 4; half.format = 5; half.layout = 1;
        std::vector<u8> bgra(W * 16 * 4);
        for (u32 y = 0; y < 16; ++y)
            for (u32 x = 0; x < W; ++x) { const u32 v = Pattern(x, y); const u8* c = reinterpret_cast<const u8*>(&v); u8* o = &bgra[(y * W + x) * 4]; o[0] = c[2]; o[1] = c[1]; o[2] = c[0]; o[3] = c[3]; }
        half.data = bgra.data(); half.size = bgra.size();
        auto letterbox = [&](const std::vector<u32>& p) {
            for (u32 y = 0; y < H; ++y)
                for (u32 x = 0; x < W; ++x) {
                    const u32 want = (y < 8 || y >= 24) ? 0xFF000000u : Pattern(x, y - 8);
                    if (p[y * W + x] != want) return false;
                }
            return true;
        };
        CHECK(settle(half, px, letterbox), "a 64x16 BGRA frame shown between black bars (%s; pixel (5, 2) %08x, (5, 10) %08x)", why.c_str(), px.empty() ? 0 : px[2 * W + 5], px.empty() ? 0 : px[10 * W + 5]);
        // the user's choices: over the whole window, without smoothing, and without waiting for the display
        presenter->Set({0, 4, 0});
        auto stretched = [&](const std::vector<u32>& p) {
            for (u32 y = 0; y < H; ++y)
                for (u32 x = 0; x < W; ++x) if (p[y * W + x] != Pattern(x, y / 2)) return false;
            return true;
        };
        CHECK(settle(half, px, stretched), "the 64x16 frame over the whole window (%s, present mode %d)", why.c_str(), int(presenter->mode()));
        presenter->Set({1, 1, 0}); // 4:3 in 64x32 is 43 wide
        auto narrow = [&](const std::vector<u32>& p) {
            for (u32 y = 0; y < H; ++y)
                for (u32 x = 0; x < W; ++x) if ((p[y * W + x] == 0xFF000000u) != (x < 10 || x >= 53)) return false;
            return true;
        };
        CHECK(settle(half, px, narrow), "the 64x16 frame as 4:3 (%s, present mode %d)", why.c_str(), int(presenter->mode()));
        // better filters than the device's: the 64x16 frame over the whole window, each pixel the weighted sum worked out here
        for (const u32 setting : {2u, 3u, 4u, 5u, 6u, 7u}) {
            presenter->Set({0, 4, setting});
            const vk::ScaleFilter sf = vk::FilterFor(setting);
            u32 tx = 0, ty = 0;
            const std::vector<float> wx = vk::ScaleWeights(sf, W, W, false, tx), wy = vk::ScaleWeights(sf, 16, H, false, ty);
            int most = 999;
            auto scaled = [&](const std::vector<u32>& p) {
                most = 0;
                for (u32 y = 0; y < H; ++y)
                    for (u32 x = 0; x < W; ++x) {
                        double c[3] = {};
                        for (u32 j = 0; j < ty; ++j)
                            for (u32 i = 0; i < tx; ++i) {
                                const u32 v = Pattern(static_cast<u32>(std::clamp(wx[x * (tx + 1)] + i, 0.0f, W - 1.0f)), static_cast<u32>(std::clamp(wy[y * (ty + 1)] + j, 0.0f, 15.0f)));
                                for (u32 k = 0; k < 3; ++k) c[k] += double(wx[x * (tx + 1) + 1 + i]) * wy[y * (ty + 1) + 1 + j] * ((v >> (8 * k)) & 0xFF);
                            }
                        for (u32 k = 0; k < 3; ++k) most = std::max(most, std::abs(int((p[y * W + x] >> (8 * k)) & 0xFF) - int(std::lround(std::clamp(c[k], 0.0, 255.0)))));
                    }
                return most <= 1;
            };
            CHECK(settle(half, px, scaled) && presenter->filter_problem().empty(), "filter setting %u: colours differ by %d (%s%s)", setting, most, why.c_str(), presenter->filter_problem().c_str());
        }
        { // smooth edges: a slanted edge between black and white gets greys beside it; flat places and a picture without edges stay as they are
            std::vector<u32> slant(W * H);
            for (u32 y = 0; y < H; ++y) for (u32 x = 0; x < W; ++x) slant[y * W + x] = x * 4 < 64 + y * 3 ? 0xFFFFFFFFu : 0xFF000000u;
            vk::GuestFrame g;
            g.width = W; g.height = H; g.pitch = W * 4; g.format = 1; g.layout = 1; g.data = reinterpret_cast<const u8*>(slant.data()); g.size = slant.size() * 4;
            presenter->Set({2, 0, 1, true});
            int greys = 0, wrong = 0;
            auto smoothed = [&](const std::vector<u32>& p) {
                greys = wrong = 0;
                for (u32 y = 0; y < H; ++y)
                    for (u32 x = 0; x < W; ++x) {
                        const double off = x - (64 + y * 3) / 4.0;
                        if (std::fabs(off) > 6) wrong += p[y * W + x] != slant[y * W + x];
                        else greys += (p[y * W + x] & 0xFF) > 16 && (p[y * W + x] & 0xFF) < 240;
                    }
                return wrong == 0 && greys >= 24;
            };
            CHECK(settle(g, px, smoothed), "smooth edges: %d greys, %d pixels elsewhere changed (%s%s)", greys, wrong, why.c_str(), presenter->filter_problem().c_str());
            const bool same = settle(f, px, exact);
            int differ = 0, by = 0;
            for (u32 i = 0; i < px.size() && i < W * H; ++i)
                if (px[i] != Pattern(i % W, i / W)) { ++differ; for (u32 k = 0; k < 3; ++k) by = std::max(by, std::abs(int(px[i] >> (8 * k) & 0xFF) - int(Pattern(i % W, i / W) >> (8 * k) & 0xFF))); }
            CHECK(same || (differ && by <= 1), "a picture without edges is the same, to within rounding (%d pixels differ, by up to %d; %s)", differ, by, why.c_str());
        }
        presenter->Set({});
        CHECK(settle(half, px, letterbox) && presenter->mode() == VK_PRESENT_MODE_FIFO_KHR, "and as it is again");
        // a render target that is newer than guest memory: shown from the device's image, guest memory untouched
        for (const u32 nv_format : {0xD5u, 0xD6u, 0xCFu}) { // A8B8G8R8, the same as sRGB (its bytes are shown), A8R8G8B8
            constexpr u64 kCpu = 0x10000000, kGpu = 0x100000000, kPush = 0x10000;
            auto memory = std::make_shared<mem::AddressSpace>();
            memory->MapNew(kCpu, 0x20000, mem::PermRW);
            vk::VulkanRenderer renderer(*dev);
            Gpu gpu;
            Channel ch;
            ch.address_space = std::make_shared<AddressSpace>();
            ch.address_space->Configure(0x20000, 0x1000000, 0x100000000, 1ull << 40);
            ch.address_space->Reserve(0x20000, 0x20000, 0, true, kGpu);
            ch.address_space->Map(memory, kCpu, 0x20000, 0x20000, 0, true, kGpu);
            ch.classes = {0xB197};
            gpu.AddChannel(&ch);
            gpu.clock_ns = [] { return u64{1}; };
            gpu.renderer = &renderer;
            std::vector<u32> words;
            auto inc = [&](u32 method, std::initializer_list<u32> d) { words.push_back((1u << 29) | (u32(d.size()) << 16) | (method / 4)); words.insert(words.end(), d); };
            auto fb = [](float v) { u32 u; std::memcpy(&u, &v, 4); return u; };
            auto rect = [&](u32 x, u32 y, u32 w, u32 h, float r, float g, float b) {
                inc(0x0FF4, {w << 16 | x, h << 16 | y});
                inc(0x0D80, {fb(r), fb(g), fb(b), fb(1)});
                inc(0x19D0, {0x3C});
            };
            inc(0, {0xB197});
            inc(0x121C, {1});
            inc(0x0800, {u32(kGpu >> 32), u32(kGpu), W, H, nv_format, 2u << 4});
            rect(0, 0, W, H, 0, 0, 1);
            rect(0, 0, 16, 8, 1, 0, 0);    // red at the top left
            rect(48, 24, 16, 8, 0, 1, 0);  // green at the bottom right
            memory->Write(kCpu + kPush, words.data(), words.size() * 4);
            GpfifoEntry e;
            e.raw = ((kGpu + kPush) & 0xFFFFFFFC) | (((kGpu + kPush) >> 32) << 32) | (u64{words.size()} << 42);
            std::string gap;
            CHECK(gpu.Submit(ch, {e}, false, gap) && gpu.Run(gap) && gap.empty(), "clears: %s", gap.c_str());
            for (u32 tr = 0; tr < 4; ++tr) {
                vk::GuestFrame g;
                g.width = W; g.height = H; g.pitch = W * 4; g.format = nv_format == 0xCF ? 5 : 1; g.layout = 3; g.block_height_log2 = 2; g.transform = tr;
                CHECK(renderer.FindFrame(*memory, kCpu, g) && g.image, "the frame found on the device");
                const u64 before = presenter->from_device();
                auto corners = [&](const std::vector<u32>& p) {
                    for (u32 y = 0; y < H; ++y)
                        for (u32 x = 0; x < W; ++x) {
                            const u32 sx = tr & 1 ? W - 1 - x : x, sy = tr & 2 ? H - 1 - y : y;
                            const u32 want = sx < 16 && sy < 8 ? 0xFF0000FFu : sx >= 48 && sy >= 24 ? 0xFF00FF00u : 0xFFFF0000u;
                            if (p[y * W + x] != want) return false;
                        }
                    return true;
                };
                CHECK(settle(g, px, corners) && presenter->from_device() > before, "format %02x, transform %u, from the device's image (%s; pixel (2, 2) %08x)", nv_format, tr, why.c_str(), px.empty() ? 0 : px[2 * W + 2]);
            }
            CHECK(renderer.surface_cache().stats().write_backs == 0, "nothing was written back for it");
            u32 first = 0;
            memory->Read(kCpu, &first, 4, Access::Read);
            CHECK(first == (nv_format == 0xCF ? 0xFFFF0000u : 0xFF0000FFu), "the CPU then reads the picture (%08x)", first);
            vk::GuestFrame g;
            g.width = W; g.height = H; g.pitch = W * 4; g.format = 1; g.layout = 3; g.block_height_log2 = 2;
            CHECK(!renderer.FindFrame(*memory, kCpu, g), "written back: guest memory is shown");
        }
    } else {
        for (int i = 0; i < 3; ++i) CHECK(presenter->Present(f).empty(), "a frame presented");
    }
    { // how bright they are, for the report of a game that turns black
        std::vector<u32> flat(W * H, 0xFF000000u);
        vk::GuestFrame g;
        g.width = W; g.height = H; g.pitch = W * 4; g.format = 1; g.layout = 1;
        g.data = reinterpret_cast<const u8*>(flat.data()); g.size = flat.size() * 4;
        for (int i = 0; i < 40; ++i) CHECK(presenter->Present(g).empty(), "a black frame");
        CHECK(presenter->brightest() == 0 && presenter->looked_at() + 24 > presenter->presented(), "black is black (%d, frame %llu)", presenter->brightest(), (unsigned long long)presenter->looked_at());
        std::fill(flat.begin(), flat.end(), 0xFF402010u);
        for (int i = 0; i < 40; ++i) CHECK(presenter->Present(g).empty(), "a dark frame");
        CHECK(presenter->brightest() == 0x40, "a dark one is not (%d)", presenter->brightest());
    }
    CHECK(presenter->presented() > 0, "frames were presented (%llu)", (unsigned long long)presenter->presented());
    std::printf("present: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
