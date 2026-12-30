// SPDX-License-Identifier: GPL-3.0-or-later
#include "common/host_stats.h"

#include <algorithm>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>
#else
#include <cstdio>
#include <ctime>
#include <unistd.h>
#endif

namespace nexus {
u64 HostStats::Installed() {
#ifdef _WIN32
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof m;
    return GlobalMemoryStatusEx(&m) ? m.ullTotalPhys : 0;
#else
    const long pages = sysconf(_SC_PHYS_PAGES), size = sysconf(_SC_PAGESIZE);
    return pages > 0 && size > 0 ? static_cast<u64>(pages) * static_cast<u64>(size) : 0;
#endif
}

u64 HostStats::Free() {
#ifdef _WIN32
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof m;
    return GlobalMemoryStatusEx(&m) ? std::max<u64>(m.ullAvailPhys, 1) : 0;
#else
    u64 kib = 0;
    if (std::FILE* f = std::fopen("/proc/meminfo", "r")) {
        char line[128];
        unsigned long long v = 0;
        while (std::fgets(line, sizeof line, f)) if (std::sscanf(line, "MemAvailable: %llu", &v) == 1) { kib = v; break; }
        std::fclose(f);
    }
    return kib << 10;
#endif
}

bool HostStats::Exhausted() {
    constexpr u64 MiB = 1u << 20;
#ifdef _WIN32
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof m;
    return GlobalMemoryStatusEx(&m) && (m.ullAvailPhys < 256 * MiB || m.ullAvailPageFile < 384 * MiB);
#else
    const u64 left = Free();
    return left && left < 256 * MiB;
#endif
}

HostStats HostStats::Now() {
    HostStats s;
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS m{};
    m.cb = sizeof m;
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &m, sizeof m)) s.memory = m.WorkingSetSize;
    FILETIME a, b, k, u;
    if (GetProcessTimes(GetCurrentProcess(), &a, &b, &k, &u)) {
        auto t = [](const FILETIME& f) { return static_cast<double>(u64{f.dwHighDateTime} << 32 | f.dwLowDateTime) / 1e7; };
        s.cpu = t(k) + t(u);
    }
#else
    if (std::FILE* f = std::fopen("/proc/self/statm", "r")) {
        unsigned long long all = 0, resident = 0;
        if (std::fscanf(f, "%llu %llu", &all, &resident) == 2) s.memory = resident * static_cast<u64>(sysconf(_SC_PAGESIZE));
        std::fclose(f);
    }
    timespec t{};
    if (!clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t)) s.cpu = static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_nsec) / 1e9;
#endif
    return s;
}
} // namespace nexus
