#pragma once

// D9MT_PROFILE: the time Present spends in the DXVK limiter (util_fps_limiter.h), for the PACE line
// (d3d9_pace.h). Only delays that waited for a deadline count. `sleepNs` runs to the last return
// from the system's sleep, so it holds that sleep's lateness; `pollNs` is the busy-wait after it.
//
// Header-only and dependency-free, for the native tests.

#include <atomic>
#include <cstdint>

namespace dxvk {

  struct FpsLimiterTotals {
    uint64_t waits   = 0u;
    uint64_t leadNs  = 0u;  // deadline - call
    uint64_t sleepNs = 0u;
    uint64_t pollNs  = 0u;
    uint64_t overNs  = 0u;  // return - deadline
    uint64_t wakes   = 0u;  // returns from the system's sleep, failed calls included
    uint64_t pollOnly = 0u;  // waits without a system sleep

    uint64_t delayNs() const { return sleepNs + pollNs; }

    FpsLimiterTotals& operator += (const FpsLimiterTotals& o) {
      waits   += o.waits;
      leadNs  += o.leadNs;
      sleepNs += o.sleepNs;
      pollNs  += o.pollNs;
      overNs  += o.overNs;
      wakes   += o.wakes;
      pollOnly += o.pollOnly;
      return *this;
    }
  };

  // One per device. Any thread that presents adds, and the end of any Present takes. A take beside
  // an add may split that wait between two frames; the sums stay exact.
  class FpsLimiterStats {

  public:

    void add(const FpsLimiterTotals& t) {
      m_waits.fetch_add(t.waits, std::memory_order_relaxed);
      m_leadNs.fetch_add(t.leadNs, std::memory_order_relaxed);
      m_sleepNs.fetch_add(t.sleepNs, std::memory_order_relaxed);
      m_pollNs.fetch_add(t.pollNs, std::memory_order_relaxed);
      m_overNs.fetch_add(t.overNs, std::memory_order_relaxed);
      m_wakes.fetch_add(t.wakes, std::memory_order_relaxed);
      m_pollOnly.fetch_add(t.pollOnly, std::memory_order_relaxed);
    }

    FpsLimiterTotals take() {
      FpsLimiterTotals t;
      t.waits   = m_waits.exchange(0u, std::memory_order_relaxed);
      t.leadNs  = m_leadNs.exchange(0u, std::memory_order_relaxed);
      t.sleepNs = m_sleepNs.exchange(0u, std::memory_order_relaxed);
      t.pollNs  = m_pollNs.exchange(0u, std::memory_order_relaxed);
      t.overNs  = m_overNs.exchange(0u, std::memory_order_relaxed);
      t.wakes   = m_wakes.exchange(0u, std::memory_order_relaxed);
      t.pollOnly = m_pollOnly.exchange(0u, std::memory_order_relaxed);
      return t;
    }

  private:

    std::atomic<uint64_t> m_waits   = { 0u };
    std::atomic<uint64_t> m_leadNs  = { 0u };
    std::atomic<uint64_t> m_sleepNs = { 0u };
    std::atomic<uint64_t> m_pollNs  = { 0u };
    std::atomic<uint64_t> m_overNs  = { 0u };
    std::atomic<uint64_t> m_wakes   = { 0u };
    std::atomic<uint64_t> m_pollOnly = { 0u };

  };

}
