// SPDX-License-Identifier: GPL-3.0-or-later
#include "common/thread_block.h"

#if defined(_WIN32) && defined(__x86_64__) && !defined(_MSC_VER)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace nexus::thread_block {

unsigned slot = 0;

ThreadBlock& Slow() {
    static thread_local ThreadBlock mine; // (made and taken down as any other)
    static const DWORD index = TlsAlloc();
    // TlsSlots of the thread environment block has the first 64, TlsExpansionSlots 1,024 more. (NEXUS's process has more than 64 before the
    // engine is there: the browser, the graphics driver. Without the others every access to memory came through here.)
    if (index != TLS_OUT_OF_INDEXES && index < 64 + 1024) {
        struct Leaves { DWORD index; ~Leaves() { TlsSetValue(index, nullptr); } };
        static thread_local const Leaves leaves{index};
        (void)&leaves;
        TlsSetValue(index, &mine);
        const unsigned at = index < 64 ? 0x1480u + 8 * index : kMore + index - 64;
        if (At(at) == &mine) __atomic_store_n(&slot, at, __ATOMIC_RELEASE); // (as it is on every Windows so far)
    }
    return mine;
}

} // namespace nexus::thread_block
#endif
