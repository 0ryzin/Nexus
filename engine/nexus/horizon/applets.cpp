// SPDX-License-Identifier: GPL-3.0-or-later
// Storages and library applets (applets.h). Commands and data layouts: libnx (services/applet.c and
// applets/*.c: swkbd, error, psel, hid_la, web, nfp_la, mii_la; ISC licence, read, not copied) and
// switchbrew. Original NEXUS code.
//
// An applet gets its input storages, is started, puts its output storages in a queue and signals its
// events; it ends in a result (0, or 2128-0022 cancelled). The screens that need the user (keyboard,
// error message) go to the front end when it offers dialogs (HostConfig::dialog) and are answered while
// the game goes on running; without one they are answered at once: the keyboard with its initial text or
// the player's name, an error message is only logged.
#include "horizon/applets.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <mutex>

#include "kernel/kernel.h"
#include "kernel/process.h"

namespace nexus::horizon {

using kernel::Result;
namespace {
constexpr Result kNoData{128, 2};          // nothing in the queue
constexpr Result kOutOfStorage{128, 503};  // IStorageAccessor beyond the end (switchbrew, Error codes)
constexpr Result kAppletCanceled{128, 22}; // the applet was closed without finishing

enum AppletId : u32 { Auth = 0x0A, Cabinet = 0x0B, Controller = 0x0C, DataErase = 0x0D, Error = 0x0E, NetConnect = 0x0F, PlayerSelect = 0x10, Keyboard = 0x11, MiiEdit = 0x12, Web = 0x13, Shop = 0x14, PhotoViewer = 0x15,
                       Settings = 0x16, OfflineWeb = 0x17, LoginShare = 0x18, WifiWebAuth = 0x19, MyPage = 0x1A };
// (0x0A is "auth", parental controls, and 0x0B "cabinet", amiibo settings)

std::string ToUtf8(const u8* p, size_t bytes) {
    std::string s;
    for (size_t i = 0; i + 2 <= bytes; i += 2) {
        u32 c = static_cast<u32>(p[i] | p[i + 1] << 8);
        if (!c) break;
        if (c >= 0xD800 && c < 0xDC00 && i + 4 <= bytes) {
            const u32 d = static_cast<u32>(p[i + 2] | p[i + 3] << 8);
            if (d >= 0xDC00 && d < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00); i += 2; }
        }
        if (c < 0x80) s += static_cast<char>(c);
        else if (c < 0x800) { s += static_cast<char>(0xC0 | c >> 6); s += static_cast<char>(0x80 | (c & 63)); }
        else if (c < 0x10000) { s += static_cast<char>(0xE0 | c >> 12); s += static_cast<char>(0x80 | (c >> 6 & 63)); s += static_cast<char>(0x80 | (c & 63)); }
        else { s += static_cast<char>(0xF0 | c >> 18); s += static_cast<char>(0x80 | (c >> 12 & 63)); s += static_cast<char>(0x80 | (c >> 6 & 63)); s += static_cast<char>(0x80 | (c & 63)); }
    }
    return s;
}
std::vector<u16> ToUtf16(const std::string& s) {
    std::vector<u16> v;
    for (size_t i = 0; i < s.size();) {
        const u8 a = static_cast<u8>(s[i]);
        const size_t n = a < 0x80 ? 1 : a < 0xE0 ? 2 : a < 0xF0 ? 3 : 4;
        u32 c = n == 1 ? a : a & (0x7Fu >> n);
        for (size_t k = 1; k < n && i + k < s.size(); ++k) c = c << 6 | (static_cast<u8>(s[i + k]) & 63);
        i += n;
        if (c >= 0x10000) { c -= 0x10000; v.push_back(static_cast<u16>(0xD800 | c >> 10)); v.push_back(static_cast<u16>(0xDC00 | (c & 0x3FF))); } else v.push_back(static_cast<u16>(c));
    }
    return v;
}
} // namespace

