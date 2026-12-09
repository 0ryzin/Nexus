// SPDX-License-Identifier: GPL-3.0-or-later
// "csrng" (nn::spl::detail::IRandomInterface). Original NEXUS code.
// https://switchbrew.org/wiki/SPL_services: command 0 GenerateRandomBytes fills the client's output
// buffer with random data. The page names the buffer as type 0x6 (B) in one revision and 0xA (C) in
// another; both are accepted. Random data comes from the kernel's generator (deterministic seed in
// tests; the runtime seeds it from the host).
#include <vector>

#include "horizon/services.h"

namespace nexus::horizon {

namespace {
class Csrng final : public kernel::ServiceObject {
public:
    const char* Name() const override { return "csrng"; }
    kernel::HandlerStatus Dispatch(kernel::CmifContext& c) override {
        if (c.command != 0) return kernel::HandlerStatus::NotImplemented;
        u64 size = 0;
        if (!c.request.b.empty()) size = c.request.b[0].size;
        else if (!c.request.c.empty()) size = c.request.c[0].size;
        else return c.Gap("GenerateRandomBytes without an output buffer");
        std::vector<u8> bytes(size);
        for (size_t i = 0; i < bytes.size(); i += 8) {
            const u64 r = c.kernel.NextRandom();
            for (size_t j = 0; j < 8 && i + j < bytes.size(); ++j) bytes[i + j] = static_cast<u8>(r >> (8 * j));
        }
        size_t written = 0;
        if (!c.WriteOutBuffer(0, bytes.data(), bytes.size(), &written)) return c.Gap("GenerateRandomBytes: output buffer not writable");
        return kernel::HandlerStatus::Replied;
    }
};
} // namespace

std::shared_ptr<kernel::ServiceObject> MakeCsrng() { return std::make_shared<Csrng>(); }

} // namespace nexus::horizon
