// Native unit test for the shared cheap profiler clock (d9mt #126) and PROF's scope/window
// (no Wine, no Metal):
//   clang++ -std=c++17 -I driver/backend test/native/prof_clock_test.cpp -o /tmp/pc && /tmp/pc
// run-native-tests.sh builds it twice: for the host (arm64: CNTVCT_EL0, as the ARM64EC d3d9.dll
// reads it) and with -arch x86_64 (Rosetta: rdtsc, as the x64 d3d9.dll sees it).
//
// Deterministic parts: calibration from fake clocks (conversion, every fallback reason, a clock
// that never advances), BasicScope with a fake clock (nested scopes stay inclusive), the window
// (rollover every 256 frames, reset, conversion). Real-clock parts: process() is consistent,
// deltas are monotonic, ticks agree with steady_clock over 50 ms, and threads agree.
// Scopes only record with D9MT_PROFILE set (read during static initialisation), so the test
// re-runs itself with it set.
#include <cstdlib>
#include <unistd.h>

#include "mtl_profiler_scope.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

using namespace dxvk;
using namespace dxvk::backend;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

static bool near(double a, double b, double rel) {
  return std::fabs(a - b) <= rel * std::fabs(b);
}

// A deterministic clock: time moves only when the test says so.
struct FakeClock {
  static inline uint64_t t = 0u;
  static uint64_t now() { return t; }
};
using FakeScope = prof::BasicScope<FakeClock>;

