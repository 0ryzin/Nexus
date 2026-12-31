// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS system services an application opens at start-up: "apm", "set", "lm", "acc:u0". Written
// from switchbrew (PPC services, Settings services, Log services, Account services); command ids
// and layouts cross-checked with libnx's apm.c, set.c and acc.c (read, not copied). Original
// NEXUS code. The values they return are NEXUS's configured console state (HostConfig: language,
// region, the user account), not data taken from a console.
//
// apm: 0 OpenSession, 1 GetPerformanceMode. ISession: 0 SetPerformanceConfiguration,
//   1 GetPerformanceConfiguration (what was set, or the default).
// set: 0 GetLanguageCode, 1 GetAvailableLanguageCodes, 2 MakeLanguageCode,
//   3 GetAvailableLanguageCodeCount, 4 GetRegionCode, 5 GetAvailableLanguageCodes2,
//   6 GetAvailableLanguageCodeCount2, 7 GetKeyCodeMap (gap), 8 GetQuestFlag, 11 GetDeviceNickname.
// set:sys: 3/4 GetFirmwareVersion(2), 23 GetColorSetId, 37 GetSettingsItemValueSize and 38
//   GetSettingsItemValue (no item is known: the console's result for that), 77 GetDeviceNickname.
// lm: 0 OpenLogger. ILogger: 0 Log (A buffer: the SDK's binary log packet; NEXUS traces it raw),
//   1 SetDestination.
// acc:u0: 0 GetUserCount, 1 GetUserExistence, 2 ListAllUsers, 3 ListOpenUsers, 4 GetLastOpenedUser,
//   5 GetProfile, 50 IsUserRegistrationRequestPermitted, 51 TrySelectUserWithoutInteraction,
//   100/140/160 InitializeApplicationInfo, 101/130 the network account of a user (none is linked: every
//   request for it answers "registration required"), 102/103 network checks (fail: offline), 110/111
//   StoreSaveDataThumbnail (dropped), 131/141 ListOpenContextStoredUsers and ListQualifiedUsers,
//   150 IsUserAccountSwitchLocked. IProfile: 0 Get, 1 GetBase, 10 GetImageSize, 11 LoadImage.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <system_error>

#include "common/paths.h"
#include "horizon/services.h"
#include "horizon/table_service.h"
#include "kernel/kernel.h"
#include "kernel/process.h"

