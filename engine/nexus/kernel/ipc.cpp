// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel (Stage 2): svcSendSyncRequest for sessions served by NEXUS host services: HIPC
// parsing (hipc.h), CMIF request/response framing, handle transfer. Original NEXUS code.
// CMIF framing from https://switchbrew.org/wiki/HIPC ("SFCI"/"SFCO" headers, 16-byte aligned raw
// data with 0x10 bytes of padding in total).
#include <cstdio>
#include <cstring>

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

// Returns NotImplemented (with `gap`) when the request needs something NEXUS does not implement;
// otherwise the reply is in the client's TLS buffer and W0 holds the SVC result.
HandlerStatus SendSyncRequest(Kernel& k, Process& p, Thread& t, Handle h, std::string& gap) {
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
    u32 words[kIpcBufferSize / 4];
    if (p.memory->Read(t.tls_address, words, sizeof words) != MemFault::None) {
        gap = "IPC message buffer not readable at " + Hex(t.tls_address);
        return HandlerStatus::NotImplemented;
    }
    hipc::Message msg;
    if (hipc::Parse(words, msg) != hipc::Error::None) {
        gap = "malformed HIPC message to " + std::string(session->service->Name());
        return HandlerStatus::NotImplemented;
    }
    ServiceObject& svc = *session->service;
    if (msg.type == hipc::MessageType::Close) {
        k.Trace(std::string("ipc: session to ") + svc.Name() + " closed by the client");
        session->service.reset();
        regs.x[0] = result::Success.raw();
        return HandlerStatus::Replied;
    }
    const bool request = msg.type == hipc::MessageType::Request || msg.type == hipc::MessageType::RequestWithContext;
    const bool control = msg.type == hipc::MessageType::Control || msg.type == hipc::MessageType::ControlWithContext;
    if (!request && !control) {
        gap = "HIPC message type " + std::to_string(static_cast<int>(msg.type)) + " to " + svc.Name();
        return HandlerStatus::NotImplemented;
    }
    // CMIF header: at the first 16-byte boundary of the raw data (relative to the message start).
    const u32 raw_byte = msg.raw_offset * 4, raw_end = raw_byte + static_cast<u32>(msg.raw.size()) * 4;
    const u32 cmif = (raw_byte + 15) & ~15u;
    if (cmif + 16 > raw_end) {
        gap = std::string("CMIF header missing in a message to ") + svc.Name();
        return HandlerStatus::NotImplemented;
    }
    const u8* bytes = reinterpret_cast<const u8*>(words);
    u32 magic, cmd;
    std::memcpy(&magic, bytes + cmif, 4);
    std::memcpy(&cmd, bytes + cmif + 8, 4);
    if (magic != kSfci) {
        gap = std::string("message to ") + svc.Name() + " without the SFCI magic (domain messages are not implemented yet)";
        return HandlerStatus::NotImplemented;
    }
    CmifContext ctx(k, p, t, msg);
    ctx.command = cmd;
    ctx.in.assign(bytes + cmif + 16, bytes + raw_end);
    ctx.client_pid = msg.send_pid ? p.process_id : 0; // the kernel fills in the real sender's pid
    if (control) {
        if (cmd != 3) {
            gap = "CMIF control command " + std::to_string(cmd) + " (domains, cloning) on " + svc.Name();
            return HandlerStatus::NotImplemented;
        }
        ctx.Out<u16>(kHostPointerBufferSize); // QueryPointerBufferSize
    } else {
        if (svc.Dispatch(ctx) == HandlerStatus::NotImplemented) {
            gap = std::string(svc.Name()) + " command " + std::to_string(cmd) + " is not implemented in NEXUS" +
                  (ctx.gap.empty() ? "" : ": " + ctx.gap);
            return HandlerStatus::NotImplemented;
        }
        k.Trace(std::string("ipc: ") + svc.Name() + " command " + std::to_string(cmd) + " -> " + Hex(ctx.result.raw()));
    }

    // Reply: handles first (sessions are moved, kernel objects copied), then the CMIF output.
    hipc::Message reply;
    reply.type = hipc::MessageType::Invalid;
    for (auto& o : ctx.out_copy) {
        Handle nh = 0;
        if (!p.handles.Add(o, &nh).ok()) { regs.x[0] = result::OutOfHandles.raw(); return HandlerStatus::Replied; }
        reply.copy_handles.push_back(nh);
    }
    for (auto& s : ctx.out_objects) {
        const Handle nh = k.AddSessionHandle(p, s);
        if (!nh) { regs.x[0] = result::OutOfHandles.raw(); return HandlerStatus::Replied; }
        reply.move_handles.push_back(nh);
    }
    // Raw data: 16 bytes of alignment padding in total, the SFCO header, the output.
    const u32 header_words = 2 + ((!reply.copy_handles.empty() || !reply.move_handles.empty())
                                      ? 1 + static_cast<u32>(reply.copy_handles.size() + reply.move_handles.size()) : 0);
    const u32 start = header_words * 4, aligned = (start + 15) & ~15u;
    std::vector<u8> raw(aligned - start, 0);
    const u32 hdr[4] = {kSfco, 0, ctx.result.raw(), 0};
    raw.insert(raw.end(), reinterpret_cast<const u8*>(hdr), reinterpret_cast<const u8*>(hdr) + 16);
    raw.insert(raw.end(), ctx.out.begin(), ctx.out.end());
    raw.resize(raw.size() + (16 - (aligned - start)), 0);
    raw.resize((raw.size() + 3) & ~size_t{3}, 0);
    reply.raw.resize(raw.size() / 4);
    std::memcpy(reply.raw.data(), raw.data(), raw.size());
    u32 out[kIpcBufferSize / 4] = {};
    u32 used = 0;
    if (hipc::Build(reply, out, &used) != hipc::Error::None) {
        gap = std::string("reply from ") + svc.Name() + " does not fit the IPC buffer";
        return HandlerStatus::NotImplemented;
    }
    p.memory->Write(t.tls_address, out, used * 4);
    regs.x[0] = result::Success.raw();
    return HandlerStatus::Replied;
}

} // namespace nexus::kernel
