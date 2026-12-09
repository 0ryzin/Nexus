// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel (Stage 2): ports, sessions and the service boundary (interface). Original NEXUS code.
//
// Model (as on Horizon): a server owns a ServerPort; a client connects (svcConnectToNamedPort /
// svcConnectToPort) and gets a ClientSession whose other end is a ServerSession. The client calls
// svcSendSyncRequest with a message in its TLS buffer and blocks; the kernel parses the message
// (hipc.h), translates handles (copy: new handle to the same object in the server's table; move:
// transferred) and buffers (X into the server's receive list, A/B/W mapped into the server's address
// space with the documented permissions: A read-only, B read-write), and delivers it when the server
// is in svcReplyAndReceive. The reply travels back the same way and wakes the client.
//
// A server is either
//   * guest code (a real system module running on the NEXUS CPU), which receives through
//     svcReplyAndReceive like on hardware, or
//   * host code implementing ServiceHandler: a NEXUS implementation of a Horizon service, written
//     from public documentation and behaving like the real one for every command it accepts.
// Both sit behind the same ServerSession, so the client cannot tell them apart and a host service
// can later be replaced by the real module without changing the kernel.
//
// No placeholder services: a port is registered only when a real implementation exists. Connecting
// to a name nobody registered fails with an error result (which one the real kernel returns is to be
// confirmed from the documentation when ConnectToNamedPort is implemented), and a host service that
// receives a command it does not implement reports it as a NEXUS gap (the process is stopped with the
// service and command named), instead of answering with an invented success.
//
// Status: interface only. Message translation, ports and sessions are not implemented yet.
#pragma once
#include <memory>
#include <string>

#include "kernel/hipc.h"
#include "kernel/object.h"
#include "kernel/result.h"

namespace nexus::kernel {

class Process;
class Thread;

// A request as the server sees it, after the kernel translated it into the server's terms.
struct IpcRequest {
    hipc::Message message;              // handles already translated into the server's table
    std::shared_ptr<Process> client;    // for buffer access and the client process id
    std::shared_ptr<Thread> client_thread;
};

enum class HandlerStatus : u8 {
    Replied,         // `reply` holds the response; the kernel delivers it and wakes the client
    Deferred,        // reply later (the service keeps the request and answers via ServerSession)
    NotImplemented,  // NEXUS gap: stop the client process, name the service and command
};

class ServiceHandler {
public:
    virtual ~ServiceHandler() = default;
    virtual const char* ServiceName() const = 0;
    virtual HandlerStatus Handle(IpcRequest& request, hipc::Message& reply) = 0;
};

// Named ports (svcConnectToNamedPort "sm:" and friends) and the service manager's registry are kept
// by the kernel and the sm implementation; both register only implemented services.
class PortRegistry {
public:
    virtual ~PortRegistry() = default;
    virtual Result RegisterNamedPort(const std::string& name, std::shared_ptr<ServiceHandler> handler) = 0;
    // An error result if nothing is registered under `name` (exact code: see the note above).
    virtual Result ConnectNamed(const std::string& name, Process& client, u32* out_handle) = 0;
};

} // namespace nexus::kernel
