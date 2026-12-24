// Native unit test for the DXVK limiter's wait accounting (D9MT_PROFILE, PACE's limiter fields): the
// driver's util_fps_limiter.cpp and util_sleep.cpp as they are, compiled for Windows against
// test/native/fps_limiter_stubs with a fake clock and a fake NtDelayExecution. Built by
// scripts/run-native-tests.sh, which copies the sources beside the stubs (ASan/UBSan and TSan).
#include "util_sleep.cpp"
#include "util_fps_limiter.cpp"

#include "d3d9_pace.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace dxvk;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

constexpr uint64_t us = 1000u;
constexpr uint64_t ms = 1000u * us;

// The clock moves 1 us per read, and by the length of every sleep plus `g_late`.
static std::atomic<uint64_t> g_now   = { 1000u * ms };
static std::atomic<uint64_t> g_reads = { 0u };
static std::atomic<uint64_t> g_slept = { 0u };  // time inside NtDelayExecution
static std::atomic<uint64_t> g_late  = { 0u };

high_resolution_clock::time_point high_resolution_clock::now() noexcept {
  g_reads++;
  return time_point(duration(int64_t(g_now.fetch_add(us) + us)));
}

static LONG NTAPI fakeDelay(BOOLEAN, LARGE_INTEGER* t) {
  const uint64_t ns = uint64_t(-t->QuadPart) * 100u + g_late;
  g_now += ns;
  g_slept += ns;
  return 0;
}

// 1 ms, as Wine reports it
static LONG NTAPI fakeQuery(ULONG* min, ULONG* max, ULONG* cur) { *min = *max = *cur = 10000u; return 0; }
static LONG NTAPI fakeSet(ULONG, BOOLEAN, ULONG* cur) { *cur = 10000u; return 0; }

HMODULE GetModuleHandleW(const wchar_t*) { static int s_ntdll; return &s_ntdll; }

FARPROC GetProcAddress(HMODULE, const char* name) {
  if (!std::strcmp(name, "NtDelayExecution"))       return reinterpret_cast<FARPROC>(&fakeDelay);
  if (!std::strcmp(name, "NtQueryTimerResolution")) return reinterpret_cast<FARPROC>(&fakeQuery);
  if (!std::strcmp(name, "NtSetTimerResolution"))   return reinterpret_cast<FARPROC>(&fakeSet);
  return nullptr;
}

static bool near(uint64_t a, uint64_t b, uint64_t tolerance = 20u * us) {
  return (a > b ? a - b : b - a) <= tolerance;
}

// One frame: `work` of the game's, then the limiter.
static FpsLimiterTotals frame(FpsLimiter& l, uint64_t work) {
  FpsLimiterStats stats;
  g_now += work;
  const uint64_t t0 = g_now, slept = g_slept;
  l.delay(&stats);
  const FpsLimiterTotals t = stats.take();
  // whatever the case, the parts are what the clock and the fake sleep say
  if (t.waits) {
    CHECK(t.waits == 1u);
    CHECK(near(t.delayNs(), g_now - t0, 2u * us));
    CHECK(near(t.sleepNs, g_slept - slept, 5u * us));
    CHECK(near(t.delayNs(), t.leadNs + t.overNs, 1u));
  } else {
    CHECK(!t.leadNs && !t.delayNs() && !t.overNs);
    CHECK(g_slept == slept);
  }
  return t;
}

static bool has(const std::string& line, const char* part) {
  return line.find(part) != std::string::npos;
}

static double field(const std::string& line, const char* name) {
  const size_t p = line.find(name);
  return p == std::string::npos ? -1.0 : std::atof(line.c_str() + p + std::strlen(name));
}

