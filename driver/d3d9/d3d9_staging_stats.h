#pragma once

// D9MT_PROFILE: what fills the staging window (D3D9DeviceEx::ThrottleAllocation) and what the
// app thread waited for there. The app thread counts under the device lock, and the window is
// taken under it too; after the STATS line, a STAGING line with the same t= reports the second
// when anything was charged:
//
//   STAGING t=63 | discard=40/0.6/40.0/1/12.50ms discardRb=0/0.0/0.0/0/0.00ms tex=... fill=...
//     bufUnlock=... bufDraw=... bufPreload=... | hint=3/2 forced=1 carry=0 | wait=1/12.50ms own=1
//     before=95.0/95.0 after=4.0/4.0 | worst=discard/12.50ms prior=100.0 target=105.0 done=100.0
//     total=195.0 sub=812 | backing=38/2 block=5/1 | inflight=31.0 sub=840/838
//
//   <use>=n/req/chg/waits/ms   by who charged the window (StagingUse below): charges, the MiB the
//               app asked for, the MiB charged, and the throttle's waits before such a charge.
//               A DISCARD asks for the range it locks and is charged the whole buffer: the rename
//               retires all of the old backing.
//   discard     DISCARD Lock of a directly mapped buffer
//   discardRb   ... of a buffer with a pending readback (ProcessVertices)
//   tex, fill   texture uploads; ColorFill of a block-compressed surface
//   bufUnlock, bufDraw, bufPreload   FlushBuffer from Unlock, from a draw, from PreLoad
//   hint        flushes the throttle asked for past a third of the window: accepted/refused by
//               GpuFlushTracker. forced: past the whole window. Together STATS flushThrottle=
//   carry       flushes that completed a carried submission before a wait (docs/g1-early-commit.md)
//   wait        waits that blocked: count/ms. own: those that needed the flush the same call had
//               just made, so nothing but a drained GPU ends them: the window was filled by one
//               submission (see hint refused)
//   before, after   MiB in flight when a wait began and ended: average/max
//   worst       the longest wait: who/ms, and in MiB since the device was created: prior (the last
//               flush's value when the call began), target (what it waited for), done (the fence
//               when the wait began), total (recorded); sub: the last submission by then
//   backing     DISCARD renames that got a retired backing / a new one
//   block       4 MiB staging blocks taken from the pool / created
//   inflight    MiB recorded and not completed when the line was made; sub: D3D9 submissions made
//               / completed (the CS and GPU side is in PROF: csExec=, allocWaitMs=, evRead=)
//
// Off (D9MT_PROFILE unset): nothing is counted. Header-only and dependency-free so the counting
// and the format are unit-tested natively (test/native/staging_window_test.cpp).

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>

namespace dxvk::stats {

  enum class StagingUse : uint32_t {
    Discard = 0,
    DiscardReadback,
    Texture,
    Fill,
    BufferUnlock,
    BufferDraw,
    BufferPreload,
    Count
  };

  inline const char* stagingUseName(uint32_t use) {
    static constexpr const char* kNames[uint32_t(StagingUse::Count)] = {
      "discard", "discardRb", "tex", "fill", "bufUnlock", "bufDraw", "bufPreload"
    };
    return use < uint32_t(StagingUse::Count) ? kNames[use] : "?";
  }

  // One throttle wait. The byte values are the staging window's running totals.
  struct StagingWait {
    uint64_t prior      = 0u;  // signalled by the last flush when the call began
    uint64_t target     = 0u;
    uint64_t completed  = 0u;  // the fence when the wait began
    uint64_t recorded   = 0u;
    uint64_t submission = 0u;  // the last submission when the wait began
    uint64_t ns         = 0u;
  };

  // The running totals that live elsewhere, read when the line is made.
  struct StagingTotals {
    uint64_t recorded = 0u, completed = 0u;              // bytes
    uint64_t submitted = 0u, completedSubmission = 0u;   // D3D9 submission ids
    uint64_t blocksReused = 0u, blocksNew = 0u;          // since the device was created
  };

  struct StagingCounts {
    struct Use {
      uint64_t charges = 0u, requested = 0u, charged = 0u, waits = 0u, waitNs = 0u;
    };

    Use      use[uint32_t(StagingUse::Count)];
    uint64_t hintFlushed = 0u, hintRefused = 0u, forced = 0u, carried = 0u;
    uint64_t waits = 0u, waitNs = 0u, ownFlush = 0u;
    uint64_t beforeSum = 0u, beforeMax = 0u, afterSum = 0u, afterMax = 0u;
    uint64_t backingReused = 0u, backingNew = 0u;
    StagingWait worst;
    uint32_t worstUse = 0u;

