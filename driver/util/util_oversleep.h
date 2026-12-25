#pragma once

// How late the system's sleep recently woke up, and from that how long before a deadline a thread
// has to stop sleeping and poll. The caller owns the wait: it picks the length of each sleep, reads
// the clock and says which wake-ups count. Times are nanoseconds on one monotonic clock of the
// caller's.
//
// Not thread-safe: one per thread that sleeps, for example a thread_local.
//
// Header-only and dependency-free (test/native/frame_cap_test.cpp).

#include <cstdint>

namespace dxvk {

  class OversleepEstimator {

  public:

    static constexpr uint64_t MaxTailNs = 4000000u;

    // `coldNs`: the least poll until the first wake-up, for a caller that knows how coarse the
    // system's timer is.
    explicit OversleepEstimator(uint64_t floorNs, uint64_t coldNs = 0u)
    : m_floorNs(floorNs < MaxTailNs ? floorNs : MaxTailNs)
    , m_coldNs(coldNs) { }

    // The poll before a deadline: the recent oversleep plus a quarter and 100 us, between the
    // floor and MaxTailNs.
    uint64_t tailNs() const {
      uint64_t ns = m_lateNs + m_lateNs / 4u + 100000u;
      ns = ns < m_floorNs ? m_floorNs : ns;
      ns = ns < m_coldNs ? m_coldNs : ns;
      return ns > MaxTailNs ? MaxTailNs : ns;
    }

    // The recent oversleep (fast up, decays by 1/64 per wake-up: half in about 44 of them).
    uint64_t lateNs() const { return m_lateNs; }

    // A sleep that should have ended at `targetNs` ended at `nowNs`.
    void wake(uint64_t targetNs, uint64_t nowNs) {
      const uint64_t late = nowNs > targetNs ? nowNs - targetNs : 0u;
      m_lateNs = late > m_lateNs ? late : m_lateNs - (m_lateNs - late) / 64u;
      m_coldNs = 0u;
    }

  private:

    uint64_t m_floorNs;
    uint64_t m_coldNs;
    uint64_t m_lateNs = 0u;

  };

}
