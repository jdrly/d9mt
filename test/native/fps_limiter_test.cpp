// Native unit test for the DXVK limiter's wait and its accounting (D9MT_PROFILE, PACE's limiter
// fields): the driver's util_fps_limiter.cpp and util_sleep.cpp as they are, compiled for Windows
// against test/native/fps_limiter_stubs with a fake clock and a fake NtDelayExecution. Built by
// scripts/run-native-tests.sh, which copies the sources beside the stubs (ASan/UBSan and TSan).
#include "thread.h"
#include "util_time.h"

// Sleep is a singleton that initializes once per process; the tests initialize it again.
#define private public
#include "util_sleep.h"
#undef private

#include "util_sleep.cpp"
#include "util_fps_limiter.cpp"

#include "d3d9_pace.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace dxvk;

static std::atomic<int> g_fail = { 0 };
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

constexpr uint64_t us = 1000u;
constexpr uint64_t ms = 1000u * us;

enum class Delay {
  Late,     // the length asked for, plus `late`
  Half,     // returns after half of it
  Instant,  // succeeds at once
  Fail,     // an error at once
  Stall,    // an error at once, and the clock hasn't moved
};

// The clock moves `step` per read, and by the length of every sleep.
struct Fake {
  std::atomic<uint64_t> now     = { 1000u * ms };
  std::atomic<uint64_t> step    = { us };
  std::atomic<uint64_t> late    = { 0u };
  std::atomic<Delay>    delay   = { Delay::Late };
  std::atomic<bool>     stalled = { false };
  std::atomic<uint64_t> reads   = { 0u };
  std::atomic<uint64_t> slept   = { 0u };  // time inside NtDelayExecution
  std::atomic<uint64_t> calls   = { 0u };
  std::atomic<uint64_t> request = { 0u };  // the last call's
};

static Fake g;
static thread_local Fake* t_fake = &g;     // nullptr: the real clock

high_resolution_clock::time_point high_resolution_clock::now() noexcept {
  if (!t_fake)
    return time_point(std::chrono::duration_cast<duration>(std::chrono::steady_clock::now().time_since_epoch()));
  Fake& f = *t_fake;
  f.reads++;
  if (f.stalled.exchange(false))
    return time_point(duration(int64_t(f.now.load())));
  const uint64_t step = f.step;
  return time_point(duration(int64_t(f.now.fetch_add(step) + step)));
}

static LONG NTAPI fakeDelay(BOOLEAN, LARGE_INTEGER* t) {
  Fake& f = *t_fake;
  CHECK(t->QuadPart < 0);                  // relative, and never a zero-tick yield
  const uint64_t ns = uint64_t(-t->QuadPart) * 100u;
  f.calls++;
  f.request = ns;
  uint64_t slept = 0u;
  switch (f.delay.load()) {
    case Delay::Late:    slept = ns + f.late; break;
    case Delay::Half:    slept = ns / 2u; break;
    case Delay::Instant: break;
    case Delay::Fail:    return LONG(0xC0000001u);
    case Delay::Stall:   f.stalled = true; return LONG(0xC0000001u);
  }
  f.now += slept;
  f.slept += slept;
  return 0;
}

// What ntdll has, how long its timer calls take, and the timer period it reports (Wine: 1 ms).
static bool     g_ntdll = true, g_ntDelay = true, g_ntTimer = true;
static uint64_t g_initNs = 0u;
static ULONG    g_period = 10000u;

static LONG NTAPI fakeQuery(ULONG* min, ULONG* max, ULONG* cur) {
  g.now += g_initNs;
  *min = *max = *cur = g_period;
  return 0;
}
static LONG NTAPI fakeSet(ULONG, BOOLEAN, ULONG* cur) { *cur = g_period; return 0; }

HMODULE GetModuleHandleW(const wchar_t*) { static int s_ntdll; return g_ntdll ? &s_ntdll : nullptr; }

