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
#include "horizon/play_log.h"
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

// A command only the Switch 2 has
TableService::Fn ForSwitch2(TableService::Fn f) {
    return [f = std::move(f)](CmifContext& c) { return c.client.switch2 ? f(c) : HandlerStatus::NotImplemented; };
}

struct AmState {
    std::shared_ptr<HostConfig> cfg;
    std::function<u64()> create_layer; // vi's managed layers
    std::function<std::shared_ptr<kernel::ServiceObject>()> graphics_system; // the Switch 2's (nx2.cpp)
    std::deque<u32> messages;
    std::shared_ptr<kernel::ReadableEvent> message_event = std::make_shared<kernel::ReadableEvent>();
    std::shared_ptr<kernel::ReadableEvent> never = std::make_shared<kernel::ReadableEvent>(); // events nothing in NEXUS signals yet
    std::shared_ptr<kernel::ReadableEvent> ready = std::make_shared<kernel::ReadableEvent>(), sleep_lock = std::make_shared<kernel::ReadableEvent>();
    std::vector<std::vector<u8>> user_channel;
    u8 focus = 1; // InFocus
    bool preselect_popped = false;
    void Update() { message_event->signaled = !messages.empty(); }
};

std::shared_ptr<TableService> MakeLockAccessor() { // ILockAccessor: free, as no other program runs
    struct Lock { bool held = false; std::shared_ptr<kernel::ReadableEvent> free = std::make_shared<kernel::ReadableEvent>(); };
    auto l = std::make_shared<Lock>();
    l->free->signaled = true;
    auto s = std::make_shared<TableService>("am:ILockAccessor");
    s->On(1, [l](CmifContext& c) { // TryLock(u8 with an event) -> u8 locked, the event
        u8 with = 0;
        c.In(0, with);
        c.Out<u8>(l->held ? 0 : 1);
        l->held = true;
        if (with) c.out_copy.push_back(l->free);
        return kReplied;
    });
    s->On(2, [l](CmifContext&) { l->held = false; return kReplied; });
    s->On(3, GivesEvent(l->free));
    s->On(4, [l](CmifContext& c) { c.Out<u8>(l->held); return kReplied; });
    return s;
}
// ExecuteProgram(u32 kind, u64 value): another program of the application (0, by its index), or this one again (2)
HandlerStatus ExecuteProgram(AmState& st, CmifContext& c) {
    u32 kind = 0;
    u64 value = 0;
    if (!c.In(0, kind) || !c.In(8, value)) return c.Gap("ExecuteProgram: input");
    const u32 own = static_cast<u32>(c.client.program_id - ApplicationOf(c.client.program_id));
    if (kind != 0 && kind != 2) return c.Gap("ExecuteProgram: kind " + std::to_string(kind)); // (1: only on development consoles)
    if (kind == 0 && value > 0xFF) return c.Gap("ExecuteProgram: program " + std::to_string(value));
    st.cfg->next_program = static_cast<i32>(kind == 2 ? own : value);
    st.cfg->next_channel = std::move(st.user_channel);
    c.kernel.Trace("am: the program ends to start program " + std::to_string(st.cfg->next_program) + " of the application");
    c.client.exit_requested = true;
    return kReplied;
}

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
        s->On(7, Returns<u8>(0));        // GetCradleStatus: none
        s->On(20, [st](CmifContext& c) { // PushToGeneralChannel
            auto d = TakeStorage(c);
            if (!d) return c.Gap("PushToGeneralChannel without a storage");
            c.kernel.Trace("am: PushToGeneralChannel (nothing here reads it)");
            return kReplied;
        });
        // the buttons of the system (home, capture) other programs could hold: 30 GetHomeButtonReaderLockAccessor,
        // 31 GetReaderLockAccessorEx(u32 button), 32 GetWriterLockAccessorEx(u32 button)
        for (u32 cmd : {30u, 31u, 32u}) s->On(cmd, Opens(MakeLockAccessor));
        s->On(40, [](CmifContext& c) { for (int k = 0; k < 4; ++k) c.Out<u32>(0); return kReplied; }); // GetCradleFwVersion
        s->On(91, [cfg](CmifContext& c) { c.Out<u32>(DefaultPerformance(cfg->docked)); return kReplied; }); // GetCurrentPerformanceConfiguration
        s->On(110, Opens([] { return std::make_shared<TableService>("am:IMyGpuErrorHandler"); }));     // OpenMyGpuErrorHandler
        s->On(120, Returns<i32>(0));     // GetAppletLaunchedHistory: none
        s->On(200, Returns<u32>(0));     // GetOperationModeSystemInfo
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
        for (u32 cmd : {310u, 610u, 611u, 650u, 651u, 2010u}) if (!s->Has(cmd)) s->On(cmd, UnknownForSwitch2("ICommonStateGetter"));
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
        s->On(9, GivesEvent(st->ready)); // GetLibraryAppletLaunchableEvent: at any time (libnx waits for it before each one)
        s->On(44, [st](CmifContext& c) { const u64 layer = st->create_layer(); c.Out<u64>(layer); c.Out<u64>(st->create_layer()); return kReplied; }); // CreateManagedDisplaySeparableLayer -> the picture's, the recording's
        s->On(45, Ack()); // SetManagedDisplayLayerSeparationMode
        s->On(46, Ack()); // SetRecordingLayerCompositionEnabled
        s->On(40, [st](CmifContext& c) { c.Out<u64>(st->create_layer()); return kReplied; }); // CreateManagedDisplayLayer -> layer id (vi)
        s->On(63, Returns<u32>(0));
        s->On(69, Returns<u8>(0));
        s->On(90, Returns<u64>(0)); // no suspension so far
        s->On(91, GivesEvent(st->never));
        s->On(2000, ForSwitch2([st](CmifContext& c) { // the graphics system, as a handle even in a domain
            auto session = std::make_shared<kernel::ClientSession>();
            session->service = st->graphics_system();
            c.out_copy.push_back(std::move(session));
            return kReplied;
        }));
        for (u32 cmd : {73u, 211u, 220u, 221u, 230u, 240u, 2100u, 2200u, 2300u, 2400u, 2401u, 2402u}) s->On(cmd, UnknownForSwitch2("ISelfController"));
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
        s->On(22, [](CmifContext& c) { // SetTerminateResult(u32): why the program is about to end
            u32 r = 0;
            c.In(0, r);
            c.kernel.Trace("am: the program gives the reason for its end: " + std::to_string(2000 + (r & 0x1FF)) + "-" + std::to_string(10000 + (r >> 9 & 0x1FFF)).substr(1));
            return kReplied;
        });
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
        s->On(110, [cfg](CmifContext& c) { return AnswerPlayStatistics(c, cfg->play_log.get(), nullptr); }); // QueryApplicationPlayStatistics
        s->On(111, [cfg](CmifContext& c) { // ...ByUid
            u64 user[2] = {};
            if (!c.In(0, user)) return c.Gap("QueryApplicationPlayStatisticsByUid: arguments");
            return AnswerPlayStatistics(c, cfg->play_log.get(), user);
        });
        s->On(121, [st](CmifContext&) { st->user_channel.clear(); return kReplied; });
        s->On(122, [st](CmifContext& c) { // UnpopToUserChannel
            auto d = TakeStorage(c);
            if (!d) return c.Gap("UnpopToUserChannel without a storage");
            st->user_channel.push_back(d->data->All());
            return kReplied;
        });
        s->On(120, [st](CmifContext& c) { return ExecuteProgram(*st, c); });
        s->On(123, Returns<i32>(cfg->previous_program)); // GetPreviousProgramIndex
        s->On(24, Returns<u64>(0));  // GetLaunchStorageInfoForDebug: the program's own storage, no update's
        s->On(35, [](CmifContext& c) { c.Out<i64>(0x100000000); c.Out<i64>(0x100000000); return kReplied; }); // GetDeviceSaveDataSizeMax
        s->On(36, Returns<u32>(0));           // GetLimitedApplicationLicense: not limited
        s->On(37, GivesEvent(st->never));     // GetLimitedApplicationLicenseUpgradableEvent
        for (u32 cmd : {70u, 71u, 80u})       // RequestToShutdown, RequestToReboot, ExitAndRequestToShowThanksMessage: the game ends
            s->On(cmd, [](CmifContext& c) { c.client.exit_requested = true; return kReplied; });
        for (u32 cmd : {72u, 181u, 1001u}) s->On(cmd, Ack()); // RequestToSleep (NEXUS does not sleep), UpgradeLaunchRequiredVersion, PrepareForJit
        s->On(140, GivesEvent(st->never));
        s->On(141, [](CmifContext& c) { c.result = kNoDataInChannel; return kReplied; });
        s->On(150, GivesEvent(st->never));
        s->On(151, [](CmifContext& c) { c.result = kNoDataInChannel; return kReplied; });
        s->On(160, GivesEvent(st->ready)); // GetHealthWarningDisappearedSystemEvent: it is not shown
        s->On(180, Returns<u32>(0));
        s->On(200, Returns<u32>(0)); // GetLastApplicationExitReason
        s->On(210, GivesEvent(st->never));
        s->On(320, ForSwitch2(Returns<u16>(0))); // asked at the start, in nn::oe::Initialize; what the bytes mean is not known
        s->On(321, ForSwitch2(Returns<u8>(0)));
        for (u32 cmd : {112u, 113u, 220u, 230u, 310u, 330u}) if (!s->Has(cmd)) s->On(cmd, UnknownForSwitch2("IApplicationFunctions"));
        return s;
    };
    auto winding = [] {
        auto s = std::make_shared<TableService>("am:IProcessWindingController");
        s->On(0, Returns<u32>(0)); // GetLaunchReason: a normal start
        return s;
    };
    auto debug = [] { return std::make_shared<TableService>("am:IDebugFunctions"); };
    const auto scale = [] { // the Switch 2's: how large the console wants pictures; 10, 20 or 30, and here it never changes
        auto s = std::make_shared<TableService>("am:IGraphicsScaleController");
        s->On(10, [](CmifContext& c) { c.Out<u32>(10); c.Out<u32>(0); c.Out<u32>(0); return kReplied; });
        s->On(1050, Ack());
        return s;
    };
    auto proxy = std::make_shared<TableService>("am:IApplicationProxy");
    for (u32 cmd : {50u, 70u, 80u, 90u}) proxy->On(cmd, ForSwitch2(Opens([cmd] { return std::make_shared<TableService>("am:IApplicationProxy " + std::to_string(cmd)); })));
    proxy->On(40, ForSwitch2(Opens([] { return std::make_shared<TableService>("am:IApplicationProxy 40"); }))).On(60, ForSwitch2(Opens(scale)));
    proxy->On(0, Opens(common)).On(1, Opens(self)).On(2, Opens(window)).On(3, Opens(audio)).On(4, Opens(display))
        .On(11, Opens(creator)).On(20, Opens(functions)).On(10, Opens(winding)).On(1000, Opens(debug));
    return proxy;
}
} // namespace

std::shared_ptr<kernel::ServiceObject> MakeAppletOE(std::shared_ptr<HostConfig> cfg, std::function<u64()> create_layer,
                                                    std::function<std::shared_ptr<kernel::ServiceObject>()> graphics_system) {
    auto st = std::make_shared<AmState>();
    st->cfg = std::move(cfg);
    st->create_layer = std::move(create_layer);
    st->graphics_system = std::move(graphics_system);
    st->user_channel = std::move(st->cfg->user_channel); // what the program before it left
    st->ready->signaled = true;
    st->messages.push_back(kMsgFocusStateChanged);
    st->Update();
    auto s = std::make_shared<TableService>("appletOE");
    s->On(0, [st](CmifContext& c) { c.out_objects.push_back(MakeApplicationProxy(st)); return kReplied; }); // OpenApplicationProxy(pid, process handle)
    s->On(10, ForSwitch2([st](CmifContext& c) { c.out_objects.push_back(MakeApplicationProxy(st)); return kReplied; })); // the same, as the Switch 2's SDK asks
    return s;
}

} // namespace nexus::horizon