bool StorageData::Copy(u64 off, void* host, u64 n, bool write) const {
    if (off > size() || n > size() - off) return false;
    if (!n) return true;
    if (!memory_) {
        if (write) std::memcpy(bytes_.data() + off, host, n); else std::memcpy(host, bytes_.data() + off, n);
        return true;
    }
    auto p = memory_->owner.lock();
    std::vector<HostRun> runs; // (the owner cannot reach lent memory itself, so its permissions do not matter here)
    if (!p) return false;
    p->memory->BeforeHostAccess(memory_->address + off, n, write);
    if (!p->memory->HostRuns(memory_->address + off, n, runs)) return false;
    u64 done = 0;
    for (const HostRun& r : runs) {
        if (r.addr != memory_->address + off + done) return false;
        if (write) std::memcpy(r.host, static_cast<const u8*>(host) + done, r.size); else std::memcpy(static_cast<u8*>(host) + done, r.host, r.size);
        done += r.size;
    }
    if (write) {
        p->memory->BeforeHostAccess(memory_->address + off, n, true); // the bytes are there now
        p->memory->NotifyDeviceWrite(memory_->address + off, n);
    }
    return done == n;
}

StorageObject::StorageObject(std::shared_ptr<StorageData> d) : TableService("am:IStorage"), data(std::move(d)) {
    On(0, [d = data](CmifContext& c) { // Open -> IStorageAccessor
        auto acc = std::make_shared<TableService>("am:IStorageAccessor");
        acc->On(0, [d](CmifContext& c2) { c2.Out<i64>(static_cast<i64>(d->size())); return kReplied; });
        acc->On(10, [d](CmifContext& c2) { // Write(s64 offset) + auto-select in buffer
            u64 off = 0;
            std::vector<u8> in;
            if (!c2.In(0, off) || !c2.ReadAutoBuffer(0, in)) return c2.Gap("IStorageAccessor::Write: input");
            if (!d->Write(off, in.data(), in.size())) c2.result = kOutOfStorage;
            return kReplied;
        });
        acc->On(11, [d](CmifContext& c2) { // Read(s64 offset) + auto-select out buffer
            u64 off = 0;
            if (!c2.In(0, off)) return c2.Gap("IStorageAccessor::Read: input");
            const u64 n = c2.AutoBufferSize(0, true);
            std::vector<u8> b(std::min<u64>(n, d->size()));
            if (n > d->size() || !d->Read(off, b.data(), n)) { c2.result = kOutOfStorage; return kReplied; }
            size_t w = 0;
            if (n && !c2.WriteAutoBuffer(0, b.data(), b.size(), &w)) return c2.Gap("IStorageAccessor::Read: buffer not writable");
            return kReplied;
        });
        c.out_objects.push_back(acc);
        return kReplied;
    });
    On(1, [d = data](CmifContext& c) { // OpenTransferStorage -> ITransferStorageAccessor
        if (!d->memory()) return c.Gap("IStorage::OpenTransferStorage of a storage without transfer memory");
        auto acc = std::make_shared<TableService>("am:ITransferStorageAccessor");
        acc->On(0, [d](CmifContext& c2) { c2.Out<i64>(static_cast<i64>(d->size())); return kReplied; });
        acc->On(1, [d](CmifContext& c2) { c2.Out<i64>(static_cast<i64>(d->size())); c2.out_copy.push_back(d->memory()); return kReplied; });
        c.out_objects.push_back(acc);
        return kReplied;
    });
}

std::shared_ptr<StorageObject> TakeStorage(CmifContext& c) {
    if (!c.in_objects.empty()) return std::dynamic_pointer_cast<StorageObject>(c.in_objects[0]);
    if (!c.in_move.empty())
        if (auto s = std::dynamic_pointer_cast<kernel::ClientSession>(c.in_move[0])) return std::dynamic_pointer_cast<StorageObject>(s->service);
    return nullptr;
}

namespace {
using EventPtr = std::shared_ptr<kernel::ReadableEvent>;
using Queue = std::deque<std::shared_ptr<StorageObject>>;

struct Applet : std::enable_shared_from_this<Applet> {
    u32 id = 0, mode = 0;
    kernel::Kernel* kernel = nullptr;
    std::shared_ptr<HostConfig> cfg;
    EventPtr state = std::make_shared<kernel::ReadableEvent>(), out_ready = std::make_shared<kernel::ReadableEvent>(), interactive_ready = std::make_shared<kernel::ReadableEvent>();
    std::vector<std::vector<u8>> in;
    Queue out, interactive;
    bool started = false, done = false;
    Result result;
    // the keyboard
    u32 text_min = 0, text_max = 0;
    bool text_check = false, multi_line = false, password = false;
    std::string header, sub, guide, text;
    // the front end's answer, until the kernel's thread takes it
    std::mutex m;
    std::shared_ptr<DialogAnswer> answer;