    void noteCharge(StagingUse u, uint64_t requested, uint64_t charged) {
      Use& c = use[uint32_t(u)];
      c.charges++;
      c.requested += requested;
      c.charged   += charged;
    }

    void noteFlush(bool force, bool flushed) {
      if (force)
        forced++;
      else
        (flushed ? hintFlushed : hintRefused)++;
    }

    void noteBacking(bool reused) {
      (reused ? backingReused : backingNew)++;
    }

    void noteWait(StagingUse u, const StagingWait& w, uint64_t completedAfter) {
      use[uint32_t(u)].waits++;
      use[uint32_t(u)].waitNs += w.ns;
      waits++;
      waitNs   += w.ns;
      ownFlush += w.target > w.prior ? 1u : 0u;
      const uint64_t before = w.recorded - w.completed;
      const uint64_t after  = w.recorded - completedAfter;
      beforeSum += before;
      afterSum  += after;
      beforeMax  = std::max(beforeMax, before);
      afterMax   = std::max(afterMax, after);
      if (waits == 1u || w.ns > worst.ns) {
        worst    = w;
        worstUse = uint32_t(u);
      }
    }

    bool any() const {
      for (const Use& c : use)
        if (c.charges || c.waits)
          return true;
      return (hintFlushed | hintRefused | forced | carried) != 0u;
    }
  };

  class StagingStats {

  public:

    // The current window: the app thread adds to it under the device lock.
    StagingCounts counts;

    // The STAGING line for the window since the last one; empty when nothing was charged.
    // acquire() returns the device lock, held only to copy and reset the counts and to read
    // totals(); the line is formatted after it.
    template<typename Acquire, typename Totals>
    std::string take(double t, Acquire&& acquire, Totals&& totals) {
      StagingCounts c;
      StagingTotals now, last;
      { auto lock = acquire();
        c      = counts;
        counts = StagingCounts();
        now    = totals();
        last   = m_last;
        m_last = now;
      }
      if (!c.any())
        return std::string();
      return format(t, c, now, now.blocksReused - last.blocksReused, now.blocksNew - last.blocksNew);
    }

  private:

    StagingTotals m_last;

    static std::string format(double t, const StagingCounts& c, const StagingTotals& now,
                              uint64_t blocksReused, uint64_t blocksNew) {
      constexpr double MiB = 1.0 / double(1u << 20);
      char buf[512];
      std::snprintf(buf, sizeof(buf), "STAGING t=%.0f |", t);
      std::string line = buf;
      for (uint32_t i = 0u; i < uint32_t(StagingUse::Count); i++) {
        const StagingCounts::Use& u = c.use[i];
        std::snprintf(buf, sizeof(buf), " %s=%llu/%.1f/%.1f/%llu/%.2fms", stagingUseName(i),
          (unsigned long long)u.charges, double(u.requested) * MiB, double(u.charged) * MiB,
          (unsigned long long)u.waits, double(u.waitNs) * 1e-6);
        line += buf;
      }
      const double n = c.waits ? double(c.waits) : 1.0;
      std::snprintf(buf, sizeof(buf),
        " | hint=%llu/%llu forced=%llu carry=%llu | wait=%llu/%.2fms own=%llu before=%.1f/%.1f after=%.1f/%.1f",
        (unsigned long long)c.hintFlushed, (unsigned long long)c.hintRefused,
        (unsigned long long)c.forced, (unsigned long long)c.carried,
        (unsigned long long)c.waits, double(c.waitNs) * 1e-6, (unsigned long long)c.ownFlush,
        double(c.beforeSum) * MiB / n, double(c.beforeMax) * MiB,
        double(c.afterSum) * MiB / n, double(c.afterMax) * MiB);
      line += buf;
      if (c.waits) {
        const StagingWait& w = c.worst;
        std::snprintf(buf, sizeof(buf), " | worst=%s/%.2fms prior=%.1f target=%.1f done=%.1f total=%.1f sub=%llu",
          stagingUseName(c.worstUse), double(w.ns) * 1e-6, double(w.prior) * MiB, double(w.target) * MiB,
          double(w.completed) * MiB, double(w.recorded) * MiB, (unsigned long long)w.submission);
        line += buf;
      }
      std::snprintf(buf, sizeof(buf), " | backing=%llu/%llu block=%llu/%llu | inflight=%.1f sub=%llu/%llu",
        (unsigned long long)c.backingReused, (unsigned long long)c.backingNew,
        (unsigned long long)blocksReused, (unsigned long long)blocksNew,
        double(now.recorded - now.completed) * MiB,
        (unsigned long long)now.submitted, (unsigned long long)now.completedSubmission);
      line += buf;
      return line;
    }

  };

}