FARPROC GetProcAddress(HMODULE, const char* name) {
  if (!std::strcmp(name, "NtDelayExecution"))
    return g_ntDelay ? reinterpret_cast<FARPROC>(&fakeDelay) : nullptr;
  if (!g_ntTimer)
    return nullptr;
  if (!std::strcmp(name, "NtQueryTimerResolution")) return reinterpret_cast<FARPROC>(&fakeQuery);
  if (!std::strcmp(name, "NtSetTimerResolution"))   return reinterpret_cast<FARPROC>(&fakeSet);
  return nullptr;
}

static void uninitializeSleep() {
  Sleep::s_instance.m_initialized = false;
  Sleep::s_instance.NtDelayExecution = nullptr;
  Sleep::s_instance.m_sleepGranularity = Sleep::TimerDuration::zero();
}

static bool near(uint64_t a, uint64_t b, uint64_t tolerance = 20u * us) {
  return (a > b ? a - b : b - a) <= tolerance;
}

// On a thread of its own: a new estimate of the sleep's lateness.
template<typename Fn>
static void fresh(Fn fn) { std::thread(fn).join(); }

// What the poll before a deadline has to be: 1.25 times the recent lateness plus 100 us, from 200 us
// to 4 ms, and at least the timer's period until a sleep has returned.
struct Tail {
  uint64_t late = 0u;
  uint64_t cold = 1u * ms;

  uint64_t ns() const { return std::min(4u * ms, std::max({ 200u * us, cold, late + late / 4u + 100u * us })); }

  void wake(uint64_t l) {
    late = l > late ? l : late - (late - l) / 64u;
    cold = 0u;
  }
};

// One limiter on a fresh thread, whose every wait is checked.
struct Rig {
  FpsLimiter      limiter;
  FpsLimiterStats stats;
  Tail            tail;
  uint64_t        deadline = 0u;           // the last wait's

  explicit Rig(double fps) { limiter.setTargetFrameRate(fps, 3u); }

  // One frame: `work` of the game's, then the limiter.
  FpsLimiterTotals frame(uint64_t work) {
    Fake& f = *t_fake;
    f.now += work;
    const uint64_t t1 = f.now + f.step, slept = f.slept, calls = f.calls, reads = f.reads;
    limiter.delay(&stats);
    const FpsLimiterTotals t = stats.take();
    CHECK(t.wakes == f.calls - calls);
    if (!t.waits) {
      CHECK(!t.leadNs && !t.delayNs() && !t.overNs && !t.wakes && !t.pollOnly);
      CHECK(f.reads - reads <= 1u);
      return t;
    }

    deadline = t1 + t.leadNs;
    CHECK(t.waits == 1u);
    CHECK(f.now >= deadline);              // never early
    CHECK(t.overNs == f.now - deadline);
    CHECK(t.delayNs() == f.now - t1);
    CHECK(t.leadNs + t.overNs == t.sleepNs + t.pollNs);
    CHECK(t.pollOnly == (t.wakes ? 0u : 1u));
    if (!t.wakes)
      CHECK(!t.sleepNs);

    if (f.delay == Delay::Late && !g_initNs) {
      // one sleep to the poll's start, rounded down to 100 ns
      const uint64_t ticks = t.leadNs > tail.ns() ? (t.leadNs - tail.ns()) / 100u : 0u;
      CHECK(t.wakes == (ticks ? 1u : 0u));
      if (ticks) {
        CHECK(f.request == ticks * 100u);
        CHECK(t.sleepNs == f.slept - slept + f.step);
        tail.wake(t.sleepNs - f.request);
      }
    }
    return t;
  }
};

static bool has(const std::string& line, const char* part) {
  return line.find(part) != std::string::npos;
}

static double field(const std::string& line, const char* name) {
  const size_t p = line.find(name);
  return p == std::string::npos ? -1.0 : std::atof(line.c_str() + p + std::strlen(name));
}

