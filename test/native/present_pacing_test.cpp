// Native unit test for Present's pacing decisions (no Wine, no Metal, no real clock):
//   clang++ -std=c++17 -I driver/d3d9 test/native/present_pacing_test.cpp -o /tmp/ppt && /tmp/ppt
#include "d3d9_present_pacing.h"
#include "d3d9_pace.h"

#include <cmath>
#include <cstdio>

using namespace dxvk;
using namespace dxvk::pacing;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

static constexpr uint64_t us = 1000u, ms = 1000u * us;
static constexpr uint64_t R120 = 8333333u;

struct Run {
  double   sdMs   = 0.0;   // of the intervals between two returns
  double   fps    = 0.0;
  double   maxHoldMs = 0.0;
  uint32_t holds  = 0u;
  std::string pace;        // the PACE line, as the swapchain feeds it
};

// The game works `gameNs` a frame and waits for a free place in the queue. Places come free in pairs:
// 3.8 ms apart, two for every two refreshes. A frame can't take one before it is free.
static Run play(bool handOut, uint64_t gameNs, uint32_t frames = 1200u) {
  HandOut h;
  pace::Window window;
  Run r;
  uint64_t now = 1000u * ms, lastOut = 0u, first = 0u;
  double mean = 0.0, m2 = 0.0;
  uint32_t n = 0u;
  uint64_t place = 0u;
  window.frameEnd(now, 0.0, 0.0, 0.0);
  for (uint32_t i = 0u; i < frames; i++) {
    now += gameNs;
    window.presentEntry(now);
    const uint64_t entered = now;
    auto freeAt = [] (uint64_t p) { return 1000u * ms + (p / 2u) * 2u * R120 + (p % 2u) * 3800u * us; };
    // frames that found the queue empty let places pass unused
    while (freeAt(place + 2u) <= now)
      place++;
    now = std::max(now, freeAt(place++));
    if (const uint64_t until = handOut ? h.next(entered, now, R120) : 0u) {
      CHECK(until > now);
      r.holds++;
      r.maxHoldMs = std::max(r.maxHoldMs, double(until - now) * 1e-6);
      now = until;
    }
    if (i == frames / 4u)
      first = now;
    if (i > frames / 4u) {
      const double dt = double(now - lastOut) * 1e-6;
      n++;
      const double d = dt - mean;
      mean += d / n;
      m2 += d * (dt - mean);
      window.frameEnd(now, dt, double(now - entered) * 1e-6, double(now - entered) * 1e-6);
    }
    lastOut = now;
  }
  r.sdMs = std::sqrt(m2 / n);
  r.fps  = n * 1e9 / double(now - first);
  r.pace = window.take(now, 0u);
  return r;
}

static void evenHandOut() {
  const Run today = play(false, 2u * ms), held = play(true, 2u * ms);
  std::printf("paired returns: sd %.2f ms at %.1f fps; held: sd %.2f ms at %.1f fps, longest hold %.2f ms\n%s\n",
    today.sdMs, today.fps, held.sdMs, held.fps, held.maxHoldMs, held.pace.c_str());
  CHECK(today.sdMs > 4.0 && std::fabs(today.fps - 120.0) < 0.5);
  CHECK(held.sdMs < 1.5 && held.fps > today.fps - 0.1);
  CHECK(held.holds > 500u && held.maxHoldMs <= 0.8 * 8.3334);

  // The game is the slower one: nothing waits, nothing is held.
  const Run slow = play(true, 9u * ms), slowToday = play(false, 9u * ms);
  CHECK(!slow.holds && slow.fps == slowToday.fps);
}

// Waits at a steady 40 percent of a refresh, returns at `out`.
static uint64_t full(HandOut& h, uint64_t out, uint64_t refresh = R120) {
  return h.next(out - refresh * 2u / 5u, out, refresh);
}

static void limits() {
  constexpr uint64_t t0 = 1000u * ms;
  HandOut h;
  for (uint32_t i = 0u; i < 20u; i++)
    CHECK(!full(h, t0 + i * R120));   // even already
  uint64_t last = t0 + 19u * R120;

  // Early: held until 0.98 of a refresh after the last return, and never for more than 0.8 of one.
  CHECK(full(h, last + 4u * ms) == last + uint64_t(0.98 * R120));
  last += uint64_t(0.98 * R120);
  CHECK(full(h, last + 1u * ms) == last + 1u * ms + uint64_t(0.8 * R120));
  last += 1u * ms + uint64_t(0.8 * R120);

  // Restarted (Reset, refocus, a cap): neither the old return nor the old waits count.
  h.reset();
  CHECK(!full(h, last + 1u * ms));
  CHECK(!h.next(last + 2u * ms, last + 2u * ms, R120));
  h = HandOut();
  for (uint32_t i = 0u; i < 20u; i++)
    full(h, t0 + i * R120);
  // Another refresh rate restarts it too: 60 Hz would hold this one.
  CHECK(!full(h, t0 + 20u * R120, 2u * R120));

  // The queue ran empty: the average falls below a fifth of a refresh within a few frames.
  h = HandOut();
  uint64_t t = t0;
  for (uint32_t i = 0u; i < 20u; i++)
    full(h, t += R120);
  uint32_t held = 0u;
  for (uint32_t i = 0u; i < 20u; i++) {
    t += 5u * ms;
    if (const uint64_t until = h.next(t, t, R120)) {
      held++;
      t = until;
    }
  }
  CHECK(held && held <= 4u);

  // A pause: the stale return is long past.
  h = HandOut();
  for (uint32_t i = 0u; i < 20u; i++)
    full(h, t0 + i * R120);
  CHECK(!full(h, t0 + 60000u * ms));
}

