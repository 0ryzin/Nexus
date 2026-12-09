// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel (Stage 2): events. Original NEXUS code.
//
// svcCreateEvent returns two handles to one event: the writable side (SignalEvent, ClearEvent) and
// the readable side (waited on; ClearEvent, ResetSignal). Signaling stays set until cleared.
#pragma once
#include <memory>

#include "kernel/object.h"

namespace nexus::kernel {

class ReadableEvent final : public SyncObject {
public:
    static constexpr ObjectType kType = ObjectType::ReadableEvent;
    ObjectType type() const override { return kType; }
    bool IsSignaled() const override { return signaled; }
    bool signaled = false;
};

class WritableEvent final : public KObject {
public:
    static constexpr ObjectType kType = ObjectType::WritableEvent;
    ObjectType type() const override { return kType; }
    std::shared_ptr<ReadableEvent> readable;
};

} // namespace nexus::kernel
