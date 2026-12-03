#pragma once

#include <windows.h>
#include <psapi.h>

namespace process_memory {

inline constexpr double BytesPerMiB = 1048576.0;

struct Sample {
    double privateMiB = -1;
    double workingSetMiB = -1;
    DWORD handles = 0;
};

inline Sample Read()
{
    Sample sample;
    const HANDLE process = GetCurrentProcess();
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof(counters);
    if (K32GetProcessMemoryInfo(process, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), counters.cb)) {
        sample.privateMiB = double(counters.PrivateUsage) / BytesPerMiB;
        sample.workingSetMiB = double(counters.WorkingSetSize) / BytesPerMiB;
    }
    GetProcessHandleCount(process, &sample.handles);
    return sample;
}

} // namespace process_memory
