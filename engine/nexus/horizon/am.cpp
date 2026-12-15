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
// ILibraryAppletCreator: 10 CreateStorage. IStorage: 0 Open. IStorageAccessor: 0 GetSize, 10 Write, 11 Read.
// IApplicationFunctions: 1 PopLaunchParameter, 20 EnsureSaveData, 21 GetDesiredLanguage,
//   22 SetTerminateResult, 40 NotifyRunning, 67 SetGamePlayRecordingState,
//   130 GetGpuErrorDetectedSystemEvent.
// Values NEXUS does not know the console's exact answer for (cradle status codes, performance
// configuration ids, storage access past the end) are left as reported gaps.
#include <cstring>
#include <deque>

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
    u8 focus = 1; // InFocus
    bool preselect_popped = false;
    void Update() { message_event->signaled = !messages.empty(); }
};

std::shared_ptr<kernel::ServiceObject> MakeStorage(std::shared_ptr<std::vector<u8>> data) {
    auto st = std::make_shared<TableService>("am:IStorage");
    st->On(0, [data](CmifContext& c) { // Open -> IStorageAccessor
        auto acc = std::make_shared<TableService>("am:IStorageAccessor");
        acc->On(0, [data](CmifContext& c2) { c2.Out<i64>(static_cast<i64>(data->size())); return kReplied; });
        acc->On(10, [data](CmifContext& c2) { // Write(s64 offset) + auto-select in buffer
            i64 off = 0;
            std::vector<u8> in;
            if (!c2.In(0, off) || !c2.ReadAutoBuffer(0, in)) return c2.Gap("IStorageAccessor::Write: input");
            if (off < 0 || static_cast<u64>(off) > data->size() || in.size() > data->size() - static_cast<u64>(off)) return c2.Gap("IStorageAccessor::Write past the end of the storage");
            std::memcpy(data->data() + off, in.data(), in.size());
            return kReplied;
        });
        acc->On(11, [data](CmifContext& c2) { // Read(s64 offset) + auto-select out buffer
            i64 off = 0;
            if (!c2.In(0, off)) return c2.Gap("IStorageAccessor::Read: input");
            const u64 n = c2.AutoBufferSize(0, true);
            if (off < 0 || static_cast<u64>(off) > data->size() || n > data->size() - static_cast<u64>(off)) return c2.Gap("IStorageAccessor::Read past the end of the storage");
            size_t w = 0;
            if (n && !c2.WriteAutoBuffer(0, data->data() + off, static_cast<size_t>(n), &w)) return c2.Gap("IStorageAccessor::Read: buffer not writable");
            return kReplied;
        });
        c.out_objects.push_back(acc);
        return kReplied;
    });
    return st;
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
        s->On(0, [](CmifContext& c) { return c.Gap("ISelfController::Exit (application exit is not wired to the front end yet)"); });
        for (u32 cmd : {1u, 2u, 10u, 11u, 12u, 13u, 14u, 16u, 19u, 50u, 62u, 65u, 68u}) s->On(cmd, Ack());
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
        s->On(10, Ack());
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
    auto creator = [] {
        auto s = std::make_shared<TableService>("am:ILibraryAppletCreator");
        s->On(10, [](CmifContext& c) { // CreateStorage(s64 size)
            i64 size = 0;
            if (!c.In(0, size) || size < 0 || size > (64 << 20)) return c.Gap("CreateStorage: size");
            c.out_objects.push_back(MakeStorage(std::make_shared<std::vector<u8>>(static_cast<size_t>(size))));
            return kReplied;
        });
        return s;
    };
    auto functions = [st, cfg] {
        auto s = std::make_shared<TableService>("am:IApplicationFunctions");
        s->On(1, [st, cfg](CmifContext& c) { // PopLaunchParameter(u32 kind)
            u32 kind = 0;
            c.In(0, kind);
            if (kind == 2 && cfg->preselect_user && !st->preselect_popped) { // PreselectedUser
                auto d = std::make_shared<std::vector<u8>>(0x88);
                const u32 magic = 0xC79497CA;
                std::memcpy(d->data(), &magic, 4);
                (*d)[4] = 1;
                std::memcpy(d->data() + 8, cfg->user_id, 16);
                st->preselect_popped = true;
                c.out_objects.push_back(MakeStorage(d));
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
    st->messages.push_back(kMsgFocusStateChanged);
    st->Update();
    auto s = std::make_shared<TableService>("appletOE");
    s->On(0, [st](CmifContext& c) { c.out_objects.push_back(MakeApplicationProxy(st)); return kReplied; }); // OpenApplicationProxy(pid, process handle)
    return s;
}

} // namespace nexus::horizon