int main(int argc, char** argv) {
  (void) argc;
  if (!prof::g_profEnabled) {
    CHECK(!dxvk::profileEnvEnabled(nullptr));
    CHECK(!dxvk::profileEnvEnabled(""));
    CHECK(!dxvk::profileEnvEnabled("0"));
    CHECK(dxvk::profileEnvEnabled("1"));
    CHECK(dxvk::profileEnvEnabled("yes"));
    CHECK(!cheap_clock::process().tsc && cheap_clock::process().nsPerTick == 1.0);
    { FakeScope scope(prof::Submit); FakeClock::t += 100u; }
    CHECK(prof::g_ticks[prof::Submit] == 0u);
    // Counters (d9mt #127) don't count either.
    prof::bump(prof::CntCsSleep);
    prof::countCsChunk(false, 10u, 4096u);
    prof::countAbFlush(1u, prof::AbCause::Cbv);
    prof::countTableFlush(0u, 3u);
    for (uint64_t c : prof::g_counts) CHECK(c == 0u);
    if (g_fail) return 1;
    const char* cur = std::getenv("D9MT_PROFILE");
    if (cur == nullptr) {
      setenv("D9MT_PROFILE", "0", 1);
      execv(argv[0], argv);
      std::printf("FAIL: could not re-run with D9MT_PROFILE=0\n");
      return 1;
    }
    setenv("D9MT_PROFILE", "1", 1);
    execv(argv[0], argv);
    std::printf("FAIL: could not re-run with D9MT_PROFILE=1\n");
    return 1;
  }

  { // Conversion: two samples -> ns per tick.
    cheap_clock::Calibration c = cheap_clock::fromSamples(1000u, 5000000u, 1000u + 7500000u, 5000000u + 3000000u);
    CHECK(c.tsc);
    CHECK(near(c.nsPerTick, 0.4, 1e-12));                  // 2.5 GHz
    CHECK(near(c.toNs(2500u), 1000.0, 1e-12));
    CHECK(near(c.toMs(2500000000u), 1000.0, 1e-12));

    cheap_clock::Calibration d;                             // default: the fallback
    CHECK(!d.tsc && d.nsPerTick == 1.0 && d.toNs(123u) == 123.0);
  }

  { // Every fallback reason gives steady_clock ns (tsc false, 1 ns per tick).
    auto isFallback = [] (const cheap_clock::Calibration& c) { return !c.tsc && c.nsPerTick == 1.0; };
    CHECK(isFallback(cheap_clock::fromSamples(0u, 0u, 1000u, 1000000u)));          // span < 2 ms
    CHECK(isFallback(cheap_clock::fromSamples(5u, 0u, 5u, 3000000u)));             // ticks stuck
    CHECK(isFallback(cheap_clock::fromSamples(9u, 0u, 5u, 3000000u)));             // ticks backwards
    CHECK(isFallback(cheap_clock::fromSamples(0u, 3000000u, 100u, 0u)));           // ns backwards
    CHECK(isFallback(cheap_clock::fromSamples(0u, 0u, 1000u, 3000000u)));          // 3000 ns/tick: too slow
    CHECK(isFallback(cheap_clock::fromSamples(0u, 0u, 3000000000000ull, 3000000u))); // 0.001 ns/tick: too fast
    CHECK(!isFallback(cheap_clock::fromSamples(0u, 0u, 72000u, 3000000u)));        // 24 MHz: plausible
  }

  { // Coherent simulated clocks: a tick is 0.4 ns, independent of read count.
    uint64_t wall = 0u, calls = 0u;
    auto noDeadline = [] { return uint64_t(0u); };
    auto c = cheap_clock::measure([&] { return wall * 5u / 2u; },
      [&] { calls++; return wall += 1000u; }, cheap_clock::kCalibrationNs, noDeadline);
    CHECK(c.tsc && near(c.nsPerTick, 0.4, 1e-12));
    CHECK(wall >= cheap_clock::kCalibrationNs && calls < 4000u);

    // Every third endpoint candidate is preempted by 500 us. Clean candidates
    // still calibrate; the old whole-window rejection exhausts its retries.
    wall = 0u;
    uint64_t candidates = 0u;
    bool closing = false;
    c = cheap_clock::measure([&] { closing = true; return wall * 2u; }, [&] {
      uint64_t step = 1000u;
      if (closing) { closing = false; if ((candidates++ % 3u) == 0u) step = 500000u; }
      return wall += step;
    }, cheap_clock::kCalibrationNs, noDeadline);
    CHECK(c.tsc && near(c.nsPerTick, 0.5, 1e-12) && candidates >= 6u);

    // The narrowest candidate changes position between start and end. Picking
    // the first candidate would bias the ratio by the asymmetric bracket widths.
    wall = 0u; candidates = 0u; closing = false;
    c = cheap_clock::measure([&] { closing = true; return wall * 2u; }, [&] {
      uint64_t step = 1000u;
      if (closing) {
        closing = false;
        const uint64_t k = candidates++ % 6u;
        step = (k == 1u || k == 3u) ? 0u : 2000u;
      }
      return wall += step;
    }, cheap_clock::kCalibrationNs, noDeadline);
    CHECK(c.tsc && near(c.nsPerTick, 0.5, 1e-12));

    // Accepted 2 us brackets need >3 ms once 1 us quantization is included.
    wall = 0u;
    c = cheap_clock::measure([&] { return wall * 2u; },
      [&] { return wall += 2000u; }, cheap_clock::kCalibrationNs, noDeadline);
    CHECK(c.tsc && near(c.nsPerTick, 0.5, 1e-12) && wall >= 3004001u);

    // Worst positions in 1 us reference buckets, in both directions. Only
    // the first candidate in each group is valid, so its midpoint is known.
    for (bool startLate : {false, true}) {
      uint64_t real = 0u, count = 0u, opening = 0u, first = 0u, last = 0u;
      bool afterTick = false;
      c = cheap_clock::measure([&] {
        const bool late = count < 3u ? startLate : !startLate;
        const uint64_t width = count % 3u == 0u ? 2000u : 3000u;
        if (count == 0u) first = opening + 1000u;
        else if (count % 3u == 0u) last = opening + 1000u;
        if (late) real += width;
        count++;
        afterTick = true;
        return real * 2u; // true nsPerTick = 0.5
      }, [&] {
        if (afterTick) {
          const uint64_t k = count - 1u;
          const bool late = k < 3u ? startLate : !startLate;
          if (!late) real += k % 3u == 0u ? 2000u : 3000u;
          afterTick = false;
        } else {
          const bool late = count < 3u ? startLate : !startLate;
          real = (real / 1000u + 1u) * 1000u + (late ? 999u : 0u);
          opening = real / 1000u * 1000u;
        }
        return real / 1000u * 1000u;
      }, cheap_clock::kCalibrationNs, noDeadline);
      // Independent of production constants: 2 us bracket + 1 us quantum + rounding.
      const uint64_t error = 2000u + 1000u + 1u;
      const double relative = std::fabs(c.nsPerTick / 0.5 - 1.0);
      CHECK(c.tsc && last - first >= error * 1001u);
      CHECK(relative <= 1e-3 && relative > 8e-4);
      std::printf("quantized fake: lateStart=%d span=%llu error=%llu relative=%.8f\n",
        int(startLate), (unsigned long long)(last - first), (unsigned long long)error, relative);
    }

    wall = 0u;
    CHECK(!cheap_clock::measure([&] { return wall; }, [&] { return wall += 500000u; },
      cheap_clock::kCalibrationNs, noDeadline).tsc); // no clean candidate
    uint64_t backwards = 10000000u;
    CHECK(!cheap_clock::measure([&] { return backwards; }, [&] { return --backwards; },
      cheap_clock::kCalibrationNs, noDeadline).tsc);
    calls = 0u;
    CHECK(!cheap_clock::measure([] { return uint64_t(1u); }, [&] {
      const uint64_t n = calls++;
      return (n % 4u < 2u ? uint64_t(10000u) : uint64_t(1000u)) + n % 2u;
    }, cheap_clock::kCalibrationNs, noDeadline).tsc); // backwards between brackets

    // Both clocks frozen: exactly the finite reference-read allowance is used.
    calls = 0u;
    CHECK(!cheap_clock::measure([] { return uint64_t(42u); }, [&] {
      calls++; return uint64_t(42u);
    }, cheap_clock::kCalibrationNs, noDeadline).tsc);
    CHECK(calls == cheap_clock::kMaxCalibrationReads);

    // Independent deadline expires even if the reference clock is frozen.
    uint64_t budgetCalls = 0u;
    calls = 0u;
    CHECK(!cheap_clock::measure([] { return uint64_t(42u); }, [&] {
      calls++; return uint64_t(42u);
    }, cheap_clock::kCalibrationNs, [&] { return budgetCalls++ * 5000000u; }).tsc);
    CHECK(calls < cheap_clock::kMaxCalibrationReads);
    // Forward and backwards budget-clock steps terminate without a long spin.
    for (bool back : {false, true}) {
      budgetCalls = 0u; wall = 0u;
      CHECK(!cheap_clock::measure([&] { return wall * 2u; }, [&] { return wall += 1000u; },
        cheap_clock::kCalibrationNs, [&] {
          if (back) return budgetCalls++ ? uint64_t(999u) : uint64_t(1000u);
          return ++budgetCalls > 3u ? cheap_clock::kCalibrationBudgetNs : uint64_t(0u);
        }).tsc);
    }
    // A backwards budget step must expire even while still above the start.
    budgetCalls = 0u; wall = 0u;
    CHECK(!cheap_clock::measure([&] { return wall * 2u; }, [&] { return wall += 1000u; },
      cheap_clock::kCalibrationNs, [&] {
        const uint64_t n = budgetCalls++;
        return n == 0u ? uint64_t(0u) : n == 1u ? uint64_t(1000000u) : uint64_t(500000u);
      }).tsc);
    CHECK(cheap_clock::elapsed(10u, 25u) == 15u);
    CHECK(cheap_clock::elapsed(25u, 10u) == 0u);
  }

  { // Nested scopes with a fake clock: buckets are inclusive, each counts its own span.
    for (uint64_t& t : prof::g_ticks) t = 0u;
    FakeClock::t = 1000u;
    { FakeScope outer(prof::PrepareDraw);
      FakeClock::t += 100u;
      { FakeScope inner(prof::ResolvePso);
        FakeClock::t += 40u;
        { FakeScope innermost(prof::FlushCmdChunk);
          FakeClock::t += 7u;
        }
      }
      { FakeScope again(prof::ResolvePso);                 // same bucket twice: adds up
        FakeClock::t += 3u;
      }
      FakeClock::t += 50u;
    }
    CHECK(prof::g_ticks[prof::PrepareDraw] == 200u);       // 100 + 47 + 3 + 50
    CHECK(prof::g_ticks[prof::ResolvePso] == 50u);         // 47 + 3
    CHECK(prof::g_ticks[prof::FlushCmdChunk] == 7u);
    CHECK(prof::g_ticks[prof::Submit] == 0u);

    // A clock that steps backwards inside a scope adds nothing (not 2^64 - n).
    { FakeScope back(prof::Submit);
      FakeClock::t -= 5u;
    }
    CHECK(prof::g_ticks[prof::Submit] == 0u);
  }

  { // Window rollover: totals appear on the 256th frame only, converted, then reset.
    cheap_clock::Calibration cal = cheap_clock::fromSamples(0u, 0u, 10000000u, 4000000u); // 0.4 ns/tick
    CHECK(cal.tsc);
    for (uint64_t& t : prof::g_ticks) t = 0u;
    prof::g_frames = 0u;
    double ms[prof::BucketCount] = {};
    uint32_t windows = 0u;

    prof::g_ticks[prof::Submit] = 5000000u;                // 2 ms at 0.4 ns/tick
    for (uint32_t f = 1u; f < prof::kWindowFrames; f++)
      windows += prof::takeWindow(cal, ms) ? 1u : 0u;
    CHECK(windows == 0u && prof::g_ticks[prof::Submit] == 5000000u);
    CHECK(prof::takeWindow(cal, ms));                      // frame 256
    CHECK(prof::g_frames == 256u);
    CHECK(near(ms[prof::Submit], 2.0, 1e-12));
    CHECK(ms[prof::PrepareDraw] == 0.0);
    for (uint64_t t : prof::g_ticks) CHECK(t == 0u);

    // The next window starts empty and is independent of the previous one.
    prof::g_ticks[prof::EncodeDraw] = 2500000u;            // 1 ms
    for (uint32_t f = 1u; f < prof::kWindowFrames; f++)
      CHECK(!prof::takeWindow(cal, ms));
    CHECK(prof::takeWindow(cal, ms) && prof::g_frames == 512u);
    CHECK(near(ms[prof::EncodeDraw], 1.0, 1e-12) && ms[prof::Submit] == 0.0);

    // The fallback calibration converts ticks as ns.
    prof::g_ticks[prof::EndFrame] = 3000000u;
    for (uint32_t f = 1u; f < prof::kWindowFrames; f++) prof::takeWindow(cheap_clock::Calibration(), ms);
    CHECK(prof::takeWindow(cheap_clock::Calibration(), ms) && near(ms[prof::EndFrame], 3.0, 1e-12));
  }

  { // CS transport and allocator waits (d9mt #127): classification, the window, the line's end.
    for (uint64_t& c : prof::g_counts) c = 0u;
    prof::countCsChunk(false, 120u, 16000u);                // ordered chunks
    prof::countCsChunk(false, 80u, 9000u);
    prof::countCsChunk(true, 2u, 192u);                     // a high-priority (injected) one
    prof::bump(prof::CntCsSleep, 3u);
    prof::bump(prof::CntAllocWait);
    CHECK(prof::g_counts[prof::CntCsChunk] == 2u && prof::g_counts[prof::CntCsInject] == 1u);
    CHECK(prof::g_counts[prof::CntCsCmd] == 202u && prof::g_counts[prof::CntCsBytes] == 25192u);
    CHECK(prof::g_counts[prof::CntCsSleep] == 3u && prof::g_counts[prof::CntAllocWait] == 1u);
    CHECK(prof::g_counts[prof::CntDraws] == 0u);            // nothing else moves

    // The CS thread's execution and the allocator wait are buckets like the others.
    for (uint64_t& t : prof::g_ticks) t = 0u;
    FakeClock::t = 0u;
    { FakeScope exec(prof::CsExec);
      FakeClock::t += 1000u;
      { FakeScope wait(prof::AllocWait); FakeClock::t += 250u; }
    }
    CHECK(prof::g_ticks[prof::CsExec] == 1250u && prof::g_ticks[prof::AllocWait] == 250u);

    // Counts survive until the window rolls over, then are taken once and reset.
    cheap_clock::Calibration cal = cheap_clock::fromSamples(0u, 0u, 10000000u, 4000000u); // 0.4 ns/tick
    prof::g_ticks[prof::CsExec]    = 640000000u;            // 256 ms: 1 ms a frame
    prof::g_ticks[prof::AllocWait] = 6400000u;              // 2.56 ms
    prof::g_frames = 0u;
    double ms[prof::BucketCount] = {};
    for (uint32_t f = 1u; f < prof::kWindowFrames; f++)
      CHECK(!prof::takeWindow(cal, ms));
    CHECK(prof::g_counts[prof::CntCsChunk] == 2u);
    CHECK(prof::takeWindow(cal, ms));
    uint64_t c[prof::CounterCount];
    prof::takeCounts(c);
    for (uint64_t v : prof::g_counts) CHECK(v == 0u);
    CHECK(c[prof::CntCsChunk] == 2u && c[prof::CntCsCmd] == 202u);
    std::string line = prof::formatCsTransport(ms, c);
    std::printf("%s\n", line.c_str());
    CHECK(line == " | csExec=256.000(1.000) csChunks=2(0.01/f) csInject=1(0.00/f) csCmds=202(0.8/f)"
                  " csKiB=24.6(0.1/f) csSleep=3(0.01/f) | allocWait=1(0.00/f) allocWaitMs=2.560(0.010)");

    // The next window holds only what happened in it.
    prof::countCsChunk(false, 1u, 1024u);
    for (uint32_t f = 1u; f <= prof::kWindowFrames; f++) prof::takeWindow(cal, ms);
    prof::takeCounts(c);
    line = prof::formatCsTransport(ms, c);
    CHECK(line == " | csExec=0.000(0.000) csChunks=1(0.00/f) csInject=0(0.00/f) csCmds=1(0.0/f)"
                  " csKiB=1.0(0.0/f) csSleep=0(0.00/f) | allocWait=0(0.00/f) allocWaitMs=0.000(0.000)");
  }

  { // Bindings (d9mt #127): why an argument buffer was rebuilt, per stage, and table flushes.
    using prof::AbCause;
    CHECK(prof::abCause(true,  false, 0u, 0u, 0u) == AbCause::Layout);   // the shader changed
    CHECK(prof::abCause(false, true,  0u, 0u, 0u) == AbCause::Layout);   // no buffer yet
    CHECK(prof::abCause(true,  false, 1u, 2u, 4u) == AbCause::Layout);   // first match wins
    CHECK(prof::abCause(false, false, 1u, 2u, 0u) == AbCause::Resources);
    CHECK(prof::abCause(false, false, 0u, 0u, 8u) == AbCause::Resources); // a sampler alone
    CHECK(prof::abCause(false, false, 5u, 0u, 0u) == AbCause::Cbv);
    CHECK(prof::abCause(false, false, 0u, 0u, 0u) == AbCause::Keep);

    for (uint64_t& c : prof::g_counts) c = 0u;
    const AbCause causes[4] = { AbCause::Layout, AbCause::Resources, AbCause::Cbv, AbCause::Keep };
    for (uint32_t k = 0u; k < 4u; k++) {
      for (uint32_t n = 0u; n <= k; n++) prof::countAbFlush(0u, causes[k]);        // VS: 1, 2, 3, 4
      for (uint32_t n = 0u; n < 2u * (k + 1u); n++) prof::countAbFlush(1u, causes[k]); // PS: 2, 4, 6, 8
    }
    CHECK(prof::g_counts[prof::CntAbLayoutVs] == 1u && prof::g_counts[prof::CntAbKeepVs] == 4u);
    CHECK(prof::g_counts[prof::CntAbResPs] == 4u && prof::g_counts[prof::CntAbCbvPs] == 6u);
    prof::countTableFlush(0u, 3u);
    prof::countTableFlush(0u, 5u);
    prof::countTableFlush(1u, 1u);
    CHECK(prof::g_counts[prof::CntTableVs] == 2u && prof::g_counts[prof::CntTableSlotsVs] == 8u);
    CHECK(prof::g_counts[prof::CntTablePs] == 1u && prof::g_counts[prof::CntTableSlotsPs] == 1u);
    CHECK(prof::g_counts[prof::CntDraws] == 0u && prof::g_counts[prof::CntAbRebuild] == 0u);

    // Scaled so each counter reads as a whole number per frame of the 256-frame window.
    for (uint64_t& c : prof::g_counts) c *= prof::kWindowFrames;
    uint64_t c[prof::CounterCount];
    prof::takeCounts(c);
    for (uint64_t v : prof::g_counts) CHECK(v == 0u);
    std::string line = prof::formatBindings(c);
    std::printf("%s\n", line.c_str());
    CHECK(line == " | abVs=1.00/2.00/3.00/4.00 abPs=2.00/4.00/6.00/8.00 tableVs=2.00/8.00 tablePs=1.00/1.00");
  }

  { // The real clock: one calibration for the process, matching the build's architecture.
    const cheap_clock::Calibration& c = cheap_clock::process();
    CHECK(&c == &cheap_clock::process());
    std::printf("process calibration: tsc=%d nsPerTick=%.6f (%.1f MHz)\n",
      int(c.tsc), c.nsPerTick, 1e3 / c.nsPerTick);
#if D9MT_CHEAP_CLOCK_TSC
    CHECK(c.tsc);                                          // with D9MT_PROFILE the TSC or CNTVCT_EL0 calibrates
#else
    CHECK(!c.tsc && c.nsPerTick == 1.0);                   // no counter: steady_clock ns
#endif
    CHECK(c.nsPerTick >= cheap_clock::kMinNsPerTick && c.nsPerTick <= cheap_clock::kMaxNsPerTick);

    // Monotonic deltas.
    uint64_t prev = cheap_clock::now(), backwards = 0u;
    for (int i = 0; i < 200000; i++) {
      const uint64_t t = cheap_clock::now();
      backwards += t < prev ? 1u : 0u;
      prev = t;
    }
    CHECK(backwards == 0u);

    // Converted ticks agree with steady_clock over 50 ms, through a real Scope.
    for (uint64_t& t : prof::g_ticks) t = 0u;
    const uint64_t ns0 = cheap_clock::steadyNs();
    { prof::Scope s(prof::SynchronizeWsi);
      while (cheap_clock::steadyNs() - ns0 < 50000000u) { }
    }
    const double steadyMs = double(cheap_clock::steadyNs() - ns0) * 1e-6;
    const double scopeMs  = c.toMs(prof::g_ticks[prof::SynchronizeWsi]);
    std::printf("50 ms spin: scope %.4f ms, steady %.4f ms\n", scopeMs, steadyMs);
    CHECK(near(scopeMs, steadyMs, 0.002));

    // Threads (and whatever cores they land on) agree: a tick read after another thread's read,
    // ordered by an atomic handoff, is never earlier.
    // rdtsc (and Rosetta's counter read) and CNTVCT_EL0 aren't ordered against loads, so allow
    // 1 us of slack.
    const uint64_t slack = uint64_t(1000.0 / c.nsPerTick) + 1u;
    std::atomic<uint64_t> baton = { 0u };
    std::atomic<uint32_t> bad = { 0u };
    std::atomic<bool> stop = { false };
    std::vector<std::thread> threads;
    for (int k = 0; k < 4; k++) {
      threads.emplace_back([&, slack] {
        uint64_t local = 0u;
        while (!stop.load(std::memory_order_relaxed)) {
          const uint64_t seen = baton.load(std::memory_order_acquire);
          const uint64_t t = cheap_clock::now();
          if (t + slack < seen || t < local) bad.fetch_add(1u, std::memory_order_relaxed);
          local = t;
          uint64_t cur = seen;
          while (cur < t && !baton.compare_exchange_weak(cur, t, std::memory_order_acq_rel)) { }
          std::this_thread::yield();
        }
      });
    }
    const uint64_t end = cheap_clock::steadyNs() + 200000000u;
    while (cheap_clock::steadyNs() < end) std::this_thread::yield();
    stop = true;
    for (std::thread& t : threads) t.join();
    CHECK(bad.load() == 0u);
  }

  if (g_fail) {
    std::printf("%d check(s) failed\n", g_fail);
    return 1;
  }
  std::printf("prof_clock_test: all checks passed\n");
  return 0;
}