static void when() {
  CHECK(handOutRefreshNs(true, 1u, false, false, 0.0, 120.0) == R120);
  CHECK(handOutRefreshNs(true, 1u, false, false, -120.0, 120.0) == R120);  // the limiter's fallback
  CHECK(!handOutRefreshNs(false, 1u, false, false, 0.0, 120.0));           // generic, swg
  CHECK(!handOutRefreshNs(true, 0u, false, false, 0.0, 120.0));            // vsync off
  CHECK(!handOutRefreshNs(true, 2u, false, false, 0.0, 120.0));
  CHECK(!handOutRefreshNs(true, 1u, true, false, 0.0, 120.0));             // D9MT_FPS_CAP
  CHECK(!handOutRefreshNs(true, 1u, false, true, 0.0, 120.0));             // hidden
  CHECK(!handOutRefreshNs(true, 1u, false, false, 90.0, 120.0));           // d3d9.maxFrameRate
  CHECK(!handOutRefreshNs(true, 1u, false, false, 0.0, 0.0));

  // The mode's rate counts only while the window's screen doesn't contradict it.
  CHECK(refreshHz(120.0, 0.0) == 120.0 && refreshHz(120.0, 120.0) == 120.0 && refreshHz(59.0, 60.0) == 59.0);
  CHECK(refreshHz(60.0, 120.0) == 0.0 && refreshHz(120.0, 60.0) == 0.0 && refreshHz(0.0, 60.0) == 0.0);
}

static void latency() {
  // SWTOR: one back buffer, D3D9's default of 3.
  CHECK(frameLatency(3u, 0u, 1u, true, 60.0) == 1u);
  CHECK(frameLatency(3u, 0u, 1u, true, 75.0) == 1u);
  CHECK(frameLatency(3u, 0u, 1u, true, 76.0) == 2u);
  CHECK(frameLatency(3u, 0u, 1u, true, 120.0) == 2u);
  CHECK(frameLatency(3u, 0u, 1u, true, 0.0) == 2u);     // refresh rate unknown
  CHECK(frameLatency(3u, 2u, 1u, true, 60.0) == 2u);    // d3d9.maxFrameLatency wins
  CHECK(frameLatency(3u, 1u, 1u, true, 120.0) == 1u);
  // generic, swg: as before
  CHECK(frameLatency(3u, 0u, 1u, false, 60.0) == 2u);
  CHECK(frameLatency(3u, 0u, 3u, false, 60.0) == 3u);
  CHECK(frameLatency(3u, 1u, 3u, false, 60.0) == 1u);
}

static void background() {
  auto is = [] (BackgroundFps f, uint32_t hidden, uint32_t minimized) {
    return f.hidden == hidden && f.minimized == minimized;
  };
  CHECK(is(backgroundFps("", "", true), 10u, 10u));
  CHECK(is(backgroundFps("", "", false), 30u, 10u));
  for (bool slow : { false, true }) {   // the variables win on every profile
    CHECK(is(backgroundFps("30", "", slow), 30u, 10u));
    CHECK(is(backgroundFps("5", "", slow), 5u, 5u));
    CHECK(is(backgroundFps("20", "0", slow), 20u, 20u));
    CHECK(is(backgroundFps("0", "", slow), 0u, 0u));
  }
  CHECK(is(backgroundFps("", "5", true), 10u, 5u));
  CHECK(is(backgroundFps("", "0", true), 10u, 10u));

  // 10 fps on a clock that only the system's sleep moves: one sleep a frame, late by up to 4 ms
  // without a drift, and no spin (a spin would never end here).
  uint64_t now = 1000u * ms, due = now;
  uint32_t sleeps = 0u;
  auto sys = [&] (uint64_t ns) { sleeps++; now += ns + 4u * ms; };
  for (uint32_t i = 0u; i < 100u; i++) {
    due += 100u * ms;
    framecap::sleepOnce(now, due, sys);
    CHECK(now == due + 4u * ms);
  }
  CHECK(sleeps == 100u);
}

int main() {
  evenHandOut();
  limits();
  when();
  latency();
  background();
  std::printf("present_pacing_test: %s\n", g_fail ? "FAIL" : "ok");
  return g_fail ? 1 : 0;
}
