#include "util_oversleep.h"
#include "util_sleep.h"
#include "util_string.h"

#include "./log/log.h"

using namespace std::chrono_literals;

namespace dxvk {

  Sleep Sleep::s_instance;


  Sleep::Sleep() {

  }


  Sleep::~Sleep() {

  }


  void Sleep::initialize() {
    std::lock_guard lock(m_mutex);

    if (m_initialized.load())
      return;

    initializePlatformSpecifics();

    m_initialized.store(true);
  }


  void Sleep::initializePlatformSpecifics() {
#ifdef _WIN32
    HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");

    if (ntdll) {
      NtDelayExecution = reinterpret_cast<NtDelayExecutionProc>(
        ::GetProcAddress(ntdll, "NtDelayExecution"));
      auto NtQueryTimerResolution = reinterpret_cast<NtQueryTimerResolutionProc>(
        ::GetProcAddress(ntdll, "NtQueryTimerResolution"));
      auto NtSetTimerResolution = reinterpret_cast<NtSetTimerResolutionProc>(
        ::GetProcAddress(ntdll, "NtSetTimerResolution"));

      ULONG min, max, cur;

      if (NtQueryTimerResolution && !NtQueryTimerResolution(&min, &max, &cur)) {
        m_sleepGranularity = TimerDuration(cur);

        if (NtSetTimerResolution && !NtSetTimerResolution(max, TRUE, &cur)) {
          Logger::info(str::format("Setting timer interval to ", (double(max) / 10.0), " us"));
          m_sleepGranularity = TimerDuration(max);
        }
      }
    } else {
      m_sleepGranularity = TimerDuration(1ms);
    }
#else
    m_sleepGranularity = TimerDuration(500us);
#endif
  }


  Sleep::TimePoint Sleep::sleep(TimePoint t0, TimePoint deadline, WaitInfo* info) {
    if (info)
      *info = WaitInfo { t0, 0u };

    if (deadline <= t0)
      return t0;

    auto ns = [] (auto duration) {
      return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count());
    };

    TimePoint now = t0;

    if (!m_initialized.load()) {
      initialize();
      now = dxvk::high_resolution_clock::now();
    }

    static thread_local OversleepEstimator s_oversleep(MinTailNs, ns(m_sleepGranularity));

    const TimePoint pollAt = deadline - std::chrono::duration_cast<TimePoint::duration>(
      std::chrono::nanoseconds(s_oversleep.tailNs()));

    for (uint32_t i = 0; i < MaxSleeps; i++) {
      // Only the sleep is rounded to the system's ticks (down), never the deadline.
      const TimerDuration sleepDuration = std::chrono::duration_cast<TimerDuration>(pollAt - now);

      if (sleepDuration <= TimerDuration::zero())
        break;

      const bool slept = systemSleep(sleepDuration);
      const TimePoint wake = dxvk::high_resolution_clock::now();
      const bool progress = wake > now;

      if (slept && progress)
        s_oversleep.wake(ns(sleepDuration), ns(wake - now));

      now = wake;

      if (info) {
        info->pollStart = wake;
        info->wakes += 1u;
      }

      if (!progress)
        break;
    }

    while (now < deadline)
      now = dxvk::high_resolution_clock::now();

    return now;
  }


  bool Sleep::systemSleep(TimerDuration duration) {
#ifdef _WIN32
    if (NtDelayExecution) {
      LARGE_INTEGER ticks;
      ticks.QuadPart = -duration.count();

      return NtDelayExecution(FALSE, &ticks) >= 0;
    }
#endif

    std::this_thread::sleep_for(duration);
    return true;
  }

}