int main() {
  { // a positive target: 10 ms of work at 60 fps leaves 6.67 ms, of which DXVK's Sleep polls 4 ms
    // plus a sixth
    FpsLimiter l;
    l.setTargetFrameRate(60.0, 3u);
    CHECK(!frame(l, 10u * ms).waits);  // no deadline yet
    for (int i = 0; i < 100; i++) {
      const FpsLimiterTotals t = frame(l, 10u * ms);
      CHECK(t.waits == 1u);
      CHECK(near(t.leadNs, 6667u * us));
      CHECK(near(t.pollNs, 5111u * us));
      CHECK(near(t.sleepNs, 1556u * us));
      CHECK(t.overNs <= 2u * us);
    }
    // a lead below the poll's share: no sleep at all
    const FpsLimiterTotals t = frame(l, 13u * ms);
    CHECK(t.waits == 1u && t.sleepNs == 0u && near(t.pollNs, 3667u * us));
  }

  { // late frames: no wait, one clock read, and the grid holds or restarts as before
    FpsLimiter l;
    l.setTargetFrameRate(50.0, 3u);
    frame(l, 0u);
    CHECK(near(frame(l, 5u * ms).leadNs, 15u * ms));
    CHECK(!frame(l, 25u * ms).waits);                    // 5 ms late: the grid holds
    CHECK(near(frame(l, 5u * ms).leadNs, 10u * ms));
    // hidden, minimized, paused, or capped by D9MT_FPS_CAP: the limiter isn't called for a while
    const uint64_t reads = g_reads;
    CHECK(!frame(l, 700u * ms).waits);
    CHECK(g_reads == reads + 1u);
    CHECK(near(frame(l, 5u * ms).leadNs, 15u * ms));     // one interval from the late frame
  }

  { // no target: not even a clock read; a target again starts without a deadline
    FpsLimiter l;
    l.setTargetFrameRate(60.0, 3u);
    frame(l, 0u);
    CHECK(frame(l, 5u * ms).waits == 1u);
    l.setTargetFrameRate(0.0, 3u);
    const uint64_t reads = g_reads;
    CHECK(!frame(l, 5u * ms).waits);
    CHECK(g_reads == reads);
    l.setTargetFrameRate(60.0, 3u);
    CHECK(!frame(l, 5u * ms).waits);
  }

  { // the refresh heuristic (negative target): silent while frames keep to the refresh rate,
    // waiting once they come faster, silent again after the display's rate changed
    FpsLimiter l;
    l.setTargetFrameRate(-60.0, 3u);
    for (int i = 0; i < 300; i++)
      CHECK(!frame(l, 16667u * us).waits);
    uint64_t waits = 0u;
    for (int i = 0; i < 200; i++)
      waits += frame(l, 5u * ms).waits;
    CHECK(waits > 50u);
    CHECK(near(frame(l, 5u * ms).leadNs, 11667u * us));
    l.setTargetFrameRate(-120.0, 3u);
    for (int i = 0; i < 300; i++)
      CHECK(!frame(l, 8334u * us).waits);
  }

  { // the system's sleep wakes 9 ms late, past the deadline: all of it is sleep, none is poll
    FpsLimiter l;
    l.setTargetFrameRate(50.0, 3u);
    frame(l, 0u);
    g_late = 9u * ms;
    FpsLimiterTotals t = frame(l, 2u * ms);              // 18 ms: 11 of sleep, then 7 of poll
    CHECK(t.pollNs == 0u);
    CHECK(near(t.sleepNs, 20u * ms));
    CHECK(near(t.overNs, 2u * ms));
    g_late = 3u * ms;                                    // late, but inside the poll's share
    t = frame(l, 2u * ms);                               // 16 ms: 9.3 of sleep
    CHECK(near(t.leadNs, 16u * ms));
    CHECK(near(t.sleepNs, 12333u * us));
    CHECK(near(t.pollNs, 3667u * us));
    CHECK(t.overNs <= 2u * us);
    g_late = 0u;
  }

  { // profiling changes nothing: the same clock reads, sleeps and wake-ups with and without it
    std::vector<uint64_t> runs[2];
    for (int profiled = 0; profiled < 2; profiled++) {
      g_now = 5000u * ms;
      FpsLimiter l;
      FpsLimiterStats stats;
      l.setTargetFrameRate(60.0, 3u);
      for (uint64_t i = 0; i < 200u; i++) {
        g_now += (i * 7919u % 23u) * ms;
        g_late = (i % 5u) * ms;
        const uint64_t reads = g_reads, slept = g_slept;
        l.delay(profiled ? &stats : nullptr);
        runs[profiled].insert(runs[profiled].end(), { g_now.load(), g_reads - reads, g_slept - slept });
      }
      g_late = 0u;
      CHECK((stats.take().waits != 0u) == (profiled != 0));
    }
    CHECK(runs[0] == runs[1]);
  }

  { // PACE: the sleep is wait, the poll stays in d9mtBusy, each once
    FpsLimiter l;
    FpsLimiterStats stats;
    pace::Window w;
    l.setTargetFrameRate(50.0, 3u);
    std::string line;
    FpsLimiterTotals sum;
    uint64_t last = 0u;
    for (int i = 0; i < 200 && line.empty(); i++) {
      g_now += 8u * ms;
      const uint64_t entry = g_now;
      w.presentEntry(entry);
      g_now += 2u * ms;                                  // Present's own work
      l.delay(&stats);
      const FpsLimiterTotals t = stats.take();
      const uint64_t end = g_now;
      if (last)
        sum += t;
      if (w.frameEnd(end, last ? double(end - last) * 1e-6 : 0.0, double(end - entry) * 1e-6, 0.0, t))
        line = w.take(end, 0u);
      last = end;
    }
    std::printf("%s\n", line.c_str());
    // 10 ms early: 5.67 ms of poll, 4.33 of sleep; 50 frames a second
    CHECK(has(line, "| d9mt=12.0/12.0/12.0 wait=4.3 game=8.0/8.0/8.0 |"));
    CHECK(near(uint64_t(field(line, "d9mtBusy=")), 383u, 1u));  // (2 + 5.67) * 50
    CHECK(field(line, "limiter=") == double(sum.waits));
    CHECK(std::fabs(field(line, "lead=") - 500.0) < 1.0);
    CHECK(std::fabs(field(line, "delay=") - 500.0) < 1.0);
    CHECK(std::fabs(field(line, "sleep=") - 216.7) < 1.0);
    CHECK(std::fabs(field(line, "poll=") - 283.3) < 1.0);
    CHECK(field(line, "over=") >= 0.0 && field(line, "over=") < 0.2);

    // the next window without a wait has no limiter fields
    line.clear();
    for (int i = 0; i < 200 && line.empty(); i++) {
      g_now += 20u * ms;
      w.presentEntry(g_now);
      if (w.frameEnd(g_now, 20.0, 1.0, 0.0, stats.take()))
        line = w.take(g_now, 0u);
    }
    CHECK(has(line, " wait=0.0 "));
    CHECK(!has(line, "limiter"));
  }

  { // Present on several threads: one swapchain's limiter under the device lock, a second device
    // thread with a swapchain of its own, and frame ends that take outside the lock. Under TSan: no
    // race; the sums are exact.
    std::mutex deviceLock, sumLock;
    FpsLimiter shared, own;
    FpsLimiterStats stats;
    shared.setTargetFrameRate(200.0, 3u);
    own.setTargetFrameRate(200.0, 3u);
    const uint64_t slept = g_slept;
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
    CHECK(sum.sleepNs >= g_slept - slept);               // the other thread's time passes too
    const FpsLimiterTotals rest = stats.take();
    CHECK(!rest.waits && !rest.delayNs());
  }

  if (g_fail)
    std::printf("fps_limiter_test: %d failures\n", g_fail);
  else
    std::printf("fps_limiter_test: all checks passed\n");
  return g_fail ? 1 : 0;
}