    void Push(Queue& q, EventPtr& e, std::vector<u8> bytes) {
        q.push_back(std::make_shared<StorageObject>(std::make_shared<StorageData>(std::move(bytes))));
        kernel->SignalEvent(*e);
    }
    void Finish(Result r = {}) {
        if (done) return;
        result = r;
        done = true;
        kernel->SignalEvent(*state);
    }

    // Shows a dialog, or answers it at once when the front end has none.
    void Ask(Dialog d, DialogAnswer otherwise) {
        if (!cfg->dialog) { Answered(otherwise); return; }
        ++kernel->host_input;
        std::weak_ptr<Applet> self = weak_from_this();
        d.answer = [self](DialogAnswer a) {
            auto s = self.lock();
            if (!s) return;
            std::lock_guard<std::mutex> l(s->m);
            s->answer = std::make_shared<DialogAnswer>(std::move(a));
        };
        const auto closed = d.closed;
        cfg->dialog(std::move(d));
        kernel->AddHostTimer(19'200 * 10, [self, closed, k = kernel, waiting = std::make_shared<bool>(true)] { // looked for every 10 ms
            if (!*waiting) return;
            auto s = self.lock();
            std::shared_ptr<DialogAnswer> a;
            if (s) { std::lock_guard<std::mutex> l(s->m); a = std::move(s->answer); }
            if (s && !a && !s->done && !*closed) return;
            *waiting = false;
            --k->host_input;
            if (a) s->Answered(*a);
        });
    }

    // ---- software keyboard ----
    std::string StartKeyboard() {
        if (mode != 0) return {}; // the inline keyboard: what it does comes as requests (Inline)
        if (in.size() < 2 || in[1].size() < 0x3D4) return "the software keyboard without its configuration";
        const std::vector<u8>& c = in[1]; // SwkbdArgCommon
        auto word = [&](size_t o) { u32 v; std::memcpy(&v, c.data() + o, 4); return v; };
        header = ToUtf8(c.data() + 0x24, 130);
        sub = ToUtf8(c.data() + 0xA6, 258);
        guide = ToUtf8(c.data() + 0x1A8, 514);
        text_max = word(0x3AC);
        text_min = word(0x3B0);
        password = word(0x3B4) != 0;
        multi_line = c[0x3BC] || c[0x3BD];
        text_check = c[0x3D0] != 0;
        const u32 at = word(0x3C0), n = word(0x3C4); // the initial text, in the work buffer
        if (n && in.size() > 2) {
            const std::vector<u8>& w = in[2];
            if (at < w.size()) text = ToUtf8(w.data() + at, std::min<size_t>(w.size() - at, size_t{n} * 2));
        }
        AskText("");
        return {};
    }
    void AskText(const std::string& problem) {
        Dialog d;
        d.kind = Dialog::Keyboard;
        d.header = header; d.sub = problem.empty() ? sub : problem; d.guide = guide; d.text = text;
        d.min = text_min; d.max = text_max; d.password = password; d.multi_line = multi_line;
        DialogAnswer a{true, text.empty() ? cfg->user_nickname : text};
        while (a.text.size() < text_min) a.text += 'X';
        if (text_max && ToUtf16(a.text).size() > text_max) a.text.resize(text_max); // (names are ASCII unless the user chose otherwise)
        shown_dialog = d.closed;
        if (!problem.empty()) a.ok = false; // refused once, and nobody to ask
        Ask(std::move(d), a);
    }
    static std::vector<u8> TextBytes(const std::string& s, size_t head, size_t size) { // UTF-16 after `head` bytes
        std::vector<u8> b(head + size, 0);
        const auto u = ToUtf16(s);
        if (!u.empty()) std::memcpy(b.data() + head, u.data(), std::min(u.size() * 2, size - 2));
        return b;
    }
    void Answered(const DialogAnswer& a) {
        if (done) return;
        if (id == Error) { Finish(); return; }
        if (mode != 0) { InlineAnswered(a); return; }
        if (!a.ok) { // closed: the first word says so
            auto b = TextBytes("", 4, 0x7D4);
            b[0] = 1;
            Push(out, out_ready, b);
            Finish();
            return;
        }
        text = a.text;
        if (text_check) { // the game looks at it first
            auto b = TextBytes(text, 8, 0x7D4);
            const u64 n = 8 + ToUtf16(text).size() * 2;
            std::memcpy(b.data(), &n, 8);
            Push(interactive, interactive_ready, b);
            return;
        }
        Push(out, out_ready, TextBytes(text, 4, 0x7D4));
        Finish();
    }
    std::string Interactive(const std::vector<u8>& b) { // the game's verdict: u32, then a message
        if (id == Keyboard && mode != 0) return Inline(b);
        if (id != Keyboard || !text_check || b.size() < 4) return "interactive data for library applet " + std::to_string(id);
        u32 verdict;
        std::memcpy(&verdict, b.data(), 4);
        const std::string message = ToUtf8(b.data() + 4, b.size() - 4);
        if (verdict == 0 || verdict == 2) { // fine; or fine if the user insists
            Push(out, out_ready, TextBytes(text, 4, 0x7D4));
            Finish();
        } else AskText(message.empty() ? "This text cannot be used." : message);
        return {};
    }