namespace nexus::horizon {

namespace {
constexpr u8 kAvatar[] = {
#include "horizon/default_avatar.inc"
};

// The language codes, in the order of the console's language ids (switchbrew Settings services:
// "Language"; 0-14 before 4.0.0 (15 entries), up to 17 since 10.1.0).
const char* const kLanguages[] = {"ja", "en-US", "fr", "de", "it", "es", "zh-CN", "ko", "nl", "pt", "ru", "zh-TW",
                                  "en-GB", "fr-CA", "es-419", "zh-Hans", "zh-Hant", "pt-BR"};
constexpr u32 kLanguageCount = sizeof(kLanguages) / sizeof(kLanguages[0]);

HandlerStatus ListLanguages(CmifContext& c, u32 max) {
    std::vector<u8> out;
    const u32 n = std::min<u32>(max, kLanguageCount);
    for (u32 i = 0; i < n; ++i) {
        const u64 v = LanguageCodeValue(kLanguages[i]);
        out.insert(out.end(), reinterpret_cast<const u8*>(&v), reinterpret_cast<const u8*>(&v) + 8);
    }
    size_t w = 0;
    if (!c.WriteOutBuffer(0, out.data(), out.size(), &w)) return c.Gap("GetAvailableLanguageCodes: no output buffer");
    c.Out<i32>(static_cast<i32>(w / 8));
    return kReplied;
}

std::shared_ptr<kernel::ServiceObject> MakeApm(std::shared_ptr<HostConfig> cfg) {
    auto s = std::make_shared<TableService>("apm");
    auto configs = std::make_shared<std::map<u32, u32>>();
    s->On(0, [configs](CmifContext& c) {
        auto ses = std::make_shared<TableService>("apm:ISession");
        ses->On(0, [configs](CmifContext& c2) { // SetPerformanceConfiguration(u32 mode, u32 config)
            u32 mode = 0, conf = 0;
            if (!c2.In(0, mode) || !c2.In(4, conf)) return c2.Gap("SetPerformanceConfiguration: input");
            (*configs)[mode] = conf;
            return kReplied;
        });
        ses->On(1, [configs](CmifContext& c2) { // GetPerformanceConfiguration(u32 mode) -> u32
            u32 mode = 0;
            c2.In(0, mode);
            auto it = configs->find(mode);
            c2.Out<u32>(it == configs->end() ? DefaultPerformance(mode == 1) : it->second);
            return kReplied;
        });
        c.out_objects.push_back(ses);
        return kReplied;
    });
    s->On(1, [cfg](CmifContext& c) { c.Out<u32>(cfg->docked ? 1 : 0); return kReplied; }); // GetPerformanceMode: 0 normal (handheld), 1 boost (docked)
    return s;
}

void DeviceNickname(CmifContext& c) {
    char n[0x80] = "NEXUS";
    size_t w = 0;
    c.WriteAutoBuffer(0, n, std::min<size_t>(sizeof n, c.AutoBufferSize(0, true)), &w);
}
std::shared_ptr<kernel::ServiceObject> MakeSet(std::shared_ptr<HostConfig> cfg) {
    auto s = std::make_shared<TableService>("set");
    for (u32 cmd : {13u, 14u, 15u, 16u, 17u}) s->On(cmd, UnknownForSwitch2("set"));
    s->On(0, [cfg](CmifContext& c) { c.Out<u64>(LanguageCodeValue(cfg->language)); return kReplied; });
    s->On(1, [](CmifContext& c) { return ListLanguages(c, 15); });
    s->On(2, [](CmifContext& c) { // MakeLanguageCode(u32 language) -> u64
        u32 l = 0;
        c.In(0, l);
        if (l >= kLanguageCount) return c.Gap("MakeLanguageCode: language id " + std::to_string(l) + " out of range");
        c.Out<u64>(LanguageCodeValue(kLanguages[l]));
        return kReplied;
    });
    s->On(3, Returns<i32>(15));
    s->On(4, [cfg](CmifContext& c) { c.Out<i32>(cfg->region); return kReplied; });
    s->On(5, [](CmifContext& c) { return ListLanguages(c, kLanguageCount); });
    s->On(6, Returns<i32>(static_cast<i32>(kLanguageCount)));
    s->On(8, Returns<u8>(0)); // GetQuestFlag: not a shop's demonstration unit
    s->On(11, [](CmifContext& c) { DeviceNickname(c); return kReplied; });
    return s;
}

constexpr kernel::Result kSettingsItemNotFound{105, 11};
std::shared_ptr<kernel::ServiceObject> MakeSetSys(std::shared_ptr<HostConfig> cfg) {
    auto s = std::make_shared<TableService>("set:sys");
    auto version = [cfg](CmifContext& c) { // FirmwareVersion (0x100 bytes)
        u8 v[0x100] = {};
        std::memcpy(v, cfg->system_version, 3);
        std::memcpy(v + 8, "NX", 2);
        char text[0x18];
        std::snprintf(text, sizeof text, "%u.%u.%u", v[0], v[1], v[2]);
        std::memcpy(v + 0x68, text, std::strlen(text));
        std::snprintf(reinterpret_cast<char*>(v + 0x80), 0x80, "NintendoSDK Firmware for NX %s-1.0", text);
        size_t w = 0;
        return c.WriteOutBuffer(0, v, sizeof v, &w) ? kReplied : c.Gap("GetFirmwareVersion without its buffer");
    };
    s->On(3, version);
    s->On(4, version);
    s->On(23, Returns<u32>(0)); // GetColorSetId: the light theme
    s->On(37, [](CmifContext& c) { c.result = kSettingsItemNotFound; return kReplied; });
    s->On(38, [](CmifContext& c) { c.result = kSettingsItemNotFound; return kReplied; });
    s->On(77, [](CmifContext& c) { DeviceNickname(c); return kReplied; });
    return s;
}

std::shared_ptr<kernel::ServiceObject> MakeLm() {
    auto s = std::make_shared<TableService>("lm");
    s->On(0, [](CmifContext& c) { // OpenLogger(pid) -> ILogger
        auto l = std::make_shared<TableService>("lm:ILogger");
        l->On(0, [](CmifContext& c2) {
            std::vector<u8> d;
            c2.ReadAutoBuffer(0, d);
            std::string hex;
            char b[4];
            for (size_t i = 0; i < d.size() && i < 256; ++i) { std::snprintf(b, sizeof b, "%02x", d[i]); hex += b; }
            c2.kernel.Trace("lm: log packet (" + std::to_string(d.size()) + " bytes) " + hex);
            return kReplied;
        });
        l->On(1, Ack());
        c.out_objects.push_back(l);
        return kReplied;
    });
    return s;
}

std::shared_ptr<kernel::ServiceObject> MakeProfile(std::shared_ptr<HostConfig> cfg) {
    auto p = std::make_shared<TableService>("acc:IProfile");
    auto base = [cfg](CmifContext& c) {
        u8 b[0x38] = {};
        std::memcpy(b, cfg->user_id, 16);
        // last edit time: none recorded (0)
        std::memcpy(b + 0x18, cfg->user_nickname.data(), std::min<size_t>(cfg->user_nickname.size(), 0x1F));
        c.out.insert(c.out.end(), b, b + sizeof b);
    };
    p->On(0, [base](CmifContext& c) { // Get -> ProfileBase + UserData (pointer buffer)
        u8 ud[0x80] = {};
        const u32 icon = 1; // a character icon, not a Mii
        std::memcpy(ud + 4, &icon, 4);
        size_t w = 0;
        if (!c.WriteAutoBuffer(0, ud, sizeof ud, &w) && !c.WriteOutBuffer(0, ud, sizeof ud, &w)) return c.Gap("IProfile::Get: no UserData buffer");
        base(c);
        return kReplied;
    });
    p->On(1, [base](CmifContext& c) { base(c); return kReplied; });
    p->On(10, [cfg](CmifContext& c) { c.Out<u32>(static_cast<u32>(cfg->user_image.empty() ? sizeof kAvatar : cfg->user_image.size())); return kReplied; });
    p->On(11, [cfg](CmifContext& c) {
        size_t w = 0;
        const std::vector<u8>& own = cfg->user_image;
        const size_t n = own.empty() ? sizeof kAvatar : own.size();
        if (!c.WriteOutBuffer(0, own.empty() ? kAvatar : own.data(), n, &w)) return c.Gap("IProfile::LoadImage: no buffer");
        c.Out<u32>(static_cast<u32>(n));
        return kReplied;
    });
    return p;
}

constexpr kernel::Result kNetworkAccountRequired{124, 200}; // no Nintendo account is linked to the user
constexpr kernel::Result kOffline{110, 1111};               // (as nifm answers: offline_services.cpp)

// Something that would ask Nintendo's servers: finished at once, failed.
std::shared_ptr<kernel::ServiceObject> MakeAsyncContext(kernel::Result r) {
    auto s = std::make_shared<TableService>("acc:IAsyncContext");
    auto done = std::make_shared<kernel::ReadableEvent>();
    done->signaled = true;
    s->On(0, GivesEvent(done));
    s->On(1, Ack());
    s->On(2, Returns<u8>(1));
    s->On(3, [r](CmifContext& c) { c.result = r; return kReplied; });
    return s;
}
std::shared_ptr<kernel::ServiceObject> MakeAccountManager() { // IManagerForApplication of a user without a linked account
    auto s = std::make_shared<TableService>("acc:IManagerForApplication");
    for (u32 cmd : {0u, 1u, 2u, 3u, 4u, 130u, 131u, 135u, 136u, 150u, 170u}) s->On(cmd, [](CmifContext& c) { c.result = kNetworkAccountRequired; return kReplied; });
    s->On(160, Ack()); // StoreOpenContext
    return s;
}

std::shared_ptr<kernel::ServiceObject> MakeAccU0(const std::string& name, std::shared_ptr<HostConfig> cfg) {
    auto s = std::make_shared<TableService>(name);
    auto same_user = [cfg](CmifContext& c) {
        u64 u[2] = {};
        c.In(0, u[0]);
        c.In(8, u[1]);
        return u[0] == cfg->user_id[0] && u[1] == cfg->user_id[1];
    };
    auto list = [cfg](CmifContext& c) { // 8 slots of AccountUid (pointer buffer), empty slots zero
        u8 out[16 * 8] = {};
        std::memcpy(out, cfg->user_id, 16);
        size_t w = 0;
        if (!c.WriteOutBuffer(0, out, sizeof out, &w)) return c.Gap("ListUsers: no output buffer");
        return kReplied;
    };
    s->On(0, Returns<i32>(1));
    s->On(1, [same_user](CmifContext& c) { c.Out<u8>(same_user(c) ? 1 : 0); return kReplied; });
    s->On(2, list);
    s->On(3, list); // the one user counts as open (selected for this application)
    s->On(4, [cfg](CmifContext& c) { c.Out<u64>(cfg->user_id[0]); c.Out<u64>(cfg->user_id[1]); return kReplied; });
    s->On(5, [cfg, same_user](CmifContext& c) {
        if (!same_user(c)) return c.Gap("GetProfile for a user that does not exist (the console's result code is not known to NEXUS)");
        c.out_objects.push_back(MakeProfile(cfg));
        return kReplied;
    });
    s->On(50, Returns<u8>(0)); // IsUserRegistrationRequestPermitted
    s->On(51, [cfg](CmifContext& c) { c.Out<u64>(cfg->user_id[0]); c.Out<u64>(cfg->user_id[1]); return kReplied; }); // TrySelectUserWithoutInteraction: the only user
    s->On(52, [cfg](CmifContext& c) { c.Out<u64>(cfg->user_id[0]); c.Out<u64>(cfg->user_id[1]); return kReplied; }); // (as 51)
    s->On(60, list); // ListOpenContextStoredUsers
    s->On(401, Returns<i32>(0)); // GetPinCodeLength: none
    s->On(6, [](CmifContext& c) { for (int k = 0; k < 2; ++k) c.Out<u64>(0); return kReplied; }); // GetProfileDigest: the profile never changes
    s->On(100, Ack());
    s->On(140, Ack());
    s->On(160, Ack());
    s->On(101, Opens(MakeAccountManager)); // GetBaasAccountManagerForApplication
    s->On(130, Opens(MakeAccountManager)); // LoadOpenContext
    s->On(102, Opens([] { return MakeAsyncContext(kOffline); })); // AuthenticateApplicationAsync
    s->On(103, Opens([] { return MakeAsyncContext(kOffline); })); // CheckNetworkServiceAvailabilityAsync
    s->On(110, Ack());
    s->On(111, Ack());
    s->On(131, list);
    s->On(141, list);
    s->On(150, Returns<u8>(0));
    return s;
}
} // namespace

ConsoleSettings ReadConsoleSettings(const std::string& ini, HostConfig& cfg) {
    std::map<std::string, std::string> v;
    std::stringstream f(ini);
    std::string section;
    for (std::string line; std::getline(f, line);) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (!line.empty() && line[0] == '[') { section = line + "/"; continue; }
        if (const size_t eq = line.find('='); eq != std::string::npos) v[section + line.substr(0, eq)] = line.substr(eq + 1);
    }
    const auto number = [&](const std::string& name, u32 most, u32 otherwise) {
        const auto it = v.find(name), plain = v.find(name + "\\default");
        if (it == v.end() || (plain != v.end() && plain->second == "true")) return otherwise;
        char* end = nullptr;
        const unsigned long n = std::strtoul(it->second.c_str(), &end, 10);
        if (it->second == "true") return 1u;
        if (it->second == "false") return 0u;
        return end == it->second.c_str() || n > most ? otherwise : static_cast<u32>(n);
    };
    cfg.docked = number("[System]/use_docked_mode", 1, 1) != 0;
    cfg.language = kLanguages[number("[System]/language_index", kLanguageCount - 1, 1)];
    static constexpr i32 kRegions[7] = {0, 1, 2, 3, 5, 4, 4}; // Japan, USA, Europe, Australia, China, Korea, Taiwan
    cfg.region = kRegions[number("[System]/region_index", 6, 1)];
    // The user's choice for this one game (app/fpsunlock.go), whose own step has to follow the time that passes: a frame-rate mod does that.
    cfg.refresh_rate = std::clamp(number("[Renderer]/nexus_refresh_rate", 240, 60), 30u, 240u);
    ConsoleSettings s;
    cfg.speed_percent = number("[Core]/use_speed_limit", 1, 1) ? std::max(10u, number("[Core]/speed_limit", 1000, 100)) : 1000;
    s.vsync = number("[Renderer]/use_vsync", 3, s.vsync);
    s.aspect = number("[Renderer]/aspect_ratio", 4, 0);
    s.filter = number("[Renderer]/scaling_filter", 100, 1);
    s.device = static_cast<int>(number("[Renderer]/vulkan_device", 63, ~0u));
    s.antialiasing = number("[Renderer]/anti_aliasing", 100, 0);
    const u32 sound = number("[System]/sound_index", 2, 1); // 0 mono, 1 stereo, 2 surround (given out as stereo)
    s.mono = sound == 0;
    s.muted = number("[Audio]/audio_muted", 1, 0) != 0;
    s.silent = number("[Audio]/output_engine", 100, 0) == 3;
    static constexpr u32 kAnisotropy[6] = {0, 0, 2, 4, 8, 16};
    s.background_shaders = number("[Renderer]/use_asynchronous_shaders", 1, 0) != 0;
    s.anisotropy = kAnisotropy[number("[Renderer]/max_anisotropy", 5, 0)];
    return s;
}

