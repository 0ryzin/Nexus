// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel (Stage 2): svcSendSyncRequest for sessions served by NEXUS host services: HIPC
// parsing (hipc.h), CMIF request/response framing, handle transfer. Original NEXUS code.
// CMIF framing from https://switchbrew.org/wiki/HIPC ("SFCI"/"SFCO" headers, 16-byte aligned raw
// data with 0x10 bytes of padding in total).
#include <chrono>
#include <cstdio>
#include <cstring>
#include <span>

#include "kernel/kernel.h"

namespace nexus::kernel {

namespace {
constexpr u32 kSfci = 0x49434653; // "SFCI"
constexpr u32 kSfco = 0x4F434653; // "SFCO"
std::string Hex(u64 v) {
    char b[24];
    std::snprintf(b, sizeof b, "0x%llx", static_cast<unsigned long long>(v));
    return b;
}
} // namespace

bool CmifContext::WriteOutBuffer(unsigned index, const void* data, size_t n, size_t* written) {
    u64 addr = 0, size = 0;
    if (index < request.b.size()) {
        addr = request.b[index].address;
        size = request.b[index].size;
    } else if (index - request.b.size() < request.c.size()) {
        addr = request.c[index - request.b.size()].address;
        size = request.c[index - request.b.size()].size;
    } else {
        return false;
    }
    const size_t len = n < size ? n : static_cast<size_t>(size);
    if (len && client.memory->Write(addr, data, len) != MemFault::None) return false;
    if (written) *written = len;
    return true;
}

namespace {
// KernelOptions::keep_going: a command NEXUS does not have is told once and answered as a service answers a command
// number it does not know (2010-0221), with nothing returned.
void Unknown(Kernel& k, CmifContext& ctx, std::string& gap) {
    k.Notice(gap);
    gap.clear();
    ctx.gap.clear();
    ctx.result = Result(10, 221);
    ctx.out.clear();
    ctx.out_copy.clear();
    ctx.out_objects.clear();
}

// Sends the reply: handles first (sessions are moved, kernel objects copied), then the raw data.
// For CMIF, `raw_payload` is placed at the first 16-byte boundary (16 bytes of padding in total);
// for TIPC it starts right after the header and handle descriptor.
HandlerStatus Reply(Kernel& k, Process& p, u64 at, u64 size, Thread& t, const CmifContext& ctx, const std::vector<u8>& raw_payload, bool cmif,
                    const std::vector<std::shared_ptr<ServiceObject>>& move_sessions, std::string& gap, const char* name,
                    const std::shared_ptr<Domain>& clone_domain = nullptr) {
    cpu::State& regs = t.context;
    hipc::Message reply;
    reply.type = hipc::MessageType::Invalid;
    for (auto& o : ctx.out_copy) {
        Handle nh = 0;
        if (!p.handles.Add(o, &nh).ok()) { regs.x[0] = result::OutOfHandles.raw(); return HandlerStatus::Replied; }
        reply.copy_handles.push_back(nh);
    }
    for (auto& s : move_sessions) {
        const Handle nh = k.AddSessionHandle(p, s, clone_domain);
        if (!nh) { regs.x[0] = result::OutOfHandles.raw(); return HandlerStatus::Replied; }
        reply.move_handles.push_back(nh);
    }
    std::vector<u8> raw;
    if (cmif) {
        const u32 header_words = 2 + ((!reply.copy_handles.empty() || !reply.move_handles.empty())
                                          ? 1 + static_cast<u32>(reply.copy_handles.size() + reply.move_handles.size()) : 0);
        const u32 start = header_words * 4, aligned = (start + 15) & ~15u;
        raw.assign(aligned - start, 0);
        raw.insert(raw.end(), raw_payload.begin(), raw_payload.end());
        raw.resize(raw.size() + (16 - (aligned - start)), 0);
    } else {
        raw = raw_payload;
    }
    raw.resize((raw.size() + 3) & ~size_t{3}, 0);
    reply.raw.resize(raw.size() / 4);
    if (!raw.empty()) std::memcpy(reply.raw.data(), raw.data(), raw.size());
    std::vector<u32> out(static_cast<size_t>(size / 4), 0);
    u32 used = 0;
    if (hipc::Build(reply, out, &used) != hipc::Error::None) {
        gap = std::string("reply from ") + name + " does not fit the IPC buffer";
        return HandlerStatus::NotImplemented;
    }
    p.memory->Write(at, out.data(), used * 4);
    regs.x[0] = result::Success.raw();
    return HandlerStatus::Replied;
}

void Append(std::vector<u8>& v, const void* d, size_t n) { v.insert(v.end(), static_cast<const u8*>(d), static_cast<const u8*>(d) + n); }
} // namespace

bool CmifContext::ReadInBuffer(unsigned index, std::vector<u8>& out, bool send) const {
    u64 addr = 0, size = 0;
    if (send) {
        if (index >= request.a.size()) return false;
        addr = request.a[index].address;
        size = request.a[index].size;
    } else {
        if (index >= request.x.size()) return false;
        addr = request.x[index].address;
        size = request.x[index].size;
    }
    if (size > (256u << 20)) return false;
    out.resize(static_cast<size_t>(size));
    return size == 0 || client.memory->Read(addr, out.data(), out.size()) == MemFault::None;
}

u64 CmifContext::AutoBufferSize(unsigned index, bool out_dir) const {
    if (out_dir) {
        if (index < request.b.size() && request.b[index].size) return request.b[index].size;
        return index < request.c.size() ? request.c[index].size : 0;
    }
    if (index < request.a.size() && request.a[index].size) return request.a[index].size;
    return index < request.x.size() ? request.x[index].size : 0;
}

bool CmifContext::WriteAutoBuffer(unsigned index, const void* data, size_t n, size_t* written) {
    if (index < request.b.size() && request.b[index].size) return WriteOutBuffer(index, data, n, written);
    // the pointer (C) buffer: WriteOutBuffer numbers B descriptors first, then C entries
    return WriteOutBuffer(static_cast<unsigned>(request.b.size()) + index, data, n, written);
}

bool CmifContext::ReadAutoBuffer(unsigned index, std::vector<u8>& out) const {
    if (index < request.a.size() && request.a[index].size) return ReadInBuffer(index, out, true);
    return ReadInBuffer(index, out, false);
}

bool CmifContext::ReadInString(unsigned index, std::string& out) const {
    std::vector<u8> b;
    if (!ReadInBuffer(index, b)) return false;
    out.assign(reinterpret_cast<const char*>(b.data()), strnlen(reinterpret_cast<const char*>(b.data()), b.size()));
    return true;
}

// Resolves the handles a request carries. A handle that is not open fails the request with
// InvalidHandle before the service sees it (NEXUS choice; the real kernel's code for this case is
// not documented on switchbrew). Moved handles leave the client's table.
static bool TakeInHandles(Process& p, Thread& t, const hipc::Message& m, CmifContext& ctx) {
    auto resolve = [&](Handle h) -> ObjectPtr {
        if (h == kCurrentProcessPseudoHandle) return p.shared_from_this();
        if (h == kCurrentThreadPseudoHandle) return t.shared_from_this();
        return p.handles.Get(h);
    };
    for (Handle h : m.copy_handles) {
        ObjectPtr o = resolve(h);
        if (!o) return false;
        ctx.in_copy.push_back(std::move(o));
    }
    for (Handle h : m.move_handles) {
        ObjectPtr o = p.handles.Get(h);
        if (!o) return false;
        ctx.in_move.push_back(std::move(o));
    }
    for (Handle h : m.move_handles) p.handles.Close(h);
    return true;
}

// Returns NotImplemented (with `gap`) when the request needs something NEXUS does not implement;
// otherwise the reply is in the client's TLS buffer and W0 holds the SVC result.
HandlerStatus SendSyncRequest(Kernel& k, Process& p, Thread& t, Handle h, std::string& gap, u64 buffer, u64 buffer_size) {
    cpu::State& regs = t.context;
    auto session = p.handles.GetAs<ClientSession>(h);
    if (!session) {
        regs.x[0] = result::InvalidHandle.raw();
        return HandlerStatus::Replied;
    }
    if (!session->service) {
        regs.x[0] = result::SessionClosed.raw();
        return HandlerStatus::Replied;
    }
    // the message is in the thread's IPC buffer, or in the caller's own (svcSendSyncRequestWithUserBuffer),
    // and the reply goes to the same place
    const u64 at = buffer ? buffer : t.tls_address, size = buffer ? buffer_size : kIpcBufferSize;
    std::vector<u32> message(static_cast<size_t>(size / 4));
    if (p.memory->Read(at, message.data(), message.size() * 4) != MemFault::None) {
        gap = "IPC message buffer not readable at " + Hex(at);
        return HandlerStatus::NotImplemented;
    }
    const std::span<const u32> words(message);
    hipc::Message msg;
    if (hipc::Parse(words, msg) != hipc::Error::None) {
        gap = "malformed HIPC message to " + std::string(session->service->Name());
        return HandlerStatus::NotImplemented;
    }
    ServiceObject& root = *session->service;
    const u16 type = static_cast<u16>(msg.type);
    if (msg.type == hipc::MessageType::Close || type == 15 /* TIPC close */) {
        k.Trace(std::string("ipc: session to ") + root.Name() + " closed by the client");
        session->service.reset();
        session->domain.reset();
        // Nobody answers this message: the service closes its side, and the kernel tells the client so. (A program may insist on it:
        // the Switch 2's film library stops its game when it gets another result here, as Ocarina of Time did on loading a save.)
        regs.x[0] = result::SessionClosed.raw();
        return HandlerStatus::Replied;
    }
    const u8* bytes = reinterpret_cast<const u8*>(message.data());
    const u32 raw_byte = msg.raw_offset * 4, raw_end = raw_byte + static_cast<u32>(msg.raw.size()) * 4;

    // ---- TIPC: type = 16 + command, raw data = arguments; reply raw = result, output ----
    if (type >= 16) {
        CmifContext ctx(k, p, t, msg);
        ctx.command = type - 16u;
        ctx.tipc = true;
        ctx.in.assign(bytes + raw_byte, bytes + raw_end);
        ctx.client_pid = msg.send_pid ? p.process_id : 0;
        if (!TakeInHandles(p, t, msg, ctx)) { regs.x[0] = result::InvalidHandle.raw(); return HandlerStatus::Replied; }
        if (root.Dispatch(ctx) == HandlerStatus::NotImplemented) {
            gap = std::string(root.Name()) + " TIPC command " + std::to_string(ctx.command) + " is not implemented in NEXUS" +
                  (ctx.gap.empty() ? "" : ": " + ctx.gap);
            if (!k.keep_going()) return HandlerStatus::NotImplemented;
            Unknown(k, ctx, gap);
        }
        k.Trace(std::string("ipc: ") + root.Name() + " TIPC command " + std::to_string(ctx.command) + " -> " + Hex(ctx.result.raw()));
        std::vector<u8> raw;
        const u32 rc = ctx.result.raw();
        Append(raw, &rc, 4);
        Append(raw, ctx.out.data(), ctx.out.size());
        return Reply(k, p, at, size, t, ctx, raw, false, ctx.out_objects, gap, root.Name());
    }

    const bool request = msg.type == hipc::MessageType::Request || msg.type == hipc::MessageType::RequestWithContext;
    const bool control = msg.type == hipc::MessageType::Control || msg.type == hipc::MessageType::ControlWithContext;
    if (!request && !control) {
        gap = "HIPC message type " + std::to_string(type) + " to " + root.Name();
        return HandlerStatus::NotImplemented;
    }
    // CMIF data: at the first 16-byte boundary of the raw data (relative to the message start).
    u32 cmif = (raw_byte + 15) & ~15u;
    u32 cmif_end = raw_end;
    const bool domain_msg = request && session->domain;
    ServiceObject* target = &root;
    std::shared_ptr<ServiceObject> target_ref;
    u32 domain_object = 0;
    std::vector<std::shared_ptr<ServiceObject>> in_objects;
    if (domain_msg) {
        if (cmif + 16 > raw_end) { gap = std::string("domain header missing in a message to ") + root.Name(); return HandlerStatus::NotImplemented; }
        const u8 kind = bytes[cmif], in_count = bytes[cmif + 1];
        u16 payload = 0;
        std::memcpy(&payload, bytes + cmif + 2, 2);
        std::memcpy(&domain_object, bytes + cmif + 4, 4);
        Domain& d = *session->domain;
        auto it = d.objects.find(domain_object);
        if (kind == 2) { // Release (close) one object of the domain; no reply data
            if (it == d.objects.end()) {
                gap = "domain Release of unknown object " + std::to_string(domain_object) + " on " + root.Name();
                return HandlerStatus::NotImplemented;
            }
            k.Trace(std::string("ipc: domain object ") + std::to_string(domain_object) + " (" + it->second->Name() + ") released");
            d.objects.erase(it);
            CmifContext ctx(k, p, t, msg);
            return Reply(k, p, at, size, t, ctx, std::vector<u8>(16, 0), true, {}, gap, root.Name());
        }
        if (kind != 1) { gap = "domain request kind " + std::to_string(kind) + " to " + root.Name(); return HandlerStatus::NotImplemented; }
        if (it == d.objects.end()) {
            gap = "domain request to unknown object " + std::to_string(domain_object) + " on " + root.Name();
            return HandlerStatus::NotImplemented;
        }
        target_ref = it->second;
        target = target_ref.get();
        const u32 ids = cmif + 16 + payload;
        if (ids + 4u * in_count > raw_end) { gap = std::string("domain message to ") + root.Name() + " larger than its raw data"; return HandlerStatus::NotImplemented; }
        for (u32 i = 0; i < in_count; ++i) {
            u32 id = 0;
            std::memcpy(&id, bytes + ids + 4 * i, 4);
            auto o = d.objects.find(id);
            if (o == d.objects.end()) { gap = "domain input object " + std::to_string(id) + " unknown on " + root.Name(); return HandlerStatus::NotImplemented; }
            in_objects.push_back(o->second);
        }
        cmif += 16;
        cmif_end = cmif + payload;
    }
    if (cmif + 16 > cmif_end) {
        gap = std::string("CMIF header missing in a message to ") + root.Name();
        return HandlerStatus::NotImplemented;
    }
    u32 magic, cmd;
    std::memcpy(&magic, bytes + cmif, 4);
    std::memcpy(&cmd, bytes + cmif + 8, 4);
    if (magic != kSfci) {
        gap = std::string("message to ") + target->Name() + " without the SFCI magic";
        return HandlerStatus::NotImplemented;
    }
    CmifContext ctx(k, p, t, msg);
    ctx.command = cmd;
    ctx.in.assign(bytes + cmif + 16, bytes + cmif_end);
    ctx.client_pid = msg.send_pid ? p.process_id : 0; // the kernel fills in the real sender's pid
    ctx.in_objects = std::move(in_objects);
    if (!TakeInHandles(p, t, msg, ctx)) { regs.x[0] = result::InvalidHandle.raw(); return HandlerStatus::Replied; }
    std::vector<std::shared_ptr<ServiceObject>> move_sessions;
    std::shared_ptr<Domain> clone_domain;
    if (control) {
        switch (cmd) {
        case 0: // ConvertCurrentObjectToDomain -> object id
            if (!session->domain) {
                session->domain = std::make_shared<Domain>();
                ctx.Out<u32>(session->domain->Add(session->service));
            } else {
                // already a domain: the root object's id
                u32 id = 0;
                for (auto& [i, o] : session->domain->objects) if (o == session->service) { id = i; break; }
                ctx.Out<u32>(id);
            }
            break;
        case 1: { // CopyFromCurrentDomain(object id) -> moved session handle to that object
            u32 id = 0;
            if (!session->domain || !ctx.In(0, id) || !session->domain->objects.count(id)) {
                gap = "CopyFromCurrentDomain on " + std::string(root.Name()) + " without that domain object";
                return HandlerStatus::NotImplemented;
            }
            move_sessions.push_back(session->domain->objects[id]);
            break;
        }
        case 2: // CloneCurrentObject -> moved session handle to the same object
        case 4: // CloneCurrentObjectEx(u32 tag)
            // A clone of a domain reaches the same domain: games open several sessions to fsp-srv this way
            // and use an object's id on any of them.
            move_sessions.push_back(session->service);
            clone_domain = session->domain;
            break;
        case 3: ctx.Out<u16>(kHostPointerBufferSize); break; // QueryPointerBufferSize
        default:
            gap = "CMIF control command " + std::to_string(cmd) + " on " + root.Name();
            return HandlerStatus::NotImplemented;
        }
        k.Trace(std::string("ipc: ") + root.Name() + " control " + std::to_string(cmd));
    } else {
        const auto from = std::chrono::steady_clock::now();
        const HandlerStatus answered = target->Dispatch(ctx);
        k.CountRequest(target->Name(), cmd, static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count()));
        if (answered == HandlerStatus::NotImplemented) {
            gap = std::string(target->Name()) + " command " + std::to_string(cmd) + " is not implemented in NEXUS" +
                  (ctx.gap.empty() ? "" : ": " + ctx.gap);
            if (!k.keep_going()) return HandlerStatus::NotImplemented;
            Unknown(k, ctx, gap);
        }
        k.Trace(std::string("ipc: ") + target->Name() + " command " + std::to_string(cmd) + " -> " + Hex(ctx.result.raw()));
    }