    // ---- the inline keyboard: it stays open beside the game, which tells it when to appear. NEXUS shows its
    // own keyboard then, and what was typed comes back as if typed at once. Requests and replies: libnx's
    // swkbd.h (ISC, read, not copied); the later layout of the request, and reply 1, from Lichii as facts. ----
    enum InlineState : u32 { kHidden = 1, kAppearing = 2, kShown = 3, kDisappearing = 4 };
    u32 inline_state = 0;
    bool utf8 = false, changed_v2 = false, cursor_v2 = false;
    std::shared_ptr<std::atomic<bool>> shown_dialog;
    void Reply(u32 type, std::vector<u8> data = {}) {
        std::vector<u8> b(8 + data.size());
        std::memcpy(b.data(), &inline_state, 4);
        std::memcpy(b.data() + 4, &type, 4);
        if (!data.empty()) std::memcpy(b.data() + 8, data.data(), data.size());
        Push(interactive, interactive_ready, std::move(b));
    }
    void InlineStateIs(u32 s) { if (inline_state != s) { inline_state = s; Reply(1); } }
    // the text (UTF-8 or UTF-16, in a field of a fixed size), then the reply's numbers
    std::vector<u8> InlineText(std::initializer_list<i32> numbers) const {
        const size_t field = utf8 ? 0x7D4 : 0x3EC;
        std::vector<u8> b(field + numbers.size() * 4, 0);
        if (utf8) std::memcpy(b.data(), text.data(), std::min(text.size(), field - 1));
        else { const auto u = ToUtf16(text); if (!u.empty()) std::memcpy(b.data(), u.data(), std::min(u.size() * 2, field - 2)); }
        size_t at = field;
        for (const i32 n : numbers) { std::memcpy(b.data() + at, &n, 4); at += 4; }
        return b;
    }
    void ReplyChanged() {
        const i32 n = static_cast<i32>(ToUtf16(text).size());
        auto b = InlineText({n, -1, -1, n}); // length, the word being converted (none), the cursor
        if (changed_v2) b.push_back(0);
        Reply(changed_v2 ? (utf8 ? 0xFu : 0xDu) : (utf8 ? 7u : 2u), std::move(b));
    }
    void InlineAnswered(const DialogAnswer& a) {
        shown_dialog = nullptr;
        if (inline_state != kShown) return; // the game took the keyboard away meanwhile
        if (a.ok) {
            text = a.text;
            ReplyChanged();
            inline_state = kDisappearing;
            Reply(utf8 ? 9u : 5u, InlineText({static_cast<i32>(ToUtf16(text).size())})); // DecidedEnter
        } else {
            inline_state = kDisappearing;
            Reply(6); // DecidedCancel
        }
        InlineStateIs(kHidden);
    }
    std::string InlineCalc(const u8* p, size_t n) {
        u16 size = 0;
        u64 flags = 0;
        if (n >= 0x18) { std::memcpy(&size, p + 4, 2); std::memcpy(&flags, p + 8, 8); }
        const bool later = size >= 0x4C8; // (a longer description of the keyboard, before the volume and the cursor)
        const size_t appear = later ? 0x18 : 0x20, field = later ? 0x90 : 0x68;
        if (size < 0x4A0 || size > n) return "the inline keyboard's request of " + std::to_string(size) + " bytes";
        auto word = [&](size_t o) { u32 v; std::memcpy(&v, p + o, 4); return v; };
        if (flags & 1) { inline_state = kHidden; Reply(0); } // FinishedInitialize
        if (flags & 0x20) utf8 = p[field + 0x3F4] != 0;
        if (flags & 0x40) Reply(0xA);                         // UnsetCustomizeDic
        if (flags & 0x400) Reply(0xB);                        // the user's words are given back
        if (flags & 8) { text = ToUtf8(p + field, 0x3F4); if (inline_state == kShown) ReplyChanged(); }
        if (flags & 4 && inline_state != kShown) {
            const u32 most = word(appear + 0x20), least = word(appear + 0x24);
            text_max = static_cast<i32>(most) > 0 ? most : 0;
            text_min = static_cast<i32>(least) > 0 ? least : 0;
            multi_line = p[appear + 0x28] != 0;
            InlineStateIs(kAppearing);
            InlineStateIs(kShown);
            AskText("");
        }
        if (flags & 0x80 && inline_state >= kAppearing) {
            if (shown_dialog) shown_dialog->store(true);
            inline_state = kDisappearing;
            Reply(1);
            InlineStateIs(kHidden);
        }
        return {};
    }
    std::string Inline(const std::vector<u8>& b) {
        u32 command = 0;
        if (b.size() >= 4) std::memcpy(&command, b.data(), 4);
        switch (command) {
        case 4: // Finalize
            if (shown_dialog) shown_dialog->store(true);
            inline_state = 0;
            Finish();
            return {};
        case 6: case 7: case 0xB: return {}; // words to suggest: NEXUS's keyboard suggests none
        case 0xC: Reply(0xC); return {};
        case 0xA: return InlineCalc(b.data() + 4, b.size() - 4);
        case 0xD: changed_v2 = b.size() > 4 && b[4]; return {};
        case 0xE: cursor_v2 = b.size() > 4 && b[4]; return {}; // (the cursor only moves with the text here)
        default: return "the inline keyboard's request " + std::to_string(command);
        }
    }

