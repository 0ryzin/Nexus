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
    if (index < 64) { // TlsSlots of the thread environment block, the first 64 of which lie in it
        struct Leaves { DWORD index; ~Leaves() { TlsSetValue(index, nullptr); } };
        static thread_local const Leaves leaves{index};
        (void)&leaves;
        TlsSetValue(index, &mine);
        __atomic_store_n(&slot, 0x1480u + 8 * index, __ATOMIC_RELEASE);
    }
    return mine;
}

} // namespace nexus::thread_block
#endif
