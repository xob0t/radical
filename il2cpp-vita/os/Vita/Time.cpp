// Radical: os::Time for the PS Vita. Monotonic time is the process clock (microseconds); wall-clock time is the
// RTC's UTC tick, which already counts microseconds from 0001-01-01, the epoch of .NET's DateTime.
#include "il2cpp-config.h"

#if IL2CPP_TARGET_VITA

#include "os/Time.h"

#include <psp2/kernel/processmgr.h>
#include <psp2/rtc.h>

namespace il2cpp
{
namespace os
{
    uint32_t Time::GetTicksMillisecondsMonotonic()
    {
        return (uint32_t)(sceKernelGetProcessTimeWide() / 1000);
    }

    int64_t Time::GetTicks100NanosecondsMonotonic()
    {
        return (int64_t)sceKernelGetProcessTimeWide() * 10;
    }

    int64_t Time::GetTicks100NanosecondsDateTime()
    {
        SceRtcTick tick;
        if (sceRtcGetCurrentTick(&tick) < 0)
            return 0;
        return (int64_t)tick.tick * 10;
    }

    // 100 ns ticks since 1601-01-01 UTC.
    int64_t Time::GetSystemTimeAsFileTime()
    {
        const int64_t kMicrosecondsFrom0001To1601 = 50491123200LL * 1000000LL;
        SceRtcTick tick;
        if (sceRtcGetCurrentTick(&tick) < 0)
            return 0;
        return ((int64_t)tick.tick - kMicrosecondsFrom0001To1601) * 10;
    }
}
}

#endif