    // Raw payload: [domain out header] SFCO header, output, [domain output object ids]
    std::vector<u8> payload;
    if (domain_msg) {
        const u32 dh[4] = {ctx.result.ok() ? static_cast<u32>(ctx.out_objects.size()) : 0u, 0, 0, 0};
        Append(payload, dh, 16);
    }
    const u32 hdr[4] = {kSfco, 0, ctx.result.raw(), 0};
    Append(payload, hdr, 16);
    if (ctx.result.ok()) {
        Append(payload, ctx.out.data(), ctx.out.size());
        if (domain_msg) {
            for (auto& o : ctx.out_objects) { const u32 id = session->domain->Add(o); Append(payload, &id, 4); }
        } else {
            for (auto& o : ctx.out_objects) move_sessions.push_back(o);
        }
    } else {
        ctx.out_copy.clear(); // a failed command returns no data, objects or handles
    }
    const HandlerStatus sent = Reply(k, p, at, size, t, ctx, payload, true, move_sessions, gap, target->Name(), clone_domain);
    if (sent == HandlerStatus::Replied && ctx.slow.size && ctx.result.ok()) k.ReadSlowly(p, t, std::move(ctx.slow));
    else if (sent == HandlerStatus::Replied && ctx.wait_ns > 0) k.HoldBack(t, ctx.wait_ns);
    return sent;
}

} // namespace nexus::kernel