u64 LanguageCodeValue(const std::string& code) {
    u64 v = 0;
    std::memcpy(&v, code.data(), std::min<size_t>(code.size(), 8));
    return v;
}

std::string SaveDataPath(const HostConfig& cfg, u8 space, u64 app, const u64 uid[2], u64 system_id, u8 type, u16 index); // fsp_srv.cpp

std::string EnsureAccountSave(const HostConfig& cfg, u64 program_id, const u64 uid[2]) {
    // the user's save, and what else the control data declares (control.nacp: device save size at 0x3090,
    // temporary storage at 0x3168, cache storage at 0x3170)
    const auto declared = [&](size_t at) { i64 v = 0; if (at + 8 <= cfg.control.size()) std::memcpy(&v, cfg.control.data() + at, 8); return v > 0; };
    const u64 nobody[2] = {};
    if (std::string e = CreateSave(cfg, 1, program_id, uid, 1, 0); !e.empty()) return e;
    if (declared(0x3090)) if (std::string e = CreateSave(cfg, 1, program_id, nobody, 3, 0); !e.empty()) return e;
    if (declared(0x3168)) if (std::string e = CreateSave(cfg, 3, program_id, nobody, 4, 0); !e.empty()) return e;
    if (declared(0x3170)) if (std::string e = CreateSave(cfg, 1, program_id, nobody, 5, 0); !e.empty()) return e;
    return "";
}
std::string CreateSave(const HostConfig& cfg, u8 space, u64 program_id, const u64 uid[2], u8 type, u16 index) {
    if (cfg.save_root.empty()) return "no save folder configured";
    const std::filesystem::path dir = PathOf(SaveDataPath(cfg, space, program_id, uid, 0, type, index));
    std::error_code ec;
    if (std::filesystem::is_directory(dir / "committed", ec) || std::filesystem::is_directory(dir / "previous", ec)) return "";
    std::filesystem::create_directories(dir / "committed", ec);
    return ec ? "cannot create " + Utf8Of(dir) : "";
}

std::shared_ptr<kernel::ServiceObject> MakeSystemService(const std::string& name, std::shared_ptr<HostConfig> cfg) {
    if (name == "apm") return MakeApm(cfg);
    if (name == "set") return MakeSet(cfg);
    if (name == "set:sys") return MakeSetSys(cfg);
    if (name == "lm") return MakeLm();
    if (name == "acc:u0" || name == "acc:u1") return MakeAccU0(name, cfg);
    return nullptr;
}

} // namespace nexus::horizon