    // ---- error message ----
    std::string StartError() {
        if (in.size() < 2 || in[1].size() < 0x10) return "the error screen without its data";
        const std::vector<u8>& e = in[1];
        auto word = [&](size_t o) { u32 v = 0; if (o + 4 <= e.size()) std::memcpy(&v, e.data() + o, 4); return v; };
        char code[32];
        std::string message, detail;
        if (e[0] == 2 && e.size() >= 0x1014) { // an application's own: number, language, two texts
            std::snprintf(code, sizeof code, "%04u", word(8));
            message.assign(reinterpret_cast<const char*>(e.data() + 0x14), strnlen(reinterpret_cast<const char*>(e.data() + 0x14), 0x800));
            detail.assign(reinterpret_cast<const char*>(e.data() + 0x814), strnlen(reinterpret_cast<const char*>(e.data() + 0x814), 0x800));
        } else if (e[0] == 1 && e.size() >= 0x1018) { // the system's: code, language, two texts
            std::snprintf(code, sizeof code, "%04u-%04u", word(8), word(12));
            message.assign(reinterpret_cast<const char*>(e.data() + 0x18), strnlen(reinterpret_cast<const char*>(e.data() + 0x18), 0x800));
        } else {
            const u32 r = word(0x10);
            if (e[6]) std::snprintf(code, sizeof code, "%04u-%04u", word(8), word(12)); // the code itself
            else std::snprintf(code, sizeof code, "%04u-%04u", 2000 + (r & 0x1FF), r >> 9 & 0x1FFF);
        }
        kernel->Trace("am: the game shows error " + std::string(code) + (message.empty() ? "" : ": " + message));
        Dialog d;
        d.kind = Dialog::ErrorMessage;
        d.header = code; d.text = message; d.sub = detail;
        Ask(std::move(d), {true, ""});
        return {};
    }

