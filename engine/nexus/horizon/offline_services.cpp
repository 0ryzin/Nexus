// SPDX-License-Identifier: GPL-3.0-or-later
// The services games use for the network and for online features, as a console in airplane mode with no
// linked Nintendo account and no parental controls answers them: there is no connection, no friend, no
// delivered content, and nothing is ever sent anywhere (play reports are dropped). This is a real state
// of the console that games handle, not a placeholder: a command that would need the network fails with
// the console's result for it. NEXUS has no online play in this engine yet.
//
// nifm:u/a/s (connection requests), bsd:u/s (sockets: they can be made and configured, and every attempt
// to reach another machine fails with "network unreachable"), sfdnsres (no name resolves), nsd:u/a (server
// name environment), ssl, friend:u/v/m/s/a, prepo:u/a/a2/m/s, bcat:u/a/m/s, ldn:u, pctl/pctl:a/s/r, npns:u,
// ngct:u, ngc:u.
//
// Command numbers and layouts: libnx (nifm.c, bsd.c, sfdnsres.c, ssl.c, friends.c, pctl.c, ldn.c; ISC,
// read, not copied) and switchbrew; the friend, prepo, bcat and ngc commands libnx does not have, and the
// result codes, checked as interface facts against Lichii (GPL-3.0, commit ec988e1). Original NEXUS code.
#include <algorithm>
#include <cstring>
#include <map>

#include "horizon/services.h"
#include "horizon/table_service.h"
#include "kernel/kernel.h"
#include "kernel/process.h"

