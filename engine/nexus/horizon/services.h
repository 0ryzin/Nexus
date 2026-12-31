// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Horizon services (Stage 2): NEXUS's own implementations of Horizon service interfaces,
// written from public documentation (switchbrew). Original NEXUS code. Each service implements the
// commands listed in its file; anything else is reported as a NEXUS gap, never answered with an
// invented result.
#pragma once
#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "fs/storage.h"
#include "input/state.h"
#include "kernel/kernel.h"

namespace nexus::gpu {
class Renderer;
}

namespace nexus::audio { class AudioCore; }

namespace nexus::gpu::shader { class ShaderCache; }

namespace nexus::horizon {

// A buffer the display showed (vi), for the front end. The pixels are plane 0 as they are in guest
// memory: `layout` 1 is pitch-linear (pitch bytes per row), 3 is the GPU's block-linear layout
// (block height 8 << block_height_log2 rows); `color_format` is the NvColorFormat.
struct PresentedFrame {
    u64 frame = 0;   // display refresh number
    u64 layer = 0;
    u32 width = 0, height = 0, stride = 0, pitch = 0, format = 0;
    u64 color_format = 0;
    u32 layout = 0, block_height_log2 = 0;
    i32 crop[4] = {}; // left, top, right, bottom (0s: whole buffer)
    u32 transform = 0, swap_interval = 0;
    // where the pixels are. A renderer may still have newer ones on the device (gpu/vk/surfaces.h), and reading
    // guest memory brings them back: a front end that can show the device's image does not need to.
    std::shared_ptr<GuestMemory> memory;
    u64 address = 0, size = 0;
    // The pixels, read at the first call (empty if they cannot be); only valid during `present`.
    const std::vector<u8>& Data() const {
        if (memory && data_.empty() && size) {
            data_.resize(static_cast<size_t>(size));
            if (memory->Read(address, data_.data(), data_.size(), Access::Read) != MemFault::None) data_.clear();
        }
        return data_;
    }
private:
    mutable std::vector<u8> data_;
};

// A question of the console's own screens (applets.cpp) for the front end to show. `answer` may be called
// from any thread, once.
struct DialogAnswer { bool ok = false; std::string text; };
struct Dialog {
    enum Kind { Keyboard, ErrorMessage } kind = Keyboard;
    std::string header, sub, guide, text; // keyboard: titles, the hint in the empty field, the initial text; error: its code, a detail, -, the message
    u32 min = 0, max = 0;                 // the text's length in UTF-16 units (0: no limit)
    bool password = false, multi_line = false;
    std::function<void(DialogAnswer)> answer;
    std::shared_ptr<std::atomic<bool>> closed = std::make_shared<std::atomic<bool>>(false); // the game took it away: not to be shown any more
};

// Host-side settings the services need.
class PlayLog;
// The performance configuration while a program chose none (switchbrew, PPC services: 0x00020003 is the default; boost: 1020 MHz and 768 MHz).
constexpr u32 DefaultPerformance(bool boost) { return boost ? 0x00010001u : 0x00020003u; }
struct HostConfig {
    // The GPU's work runs on a thread of its own (docs/stage2/THREADS.md): faster, but two runs are no longer
    // the same step by step. `present` is then called on that thread.
    bool gpu_thread = false;
    std::string sd_root;   // host folder used as the SD card ("" = none)
    // The homebrew program that runs, as it finds itself on its SD card, wherever the file is on this computer:
    // the path ("/switch/name.nro") and the whole file, which can be read there.
    std::string program_path;
    fs::StoragePtr program_file;
    std::string save_root; // host folder for save data ("" = none); never the production engine's
    std::deque<std::pair<u64, u64>> recent_reads; // of the program's RomFS: offset, size (for the report of a game that stopped)
    std::function<fs::StoragePtr(u64 program_id)> romfs; // the RomFS of a loaded program, if any
    std::set<std::string> open_saves; // (fsp-srv bookkeeping: save data currently mounted)

    // System settings and the console's state as NEXUS presents them (user-configurable choices,
    // like a console's System Settings; not values read from any real console).
    std::string language = "en-US"; // set / am GetDesiredLanguage
    i32 region = 1;                 // set GetRegionCode: 0 Japan, 1 USA, 2 Europe, 3 Australia, 4 HK/TW/KR, 5 China
    std::string time_zone;          // where the console is ("Europe/London"); "": where the computer is
    u32 refresh_rate = 60;          // the Switch 2's display: pictures a second at most, each of which starts one of the game's own frames (30 to 240)
    u32 speed_percent = 100;        // the display refreshes this much faster than 60 Hz (10 to 1000), and with it most games run
    bool docked = false;            // am GetOperationMode / apm GetPerformanceMode
    // the one user account: id (two u64 halves, never all zero) and nickname
    u64 user_id[2] = {0x4E4558555345ull, 0x5245525F4E58ull};
    std::string user_nickname = "NEXUS";
    std::vector<u8> user_image;     // a JPEG of 256x256 pixels, at most 128 KiB; empty: NEXUS's own
    bool preselect_user = true;     // offer the user as the launch's preselected account (as when the console picked it)
    // Controller input for the connected npad (HID): buttons (HidNpadButton bits) and the two
    // sticks (left x, y, right x, y; -32768..32767). Unset: connected, nothing pressed.
    std::function<void(u64& buttons, i32 sticks[4])> input;
    // All players' controllers with motion, and the touch screen (input/state.h); used instead of `input`.
    std::function<void(input::Frame&)> controllers;
    // Vibration for a player's controller (0-7), for its left or right half, until the next call.
    std::function<void(u32 player, bool right, const input::Rumble&)> rumble;
    input::Present present_as = input::Present::Automatic; // how the controllers appear to the game
    // Called at each display refresh that shows a new buffer (vi).
    std::function<void(const PresentedFrame&)> present;
    // The renderer the GPU's draws and clears go to (none: they stop the channel with a gap).
    gpu::Renderer* renderer = nullptr;
    std::shared_ptr<gpu::shader::ShaderCache> shader_cache; // compiled shaders (none: a cache of this run only)
    // The audio core guest audio goes to (audio/core.h); none: opening an audio output is a gap.
    std::shared_ptr<nexus::audio::AudioCore> audio;

