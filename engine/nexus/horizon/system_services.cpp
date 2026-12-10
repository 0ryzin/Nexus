// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS system services an application opens at start-up: "apm", "set", "lm", "acc:u0". Written
// from switchbrew (PPC services, Settings services, Log services, Account services); command ids
// and layouts cross-checked with libnx's apm.c, set.c and acc.c (read, not copied). Original
// NEXUS code. The values they return are NEXUS's configured console state (HostConfig: language,
// region, the user account), not data taken from a console.
//
// apm: 0 OpenSession, 1 GetPerformanceMode. ISession: 0 SetPerformanceConfiguration,
//   1 GetPerformanceConfiguration (returns what was set; unset modes are a gap).
// set: 0 GetLanguageCode, 1 GetAvailableLanguageCodes, 2 MakeLanguageCode,
//   3 GetAvailableLanguageCodeCount, 4 GetRegionCode, 5 GetAvailableLanguageCodes2,
//   6 GetAvailableLanguageCodeCount2.
// lm: 0 OpenLogger. ILogger: 0 Log (A buffer: the SDK's binary log packet; NEXUS traces it raw),
//   1 SetDestination.
// acc:u0: 0 GetUserCount, 1 GetUserExistence, 2 ListAllUsers, 3 ListOpenUsers, 4 GetLastOpenedUser,
//   5 GetProfile, 50 IsUserRegistrationRequestPermitted, 51 TrySelectUserWithoutInteraction,
//   100/140 InitializeApplicationInfo. IProfile: 0 Get, 1 GetBase, 10 GetImageSize, 11 LoadImage.
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <map>
#include <system_error>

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
            if (it == configs->end()) return c2.Gap("GetPerformanceConfiguration before one was set (the console's default ids are not known to NEXUS)");
            c2.Out<u32>(it->second);
            return kReplied;
        });
        c.out_objects.push_back(ses);
        return kReplied;
    });
    s->On(1, [cfg](CmifContext& c) { c.Out<u32>(cfg->docked ? 1 : 0); return kReplied; }); // GetPerformanceMode: 0 normal (handheld), 1 boost (docked)
    return s;
}

std::shared_ptr<kernel::ServiceObject> MakeSet(std::shared_ptr<HostConfig> cfg) {
    auto s = std::make_shared<TableService>("set");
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
    p->On(10, Returns<u32>(sizeof kAvatar));
    p->On(11, [](CmifContext& c) {
        size_t w = 0;
        if (!c.WriteOutBuffer(0, kAvatar, sizeof kAvatar, &w)) return c.Gap("IProfile::LoadImage: no buffer");
        c.Out<u32>(sizeof kAvatar);
        return kReplied;
    });
    return p;
}

std::shared_ptr<kernel::ServiceObject> MakeAccU0(std::shared_ptr<HostConfig> cfg) {
    auto s = std::make_shared<TableService>("acc:u0");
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
    s->On(100, Ack());
    s->On(140, Ack());
    return s;
}
} // namespace

u64 LanguageCodeValue(const std::string& code) {
    u64 v = 0;
    std::memcpy(&v, code.data(), std::min<size_t>(code.size(), 8));
    return v;
}

std::string SaveDataPath(const HostConfig& cfg, u8 space, u64 app, const u64 uid[2], u64 system_id, u8 type, u16 index); // fsp_srv.cpp

std::string EnsureAccountSave(const HostConfig& cfg, u64 program_id, const u64 uid[2]) {
    if (cfg.save_root.empty()) return "no save folder configured";
    const std::filesystem::path dir = SaveDataPath(cfg, 1, program_id, uid, 0, 1, 0);
    std::error_code ec;
    if (std::filesystem::is_directory(dir / "committed", ec)) return "";
    std::filesystem::create_directories(dir / "committed", ec);
    return ec ? "cannot create " + dir.string() : "";
}

std::shared_ptr<kernel::ServiceObject> MakeSystemService(const std::string& name, std::shared_ptr<HostConfig> cfg) {
    if (name == "apm") return MakeApm(cfg);
    if (name == "set") return MakeSet(cfg);
    if (name == "lm") return MakeLm();
    if (name == "acc:u0") return MakeAccU0(cfg);
    return nullptr;
}

} // namespace nexus::horizon
