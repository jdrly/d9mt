#pragma once

#include "thread.h"
#include "util_time.h"

namespace dxvk {

  class Sleep {

  public:

    using TimePoint = dxvk::high_resolution_clock::time_point;

    ~Sleep();

    struct WaitInfo {
      TimePoint pollStart = TimePoint();  // the last return from the system's sleep, or t0 without one
      uint32_t  wakes     = 0u;           // returns from the system's sleep, failed calls included
    };

    template<typename Rep, typename Period>
    static TimePoint sleepFor(TimePoint t0, std::chrono::duration<Rep, Period> duration, WaitInfo* info = nullptr) {
      return sleepUntil(t0, t0 + std::chrono::duration_cast<TimePoint::duration>(duration), info);
    }

    // Returns the time it woke up, never before `deadline`. `t0`: now.
    static TimePoint sleepUntil(TimePoint t0, TimePoint deadline, WaitInfo* info = nullptr) {
      return s_instance.sleep(t0, deadline, info);
    }

  private:

    // The least poll before a deadline, as the frame cap's default (d3d9_frame_cap.h).
    static constexpr uint64_t MinTailNs = 200000u;

    // System sleeps per wait: more than one only after an early return or a failed call.
    static constexpr uint32_t MaxSleeps = 4u;

    static Sleep s_instance;

    dxvk::mutex       m_mutex;
    std::atomic<bool> m_initialized = { false };

#ifdef _WIN32
    using TimerDuration = std::chrono::duration<int64_t, std::ratio<1, 10000000>>;
    using NtQueryTimerResolutionProc = LONG (NTAPI *) (ULONG*, ULONG*, ULONG*);
    using NtSetTimerResolutionProc = LONG (NTAPI *) (ULONG, BOOLEAN, ULONG*);
    using NtDelayExecutionProc = LONG (NTAPI *) (BOOLEAN, LARGE_INTEGER*);
    NtDelayExecutionProc NtDelayExecution = nullptr;
#else
    using TimerDuration = std::chrono::nanoseconds;
#endif

    TimerDuration m_sleepGranularity = TimerDuration::zero();

    Sleep();

    void initialize();

    void initializePlatformSpecifics();

    TimePoint sleep(TimePoint t0, TimePoint deadline, WaitInfo* info);

    // False if the system refused to sleep.
    bool systemSleep(TimerDuration duration);

  };

}
