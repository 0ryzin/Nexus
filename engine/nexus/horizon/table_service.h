// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Horizon services: a service object whose commands are a table of handlers. Commands not
// in the table are NEXUS gaps (the client stops with the service and command named). Original
// NEXUS code.
#pragma once
#include <functional>
#include <map>
#include <memory>
#include <string>

#include "kernel/event.h"
#include "kernel/ipc.h"

namespace nexus::horizon {

using kernel::CmifContext;
using kernel::HandlerStatus;

class TableService : public kernel::ServiceObject {
public:
    using Fn = std::function<HandlerStatus(CmifContext&)>;
    explicit TableService(std::string name) : name_(std::move(name)) {}
    const char* Name() const override { return name_.c_str(); }
    HandlerStatus Dispatch(CmifContext& c) override {
        auto it = table_.find(c.command);
        return it == table_.end() ? HandlerStatus::NotImplemented : it->second(c);
    }
    TableService& On(u32 cmd, Fn f) { table_[cmd] = std::move(f); return *this; }

private:
    std::string name_;
    std::map<u32, Fn> table_;
};

constexpr HandlerStatus kReplied = HandlerStatus::Replied;
// A command that only acknowledges (the console returns success and no data).
inline TableService::Fn Ack() { return [](CmifContext&) { return kReplied; }; }
template <typename T> TableService::Fn Returns(T v) { return [v](CmifContext& c) { c.Out<T>(v); return kReplied; }; }
// A command that returns a new sub-object made by `make`.
inline TableService::Fn Opens(std::function<std::shared_ptr<kernel::ServiceObject>()> make) {
    return [make](CmifContext& c) { c.out_objects.push_back(make()); return kReplied; };
}
// A command that returns a copy handle to `ev` (the readable side of a kernel event).
inline TableService::Fn GivesEvent(std::shared_ptr<kernel::ReadableEvent> ev) {
    return [ev](CmifContext& c) { c.out_copy.push_back(ev); return kReplied; };
}

} // namespace nexus::horizon