    // The system version the console reports (set:sys); the user's firmware's when it is known.
    u8 system_version[3] = {19, 0, 1};
    // A shared font (pl:u) as a TrueType/OpenType file: 0 standard, 1 and 2 simplified Chinese, 3
    // traditional Chinese, 4 Korean, 5 Nintendo's symbols. Empty: not available.
    std::function<std::vector<u8>(int type)> shared_font;
    // The add-on content installed for the program (title ids), and the data content of a title.
    std::vector<u64> add_ons;
    std::function<fs::StoragePtr(u64 title_id)> data_content;
    std::vector<u8> control;  // the program's control.nacp (0x4000 bytes), when known
    std::function<void(Dialog)> dialog; // shows a dialog without blocking; unset: answered without the user (applets.cpp)
    std::function<u32()> players;       // how many controllers are connected (unset: 1)
    std::vector<u8> mii_database; // the player's MiiDatabase.dat (mii_irs.cpp); empty: no Miis of their own
    std::function<void(u32 min, u32 max)> controllers_asked; // the game showed its "connect controllers" screen
    // A game of several programs, and a game that starts over: what it asked for (am ExecuteProgram); it then
    // ends, and whoever runs it starts program `next_program` with `next_channel` as its user_channel.
    u32 programs = 1;          // how many programs the application has
    i32 previous_program = -1; // the index of the program that started this one (-1: none)
    i32 next_program = -1;     // (-1: nothing was asked for)
    std::vector<std::vector<u8>> user_channel, next_channel;
    std::string album_root;   // host folder for the screenshots a game takes ("" = not kept)
    std::shared_ptr<PlayLog> play_log; // what was played (play_log.h); none: nothing yet
};

// The application a program belongs to: programs of one application differ in the lowest byte of their id.
inline u64 ApplicationOf(u64 program_id) { return program_id >= 0x0100000000010000ull && !(program_id & 0xF00) ? program_id & ~u64{0xFF} : program_id; }
// The settings of a NEXUS session file (Lichii's format, app/ini.go; names and numbers as in app/engine_options.go). Those of
// the console go to `cfg`: [System] use_docked_mode, language_index and region_index, [Core] speed_limit. Those of the
// picture and the sound are returned. A setting that is missing or marked as default has the application's default.
struct ConsoleSettings {
    u32 vsync = 2;      // 0 off, 1 mailbox, 2 on, 3 relaxed
    u32 aspect = 0;     // 0 the picture's own, 1 4:3, 2 21:9, 3 16:10, 4 the whole window
    u32 filter = 1;       // how the picture is scaled: 0 nearest, 1 bilinear, 2 bicubic, 3 Gaussian, 4 Lanczos, 7 area (gpu/vk/picture_filter.h)
    u32 antialiasing = 0; // 0 none, 1 FXAA, 2 SMAA (the same as 1 here)
    bool mono = false, muted = false, silent = false; // silent: no sound device wanted
    int device = -1;    // the graphics card: its number in the Vulkan loader's list (app/gpu_select.go), -1 not chosen
    bool background_shaders = false; // what may be drawn a moment later does not wait for its shaders
    u32 anisotropy = 0; // 0 as the game asks, else at least this for textures with mipmaps
};
ConsoleSettings ReadConsoleSettings(const std::string& ini, HostConfig& cfg);
// Packs a language code ("en-US") into the u64 the settings services use (bytes in order, zero padded).
u64 LanguageCodeValue(const std::string& code);
// Copies the save of the production engine in `from` (only read) the first time; a save that is here is set aside. What was done, or "".
std::string ImportSave(const HostConfig& cfg, u64 app, const u64 uid[2], u8 type, const std::string& from);
// Creates the account save data of a program for a user if missing (am EnsureSaveData); "" or error.
std::string EnsureAccountSave(const HostConfig& cfg, u64 program_id, const u64 uid[2]);
// An empty save of a type (1 account, 3 device, 4 temporary, 5 cache) unless it is there already.
std::string CreateSave(const HostConfig& cfg, u8 space, u64 program_id, const u64 uid[2], u8 type, u16 index);

// The parts of RegisterServices with files of their own.
void RegisterOfflineServices(kernel::Kernel& k);                                          // offline_services.cpp
void RegisterContentServices(kernel::Kernel& k, std::shared_ptr<HostConfig> cfg);         // content_services.cpp

void RegisterMoreServices(kernel::Kernel& k, std::shared_ptr<HostConfig> cfg);            // more_services.cpp
void RegisterJitService(kernel::Kernel& k);                                                 // jit_service.cpp
void RegisterPlayLogServices(kernel::Kernel& k, std::shared_ptr<HostConfig> cfg);         // play_log.cpp

// Registers the services implemented so far: the "sm:" named port and the services sm: hands out.
void RegisterServices(kernel::Kernel& k, std::shared_ptr<HostConfig> cfg = nullptr);

} // namespace nexus::horizon
