// SPDX-License-Identifier: GPL-3.0-or-later
// "sm:" (nn::sm::detail::IUserInterface), the service manager. Original NEXUS code.
// Commands from https://switchbrew.org/wiki/Services_API: 0 RegisterClient (PID descriptor + reserved
// u64), 1 GetServiceHandle (service name as a zero-padded u64 -> session handle). RegisterService and
// UnregisterService (2, 3) serve guest-code servers and are not implemented yet.
#include "gpu/gpu.h"
#include "horizon/services.h"

namespace nexus::horizon {

namespace {

class SmUser final : public kernel::ServiceObject {
public:
    const char* Name() const override { return "sm:"; }
    kernel::HandlerStatus Dispatch(kernel::CmifContext& c) override {
        switch (c.command) {
        case 0: // RegisterClient
            if (!c.request.send_pid) return c.Gap("RegisterClient without a PID descriptor");
            registered_ = true;
            return kernel::HandlerStatus::Replied;
        case 1: { // GetServiceHandle
            u64 raw = 0;
            if (!c.In(0, raw)) return c.Gap("GetServiceHandle without a service name");
            std::string name;
            for (int i = 0; i < 8 && ((raw >> (8 * i)) & 0xFF); ++i) name += static_cast<char>((raw >> (8 * i)) & 0xFF);
            // Real sm: refuses clients that did not register; the exact result is not documented on
            // switchbrew, so NEXUS reports the situation instead of inventing one.
            if (!registered_) return c.Gap("GetServiceHandle(\"" + name + "\") before RegisterClient");
            auto f = c.kernel.FindService(name);
            if (!f && c.client.homebrew) { // it runs with a game's rights, and most programs go on without the system's services
                c.kernel.Notice("this program asks for the service \"" + name + "\", which NEXUS does not have; it is told that it may not use it");
                c.result = kernel::Result{21, 8}; // not allowed
                return kernel::HandlerStatus::Replied;
            }
            if (!f) return c.Gap("service \"" + name + "\" is not implemented in NEXUS");
            c.out_objects.push_back(f());
            c.kernel.Trace("sm: handed out a session to \"" + name + "\"");
            return kernel::HandlerStatus::Replied;
        }
        default: return kernel::HandlerStatus::NotImplemented;
        }
    }

private:
    bool registered_ = false;
};

} // namespace

std::shared_ptr<kernel::ServiceObject> MakeCsrng();                                // csrng.cpp
std::shared_ptr<kernel::ServiceObject> MakeFspSrv(std::shared_ptr<HostConfig> cfg); // fsp_srv.cpp
std::shared_ptr<kernel::ServiceObject> MakeAppletOE(std::shared_ptr<HostConfig> cfg, std::function<u64()> create_layer,
                                                    std::function<std::shared_ptr<kernel::ServiceObject>()> graphics_system); // am.cpp
std::function<std::shared_ptr<kernel::ServiceObject>(const std::string&)> MakeTimeServices(std::shared_ptr<HostConfig> cfg); // time_service.cpp
std::shared_ptr<kernel::ServiceObject> MakeHid(std::shared_ptr<HostConfig> cfg);      // hid.cpp
std::shared_ptr<void> MakeNvState(std::shared_ptr<gpu::Gpu> gpu, bool thread);                      // nvdrv.cpp
std::shared_ptr<kernel::ServiceObject> MakeNvdrv(const std::string& name, std::shared_ptr<void> state);
std::shared_ptr<void> MakeViState(std::shared_ptr<HostConfig> cfg, std::shared_ptr<gpu::Gpu> gpu); // vi.cpp
std::function<std::shared_ptr<kernel::ServiceObject>()> MakeGraphicsSystem(std::shared_ptr<HostConfig> cfg, std::shared_ptr<gpu::Gpu> gpu,
                                                                             std::function<std::shared_ptr<kernel::ServiceObject>()> nvdrv); // nx2.cpp
u64 ViCreateManagedLayer(const std::shared_ptr<void>& state);
std::shared_ptr<kernel::ServiceObject> MakeVi(const std::string& name, std::shared_ptr<void> state);
std::shared_ptr<kernel::ServiceObject> MakeAudout(std::shared_ptr<HostConfig> cfg); // audout.cpp
std::shared_ptr<kernel::ServiceObject> MakeAudren(std::shared_ptr<HostConfig> cfg); // audren.cpp
std::shared_ptr<kernel::ServiceObject> MakeAudinManager(); // content_services.cpp
void RegisterSwitch2Audio(kernel::Kernel& k, std::shared_ptr<HostConfig> cfg, std::function<std::shared_ptr<kernel::ServiceObject>(const char*)> manager); // nx2_audio.cpp
std::shared_ptr<kernel::ServiceObject> MakeHwopus();                                // hwopus.cpp
std::shared_ptr<kernel::ServiceObject> MakeMii(bool system, std::shared_ptr<HostConfig> cfg); // mii_irs.cpp
std::shared_ptr<kernel::ServiceObject> MakeIrs();
std::shared_ptr<kernel::ServiceObject> MakeSystemService(const std::string& name, std::shared_ptr<HostConfig> cfg); // system_services.cpp

void RegisterServices(kernel::Kernel& k, std::shared_ptr<HostConfig> cfg) {
    if (!cfg) cfg = std::make_shared<HostConfig>();
    k.RegisterNamedPort("sm:", [] { return std::make_shared<SmUser>(); });
    k.RegisterService("csrng", [] { return MakeCsrng(); });
    k.RegisterService("fsp-srv", [cfg] { return MakeFspSrv(cfg); });
    // one GPU and one display per kernel; nvdrv sessions of the application share the driver state
    auto gpu = std::make_shared<gpu::Gpu>();
    gpu->renderer = cfg->renderer;
    gpu->shader_cache = cfg->shader_cache;
    auto nv = MakeNvState(gpu, cfg->gpu_thread);
    for (const char* name : {"nvdrv", "nvdrv:a"})
        k.RegisterService(name, [nv, n = std::string(name)] { return MakeNvdrv(n, nv); });
    auto vi = MakeViState(cfg, gpu);
    for (const char* name : {"vi:u", "vi:s", "vi:m"}) k.RegisterService(name, [vi, n = std::string(name)] { return MakeVi(n, vi); });
    // am keeps one state per kernel (one application): every session to appletOE sees it; its
    // CreateManagedDisplayLayer makes the layer vi's OpenLayer then opens
    auto am = MakeAppletOE(cfg, [vi] { return ViCreateManagedLayer(vi); }, MakeGraphicsSystem(cfg, gpu, [nv] { return MakeNvdrv("nvdrv", nv); }));
    k.RegisterService("appletOE", [am] { return am; });
    auto hid = MakeHid(cfg); // one controller state per kernel
    k.RegisterService("hid", [hid] { return hid; });
    const auto time = MakeTimeServices(cfg); // one set of clocks per kernel
    for (const char* name : {"time:u", "time:a", "time:s"})
        k.RegisterService(name, [time, n = std::string(name)] { return time(n); });
    k.RegisterService("audout:u", [cfg] { return MakeAudout(cfg); });
    auto audren = MakeAudren(cfg); // the output devices' volumes are shared by every session
    k.RegisterService("audren:u", [audren] { return audren; });
    RegisterSwitch2Audio(k, cfg, [cfg, audren](const char* name) -> std::shared_ptr<kernel::ServiceObject> {
        return !std::strcmp(name, "audren:u") ? audren : !std::strcmp(name, "audout:u") ? MakeAudout(cfg) : MakeAudinManager();
    });
    k.RegisterService("hwopus", [] { return MakeHwopus(); });
    k.RegisterService("mii:u", [cfg] { return MakeMii(false, cfg); });
    k.RegisterService("mii:e", [cfg] { return MakeMii(true, cfg); });
    auto irs = MakeIrs(); // one block of shared memory per kernel
    k.RegisterService("irs", [irs] { return irs; });
    for (const char* name : {"apm", "set", "set:sys", "lm", "acc:u0", "acc:u1"})
        k.RegisterService(name, [cfg, n = std::string(name)] { return MakeSystemService(n, cfg); });
    RegisterOfflineServices(k);
    RegisterContentServices(k, cfg);
    RegisterMoreServices(k, cfg);
    RegisterPlayLogServices(k, cfg);
    RegisterJitService(k);
}

} // namespace nexus::horizon
