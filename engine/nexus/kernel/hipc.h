// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel (Stage 2): HIPC message layout (parse and build). Original NEXUS code.
//
// HIPC is the message format the Horizon kernel copies between a client and a server on
// svcSendSyncRequest / svcReplyAndReceive. The kernel only interprets this outer layout: header,
// handle descriptor (process id, copied and moved handles), buffer descriptors and the size of the
// raw data. The raw data (CMIF "SFCI"/"SFCO" headers, command ids, arguments) belongs to the
// services and is copied unchanged.
//
// Layout from https://switchbrew.org/wiki/HIPC (read 2026-12-09), in u32 words:
//   0          type (15-0), #X (19-16), #A (23-20), #B (27-24), #W (31-28)
//   1          raw data words (9-0), C descriptor mode (13-10), handle descriptor present (31)
//   [handle descriptor: send pid (0), #copy (4-1), #move (8-5); then pid (2 words) if sent,
//    then copy handles, then move handles]
//   X descriptors, 2 words each; A, B, W descriptors, 3 words each
//   raw data (#raw words, including its alignment padding)
//   C descriptors, 2 words each. C mode: 0 none, 1 one inline buffer in the raw data (no
//   descriptor words), 2 one descriptor shared by all X, n >= 3: n - 2 descriptors.
//
// Verification: round-trip tests and words built by hand from the table above. There is no
// independent implementation to compare against in this repository, so a misreading of the table
// would be consistent in both directions; this is checked again when real guest messages are seen.
#pragma once
#include <span>
#include <vector>

#include "common/types.h"

namespace nexus::kernel::hipc {

enum class MessageType : u16 {
    Invalid = 0,
    LegacyRequest = 1,
    Close = 2,
    LegacyControl = 3,
    Request = 4,
    Control = 5,
    RequestWithContext = 6, // 5.0.0+
    ControlWithContext = 7, // 5.0.0+
};

// X "Pointer": data the kernel copies into the server's receive list (C) buffer.
struct PointerDesc {
    u64 address = 0; // 39 bits
    u16 size = 0;
    u16 index = 0;   // 9 bits: which receive-list buffer
};
// A "Send", B "Receive", W "Exchange": buffers the kernel maps into the server.
struct MapDesc {
    u64 address = 0; // 39 bits
    u64 size = 0;    // 36 bits
    u8 mode = 0;     // 0 Ipc, 1 NonSecureIpc, 3 NonDeviceIpc
};
// C "ReceiveList": where a receiver accepts X data.
struct ReceiveEntry {
    u64 address = 0; // 48 bits
    u16 size = 0;
};

struct Message {
    MessageType type = MessageType::Invalid;
    bool has_handle_desc = false;
    bool send_pid = false;
    u64 pid = 0;
    std::vector<u32> copy_handles; // at most 15
    std::vector<u32> move_handles; // at most 15
    std::vector<PointerDesc> x;    // at most 15
    std::vector<MapDesc> a, b, w;  // at most 15 each
    u32 raw_offset = 0;            // word index of the raw data (set by Parse and Build)
    std::vector<u32> raw;          // raw data words, padding included; at most 0x3FF
    u32 c_mode = 0;                // 0..15, see above
    std::vector<ReceiveEntry> c;   // descriptors present for c_mode >= 2
};

enum class Error : u8 { None, Truncated, FieldTooLarge, CountMismatch };

// Number of C descriptor words implied by a C mode.
u32 ReceiveDescriptorCount(u32 c_mode);

// Reads a message from `words` (normally the 0x100-byte TLS buffer). Truncated if the message as
// described by its header does not fit.
Error Parse(std::span<const u32> words, Message& out);

// Writes `m` into `out`, returns the number of words used in *used. FieldTooLarge if a count, an
// address or a size cannot be represented; CountMismatch if c does not match c_mode.
Error Build(Message& m, std::span<u32> out, u32* used);

} // namespace nexus::kernel::hipc