namespace nexus::horizon {

namespace {
using kernel::Result;
using ServicePtr = std::shared_ptr<kernel::ServiceObject>;
constexpr Result kNotConnected{110, 1111};     // nifm: network communication disabled (2110-1111, airplane mode)
constexpr Result kNoNotification{124, 15};     // friend notifications: none left
constexpr Result kBcatNotFound{122, 2};        // bcat: no such delivered directory or file
constexpr Result kLdnAirplaneMode{203, 23};    // ldn: airplane mode is on
constexpr Result kLdnBadState{203, 32};

std::shared_ptr<TableService> Table(std::string name) { return std::make_shared<TableService>(std::move(name)); }
TableService::Fn Fails(Result r) { return [r](CmifContext& c) { c.result = r; return kReplied; }; }
TableService::Fn QuietEvent() { return GivesEvent(std::make_shared<kernel::ReadableEvent>()); }
// Fills the index-th output buffer (up to `most` bytes) with zeros.
bool ZeroBuffer(CmifContext& c, unsigned index, u64 most = 0x100000) {
    const std::vector<u8> z(std::min(c.AutoBufferSize(index, true), most), 0);
    size_t w = 0;
    return z.empty() || c.WriteAutoBuffer(index, z.data(), z.size(), &w);
}
template <typename T> TableService::Fn Zeroed(T v, unsigned buffers = 1) {
    return [v, buffers](CmifContext& c) {
        for (unsigned k = 0; k < buffers; ++k) if (!ZeroBuffer(c, k)) return c.Gap("the output buffer cannot be written");
        c.Out<T>(v);
        return kReplied;
    };
}

// ---- nifm ------------------------------------------------------------------------------------------
ServicePtr MakeNifmRequest() {
    struct State { u32 state = 1; bool submitted = false; std::shared_ptr<kernel::ReadableEvent> changed = std::make_shared<kernel::ReadableEvent>(), other = std::make_shared<kernel::ReadableEvent>(); };
    auto st = std::make_shared<State>();
    auto s = Table("nifm:IRequest");
    s->On(0, [st](CmifContext& c) { c.Out<u32>(st->state); return kReplied; }); // GetRequestState: 1 free, 2 on hold, 3 accepted
    s->On(1, Fails(kNotConnected));                                            // GetResult
    s->On(2, [st](CmifContext& c) { c.out_copy.push_back(st->changed); c.out_copy.push_back(st->other); return kReplied; });
    s->On(3, Ack());                                                           // Cancel
    auto submit = [st](CmifContext& c) { st->submitted = true; c.kernel.SignalEvent(*st->changed); return kReplied; }; // refused at once
    s->On(4, submit);
    for (u32 cmd : {5u, 6u, 8u, 9u, 10u, 11u, 12u, 13u, 14u, 15u, 16u, 17u, 18u, 23u}) s->On(cmd, Ack()); // requirements, priority, options
    s->On(21, Fails(kNotConnected));                                           // GetAppletInfo: which system screen could help (none)
    return s;
}
ServicePtr MakeNifmGeneral() {
    auto s = Table("nifm:IGeneralService");
    s->On(1, [](CmifContext& c) { // GetClientId
        const u32 id = 1;
        size_t w = 0;
        return c.WriteOutBuffer(0, &id, 4, &w) ? kReplied : c.Gap("GetClientId without its buffer");
    });
    s->On(2, [](CmifContext& c) { // CreateScanRequest
        auto r = Table("nifm:IScanRequest");
        auto done = std::make_shared<kernel::ReadableEvent>();
        r->On(0, [done](CmifContext& c2) { c2.kernel.SignalEvent(*done); return kReplied; });
        r->On(1, Returns<u8>(0));
        r->On(2, Fails(kNotConnected));
        r->On(3, GivesEvent(done));
        r->On(4, Ack());
        c.out_objects.push_back(r);
        return kReplied;
    });
    s->On(4, Opens(MakeNifmRequest));
    for (u32 cmd : {5u, 8u, 12u, 15u, 18u, 36u}) s->On(cmd, Fails(kNotConnected)); // the current profile, address, status, access point
    s->On(6, Returns<u32>(0));  // EnumerateNetworkInterfaces
    s->On(7, Returns<u32>(0));  // EnumerateNetworkProfiles
    s->On(11, Returns<u32>(0)); // GetScanData
    s->On(35, Returns<u32>(0));
    s->On(47, Returns<u32>(0));
    s->On(17, Returns<u8>(0));  // IsWirelessCommunicationEnabled
    s->On(20, Returns<u8>(0));  // IsEthernetCommunicationEnabled
    s->On(21, Returns<u8>(0));  // IsAnyInternetRequestAccepted
    s->On(22, Returns<u8>(0));  // IsAnyForegroundRequestAccepted
    s->On(25, Returns<u32>(0)); // GetSsidListVersion
    s->On(33, Ack());           // ConfirmSystemAvailability
    s->On(34, Ack());           // SetBackgroundRequestEnabled
    for (u32 cmd : {14u, 16u, 19u}) s->On(cmd, Fails(kNotConnected)); // CreateTemporaryNetworkProfile, SetWirelessCommunicationEnabled, SetEthernetCommunicationEnabled
    s->On(101, UnknownForSwitch2("nifm IGeneralService"));
    return s;
}
ServicePtr MakeNifm(const std::string& name) {
    auto s = Table(name);
    s->On(4, Opens(MakeNifmGeneral));
    s->On(5, Opens(MakeNifmGeneral));
    return s;
}

// ---- bsd -------------------------------------------------------------------------------------------
constexpr i32 kBadF = 9, kAgain = 11, kInval = 22, kMFile = 24, kNetUnreach = 101, kNotConn = 107, kOpNotSupp = 95; // (Linux numbers, as bsd:u answers)
constexpr size_t kMaxSockets = 128;

struct Socket {
    i32 domain = 0, type = 0, protocol = 0, flags = 0;
    std::vector<u8> name = {16, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}; // sockaddr_in: length, AF_INET, port, 0.0.0.0
    std::map<std::pair<i32, i32>, std::vector<u8>> options;
    // EventFd: a counter instead of a connection, shared by the copies of its number
    struct Counter { u64 value = 0; bool one_by_one = false; };
    std::shared_ptr<Counter> counter;
    bool Readable() const { return counter && counter->value; }
    bool Writable() const { return counter && counter->value < kFull; }
    static constexpr u64 kFull = ~u64{0} - 1; // the highest a counter goes
};
struct Sockets { std::map<i32, Socket> open; u16 next_port = 49152; };

ServicePtr MakeBsd(const std::string& name, std::shared_ptr<Sockets> st) {
    auto s = Table(name);
    auto answer = [](CmifContext& c, i32 value, i32 error = 0) { c.Out<i32>(error ? -1 : value); c.Out<i32>(error); return kReplied; };
    // a command on a socket: its number is the first argument
    auto on = [st, answer](std::function<HandlerStatus(CmifContext&, Socket&)> f) {
        return [st, answer, f](CmifContext& c) {
            i32 fd = -1;
            c.In(0, fd);
            auto it = st->open.find(fd);
            if (it == st->open.end()) { answer(c, -1, kBadF); c.Out<u32>(0); return kReplied; }
            return f(c, it->second);
        };
    };
    // RegisterClient. The console's SDK takes the first word for an error number: anything but 0, and it gives sockets up. libnx takes
    // all eight bytes for the number to monitor with, and only hands it back to StartMonitoring.
    s->On(0, [](CmifContext& c) { c.Out<i32>(0); c.Out<u32>(0); return kReplied; });
    s->On(36, [](CmifContext& c) { c.Out<i32>(0); c.Out<u32>(0); return kReplied; }); // the same for newer SDKs (the Switch 2's games)
    s->On(1, Ack());                                                            // StartMonitoring
    auto open = [st, answer](CmifContext& c) {
        Socket k;
        if (!c.In(0, k.domain) || !c.In(4, k.type) || !c.In(8, k.protocol)) return c.Gap("Socket without its arguments");
        if (st->open.size() >= kMaxSockets) return answer(c, -1, kMFile);
        k.flags = (k.type >> 29 & 1) ? 0x800 : 0; // SOCK_NONBLOCK
        i32 fd = 0;
        while (st->open.count(fd)) ++fd;
        st->open[fd] = std::move(k);
        return answer(c, fd);
    };
    s->On(2, open);
    s->On(3, open);
    s->On(4, [answer](CmifContext& c) { return answer(c, -1, kOpNotSupp); }); // Open
    s->On(5, [st, answer](CmifContext& c) { // Select: of the sockets nothing becomes ready, only counters
        i32 ready = 0;
        for (unsigned k = 0; k < 3; ++k) {
            std::vector<u8> set;
            if (!c.AutoBufferSize(k, true) || !c.ReadAutoBuffer(k, set) || set.empty()) { ZeroBuffer(c, k); continue; }
            std::vector<u8> out(set.size(), 0);
            for (const auto& [fd, s] : st->open) {
                const size_t at = static_cast<size_t>(fd) / 8;
                const u8 bit = static_cast<u8>(1u << fd % 8);
                if (at < set.size() && (set[at] & bit) && (k == 0 ? s.Readable() : k == 1 && s.Writable())) { out[at] |= bit; ++ready; }
            }
            size_t w = 0;
            if (!c.WriteAutoBuffer(k, out.data(), out.size(), &w)) return c.Gap("Select: a set cannot be written back");
        }
        return answer(c, ready);
    });
    s->On(6, [st, answer](CmifContext& c) { // Poll: the same
        std::vector<u8> f;
        c.ReadAutoBuffer(0, f);
        i32 ready = 0;
        for (size_t k = 0; k + 8 <= f.size(); k += 8) { // s32 number, s16 wanted, s16 what happened (1 can be read, 4 can be written)
            i32 fd = 0;
            i16 want = 0, is = 0;
            std::memcpy(&fd, &f[k], 4);
            std::memcpy(&want, &f[k + 4], 2);
            if (auto it = st->open.find(fd); it != st->open.end()) is = static_cast<i16>((it->second.Readable() ? 1 : 0) | (it->second.Writable() ? 4 : 0));
            is &= want;
            std::memcpy(&f[k + 6], &is, 2);
            ready += is != 0;
        }
        size_t w = 0;
        if (!f.empty() && !c.WriteAutoBuffer(0, f.data(), f.size(), &w)) return c.Gap("Poll: the entries cannot be written back");
        i32 wait = 0; // ms, -1 without end; here at most 5, after which the caller looks again (it would otherwise ask without a pause)
        if (!ready && c.In(4, wait) && wait) c.wait_ns = (wait < 0 ? 5 : std::min(wait, 5)) * 1'000'000ll;
        return answer(c, ready);
    });
    s->On(7, [answer](CmifContext& c) { answer(c, -1, kOpNotSupp); c.Out<u32>(0); return kReplied; }); // Sysctl
    s->On(8, on([answer](CmifContext& c, Socket& k) { return answer(c, -1, k.type == 1 ? kNotConn : kAgain); }));  // Recv
    s->On(9, on([answer](CmifContext& c, Socket&) { answer(c, -1, kAgain); c.Out<u32>(0); return kReplied; }));   // RecvFrom
    s->On(10, on([answer](CmifContext& c, Socket& k) { return answer(c, -1, k.type == 1 ? kNotConn : kNetUnreach); })); // Send
    s->On(11, on([answer](CmifContext& c, Socket&) { return answer(c, -1, kNetUnreach); }));                       // SendTo
    s->On(12, on([answer](CmifContext& c, Socket&) { answer(c, -1, kAgain); c.Out<u32>(0); return kReplied; }));  // Accept
    s->On(13, on([answer, st](CmifContext& c, Socket& k) { // Bind
        std::vector<u8> a;
        c.ReadAutoBuffer(0, a);
        if (a.size() < 8) return answer(c, -1, kInval);
        k.name = a;
        if (!k.name[2] && !k.name[3]) { k.name[2] = static_cast<u8>(st->next_port >> 8); k.name[3] = static_cast<u8>(st->next_port++); if (!st->next_port) st->next_port = 49152; }
        return answer(c, 0);
    }));
    s->On(14, on([answer](CmifContext& c, Socket&) { return answer(c, -1, kNetUnreach); })); // Connect
    s->On(15, on([answer](CmifContext& c, Socket&) { answer(c, -1, kNotConn); c.Out<u32>(0); return kReplied; })); // GetPeerName
    s->On(16, on([answer](CmifContext& c, Socket& k) { // GetSockName
        size_t w = 0;
        const size_t n = std::min<size_t>(k.name.size(), c.AutoBufferSize(0, true));
        if (n) c.WriteAutoBuffer(0, k.name.data(), n, &w);
        answer(c, 0);
        c.Out<u32>(static_cast<u32>(k.name.size()));
        return kReplied;
    }));
    s->On(17, on([answer](CmifContext& c, Socket& k) { // GetSockOpt: what was set, else 0
        i32 level = 0, option = 0;
        c.In(4, level); c.In(8, option);
        auto it = k.options.find({level, option});
        std::vector<u8> v = it != k.options.end() ? it->second : std::vector<u8>(4, 0);
        v.resize(std::min<size_t>(v.size(), c.AutoBufferSize(0, true)));
        size_t w = 0;
        if (!v.empty()) c.WriteAutoBuffer(0, v.data(), v.size(), &w);
        answer(c, 0);
        c.Out<u32>(static_cast<u32>(v.size()));
        return kReplied;
    }));
    s->On(18, on([answer](CmifContext& c, Socket&) { return answer(c, 0); })); // Listen
    s->On(19, [answer](CmifContext& c) { return answer(c, -1, kOpNotSupp); }); // Ioctl
    s->On(20, on([answer](CmifContext& c, Socket& k) { // Fcntl: 3 F_GETFL, 4 F_SETFL
        i32 cmd = 0, flags = 0;
        c.In(4, cmd); c.In(8, flags);
        if (cmd == 3) return answer(c, k.flags);
        if (cmd != 4) return answer(c, -1, kOpNotSupp);
        k.flags = flags;
        return answer(c, 0);
    }));
    s->On(21, on([answer](CmifContext& c, Socket& k) { // SetSockOpt
        i32 level = 0, option = 0;
        c.In(4, level); c.In(8, option);
        std::vector<u8> v;
        c.ReadAutoBuffer(0, v);
        k.options[{level, option}] = std::move(v);
        return answer(c, 0);
    }));
    s->On(22, on([answer](CmifContext& c, Socket&) { return answer(c, -1, kNotConn); })); // Shutdown
    s->On(23, [answer](CmifContext& c) { return answer(c, 0); });                        // ShutdownAllSockets
    s->On(24, on([answer](CmifContext& c, Socket& k) { // Write
        if (!k.counter) return answer(c, -1, kNotConn);
        std::vector<u8> in;
        u64 v = 0;
        if (!c.ReadAutoBuffer(0, in) || in.size() < 8) return answer(c, -1, kInval);
        std::memcpy(&v, in.data(), 8);
        if (v == ~u64{0}) return answer(c, -1, kInval);
        if (v > Socket::kFull - k.counter->value) return answer(c, -1, kAgain);
        k.counter->value += v;
        return answer(c, 8);
    }));
    s->On(25, on([answer](CmifContext& c, Socket& k) { // Read. (An empty counter answers "again" at once, also when the program would rather wait.)
        if (!k.counter) return answer(c, -1, kNotConn);
        if (c.AutoBufferSize(0, true) < 8) return answer(c, -1, kInval);
        if (!k.counter->value) return answer(c, -1, kAgain);
        const u64 v = k.counter->one_by_one ? 1 : k.counter->value;
        size_t w = 0;
        if (!c.WriteAutoBuffer(0, &v, 8, &w)) return c.Gap("Read: the counter cannot be written");
        k.counter->value -= v;
        return answer(c, 8);
    }));
    s->On(31, [st, answer](CmifContext& c) { // EventFd(u32 flags: 1 one by one, 4 do not wait; u64 start)
        u32 flags = 0;
        Socket k;
        k.counter = std::make_shared<Socket::Counter>();
        if (!c.In(0, flags) || !c.In(8, k.counter->value)) return c.Gap("EventFd without its arguments");
        if (st->open.size() >= kMaxSockets) return answer(c, -1, kMFile);
        k.counter->one_by_one = flags & 1;
        k.flags = flags & 4 ? 0x800 : 0;
        i32 fd = 0;
        while (st->open.count(fd)) ++fd;
        st->open[fd] = std::move(k);
        return answer(c, fd);
    });
    s->On(32, Ack()); // RegisterResourceStatisticsName
    s->On(26, [st, answer](CmifContext& c) { // Close
        i32 fd = -1;
        c.In(0, fd);
        return st->open.erase(fd) ? answer(c, 0) : answer(c, -1, kBadF);
    });
    s->On(27, on([st, answer](CmifContext& c, Socket& k) { // DuplicateSocket
        if (st->open.size() >= kMaxSockets) return answer(c, -1, kMFile);
        const Socket copy = k;
        i32 fd = 0;
        while (st->open.count(fd)) ++fd;
        st->open[fd] = copy;
        return answer(c, fd);
    }));
    s->On(29, on([answer](CmifContext& c, Socket&) { return answer(c, -1, kAgain); }));      // RecvMMsg
    s->On(30, on([answer](CmifContext& c, Socket&) { return answer(c, -1, kNetUnreach); })); // SendMMsg
    s->On(33, Ack()); // RegisterClientShared
    return s;
}

ServicePtr MakeSfdnsres() {
    auto s = Table("sfdnsres");
    // a name server that does not answer: h_errno and getaddrinfo's error 2 (TRY_AGAIN, EAI_AGAIN), errno 0,
    // no data. Each command has its own order of the numbers.
    auto says = [](std::initializer_list<i32> v) { return [v = std::vector<i32>(v)](CmifContext& c) { for (i32 x : v) c.Out<i32>(x); return kReplied; }; };
    for (u32 cmd : {2u, 3u}) s->On(cmd, says({2, 0, 0}));  // GetHostByName, GetHostByAddr: h_errno, errno, size
    s->On(6, says({0, 2, 0}));                             // GetAddrInfo: errno, error, size
    s->On(7, says({0, 2}));                                // GetNameInfo: errno, error
    for (u32 cmd : {10u, 11u}) s->On(cmd, says({0, 2, 0})); // ...WithOptions: size, h_errno, errno
    s->On(12, says({0, 2, 2, 0}));                          // size, error, h_errno, errno
    s->On(13, says({0, 0, 2, 2, 0}));                       // sizes of host and service, error, h_errno, errno
    auto text = [](const char* t) {
        return [t](CmifContext& c) {
            const std::string m = t;
            size_t w = 0;
            if (c.AutoBufferSize(0, true) > m.size()) c.WriteAutoBuffer(0, m.c_str(), m.size() + 1, &w);
            return kReplied;
        };
    };
    s->On(4, text("Host name lookup failure"));              // GetHostStringErrorRequest
    s->On(5, text("Temporary failure in name resolution")); // GetGaiStringErrorRequest
    s->On(8, Returns<u32>(1));                               // RequestCancelHandleRequest
    s->On(9, Ack());
    s->On(14, Returns<i32>(0));                              // ResolverSetOptionRequest
    return s;
}

ServicePtr MakeNsd(const std::string& name) {
    auto s = Table(name);
    auto resolve = [](bool ex) {
        return [ex](CmifContext& c) { // the environment ("lp1") goes in the name's "%"
            std::vector<u8> in;
            c.ReadAutoBuffer(0, in);
            std::string n(in.begin(), std::find(in.begin(), in.end(), u8{0})), r;
            for (char ch : n) if (ch == '%') r += "lp1"; else r += ch;
            std::vector<u8> out(0x100, 0);
            std::memcpy(out.data(), r.data(), std::min<size_t>(r.size(), 0xFF));
            size_t w = 0;
            if (!c.WriteAutoBuffer(0, out.data(), std::min<size_t>(out.size(), c.AutoBufferSize(0, true)), &w)) return c.Gap("nsd Resolve without an output buffer");
            if (ex) c.Out<u32>(0);
            return kReplied;
        };
    };
    s->On(11, [](CmifContext& c) { const char id[8] = "lp1"; size_t w = 0; return c.WriteAutoBuffer(0, id, 8, &w) ? kReplied : c.Gap("GetEnvironmentIdentifier without its buffer"); });
    s->On(20, resolve(false));
    s->On(21, resolve(true));
    s->On(100, Returns<u32>(0x6C)); // GetApplicationServerEnvironmentType: 'l' (production)
    return s;
}

// ---- ssl: contexts and connections can be prepared; a handshake needs a connected socket, which cannot exist
ServicePtr MakeSsl(const std::string& name) {
    auto connection = [] {
        struct Values { std::map<u32, u32> set; std::string host; i32 fd = -1; };
        auto v = std::make_shared<Values>();
        auto s = Table("ssl:ISslConnection");
        s->On(0, [v](CmifContext& c) { c.In(0, v->fd); c.Out<i32>(-1); return kReplied; }); // SetSocketDescriptor: no earlier one
        s->On(1, [v](CmifContext& c) { std::vector<u8> b; c.ReadAutoBuffer(0, b); v->host.assign(b.begin(), std::find(b.begin(), b.end(), u8{0})); return kReplied; });
        for (auto [set, get] : {std::pair{2u, 6u}, {3u, 7u}, {17u, 18u}, {20u, 21u}}) { // verify option, IO mode, session cache, renegotiation
            s->On(set, [v, k = get](CmifContext& c) { u32 x = 0; c.In(0, x); v->set[k] = x; return kReplied; });
            s->On(get, [v, k = get](CmifContext& c) { c.Out<u32>(v->set[k]); return kReplied; });
        }
        s->On(4, [v](CmifContext& c) { c.Out<i32>(v->fd); return kReplied; });
        s->On(5, [v](CmifContext& c) { size_t w = 0; if (!v->host.empty()) c.WriteAutoBuffer(0, v->host.data(), v->host.size(), &w); c.Out<u32>(static_cast<u32>(v->host.size())); return kReplied; });
        s->On(12, Returns<i32>(0)); // Pending
        s->On(19, Ack());
        s->On(22, Ack());
        s->On(26, Ack());
        return s;
    };
    auto context = [connection] {
        struct Counts { u64 next = 1; };
        auto n = std::make_shared<Counts>();
        auto s = Table("ssl:ISslContext");
        s->On(0, Ack());
        s->On(1, Returns<i32>(0));
        s->On(2, Opens(connection));
        s->On(3, Returns<u32>(0));
        auto import = [n](CmifContext& c) { c.Out<u64>(n->next++); return kReplied; }; // an identifier for the certificate
        for (u32 cmd : {4u, 5u, 8u, 10u}) s->On(cmd, import);
        for (u32 cmd : {6u, 7u, 9u, 11u}) s->On(cmd, Ack());
        s->On(100, Opens(connection));
        return s;
    };
    auto s = Table(name);
    s->On(0, Opens(context));
    s->On(1, Returns<u32>(0));
    s->On(5, Ack()); // SetInterfaceVersion
    s->On(100, Opens(context));
    return s;
}

// ---- friends: none ---------------------------------------------------------------------------------
ServicePtr MakeFriend(const std::string& name) {
    auto friends = [] {
        auto s = Table("friend:IFriendService");
        auto done = std::make_shared<kernel::ReadableEvent>();
        done->signaled = true;
        s->On(0, GivesEvent(done));
        s->On(1, Ack());
        s->On(10100, Returns<u32>(0));        // GetFriendListIds
        s->On(10101, Returns<u32>(0));        // GetFriendList
        s->On(10102, Zeroed<u32>(0));         // UpdateFriendInfo
        s->On(10120, Returns<u8>(1));         // CheckFriendListAvailability
        s->On(10121, Ack());
        s->On(10400, Returns<u32>(0));        // GetBlockedUserListIds
        s->On(10420, Returns<u8>(1));
        s->On(10421, Ack());
        s->On(10500, Fails(kNotConnected));   // GetProfileList
        s->On(10501, Fails(kNotConnected));
        s->On(10600, Ack());                  // DeclareOpenOnlinePlaySession
        s->On(10601, Ack());
        s->On(10610, Ack());                  // UpdateUserPresence
        s->On(10700, Zeroed<u32>(0));         // GetPlayHistoryRegistrationKey
        for (u32 cmd : {20100u, 20101u, 20200u, 22010u}) s->On(cmd, Returns<u32>(0)); // counts of friends, requests, invitations
        return s;
    };
    auto notifications = [] {
        auto s = Table("friend:INotificationService");
        s->On(0, QuietEvent());
        s->On(1, Ack());
        s->On(2, Fails(kNoNotification));
        return s;
    };
    auto s = Table(name);
    s->On(0, Opens(friends));
    s->On(1, Opens(notifications));
    s->On(2, Opens([] { return Table("friend:IDaemonSuspendSessionService"); }));
    return s;
}

// ---- play reports: read, named in the trace, dropped -----------------------------------------------
ServicePtr MakePrepo(const std::string& name) {
    auto s = Table(name);
    auto drop = [](CmifContext& c) {
        std::vector<u8> report;
        c.ReadInBuffer(0, report, true);
        c.kernel.Trace("prepo: a play report of " + std::to_string(report.size()) + " bytes was dropped");
        return kReplied;
    };
    for (u32 cmd : {10100u, 10101u, 10102u, 10103u, 10104u, 10105u, 10106u, 10107u, 20100u, 20101u, 20102u, 20103u}) s->On(cmd, drop);
    s->On(10200, Ack());           // RequestImmediateTransmission
    s->On(10300, Returns<i32>(0)); // GetTransmissionStatus: idle
    s->On(10400, Returns<u64>(0)); // GetSystemSessionId
    return s;
}

// ---- background content delivery: nothing was delivered --------------------------------------------
ServicePtr MakeBcat(const std::string& name) {
    auto progress = [] {
        auto s = Table("bcat:IDeliveryCacheProgressService");
        auto done = std::make_shared<kernel::ReadableEvent>();
        done->signaled = true;
        s->On(0, GivesEvent(done));
        s->On(1, [](CmifContext& c) { // DeliveryCacheProgressImpl (0x200 bytes): status 9 done, and why
            std::vector<u8> p(0x200, 0);
            const u32 status = 9, result = kNotConnected.raw();
            std::memcpy(p.data(), &status, 4);
            std::memcpy(p.data() + 4, &result, 4);
            size_t w = 0;
            return c.WriteAutoBuffer(0, p.data(), p.size(), &w) ? kReplied : c.Gap("bcat progress without its buffer");
        });
        return s;
    };
    auto service = [progress] {
        auto s = Table("bcat:IBcatService");
        s->On(10100, Opens(progress));
        s->On(10101, Opens(progress));
        s->On(10200, Ack());
        for (u32 cmd : {20300u}) s->On(cmd, QuietEvent());
        for (u32 cmd : {30100u, 30200u, 30201u, 30202u, 30203u, 30210u, 30300u, 90201u, 90202u}) s->On(cmd, Ack());
        s->On(90100, Returns<u32>(0));
        s->On(90200, Zeroed<u64>(0));
        return s;
    };
    auto storage = [] {
        auto s = Table("bcat:IDeliveryCacheStorageService");
        s->On(0, Opens([] { auto f = Table("bcat:IDeliveryCacheFileService"); f->On(0, Fails(kBcatNotFound)); return f; }));
        s->On(1, Opens([] { auto d = Table("bcat:IDeliveryCacheDirectoryService"); d->On(0, Fails(kBcatNotFound)); return d; }));
        s->On(10, Returns<i32>(0)); // EnumerateDeliveryCacheDirectory
        return s;
    };
    auto s = Table(name);
    s->On(0, Opens(service));
    s->On(1, Opens(storage));
    s->On(2, Opens(storage));
    s->On(3, Opens(progress));
    return s;
}

// ---- local wireless --------------------------------------------------------------------------------
ServicePtr MakeLdn(const std::string& name) {
    auto user = [] {
        auto s = Table("ldn:IUserLocalCommunicationService");
        s->On(0, Returns<u32>(0)); // GetState: none
        for (u32 cmd : {1u, 2u, 4u, 5u, 101u, 102u, 103u, 104u, 200u, 201u, 202u, 203u, 204u, 205u, 206u, 207u, 208u, 209u, 300u, 301u, 302u, 303u, 304u}) s->On(cmd, Fails(kLdnBadState));
        s->On(3, Returns<u16>(0)); // GetDisconnectReason
        s->On(100, QuietEvent());
        s->On(400, Fails(kLdnAirplaneMode));
        s->On(401, Ack());
        s->On(402, Fails(kLdnAirplaneMode));
        return s;
    };
    auto s = Table(name);
    s->On(0, Opens(user));
    s->On(1, Opens([] { auto m = Table("ldn:IClientProcessMonitor"); m->On(0, Ack()); return m; }));
    return s;
}

// ---- parental controls: not set up -----------------------------------------------------------------
ServicePtr MakePctl(const std::string& name) {
    auto service = [] {
        auto s = Table("pctl:IParentalControlService");
        // everything asked for is allowed: Initialize, communication, launching, posting, settings, stereo, timers
        for (u32 cmd : {1u, 1001u, 1002u, 1003u, 1004u, 1005u, 1013u, 1014u, 1015u, 1016u, 1017u, 1018u, 1019u, 1063u, 1064u, 1451u, 1452u}) s->On(cmd, Ack());
        for (u32 cmd : {1006u, 1010u, 1031u, 1062u, 1403u, 1453u, 1455u, 1458u}) s->On(cmd, Returns<u8>(0)); // no restriction, no pairing, no play timer
        s->On(1061, Ack());            // ConfirmStereoVisionRestrictionConfigurable
        s->On(1454, Returns<i64>(0));  // GetPlayTimerRemainingTime
        s->On(1456, [](CmifContext& c) { c.out.resize(c.out.size() + 0x34); return kReplied; });   // GetPlayTimerSettings: none set
        s->On(145601, [](CmifContext& c) { c.out.resize(c.out.size() + 0x44); return kReplied; }); // (as it is from 18.0.0 on)
        s->On(1065, Returns<u8>(1));   // IsStereoVisionPermitted
        s->On(1032, Returns<u32>(0));  // GetSafetyLevel: none
        s->On(1035, [](CmifContext& c) { for (int k = 0; k < 3; ++k) c.Out<u8>(0); return kReplied; }); // GetCurrentSettings
        s->On(1039, Returns<i32>(0));
        s->On(1206, Returns<i32>(0));  // GetPinCodeLength
        for (u32 cmd : {1207u, 1432u, 1457u, 1473u}) s->On(cmd, QuietEvent());
        return s;
    };
    auto s = Table(name);
    s->On(0, Opens(service));
    s->On(1, Opens(service));
    return s;
}

// ---- push notifications: never one -----------------------------------------------------------------
ServicePtr MakeNpns(const std::string& name) {
    auto s = Table(name);
    s->On(1, Ack());       // ListenAll
    s->On(2, Ack());       // ListenTo
    s->On(5, QuietEvent()); // GetReceiveEvent
    s->On(7, QuietEvent()); // GetStateChangeEvent
    s->On(8, Ack());
    s->On(21, Fails(kNotConnected)); // CreateToken
    s->On(103, Returns<u32>(0));     // GetState
    return s;
}

// ---- the word filter: NEXUS has no word list, so nothing matches and texts stay as they are --------
ServicePtr MakeWordFilter(bool old) {
    auto copy = [](CmifContext& c) {
        std::vector<u8> t;
        c.ReadAutoBuffer(0, t);
        t.resize(std::min<size_t>(t.size(), c.AutoBufferSize(0, true)));
        size_t w = 0;
        return t.empty() || c.WriteAutoBuffer(0, t.data(), t.size(), &w);
    };
    auto s = Table(old ? "ngct:u" : "ngc:u");
    if (old) {
        s->On(0, Returns<u8>(0)); // Match
        s->On(1, [copy](CmifContext& c) { return copy(c) ? kReplied : c.Gap("Filter: the text cannot be written"); });
        return s;
    }
    s->On(0, Returns<u32>(1)); // GetContentVersion
    s->On(3, Ack());           // Reload
    for (u32 cmd : {1u, 4u}) s->On(cmd, Returns<u32>(0)); // Check: no word found
    for (u32 cmd : {2u, 5u}) s->On(cmd, [copy](CmifContext& c) { if (!copy(c)) return c.Gap("Mask: the text cannot be written"); c.Out<u32>(0); return kReplied; });
    return s;
}
} // namespace

void RegisterOfflineServices(kernel::Kernel& k) {
    auto add = [&](std::initializer_list<const char*> names, std::function<ServicePtr(const std::string&)> make) {
        for (const char* n : names) k.RegisterService(n, [make, n = std::string(n)] { return make(n); });
    };
    add({"nifm:u", "nifm:a", "nifm:s"}, MakeNifm);
    auto sockets = std::make_shared<Sockets>();
    add({"bsd:u", "bsd:s"}, [sockets](const std::string& n) { return MakeBsd(n, sockets); });
    add({"sfdnsres"}, [](const std::string&) { return MakeSfdnsres(); });
    add({"nsd:u", "nsd:a"}, MakeNsd);
    add({"ssl", "ssl:s"}, MakeSsl);
    add({"friend:u", "friend:v", "friend:m", "friend:s", "friend:a"}, MakeFriend);
    add({"prepo:u", "prepo:a", "prepo:a2", "prepo:m", "prepo:s"}, MakePrepo);
    add({"bcat:u", "bcat:a", "bcat:m", "bcat:s"}, MakeBcat);
    add({"ldn:u"}, MakeLdn);
    add({"pctl", "pctl:a", "pctl:s", "pctl:r"}, MakePctl);
    add({"npns:u"}, MakeNpns);
    add({"ngct:u"}, [](const std::string&) { return MakeWordFilter(true); });
    add({"ngc:u"}, [](const std::string&) { return MakeWordFilter(false); });
}

} // namespace nexus::horizon
