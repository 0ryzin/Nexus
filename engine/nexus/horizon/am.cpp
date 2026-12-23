// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS "appletOE" (am, application side): the applet manager as an application sees it. Written
// from switchbrew's "Applet Manager services" page; command ids and argument layouts cross-checked
// with libnx's applet.c (read, not copied). Original NEXUS code.
//
// The application is the only applet: it starts in focus, with one FocusStateChanged message
// pending (the message an application receives when it gains focus), in the operation and
// performance mode of the configured console state (handheld or docked).
//
// IApplicationProxy: 0 GetCommonStateGetter, 1 GetSelfController, 2 GetWindowController,
//   3 GetAudioController, 4 GetDisplayController, 11 GetLibraryAppletCreator,
//   20 GetApplicationFunctions, 1000 GetDebugFunctions.
// ICommonStateGetter: 0 GetEventHandle, 1 ReceiveMessage, 5 GetOperationMode, 6 GetPerformanceMode,
//   9 GetCurrentFocusState, 50 IsVrModeEnabled, 60 GetDefaultDisplayResolution,
//   61 GetDefaultDisplayResolutionChangeEvent, 66 SetCpuBoostMode.
// ISelfController: 0 Exit, 1 LockExit, 2 UnlockExit, 9 GetLibraryAppletLaunchableEvent,
//   10 SetScreenShotPermission, 11/12 Set{OperationMode,PerformanceMode}ChangedNotification,
//   13 SetFocusHandlingMode, 14 SetRestartMessageEnabled, 16 SetOutOfFocusSuspendingEnabled,
//   19 SetAlbumImageOrientation, 40 CreateManagedDisplayLayer, 50 SetHandlesRequestToDisplay,
//   62 SetIdleTimeDetectionExtension, 63 GetIdleTimeDetectionExtension, 65 ReportUserIsActive,
//   68 SetAutoSleepDisabled, 69 IsAutoSleepDisabled, 90 GetAccumulatedSuspendedTickValue,
//   91 GetAccumulatedSuspendedTickChangedEvent.
// IWindowController: 1 GetAppletResourceUserId, 10 AcquireForegroundRights.
// IAudioController: 0 SetExpectedMasterVolume, 1 GetMainAppletExpectedMasterVolume,
//   2 GetLibraryAppletExpectedMasterVolume, 3 ChangeMainAppletMasterVolume, 4 SetTransparentVolumeRate.
// ILibraryAppletCreator: 0 CreateLibraryApplet, 1, 2, 10 CreateStorage, 11 CreateTransferMemoryStorage,
//   12 CreateHandleStorage. The applets and the storages: applets.cpp.
// IApplicationFunctions: 1 PopLaunchParameter, 20 EnsureSaveData, 21 GetDesiredLanguage,
//   22 SetTerminateResult, 40 NotifyRunning, 67 SetGamePlayRecordingState,
//   130 GetGpuErrorDetectedSystemEvent, and the rest an application can use: the version and save sizes
//   from its control data, the user channel, play statistics (none), cache storage, blocking the home
//   button, recording (not supported), friend and notification channels (always empty).
// Values NEXUS does not know the console's exact answer for (cradle status codes, performance
// configuration ids, storage access past the end) are left as reported gaps.
#include <cstring>
#include <deque>

#include "horizon/applets.h"
#include "horizon/services.h"
#include "horizon/table_service.h"
#include "kernel/kernel.h"
#include "kernel/process.h"

