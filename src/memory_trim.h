#pragma once
#include <windows.h>
#include <objbase.h>
#include <psapi.h>

namespace zframe {

inline void TrimIdleMemory() {
    CoFreeUnusedLibraries();
    HeapCompact(GetProcessHeap(), 0);
    SetProcessWorkingSetSizeEx(
        GetCurrentProcess(),
        static_cast<SIZE_T>(-1),
        static_cast<SIZE_T>(-1),
        0
    );
}

inline void QueryProcessMemoryMB(double& workingSetMB, double& privateMB) {
    workingSetMB = 0.0;
    privateMB = 0.0;
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        constexpr double kMB = 1024.0 * 1024.0;
        workingSetMB = static_cast<double>(pmc.WorkingSetSize) / kMB;
        privateMB = static_cast<double>(pmc.PrivateUsage) / kMB;
    }
}

} // namespace zframe
