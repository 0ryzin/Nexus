// SPDX-License-Identifier: GPL-3.0-or-later
// Smaller services some games open: the console's volume (audctl), accessories on the Joy-Con's rail
// (hidbus: none attached), error context (ectx:aw/w/r), alarms (notif:a), Bluetooth LE (btm:u: nothing
// found), the battery (psm), temperature (ts), and what the running program was started with (arp:r).
//
// Command numbers and layouts: libnx (audctl.c, hidbus.c, notif.c, btmu.c, psm.c; ISC, read, not copied)
// and switchbrew; ectx, arp and the ranges of values checked as interface facts against Lichii (GPL-3.0,
// commit ec988e1). Original NEXUS code.
#include <algorithm>
#include <cstring>
#include <map>

#include "horizon/services.h"
#include "horizon/table_service.h"
#include "kernel/kernel.h"
#include "kernel/process.h"

namespace nexus::horizon {

namespace {
using ServicePtr = std::shared_ptr<kernel::ServiceObject>;
std::shared_ptr<TableService> Table(const std::string& name) { return std::make_shared<TableService>(name); }
TableService::Fn QuietEvent() { return GivesEvent(std::make_shared<kernel::ReadableEvent>()); }

constexpr i32 kLoudest = 15;
// ---- audctl ----------------------------------------------------------------------------------------
ServicePtr MakeAudctl() { // the volumes as the console's own settings; NEXUS has a volume of its own on top
    struct State { std::map<u32, i32> volume; std::map<u32, bool> mute; std::map<u32, u32> mode; u32 headphones = 0; bool auto_mute = false; };
    auto st = std::make_shared<State>();
    auto s = Table("audctl");
    s->On(0, [st](CmifContext& c) { u32 t = 0; c.In(0, t); auto it = st->volume.find(t); c.Out<i32>(it == st->volume.end() ? kLoudest : it->second); return kReplied; }); // GetTargetVolume
    s->On(1, [st](CmifContext& c) { u32 t = 0; i32 v = 0; c.In(0, t); c.In(4, v); st->volume[t] = std::clamp(v, 0, kLoudest); return kReplied; });
    s->On(2, Returns<i32>(0));
    s->On(3, Returns<i32>(kLoudest));
    s->On(4, [st](CmifContext& c) { u32 t = 0; c.In(0, t); c.Out<u8>(st->mute[t]); return kReplied; }); // IsTargetMute
    s->On(5, [st](CmifContext& c) { u32 m = 0, t = 0; c.In(0, m); c.In(4, t); st->mute[t] = (m & 0xFF) != 0; return kReplied; });
    s->On(6, Returns<u8>(1));
    auto mode = [st](CmifContext& c) { u32 t = 0; c.In(0, t); auto it = st->mode.find(t); c.Out<u32>(it == st->mode.end() ? 2u : it->second); return kReplied; }; // stereo
    auto set_mode = [st](CmifContext& c) { u32 t = 0, m = 0; c.In(0, t); c.In(4, m); st->mode[t] = m; return kReplied; };
    s->On(9, mode).On(13, mode).On(10, set_mode).On(14, set_mode);
    s->On(12, Returns<u32>(0)); // GetForceMutePolicy: off
    s->On(17, [st](CmifContext& c) { c.In(0, st->headphones); return kReplied; });
    s->On(18, [st](CmifContext& c) { c.Out<u32>(st->headphones); return kReplied; });
    s->On(30, [st](CmifContext& c) { u8 on = 0; c.In(0, on); st->auto_mute = on != 0; return kReplied; });
    s->On(31, [st](CmifContext& c) { c.Out<u8>(st->auto_mute); return kReplied; });
    s->On(32, Returns<u32>(1)); // GetActiveOutputTarget: the speaker
    s->On(34, QuietEvent());
    return s;
}

// ---- hidbus: nothing is attached to a Joy-Con's rail -----------------------------------------------
ServicePtr MakeHidbus() {
    auto s = Table("hidbus");
    s->On(1, [](CmifContext& c) { c.Out<u64>(0); c.Out<u64>(0); return kReplied; }); // GetBusHandle -> no handle
    s->On(2, Returns<u8>(0)); // IsExternalDeviceConnected
    s->On(4, Ack());
    s->On(14, Ack()); // SetStatusManagerType
    return s;
}

// ---- ectx: what a program notes for an error report, which NEXUS does not make ---------------------
ServicePtr MakeEctx(const std::string& name) {
    auto s = Table(name);
    if (name == "ectx:r") return s;
    s->On(0, Opens([] { // CreateContextRegistrar
        auto r = Table("ectx:IContextRegistrar");
        r->On(0, Returns<u32>(0)); // Complete(u32) + the context -> its descriptor
        return r;
    }));
    s->On(1, Returns<u32>(0)); // CommitContext
    return s;
}

// ---- notif:a: the alarms a game sets; they are kept while it runs and never ring --------------------
ServicePtr MakeNotif() {
    struct Alarm { std::vector<u8> setting, parameter; };
    struct State { std::map<u16, Alarm> alarms; u16 last = 0; };
    auto st = std::make_shared<State>();
    auto s = Table("notif:a");
    constexpr size_t kSize = 0x40, kMost = 8;
    auto read = [](CmifContext& c, Alarm& a) {
        if (!c.ReadInBuffer(0, a.setting, true) || a.setting.size() < kSize) return false;
        a.setting.resize(kSize);
        c.ReadInBuffer(1, a.parameter, true);
        return true;
    };
    s->On(500, [st, read](CmifContext& c) { // RegisterAlarmSetting -> u16 id
        Alarm a;
        if (!read(c, a)) return c.Gap("RegisterAlarmSetting without its setting");
        if (st->alarms.size() >= kMost) return c.Gap("RegisterAlarmSetting: more than eight alarms (the console's result is not known to NEXUS)");
        const u16 id = ++st->last;
        std::memcpy(a.setting.data(), &id, 2);
        st->alarms[id] = std::move(a);
        c.kernel.Trace("notif: an alarm was set (NEXUS does not ring it)");
        c.Out<u16>(id);
        return kReplied;
    });
    s->On(510, [st, read](CmifContext& c) {
        Alarm a;
        if (!read(c, a)) return c.Gap("UpdateAlarmSetting without its setting");
        u16 id = 0;
        std::memcpy(&id, a.setting.data(), 2);
        auto it = st->alarms.find(id);
        if (it == st->alarms.end()) return c.Gap("UpdateAlarmSetting of an alarm that is not set");
        it->second = std::move(a);
        return kReplied;
    });
    s->On(520, [st](CmifContext& c) { // ListAlarmSettings -> i32
        const size_t room = c.request.b.empty() ? 0 : static_cast<size_t>(c.request.b[0].size / kSize);
        std::vector<u8> out;
        for (const auto& [id, a] : st->alarms) if (out.size() / kSize < room) out.insert(out.end(), a.setting.begin(), a.setting.end());
        if (!out.empty() && !c.WriteOutBuffer(0, out.data(), out.size(), nullptr)) return c.Gap("ListAlarmSettings: buffer");
        c.Out<i32>(static_cast<i32>(out.size() / kSize));
        return kReplied;
    });
    s->On(530, [st](CmifContext& c) { // LoadApplicationParameter(u16 id) -> u32 size
        u16 id = 0;
        c.In(0, id);
        auto it = st->alarms.find(id);
        if (it == st->alarms.end()) return c.Gap("LoadApplicationParameter of an alarm that is not set");
        const std::vector<u8>& p = it->second.parameter;
        const size_t n = std::min<size_t>(p.size(), c.request.b.empty() ? 0 : static_cast<size_t>(c.request.b[0].size));
        if (n && !c.WriteOutBuffer(0, p.data(), n, nullptr)) return c.Gap("LoadApplicationParameter: buffer");
        c.Out<u32>(static_cast<u32>(n));
        return kReplied;
    });
    s->On(540, [st](CmifContext& c) { u16 id = 0; c.In(0, id); st->alarms.erase(id); return kReplied; });
    s->On(1000, Ack());
    return s;
}

// ---- btm:u: Bluetooth LE, with no device in reach --------------------------------------------------
ServicePtr MakeBtmUser() {
    auto s = Table("btm:u");
    s->On(0, Opens([] {
        auto u = Table("btm:IBtmUserCore");
        for (u32 cmd : {0u, 17u, 21u, 26u, 33u}) { // Acquire*Event -> u8 valid, the event
            auto e = std::make_shared<kernel::ReadableEvent>();
            u->On(cmd, [e](CmifContext& c) { c.Out<u8>(1); c.out_copy.push_back(e); return kReplied; });
        }
        for (u32 cmd : {3u, 4u, 6u, 7u, 8u, 9u, 19u, 36u, 37u}) u->On(cmd, Ack());            // scans start and find nothing
        for (u32 cmd : {5u, 10u, 20u, 25u, 27u, 29u, 31u, 32u}) u->On(cmd, Returns<u8>(0)); // how many were found
        return u;
    }));
    return s;
}

// ---- psm, ts ---------------------------------------------------------------------------------------
ServicePtr MakePsm() { // a console on its charger, full
    auto s = Table("psm");
    s->On(0, Returns<u32>(100)); // GetBatteryChargePercentage
    s->On(1, Returns<u32>(1));   // GetChargerType: enough power
    s->On(4, Returns<u8>(1));
    s->On(7, Opens([] {
        auto n = Table("psm:IPsmSession");
        n->On(0, QuietEvent());
        for (u32 cmd : {1u, 2u, 3u, 4u}) n->On(cmd, Ack());
        return n;
    }));
    s->On(12, Returns<u32>(3));  // GetBatteryVoltageState: good
    s->On(13, Returns<double>(100.0));
    s->On(14, Returns<u8>(1));
    s->On(15, Returns<double>(100.0));
    return s;
}
ServicePtr MakeTs() {
    auto s = Table("ts");
    s->On(0, [](CmifContext& c) { c.Out<i32>(-100); c.Out<i32>(100); return kReplied; }); // GetTemperatureRange
    s->On(1, Returns<i32>(35));    // GetTemperature
    s->On(3, Returns<i32>(35000)); // GetTemperatureMilliC
    s->On(4, Opens([] {
        auto n = Table("ts:ISession");
        n->On(0, [](CmifContext& c) { c.Out<i32>(-100); c.Out<i32>(100); return kReplied; });
        n->On(2, Ack());
        n->On(4, Returns<float>(35.0f)); // GetTemperature
        return n;
    }));
    return s;
}

// ---- arp:r -----------------------------------------------------------------------------------------
ServicePtr MakeArp(std::shared_ptr<HostConfig> cfg) {
    auto s = Table("arp:r");
    const kernel::Result unknown{157, 1}; // no such program
    auto launch = [unknown](bool by_id) {
        return [by_id, unknown](CmifContext& c) { // -> u64 application, u32 version, u8 the storages of the base and the update, 0x10 bytes in all
            u64 which = 0;
            c.In(0, which);
            const u64 own = ApplicationOf(c.client.program_id);
            if (by_id ? which != own : which != c.client_pid) { c.result = unknown; return kReplied; }
            c.Out<u64>(own);
            c.Out<u32>(0);
            c.Out<u8>(5); // the SD card
            c.Out<u8>(0); // no update of its own
            c.Out<u16>(0);
            return kReplied;
        };
    };
    auto control = [cfg, unknown](bool by_id) {
        return [cfg, by_id, unknown](CmifContext& c) {
            u64 which = 0;
            c.In(0, which);
            if (cfg->control.size() < 0x4000 || (by_id ? which != ApplicationOf(c.client.program_id) : which != c.client_pid)) { c.result = unknown; return kReplied; }
            return c.WriteOutBuffer(0, cfg->control.data(), 0x4000, nullptr) ? kReplied : c.Gap("GetApplicationControlProperty: buffer");
        };
    };
    s->On(0, launch(false)).On(1, launch(true)).On(2, control(false)).On(3, control(true));
    return s;
}
} // namespace

void RegisterMoreServices(kernel::Kernel& k, std::shared_ptr<HostConfig> cfg) {
    k.RegisterService("audctl", MakeAudctl);
    k.RegisterService("hidbus", MakeHidbus);
    for (const char* n : {"ectx:aw", "ectx:w", "ectx:r"}) k.RegisterService(n, [n = std::string(n)] { return MakeEctx(n); });
    k.RegisterService("notif:a", MakeNotif);
    k.RegisterService("btm:u", MakeBtmUser);
    k.RegisterService("psm", MakePsm);
    k.RegisterService("ts", MakeTs);
    k.RegisterService("arp:r", [cfg] { return MakeArp(cfg); });
}

} // namespace nexus::horizon