int main() {
  fresh([] { // the first wait initializes the timer: that time comes off the sleep, isn't lateness
    g_initNs = 2u * ms;
    Rig r(50.0);
    r.frame(0u);
    const FpsLimiterTotals t = r.frame(10u * ms);
    CHECK(t.wakes == 1u && near(g.request, 7u * ms));    // 10 ms less 2 of it and the cold 1 ms
    CHECK(t.overNs <= us);
    g_initNs = 0u;
    r.tail.wake(us);
    r.frame(10u * ms);
  });

  fresh([] { // initialized past the deadline: no sleep, and the next one still has the cold poll
    uninitializeSleep();
    g_initNs = 15u * ms;
    Rig r(50.0);
    r.frame(0u);
    const FpsLimiterTotals t = r.frame(10u * ms);
    CHECK(t.pollOnly == 1u && near(t.overNs, 5u * ms));
    g_initNs = 0u;
    CHECK(r.tail.cold == 1u * ms);
    r.frame(5u * ms);
  });

  // a timer that reports nothing, and a coarse one: the cold poll stays from 200 us to 4 ms
  for (const uint64_t cold : { uint64_t(0u), 15625u * us }) {
    fresh([cold] {
      uninitializeSleep();
      g_ntTimer = cold != 0u;
      g_period = ULONG(cold / 100u);
      Sleep::s_instance.initialize();
      Rig r(50.0);
      r.tail.cold = cold;
      r.frame(0u);
      CHECK(near(r.frame(5u * ms).pollNs, cold ? 4u * ms : 200u * us, 2u * us));
      CHECK(near(r.frame(5u * ms).pollNs, 200u * us, 2u * us));
      g_ntTimer = true;
      g_period = 10000u;
    });
  }

  // no ntdll, or one without NtDelayExecution: the standard library's sleep, on the real clock
  for (const bool ntdll : { false, true }) {
    fresh([ntdll] {
      uninitializeSleep();
      g_ntdll = ntdll;
      g_ntDelay = false;
      t_fake = nullptr;
      if (ntdll)
        t_fake = &g;                       // initialize() moves the fake clock
      Sleep::s_instance.initialize();
      t_fake = nullptr;
      const auto t0 = high_resolution_clock::now();
      Sleep::WaitInfo info;
      const auto woke = Sleep::sleepUntil(t0, t0 + std::chrono::milliseconds(8), &info);
      CHECK(woke >= t0 + std::chrono::milliseconds(8));
      CHECK(info.wakes >= 1u && info.wakes <= 4u);
      CHECK(info.pollStart > t0 && info.pollStart <= woke);
      g_ntdll = g_ntDelay = true;
    });
  }
  uninitializeSleep();
  Sleep::s_instance.initialize();

  // 60 and 120 Hz, the sleep always as late: after the cold wait the poll covers it, and no more
  for (const double fps : { 60.0, 120.0 }) {
    for (const uint64_t late : { uint64_t(0u), 540u * us, 1u * ms }) {
      fresh([fps, late] {
        const uint64_t interval = uint64_t(1e9 / fps);
        g.late = late;
        Rig r(fps);
        CHECK(!r.frame(interval / 2u).waits);            // no deadline yet
        CHECK(r.frame(interval / 2u).overNs <= 2u * us);
        for (int i = 0; i < 100; i++) {
          const FpsLimiterTotals t = r.frame(interval / 2u);
          CHECK(near(t.leadNs, interval - interval / 2u, 3u * us));
          CHECK(near(t.pollNs, late ? late / 4u + 100u * us : 200u * us, 5u * us));
          CHECK(t.overNs <= us);
        }
        // a lead inside the poll: no sleep at all
        const FpsLimiterTotals t = r.frame(interval - 150u * us);
        CHECK(t.pollOnly == 1u && near(t.pollNs, 150u * us, 3u * us));
        g.late = 0u;
      });
    }
  }

  fresh([] { // one wake-up 9 ms late: that frame is late, the next ones leave on time
    Rig r(50.0);
    r.frame(0u);
    for (int i = 0; i < 10; i++)
      r.frame(2u * ms);
    g.late = 9u * ms;
    FpsLimiterTotals t = r.frame(2u * ms);
    CHECK(t.pollNs == 0u && near(t.overNs, 8800u * us, 2u * us));
    g.late = 0u;
    t = r.frame(1u * ms);
    CHECK(near(t.pollNs, 4u * ms, 2u * us));
    int floor = 0;
    for (int i = 1; i <= 600; i++) {
      t = r.frame(2u * ms);
      CHECK(t.overNs <= us);
      if (!floor && near(t.pollNs, 200u * us, 2u * us))
        floor = i;
    }
    CHECK(floor > 200 && floor < 500);     // 1/64 a wake-up, from 9 ms to 80 us
  });

  fresh([] { // jitter up to 0.9 ms is covered once seen; 6 ms every time meets the 4 ms cap
    Rig r(50.0);
    r.frame(0u);
    g.late = 900u * us;
    r.frame(5u * ms);
    for (uint64_t i = 0; i < 2000u; i++) {
      g.late = 100u * us + (i * 7919u % 9u) * 100u * us;
      const FpsLimiterTotals t = r.frame(5u * ms);
      CHECK(t.overNs <= us && t.pollNs < 1200u * us);
    }
    g.late = 6u * ms;
    r.frame(5u * ms);
    for (int i = 0; i < 20; i++)
      CHECK(near(r.frame(5u * ms).overNs, 2u * ms, 2u * us));
    g.late = 0u;
  });

  fresh([] { // deadlines between the timer's 100 ns ticks
    g.step = 10u;
    Rig r(60.0);
    r.frame(0u);
    for (uint64_t i = 0; i < 60u; i++)
      CHECK(r.frame(10u * ms + i * 37u).overNs < 10u);
    using ns = std::chrono::nanoseconds;
    for (uint64_t lead = 0u; lead < 400u; lead += 13u) {
      for (const uint64_t base : { uint64_t(0u), r.tail.ns() }) {
        const uint64_t calls = g.calls;
        const auto t0 = high_resolution_clock::now();
        const auto deadline = t0 + ns(base + lead);
        const auto woke = Sleep::sleepUntil(t0, deadline);
        CHECK(woke >= deadline && woke - deadline < ns(10));
        CHECK(g.calls - calls == (base && lead >= 100u ? 1u : 0u));
      }
    }
    g.step = us;
  });

  fresh([] { // early returns: the rest is slept too, in at most 4 sleeps
    Rig r(50.0);
    r.frame(0u);
    r.frame(5u * ms);
    g.delay = Delay::Half;
    FpsLimiterTotals t = r.frame(5u * ms);               // 15 ms: 7.4, 3.7, 1.85, 0.925 slept
    CHECK(t.wakes == 4u && near(t.sleepNs, 13875u * us) && t.overNs <= us);
    g.delay = Delay::Instant;
    t = r.frame(5u * ms);
    CHECK(t.wakes == 4u && t.sleepNs <= 5u * us && t.overNs <= us);
    g.delay = Delay::Late;
  });

  fresh([] { // failed calls: a few tries, then the poll; they teach nothing
    Rig r(50.0);
    r.frame(0u);
    g.delay = Delay::Fail;
    FpsLimiterTotals t = r.frame(5u * ms);
    CHECK(t.wakes == 4u && t.sleepNs <= 5u * us && t.overNs <= us);
    g.delay = Delay::Stall;
    t = r.frame(5u * ms);
    CHECK(t.wakes == 1u && t.sleepNs == 0u && t.overNs <= us);
    g.delay = Delay::Late;
    CHECK(r.tail.cold == 1u * ms);
    r.frame(5u * ms);                                    // still the cold poll
  });

  fresh([] { // late frames: no wait, one clock read, and the grid holds or restarts as before
    Rig r(50.0);
    r.frame(0u);
    CHECK(near(r.frame(5u * ms).leadNs, 15u * ms));
    CHECK(!r.frame(25u * ms).waits);                     // 5 ms late: the grid holds
    CHECK(near(r.frame(5u * ms).leadNs, 10u * ms));
    // at the deadline exactly
    const uint64_t deadline = r.deadline;
    g.now = deadline + 20u * ms - us;
    CHECK(!r.frame(0u).waits);
    r.frame(5u * ms);
    CHECK(r.deadline == deadline + 40u * ms);
    // hidden, minimized, paused, or capped by D9MT_FPS_CAP: the limiter isn't called for a while
    CHECK(!r.frame(700u * ms).waits);
    CHECK(near(r.frame(5u * ms).leadNs, 15u * ms));      // one interval from the late frame
    // another target: the deadline already set, then the new interval
    r.limiter.setTargetFrameRate(100.0, 3u);
    CHECK(near(r.frame(5u * ms).leadNs, 15u * ms));
    CHECK(near(r.frame(5u * ms).leadNs, 5u * ms));
  });

  fresh([] { // no target: not even a clock read; a target again starts without a deadline
    Rig r(60.0);
    r.frame(0u);
    CHECK(r.frame(5u * ms).waits == 1u);
    r.limiter.setTargetFrameRate(0.0, 3u);
    const uint64_t reads = g.reads;
    CHECK(!r.frame(5u * ms).waits);
    CHECK(g.reads == reads);
    r.limiter.setTargetFrameRate(60.0, 3u);
    CHECK(!r.frame(5u * ms).waits);
  });

  fresh([] { // the refresh heuristic (negative target): silent while frames keep to the refresh rate,
             // waiting once they come faster, silent again after the display's rate changed
    Rig r(-60.0);
    for (int i = 0; i < 300; i++)
      CHECK(!r.frame(16667u * us).waits);
    uint64_t waits = 0u;
    for (int i = 0; i < 200; i++)
      waits += r.frame(5u * ms).waits;
    CHECK(waits > 50u);
    CHECK(near(r.frame(5u * ms).leadNs, 11667u * us));
    r.limiter.setTargetFrameRate(-120.0, 3u);
    for (int i = 0; i < 300; i++)
      CHECK(!r.frame(8334u * us).waits);
  });

  { // profiling changes nothing: the same clock reads, sleeps and wake-ups with and without it
    std::vector<uint64_t> runs[2];
    for (int profiled = 0; profiled < 2; profiled++) {
      fresh([&runs, profiled] {
        g.now = 5000u * ms;
        g.request = 0u;
        FpsLimiter l;
        FpsLimiterStats stats;
        l.setTargetFrameRate(60.0, 3u);
        for (uint64_t i = 0; i < 200u; i++) {
          g.now += (i * 7919u % 23u) * ms;
          g.late = (i % 5u) * ms;
          g.delay = i % 7u == 3u ? Delay::Half : i % 11u == 5u ? Delay::Fail : Delay::Late;
          const uint64_t reads = g.reads, slept = g.slept, calls = g.calls;
          l.delay(profiled ? &stats : nullptr);
          runs[profiled].insert(runs[profiled].end(),
            { g.now.load(), g.reads - reads, g.slept - slept, g.calls - calls, g.request.load() });
        }
        g.late = 0u;
        g.delay = Delay::Late;
        CHECK((stats.take().waits != 0u) == (profiled != 0));
      });
    }
    CHECK(runs[0] == runs[1]);
  }

  fresh([] { // PACE: the sleep is wait, the poll stays in d9mtBusy, each once
    Rig warm(50.0);
    warm.frame(0u);
    warm.frame(5u * ms);
    FpsLimiter l;
    FpsLimiterStats stats;
    pace::Window w;
    l.setTargetFrameRate(50.0, 3u);
    std::string line;
    FpsLimiterTotals sum;
    uint64_t last = 0u;
    for (int i = 0; i < 200 && line.empty(); i++) {
      g.now += 8u * ms;
      const uint64_t entry = g.now;
      w.presentEntry(entry);
      g.now += (i % 10 == 9 ? 11900u : 2000u) * us;      // Present's own work
      l.delay(&stats);
      const FpsLimiterTotals t = stats.take();
      const uint64_t end = g.now;
      if (last)
        sum += t;
      if (w.frameEnd(end, last ? double(end - last) * 1e-6 : 0.0, double(end - entry) * 1e-6, 0.0, t))
        line = w.take(end, 0u);
      last = end;
    }
    std::printf("%s\n", line.c_str());
    // 50 frames a second: 45 come 10 ms early (9.8 of sleep, 0.2 of poll), 5 come 0.1 ms early
    CHECK(has(line, "| d9mt=12.0/12.0/12.0 wait=8.8 game=8.0/8.0/8.0 |"));
    CHECK(near(uint64_t(field(line, "d9mtBusy=")), 159u, 1u));  // 45 * (2 + 0.2) + 5 * 12
    CHECK(sum.waits == 50u);
    CHECK(field(line, "limiter=") == 50.0);
    CHECK(std::fabs(field(line, "lead=") - 450.5) < 1.0);
    CHECK(std::fabs(field(line, "delay=") - 450.5) < 1.0);
    CHECK(std::fabs(field(line, "sleep=") - 441.0) < 1.0);
    CHECK(std::fabs(field(line, "poll=") - 9.5) < 1.0);
    CHECK(field(line, "over=") >= 0.0 && field(line, "over=") < 0.2);
    CHECK(field(line, "wakes=") == 45.0);
    CHECK(field(line, "pollOnly=") == 5.0);

    // the next window without a wait has no limiter fields
    line.clear();
    for (int i = 0; i < 200 && line.empty(); i++) {
      g.now += 20u * ms;
      w.presentEntry(g.now);
      if (w.frameEnd(g.now, 20.0, 1.0, 0.0, stats.take()))
        line = w.take(g.now, 0u);
    }
    CHECK(has(line, " wait=0.0 "));
    CHECK(!has(line, "limiter"));
  });

  { // two threads at once, each with a clock and a timer of its own: neither learns the other's
    // lateness
    std::atomic<int> ready { 0 };
    std::vector<std::thread> threads;
    for (const uint64_t late : { uint64_t(0u), 2u * ms }) {
      threads.emplace_back([&ready, late] {
        Fake f;
        f.late = late;
        t_fake = &f;
        ready++;
        while (ready < 2)
          std::this_thread::yield();
        Rig r(50.0);
        r.frame(0u);
        r.frame(5u * ms);
        for (int i = 0; i < 500; i++)
          CHECK(near(r.frame(5u * ms).pollNs, late ? 600u * us : 200u * us, 5u * us));
      });
    }
    for (auto& t : threads) t.join();
  }

  { // Present on several threads: one swapchain's limiter under the device lock, a second device
    // thread with a swapchain of its own, and frame ends that take outside the lock. Under TSan: no
    // race; the sums are exact.
    std::mutex deviceLock, sumLock;
    FpsLimiter shared, own;
    FpsLimiterStats stats;
    shared.setTargetFrameRate(200.0, 3u);
    own.setTargetFrameRate(200.0, 3u);
    const uint64_t slept = g.slept, calls = g.calls;
    FpsLimiterTotals sum;
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; t++) {
      threads.emplace_back([&, t] {
        for (int i = 0; i < 200; i++) {
          if (t < 3) {
            std::lock_guard lock(deviceLock);
            shared.delay(&stats);
          } else {
            own.delay(&stats);
          }
          const FpsLimiterTotals got = stats.take();
          std::lock_guard lock(sumLock);
          sum += got;
        }
      });
    }
    for (auto& t : threads) t.join();
    CHECK(sum.waits > 0u && sum.waits <= 800u);
    // each wait: held for its lead and its overshoot
    CHECK(sum.delayNs() == sum.leadNs + sum.overNs);
    CHECK(sum.sleepNs >= g.slept - slept);               // the other thread's time passes too
    CHECK(sum.wakes == g.calls - calls);
    CHECK(sum.wakes + sum.pollOnly == sum.waits);
    const FpsLimiterTotals rest = stats.take();
    CHECK(!rest.waits && !rest.delayNs() && !rest.wakes && !rest.pollOnly);
  }

  if (g_fail)
    std::printf("fps_limiter_test: %d failures\n", g_fail.load());
  else
    std::printf("fps_limiter_test: all checks passed\n");
  return g_fail ? 1 : 0;
}