namespace nexus::horizon {

namespace {
constexpr u32 kModuleAm = 128;
constexpr kernel::Result kNoMessages{kModuleAm, 3};     // 0x680 (libnx compares ReceiveMessage against it)
constexpr kernel::Result kNoDataInChannel{kModuleAm, 2}; // 0x480: nothing to pop

constexpr u32 kMsgFocusStateChanged = 15;
constexpr u64 kAppletResourceUserId = 0x100; // NEXUS's id for the application applet

struct AmState {
    std::shared_ptr<HostConfig> cfg;
    std::function<u64()> create_layer; // vi's managed layers
    std::deque<u32> messages;
    std::shared_ptr<kernel::ReadableEvent> message_event = std::make_shared<kernel::ReadableEvent>();
    std::shared_ptr<kernel::ReadableEvent> never = std::make_shared<kernel::ReadableEvent>(); // events nothing in NEXUS signals yet
    std::shared_ptr<kernel::ReadableEvent> ready = std::make_shared<kernel::ReadableEvent>(), sleep_lock = std::make_shared<kernel::ReadableEvent>();
    std::vector<std::vector<u8>> user_channel;
    u8 focus = 1; // InFocus
    bool preselect_popped = false;
    void Update() { message_event->signaled = !messages.empty(); }
};

std::shared_ptr<kernel::ServiceObject> MakeApplicationProxy(std::shared_ptr<AmState> st) {
    auto cfg = st->cfg;
    auto common = [st, cfg] {
        auto s = std::make_shared<TableService>("am:ICommonStateGetter");
        s->On(0, GivesEvent(st->message_event));
        s->On(1, [st](CmifContext& c) {
            if (st->messages.empty()) { c.result = kNoMessages; return kReplied; }
            c.Out<u32>(st->messages.front());
            st->messages.pop_front();
            st->Update();
            return kReplied;
        });
        s->On(5, [cfg](CmifContext& c) { c.Out<u8>(cfg->docked ? 1 : 0); return kReplied; });  // OperationMode: 0 handheld, 1 console
        s->On(6, [cfg](CmifContext& c) { c.Out<u32>(cfg->docked ? 1 : 0); return kReplied; }); // PerformanceMode: 0 normal, 1 boost
        s->On(9, [st](CmifContext& c) { c.Out<u8>(st->focus); return kReplied; });
        s->On(2, [](CmifContext& c) { c.Out<u32>(0); c.Out<u32>(0); return kReplied; });          // GetThisAppletKind: an application
        s->On(3, Ack());                 // AllowToEnterSleep
        s->On(4, Ack());
        s->On(8, Returns<u8>(0));        // GetBootMode: normal
        s->On(10, [st](CmifContext& c) { c.kernel.SignalEvent(*st->sleep_lock); return kReplied; }); // RequestToAcquireSleepLock: granted
        s->On(11, Ack());
        s->On(12, Ack());
        s->On(13, GivesEvent(st->sleep_lock));
        s->On(14, Returns<u64>(0));      // GetWakeupCount
        s->On(51, Ack());                // SetVrModeEnabled
        s->On(52, Ack());                // SetLcdBacklighOffEnabled
        s->On(53, Ack());
        s->On(54, Ack());
        s->On(55, Returns<u8>(0));       // IsInControllerFirmwareUpdateSection
        s->On(62, Returns<u32>(0));      // GetHdcpAuthenticationState
        s->On(63, GivesEvent(st->never));
        s->On(64, Ack());
        s->On(67, Ack());                // CancelCpuBoostMode
        s->On(68, Returns<u32>(0));      // GetBuiltInDisplayType
        s->On(80, Ack());
        s->On(90, Ack());
        s->On(300, Returns<u8>(cfg->region == 5 ? 2 : 1)); // GetSettingsPlatformRegion: 1 global, 2 China
        s->On(900, Ack());
        s->On(50, Returns<u8>(0));                                                              // IsVrModeEnabled
        s->On(60, [cfg](CmifContext& c) {                                                        // GetDefaultDisplayResolution
            c.Out<i32>(cfg->docked ? 1920 : 1280);
            c.Out<i32>(cfg->docked ? 1080 : 720);
            return kReplied;
        });
        s->On(61, GivesEvent(st->never));
        s->On(66, Ack()); // SetCpuBoostMode
        return s;
    };
    auto self = [st] {
        auto s = std::make_shared<TableService>("am:ISelfController");
        s->On(0, [](CmifContext& c) { c.client.exit_requested = true; return kReplied; }); // Exit: the program ends
        for (u32 cmd : {1u, 2u, 3u, 4u, 10u, 11u, 12u, 13u, 14u, 15u, 16u, 17u, 18u, 19u, 20u, 50u, 51u, 60u, 61u, 62u, 64u, 65u, 68u, 70u, 72u, 80u, 100u, 110u, 130u}) s->On(cmd, Ack());
        s->On(41, Returns<u8>(0)); // IsSystemBufferSharingEnabled
        s->On(67, Returns<u8>(0)); // IsIlluminanceAvailable
        s->On(66, Returns<float>(0.0f));
        s->On(71, [](CmifContext& c) { c.Out<u32>(0); c.Out<float>(0.0f); return kReplied; }); // GetCurrentIlluminanceEx
        s->On(9, GivesEvent(st->never));
        s->On(40, [st](CmifContext& c) { c.Out<u64>(st->create_layer()); return kReplied; }); // CreateManagedDisplayLayer -> layer id (vi)
        s->On(63, Returns<u32>(0));
        s->On(69, Returns<u8>(0));
        s->On(90, Returns<u64>(0)); // no suspension so far
        s->On(91, GivesEvent(st->never));
        return s;
    };
    auto window = [] {
        auto s = std::make_shared<TableService>("am:IWindowController");
        s->On(1, Returns<u64>(kAppletResourceUserId));
        s->On(2, Returns<u64>(0)); // GetAppletResourceUserIdOfCallerApplet: none
        for (u32 cmd : {10u, 11u, 12u, 20u, 21u}) s->On(cmd, Ack());
        return s;
    };
    auto audio = [] {
        auto s = std::make_shared<TableService>("am:IAudioController");
        for (u32 cmd : {0u, 3u, 4u}) s->On(cmd, Ack());
        s->On(1, Returns<float>(1.0f));
        s->On(2, Returns<float>(1.0f));
        return s;
    };
    auto display = [] { return std::make_shared<TableService>("am:IDisplayController"); };
    auto creator = [cfg] {
        auto s = std::make_shared<TableService>("am:ILibraryAppletCreator");
        s->On(0, [cfg](CmifContext& c) { // CreateLibraryApplet(u32 id, u32 mode)
            u32 id = 0, mode = 0;
            c.In(0, id); c.In(4, mode);
            c.out_objects.push_back(MakeLibraryApplet(id, mode, c.kernel, cfg));
            return kReplied;
        });
        s->On(1, Ack());
        s->On(2, Returns<u8>(0)); // AreAnyLibraryAppletsLeft
        s->On(10, [](CmifContext& c) { // CreateStorage(s64 size)
            i64 size = 0;
            if (!c.In(0, size) || size < 0 || size > (64 << 20)) return c.Gap("CreateStorage: size");
            c.out_objects.push_back(MakeStorage(std::vector<u8>(static_cast<size_t>(size))));
            return kReplied;
        });
        auto lent = [](size_t at) { // CreateTransferMemoryStorage(bool writable, s64 size), CreateHandleStorage(s64 size)
            return [at](CmifContext& c) {
                u64 size = 0;
                c.In(at, size);
                auto tm = c.in_copy.empty() ? nullptr : std::dynamic_pointer_cast<kernel::TransferMemory>(c.in_copy[0]);
                if (!tm || size > tm->size) return c.Gap("a storage of transfer memory without the memory");
                c.out_objects.push_back(std::make_shared<StorageObject>(std::make_shared<StorageData>(tm, size)));
                return kReplied;
            };
        };
        s->On(11, lent(8));
        s->On(12, lent(0));
        return s;
    };
    auto functions = [st, cfg] {
        auto s = std::make_shared<TableService>("am:IApplicationFunctions");
        s->On(1, [st, cfg](CmifContext& c) { // PopLaunchParameter(u32 kind)
            u32 kind = 0;
            c.In(0, kind);
            if (kind == 1 && !st->user_channel.empty()) { // what the program left for itself (or its next program)
                c.out_objects.push_back(MakeStorage(std::move(st->user_channel.back())));
                st->user_channel.pop_back();
                return kReplied;
            }
            if (kind == 2 && cfg->preselect_user && !st->preselect_popped) { // PreselectedUser
                std::vector<u8> d(0x88);
                const u32 magic = 0xC79497CA;
                std::memcpy(d.data(), &magic, 4);
                d[4] = 1;
                std::memcpy(d.data() + 8, cfg->user_id, 16);
                st->preselect_popped = true;
                c.out_objects.push_back(MakeStorage(std::move(d)));
                return kReplied;
            }
            c.result = kNoDataInChannel;
            return kReplied;
        });
        s->On(20, [cfg](CmifContext& c) { // EnsureSaveData(AccountUid) -> u64 required size (0: nothing missing)
            u64 uid[2] = {};
            if (!c.In(0, uid[0]) || !c.In(8, uid[1])) return c.Gap("EnsureSaveData: input");
            if (std::string e = EnsureAccountSave(*cfg, c.client.program_id, uid); !e.empty()) return c.Gap("EnsureSaveData: " + e);
            c.Out<u64>(0);
            return kReplied;
        });
        s->On(21, [cfg](CmifContext& c) { c.Out<u64>(LanguageCodeValue(cfg->language)); return kReplied; });
        s->On(22, Ack());          // SetTerminateResult
        s->On(40, Returns<u8>(0)); // NotifyRunning
        s->On(67, Ack());          // SetGamePlayRecordingState
        s->On(130, GivesEvent(st->never));
        // control.nacp: the display version at 0x3060, save data sizes from 0x3080 (account, its journal,
        // device, its journal)
        auto control = [cfg](size_t off, i64 otherwise) { i64 v = 0; if (off + 8 <= cfg->control.size()) std::memcpy(&v, cfg->control.data() + off, 8); return v > 0 ? v : otherwise; };
        s->On(23, [cfg](CmifContext& c) { // GetDisplayVersion
            char v[0x10] = "1.0.0";
            if (cfg->control.size() >= 0x3070 && cfg->control[0x3060]) std::memcpy(v, cfg->control.data() + 0x3060, 0xF);
            c.out.insert(c.out.end(), v, v + sizeof v);
            return kReplied;
        });
        s->On(25, Returns<u64>(0)); // ExtendSaveData: nothing missing (saves have no size limit here)
        s->On(26, [control](CmifContext& c) { // GetSaveDataSize(u8 type, user) -> s64 size, s64 journal
            u8 type = 1;
            c.In(0, type);
            const size_t at = type == 3 ? 0x3090 : 0x3080;
            c.Out<i64>(control(at, 0x4000000));
            c.Out<i64>(control(at + 8, 0x1000000));
            return kReplied;
        });
        s->On(27, [cfg](CmifContext& c) { // CreateCacheStorage(u16 index, s64 size, s64 journal) -> u32 target (1: the console's memory), u64 required size
            u16 index = 0;
            c.In(0, index);
            const u64 nobody[2] = {};
            if (std::string e = CreateSave(*cfg, 1, c.client.program_id, nobody, 5, index); !e.empty()) return c.Gap("CreateCacheStorage: " + e);
            c.Out<u32>(1); c.Out<u32>(0); c.Out<u64>(0);
            return kReplied;
        });
        s->On(28, [](CmifContext& c) { c.Out<i64>(0x100000000); c.Out<i64>(0x100000000); return kReplied; }); // GetSaveDataSizeMax
        s->On(29, [cfg](CmifContext& c) { // GetCacheStorageMax -> u32 the highest index, s64 the largest size (control.nacp 0x3188, 0x3180)
            u16 top = 0;
            if (cfg->control.size() >= 0x318A) std::memcpy(&top, cfg->control.data() + 0x3188, 2);
            c.Out<u32>(top); c.Out<u32>(0); c.Out<i64>(0x100000000);
            return kReplied;
        });
        for (u32 cmd : {30u, 31u, 32u, 33u, 60u, 66u, 68u, 90u, 100u, 101u, 102u, 124u, 131u, 170u, 190u}) s->On(cmd, Ack());
        s->On(50, [cfg](CmifContext& c) { // GetPseudoDeviceId: made of the user and the program, always the same
            c.Out<u64>(cfg->user_id[0] * 0x9E3779B97F4A7C15ull ^ c.client.program_id);
            c.Out<u64>(cfg->user_id[1] * 0xC2B2AE3D27D4EB4Full ^ c.client.program_id);
            return kReplied;
        });
        s->On(65, Returns<u8>(0));   // IsGamePlayRecordingSupported
        s->On(110, Returns<i32>(0)); // QueryApplicationPlayStatistics
        s->On(111, Returns<i32>(0));
        s->On(121, [st](CmifContext&) { st->user_channel.clear(); return kReplied; });
        s->On(122, [st](CmifContext& c) { // UnpopToUserChannel
            auto d = TakeStorage(c);
            if (!d) return c.Gap("UnpopToUserChannel without a storage");
            st->user_channel.push_back(d->data->All());
            return kReplied;
        });
        s->On(123, Returns<i32>(-1)); // GetPreviousProgramIndex
        s->On(140, GivesEvent(st->never));
        s->On(141, [](CmifContext& c) { c.result = kNoDataInChannel; return kReplied; });
        s->On(150, GivesEvent(st->never));
        s->On(151, [](CmifContext& c) { c.result = kNoDataInChannel; return kReplied; });
        s->On(160, GivesEvent(st->ready)); // GetHealthWarningDisappearedSystemEvent: it is not shown
        s->On(180, Returns<u32>(0));
        s->On(200, Returns<u32>(0)); // GetLastApplicationExitReason
        s->On(210, GivesEvent(st->never));
        return s;
    };
    auto debug = [] { return std::make_shared<TableService>("am:IDebugFunctions"); };
    auto proxy = std::make_shared<TableService>("am:IApplicationProxy");
    proxy->On(0, Opens(common)).On(1, Opens(self)).On(2, Opens(window)).On(3, Opens(audio)).On(4, Opens(display))
        .On(11, Opens(creator)).On(20, Opens(functions)).On(1000, Opens(debug));
    return proxy;
}
} // namespace

std::shared_ptr<kernel::ServiceObject> MakeAppletOE(std::shared_ptr<HostConfig> cfg, std::function<u64()> create_layer) {
    auto st = std::make_shared<AmState>();
    st->cfg = std::move(cfg);
    st->create_layer = std::move(create_layer);
    st->ready->signaled = true;
    st->messages.push_back(kMsgFocusStateChanged);
    st->Update();
    auto s = std::make_shared<TableService>("appletOE");
    s->On(0, [st](CmifContext& c) { c.out_objects.push_back(MakeApplicationProxy(st)); return kReplied; }); // OpenApplicationProxy(pid, process handle)
    return s;
}

} // namespace nexus::horizon