    // "" or what is not supported.
    std::string Start() {
        if (started) return "a library applet started twice";
        started = true;
        std::vector<u8> b;
        auto done_with = [&](std::vector<u8> v) { Push(out, out_ready, std::move(v)); Finish(); return std::string(); };
        switch (id) {
        case Keyboard: return StartKeyboard();
        case Error: return StartError();
        case PlayerSelect: // Result, user id: NEXUS has one user
            b.assign(0x18, 0);
            std::memcpy(b.data() + 8, cfg->user_id, 16);
            return done_with(b);
        case Controller: { // s8 players, u32 the chosen player's npad id, u32 result
            // in: private arguments, then a header: the fewest and most players, ..., single mode at byte 5 (libnx's hid_la.h)
            if (cfg->controllers_asked && in.size() > 2 && in[2].size() >= 7) {
                const bool one = in[2][5] != 0;
                cfg->controllers_asked(one ? 1u : in[2][0], one ? 1u : in[2][1]);
            }
            b.assign(12, 0);
            const u32 players = std::max(1u, cfg->players ? cfg->players() : 1u), npad = cfg->docked ? 0 : 0x20;
            b[0] = static_cast<u8>(players);
            std::memcpy(b.data() + 4, &npad, 4);
            return done_with(b);
        }
        case Auth: return done_with(std::vector<u8>(4, 0));       // parental controls: allowed (none are set up)
        case Cabinet: return done_with(std::vector<u8>(0x188, 0)); // amiibo settings: closed without a change
        case MiiEdit: b.assign(0x100, 0); b[0] = 1; return done_with(b); // closed without a Mii
        case Web: case Shop: case OfflineWeb: case LoginShare: { // left with the exit button; both layouts of the answer read it so
            b.assign(0x2000, 0);
            if (in.size() > 1 && in[1].size() >= 8) std::memcpy(b.data() + 4, in[1].data() + 4, 4); // the page's kind
            return done_with(b);
        }
        case WifiWebAuth: case NetConnect: Finish(kAppletCanceled); return {}; // there is no network
        case PhotoViewer: case MyPage: case Settings: case DataErase: Finish(); return {};
        default: return "library applet " + std::to_string(id);
        }
    }
};
} // namespace

std::shared_ptr<kernel::ServiceObject> MakeLibraryApplet(u32 id, u32 mode, kernel::Kernel& k, std::shared_ptr<HostConfig> cfg) {
    auto a = std::make_shared<Applet>();
    a->id = id;
    a->mode = mode;
    a->kernel = &k;
    a->cfg = std::move(cfg);
    auto s = std::make_shared<TableService>("am:ILibraryAppletAccessor");
    auto push = [a](CmifContext& c) {
        auto st = TakeStorage(c);
        if (!st) return c.Gap("PushInData without a storage");
        a->in.push_back(st->data->All());
        return kReplied;
    };
    auto pop = [a](Queue Applet::*queue, EventPtr Applet::*event) {
        return [a, queue, event](CmifContext& c) {
            Queue& q = (*a).*queue;
            if (q.empty()) { c.result = kNoData; return kReplied; }
            c.out_objects.push_back(q.front());
            q.pop_front();
            if (q.empty()) ((*a).*event)->signaled = false;
            return kReplied;
        };
    };
    s->On(0, GivesEvent(a->state));
    s->On(1, [a](CmifContext& c) { c.Out<u8>(a->done ? 1 : 0); return kReplied; });
    s->On(10, [a](CmifContext& c) { const std::string e = a->Start(); return e.empty() ? kReplied : c.Gap(e); });
    auto end = [a](CmifContext&) { a->Finish(kAppletCanceled); return kReplied; };
    s->On(160, Returns<u64>(1)); // GetIndirectLayerConsumerHandle (vi GetIndirectLayerImageMap: there is no picture to draw)
    s->On(20, end); // RequestExit
    s->On(25, end); // Terminate
    s->On(30, [a](CmifContext& c) { c.result = a->result; return kReplied; });
    s->On(50, Ack());
    s->On(60, Ack());
    s->On(80, Ack());
    s->On(100, push);
    s->On(102, Ack());
    s->On(101, pop(&Applet::out, &Applet::out_ready));
    s->On(103, [a](CmifContext& c) {
        auto st = TakeStorage(c);
        if (!st) return c.Gap("PushInteractiveInData without a storage");
        const std::string e = a->Interactive(st->data->All());
        return e.empty() ? kReplied : c.Gap(e);
    });
    s->On(104, pop(&Applet::interactive, &Applet::interactive_ready));
    s->On(105, GivesEvent(a->out_ready));
    s->On(106, GivesEvent(a->interactive_ready));
    s->On(110, Returns<u8>(0)); // NeedsToExitProcess
    s->On(120, [a](CmifContext& c) { c.Out<u32>(a->id); c.Out<u32>(a->mode); return kReplied; });
    s->On(150, Ack());
    return s;
}

} // namespace nexus::horizon
