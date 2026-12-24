// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel (Stage 2): sessions and the host-service boundary. Original NEXUS code.
//
// A client gets a ClientSession from svcConnectToNamedPort or from a service reply. svcSendSyncRequest
// reads the HIPC message from the client's TLS buffer (hipc.h), and the CMIF layer (the raw-data
// protocol inside HIPC: "SFCI" request / "SFCO" response, command id, arguments) dispatches it to a
// ServiceObject. A ServiceObject is NEXUS's own implementation of a Horizon service interface,
// written from public documentation. Guest-code servers (real system modules, svcReplyAndReceive)
// will sit behind the same ClientSession later.
//
// Protocols (layouts from switchbrew's HIPC page and cross-checked against libnx's sf/cmif.h and
// sf/tipc.h by tests/test_ipc.cpp, which drives these paths with libnx's own message code):
//  * CMIF requests and control messages ("SFCI"/"SFCO"), including domains: after
//    ConvertCurrentObjectToDomain a session multiplexes objects by id; requests carry a 16-byte
//    domain header (kind, input object count, payload size, target object id, token), responses a
//    16-byte header with the output object count, and output object ids follow the output data.
//  * TIPC (used by sm: since 12.0.0): the HIPC type is 16 + the command id, the raw data is the
//    arguments with no header, and the response raw data is the result followed by the output.
//
// No placeholder services: a service is registered only when it is implemented. A command a
// service does not implement returns HandlerStatus::NotImplemented and the client process is stopped
// with the service and command named; nothing invents a result.
#pragma once
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "kernel/hipc.h"
#include "kernel/object.h"
#include "kernel/result.h"

namespace nexus::kernel {

class Process;
class Thread;
class Kernel;
class ServiceObject;

enum class HandlerStatus : u8 {
    Replied,         // reply filled in
    NotImplemented,  // NEXUS gap: stop the client process, name the service and command
};

// Data that a reply brings and that takes a while to get (the game's files: disk, decryption, unpacking). With a host
// thread per core it is fetched outside of the kernel's lock, while the thread that asked waits and all others go on.
struct SlowRead {
    std::function<bool(u64 at, void* to, size_t n)> read; // by another thread, one piece after the other
    u64 address = 0, size = 0; // where it goes in the client's memory
    std::string what;          // for the message if it fails
};

// One CMIF request as a host service sees it.
struct CmifContext {
    CmifContext(Kernel& k, Process& p, Thread& t, const hipc::Message& m) : kernel(k), client(p), client_thread(t), request(m) {}
    Kernel& kernel;
    Process& client;
    Thread& client_thread;
    const hipc::Message& request;   // descriptors as the client sent them (client addresses)
    u32 command = 0;
    std::vector<u8> in;             // raw arguments after the 16-byte CMIF header
    u64 client_pid = 0;             // valid when request.send_pid
    std::vector<ObjectPtr> in_copy; // objects behind the client's copied handles (pseudo-handles resolved)
    std::vector<ObjectPtr> in_move; // objects behind the client's moved handles (closed in the client)

    // ---- reply ----
    Result result = result::Success;
    std::vector<u8> out;            // raw output after the CMIF header
    std::vector<std::shared_ptr<ServiceObject>> out_objects; // new sessions, moved to the client
    std::vector<ObjectPtr> out_copy; // kernel objects whose handles are copied to the client
    std::vector<std::shared_ptr<ServiceObject>> in_objects; // domain input objects (in the order sent)
    bool tipc = false;              // the request came as TIPC
    i64 wait_ns = 0;                // the client gets the reply after this time
    SlowRead slow;                  // with a reply that is otherwise complete (Kernel::core_threads only)
    std::string gap;                // set with NotImplemented: what is missing

    template <typename T> bool In(size_t off, T& v) const {
        if (off + sizeof(T) > in.size()) return false;
        std::memcpy(&v, in.data() + off, sizeof(T));
        return true;
    }
    template <typename T> void Out(const T& v) {
        const size_t o = out.size();
        out.resize(o + sizeof(T));
        std::memcpy(out.data() + o, &v, sizeof(T));
    }
    // Writes to the index-th output buffer the client described: B (receive) descriptors first,
    // then C (receive list) entries. Returns false if there is no such buffer or it is not writable.
    bool WriteOutBuffer(unsigned index, const void* data, size_t n, size_t* written);
    u64 OutBufferSize(unsigned index) const { // of that buffer; 0 when there is none
        const size_t b = request.b.size();
        return index < b ? request.b[index].size : index - b < request.c.size() ? request.c[index - b].size : 0;
    }
    // Reads the index-th X (pointer) buffer, or with `send` the index-th A (send) buffer, from the
    // client (host services read client memory directly).
    bool ReadInBuffer(unsigned index, std::vector<u8>& out, bool send = false) const;
    // A zero-terminated string in the index-th X buffer (at most the buffer's size).
    bool ReadInString(unsigned index, std::string& out) const;
    // HipcAutoSelect buffers: the client sends a map-alias buffer and a pointer buffer for each
    // argument and uses the one whose size is not zero.
    bool WriteAutoBuffer(unsigned index, const void* data, size_t n, size_t* written);
    bool ReadAutoBuffer(unsigned index, std::vector<u8>& out) const;
    u64 AutoBufferSize(unsigned index, bool out) const;
    HandlerStatus Gap(std::string what) { gap = std::move(what); return HandlerStatus::NotImplemented; }
};

class ServiceObject : public std::enable_shared_from_this<ServiceObject> {
public:
    virtual ~ServiceObject() = default;
    virtual const char* Name() const = 0;
    virtual HandlerStatus Dispatch(CmifContext& ctx) = 0;
};
using ServiceFactory = std::function<std::shared_ptr<ServiceObject>()>;

// The objects of a session converted to a CMIF domain, by object id.
struct Domain {
    std::map<u32, std::shared_ptr<ServiceObject>> objects;
    u32 next_id = 1;
    u32 Add(std::shared_ptr<ServiceObject> o) { objects[next_id] = std::move(o); return next_id++; }
};

// The client end of a session to a host service.
class ClientSession final : public KObject {
public:
    static constexpr ObjectType kType = ObjectType::ClientSession;
    ObjectType type() const override { return kType; }
    std::shared_ptr<ServiceObject> service; // the session's object (null once closed)
    std::shared_ptr<Domain> domain;         // set by ConvertCurrentObjectToDomain
};

// Pointer-buffer size NEXUS host services report through the CMIF control command
// QueryPointerBufferSize. Host services read X data straight from client memory, so this only
// steers clients that choose between X and A buffers by size.
constexpr u16 kHostPointerBufferSize = 0x8000;

} // namespace nexus::kernel
