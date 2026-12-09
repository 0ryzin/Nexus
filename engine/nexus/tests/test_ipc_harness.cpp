// SPDX-License-Identifier: GPL-3.0-or-later
// Host side of tests/test_ipc.c: a NEXUS kernel with one process and thread, NEXUS's services plus a
// test service ("nxtest"), and the two SVCs libnx's IPC headers call. A message libnx builds in the
// host "TLS" buffer is copied to the guest thread's TLS, handled by NEXUS's svcSendSyncRequest
// path (kernel/ipc.cpp), and the reply is copied back for libnx to parse.
#include <cstdio>
#include <cstring>
#include <string>

#include "horizon/services.h"
#include "kernel/kernel.h"
#include "kernel/memory_state.h"
#include "runtime/runtime.h"

using namespace nexus;
using namespace nexus::kernel;

namespace nexus::kernel {
HandlerStatus SendSyncRequest(Kernel& k, Process& p, Thread& t, Handle h, std::string& gap); // ipc.cpp
}

namespace {
// "nxtest": 0 Add(u32, u32) -> u32; 1 OpenSub(u32 tag) -> object; 2 FillBuffer(u8 value) into B buffer 0
// "nxtest:sub": 0 GetTag -> u32; 1 AddTagOf(object) -> u32 (own tag + the input object's tag);
//               2 FailWithObject -> result 0x2A2 and an object that must not reach the client
class Sub final : public ServiceObject {
public:
    explicit Sub(u32 tag) : tag_(tag) {}
    const char* Name() const override { return "nxtest:sub"; }
    HandlerStatus Dispatch(CmifContext& c) override {
        switch (c.command) {
        case 0: c.Out<u32>(tag_); return HandlerStatus::Replied;
        case 1: {
            if (c.in_objects.size() != 1) return c.Gap("AddTagOf needs one input object");
            auto* o = dynamic_cast<Sub*>(c.in_objects[0].get());
            if (!o) return c.Gap("AddTagOf: input object is not a sub");
            c.Out<u32>(tag_ + o->tag_);
            return HandlerStatus::Replied;
        }
        case 2:
            c.out_objects.push_back(std::make_shared<Sub>(99));
            c.result = Result(0x2A2);
            return HandlerStatus::Replied;
        default: return HandlerStatus::NotImplemented;
        }
    }
    u32 tag_;
};
class Test final : public ServiceObject {
public:
    const char* Name() const override { return "nxtest"; }
    HandlerStatus Dispatch(CmifContext& c) override {
        switch (c.command) {
        case 0: {
            u32 a = 0, b = 0;
            if (!c.In(0, a) || !c.In(4, b)) return c.Gap("Add: short input");
            c.Out<u32>(a + b);
            return HandlerStatus::Replied;
        }
        case 1: {
            u32 tag = 0;
            if (!c.In(0, tag)) return c.Gap("OpenSub: short input");
            c.out_objects.push_back(std::make_shared<Sub>(tag));
            return HandlerStatus::Replied;
        }
        case 2: {
            u8 v = 0;
            if (!c.In(0, v) || c.request.b.empty()) return c.Gap("FillBuffer: input");
            std::string bytes(c.request.b[0].size, static_cast<char>(v));
            size_t n = 0;
            if (!c.WriteOutBuffer(0, bytes.data(), bytes.size(), &n)) return c.Gap("FillBuffer: not writable");
            return HandlerStatus::Replied;
        }
        default: return HandlerStatus::NotImplemented;
        }
    }
};

struct World {
    Kernel k;
    std::shared_ptr<Process> p;
    std::shared_ptr<Thread> t;
    alignas(16) u8 tls[kIpcBufferSize] = {};
    std::string gap;
    u64 buffer = 0;
    World() {
        horizon::RegisterServices(k);
        k.RegisterService("nxtest", [] { return std::make_shared<Test>(); });
        const Layout l = runtime::Runtime::DefaultLayout39();
        Capabilities caps;
        caps.allowed_svcs.set();
        p = k.CreateProcess("ipc-test", l, caps, 0, 64u << 20);
        k.MapNew(*p, l.stack.base, 0x10000, kernel::memstate::Stack, mem::PermRW);
        buffer = l.heap.base;
        k.MapNew(*p, buffer, 0x10000, kernel::memstate::Normal, mem::PermRW);
        Handle h = 0;
        k.CreateThread(*p, l.code.base, 0, l.stack.base + 0x10000, 44, 0, &t, &h);
    }
};
World* g;
} // namespace

extern "C" {
void* armGetTls(void) { return g->tls; }
u32 svcSendSyncRequest(Handle session) {
    g->p->memory->Write(g->t->tls_address, g->tls, sizeof g->tls);
    g->gap.clear();
    if (SendSyncRequest(g->k, *g->p, *g->t, session, g->gap) == HandlerStatus::NotImplemented) {
        std::printf("  (NEXUS gap: %s)\n", g->gap.c_str());
        return 0xF601; // reported by the test as a failure
    }
    g->p->memory->Read(g->t->tls_address, g->tls, sizeof g->tls);
    return static_cast<u32>(g->t->context.x[0]);
}
u32 svcCloseHandle(Handle h) { return g->p->handles.Close(h).raw(); }
Handle nx_connect_sm(void) { return g->k.AddSessionHandle(*g->p, g->k.FindNamedPort("sm:")()); }
u64 nx_buffer(void) { return g->buffer; }
void nx_read(u64 addr, void* dst, size_t n) { g->p->memory->Read(addr, dst, n); }
u64 nx_process_id(void) { return g->p->process_id; }
int nx_ipc_tests(void); // test_ipc.c
}

int main() {
    World w;
    g = &w;
    return nx_ipc_tests();
}
