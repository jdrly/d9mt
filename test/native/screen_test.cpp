// Native unit test for the D9MT_PROFILE SCREEN line (no Wine, no Metal):
//   clang++ -std=c++17 -I driver/d3d9 test/native/screen_test.cpp -o build/st && build/st
// Synthetic presentedTime records, in present order as the stream retires them: steady pacing, a
// repeated frame, drops, a sustained 33 ms on 60 Hz, 60 fps on 120 Hz (swap interval 1, and
// capped at 60), the refresh histogram, the requested cadence, latency quantiles, the carry-over
// between windows, chain breaks (a seq gap, a break marker, a stream switch A -> B -> A), the
// D3D9 interval mapping, SCREEN-INFO (unknown values as "?"), the unprofiled SCREEN-INFO
// cadence. The ring itself, and delayed handlers across drains: present_ring_test.cpp.
// The DELIVERY line's accounting from the present to the screen (the handoff before it:
// presenter_handoff_test.cpp).
#include "d3d9_screen.h"
#include "../../driver/mtl/mtl_present_delivery.h"
#include "../../driver/mtl/mtl_overlay.h"
#include "../../bridge/unix/overlay_timing.h"
#include "../../bridge/unix/present_deadline.h"
#include "d3d9_frame_lead.h"

#include <future>
#include <thread>

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

using namespace dxvk;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

static bool has(const std::string& line, const char* part) {
  return line.find(part) != std::string::npos;
}

static const double R60 = 1000.0 / 60.0, R120 = 1000.0 / 120.0;

static void testFrameLead() {
  CHECK(!FrameLead::create(0));
  const auto running = [] { return false; };
  for (uint32_t limit : { 1u, 2u, 3u }) {
    auto lead = FrameLead::create(limit);
    for (uint32_t i = 0; i < limit; ++i) {
      auto id = lead->tryReserve();
      CHECK(id != 0);
      lead->resolve(id, 17 + 5 * i);
    }
    CHECK(!lead->tryReserve());
    for (uint32_t i = 0; i < limit; ++i) {
      int slices = 0;
      CHECK(lead->waitForRoom([&] (uint64_t serial) {
        CHECK(serial == 17 + 5 * i);
        CHECK(!lead->tryReserve());
        return ++slices == 3 ? FrameWait::Complete : FrameWait::Pending;
      }, running) == FrameWait::Complete);
      CHECK(slices == 3);
      CHECK(lead->tryReserve() != 0);
      CHECK(!lead->tryReserve());
    }
  }

  auto lead = FrameLead::create(2);
  auto windowA = lead->tryReserve();
  auto windowB = lead->tryReserve();
  lead->resolve(windowB, 0);
  CHECK(lead->tryReserve() != 0);
  CHECK(!lead->tryReserve());
  auto other = FrameLead::create(1);
  CHECK(other->tryReserve() != 0);
  lead->reset();
  CHECK(!other->tryReserve());
  auto first = lead->tryReserve();
  auto second = lead->tryReserve();
  lead->resolve(windowA, 91);
  lead->resolve(first, 0);
  CHECK(lead->tryReserve() != 0);
  lead->resolve(second, 94);
  bool sawNew = false;
  CHECK(lead->waitForRoom([&] (uint64_t serial) {
    if (serial == 99) {
      sawNew = true;
      return FrameWait::Complete;
    }
    CHECK(serial == 94);
    lead->reset();
    auto next = lead->tryReserve();
    lead->resolve(next, 99);
    CHECK(lead->tryReserve() != 0);
    return FrameWait::Complete;
  }, running) == FrameWait::Complete);

  CHECK(sawNew);
  auto slow = FrameLead::create(1);
  slow->resolve(slow->tryReserve(), 100);
  CHECK(slow->waitForRoom([] (uint64_t) { return FrameWait::Pending; }, running,
    std::chrono::milliseconds(0)) == FrameWait::Pending);
  CHECK(!slow->tryReserve());
  CHECK(slow->waitForRoom([] (uint64_t serial) {
    CHECK(serial == 100);
    return FrameWait::Complete;
  }, running) == FrameWait::Complete);
  CHECK(slow->tryReserve() != 0);

  for (bool teardown : { false, true }) {
    auto queue = FrameLead::create(1);
    auto pending = queue->tryReserve();
    std::promise<void> entered;
    uint64_t waited = 0;
    FrameWait result = FrameWait::Pending;
    std::thread producer([&] {
      bool firstCheck = true;
      result = queue->waitForRoom([&] (uint64_t serial) {
        waited = serial;
        return FrameWait::Complete;
      }, [&] {
        if (firstCheck)
          entered.set_value();
        firstCheck = false;
        return false;
      });
    });
    entered.get_future().wait();
    if (teardown)
      queue->reset(true);
    queue->resolve(pending, 101);
    producer.join();
    CHECK(result == (teardown ? FrameWait::Cancelled : FrameWait::Complete));
    CHECK(waited == (teardown ? 0u : 101u));
  }

  auto stopped = FrameLead::create(1);
  stopped->resolve(stopped->tryReserve(), 70);
  CHECK(stopped->waitForRoom([] (uint64_t) { return FrameWait::Cancelled; }, running) == FrameWait::Cancelled);
  CHECK(stopped->waitForRoom([] (uint64_t) { return FrameWait::Complete; }, [] { return true; }) == FrameWait::Cancelled);
}

static void testPresentDeadline() {
  const double interval = screen::deadlineInterval(1, 120, false, 0, false, false);
  CHECK(interval == 1.0 / 120);
  for (auto sync : { 0u, 2u, 4u })
    CHECK(!screen::deadlineInterval(sync, 120, false, 0, false, false));
  for (double hz : { 0.0, -1.0, double(NAN), double(INFINITY) })
    CHECK(!screen::deadlineInterval(1, hz, false, 0, false, false));
  CHECK(!screen::deadlineInterval(1, 120, true, 0, false, false));
  CHECK(!screen::deadlineInterval(1, 120, false, 1.0 / 60, false, false));
  CHECK(!screen::deadlineInterval(1, 120, false, 0, true, false));
  CHECK(!screen::deadlineInterval(1, 120, false, 0, false, true));

  const double target = d9mt_present_deadline(10, interval, true, true);
  CHECK(target == 10 + interval);
  CHECK(!d9mt_present_deadline(10, interval, false, true));
  CHECK(!d9mt_present_deadline(10, interval, true, false));
  CHECK(d9mt_deadline_pending(target, 10 + interval / 2));
  CHECK(!d9mt_deadline_pending(target, target));
  CHECK(!d9mt_deadline_pending(target, target + interval));
  for (double bad : { 0.0, -1.0, double(NAN), double(INFINITY) }) {
    CHECK(!d9mt_present_deadline(10, bad, true, true));
    CHECK(!d9mt_deadline_pending(bad, 10));
  }
}

static void testPromotion() {
  constexpr double fast = 1.0 / 120, slow = 1.0 / 24, fixed = 1.0 / 60;
  auto declined = [] (screen::PromotionPacing p) {
    CHECK(p.displaySync && p.minDurationS == 0.0);
  };
  auto panel = [] (double minS, double maxS) {
    return screen::promotionPacing(1, true, false, false, 0, true, minS, maxS);
  };

  auto p = panel(fast, slow);
  CHECK(!p.displaySync && p.minDurationS == fast);
  screen::Info info;
  info.displaySync = p.displaySync;
  info.capMs = p.minDurationS * 1000;
  CHECK(has(screen::formatInfo(info), "displaySync=0 drawables=0 interval=1 cap=8.3 "));
  declined(panel(fixed, fixed));
  declined(panel(0, slow));
  declined(panel(-fast, slow));
  declined(panel(slow, fast));
  declined(panel(fast, INFINITY));
  declined(panel(NAN, slow));
  p = panel(fast, slow);
  CHECK(!p.displaySync && p.minDurationS == fast);
  CHECK(panel(fixed, slow).minDurationS == fixed);

  for (auto interval : { 0u, 2u })
    declined(screen::promotionPacing(interval, true, false, false, 0, true, fast, slow));
  declined(screen::promotionPacing(1, true, false, false, 0, false, fast, slow));
  declined(screen::promotionPacing(1, false, false, false, 0, true, fast, slow));
  declined(screen::promotionPacing(1, true, true, false, 0, true, fast, slow));
  declined(screen::promotionPacing(1, true, false, true, 0, true, fast, slow));
  declined(screen::promotionPacing(1, true, false, false, 60, true, fast, slow));
  CHECK(!screen::promotionPacing(1, true, false, false, 120, true, fast, slow).displaySync);
}

static void testOverlay() {
  using namespace overlay;
  unsigned warnings = 0;
  auto warn = [&](const char*) { ++warnings; };
  for (auto list : {static_cast<const char*>(nullptr), "", " ", " 0 "}) {
    Display d(parse(list, "bad", "bad", "bad", warn), {});
    d.update(1, 1, 1, 1, 1);
    CHECK(!d.config.lines && !d.intervals.last && !d.count && !warnings);
  }
  CHECK(!parse("bad,BAD", nullptr, nullptr, nullptr, warn).lines && warnings == 1);
  auto cfg = parse("fPs, fps, ,Frametime,1,wrong,full", "wrong", "8,", "NaN", warn);
  CHECK(cfg.lines == Full && !cfg.anchor && !cfg.x && !cfg.y && cfg.scale == 1 && warnings == 5);
  for (auto alias : {"1", " FULL "})
    CHECK(parse(alias, nullptr, nullptr, nullptr, warn).lines == Full);
  for (auto bad : {"1", "1.5,2", ",2", "1, 2x", "2,4,0"}) {
    auto c = parse("gpu", nullptr, bad, "1.2x", warn);
    CHECK(!c.x && !c.y && c.scale == 1);
  }
  CHECK(warnings == 15);
  cfg = parse("gpu,SWITCHES, CPU,draws,version,frametime,fps", " TopRight ", "-5000, +9000", "9", warn);
  CHECK(cfg.lines == 127 && cfg.anchor == 2 && cfg.x == -4096 && cfg.y == 4096 && cfg.scale == 4);
  CHECK(parse("cpu", nullptr, nullptr, "-1", warn).scale == .5f);
  const char* names[] = {"top-left","top-center","top-right","center-left","center","center-right",
    "bottom-left","bottom-center","bottom-right","topleft","topcenter","topright","centerleft",
    "CENTERED","centerright","bottomleft","bottomcenter","bottomright"};
  for (unsigned i = 0; i < std::size(names); ++i) {
    auto c = parse("fps", names[i], " 10, -5 ", " 1.5 ", warn);
    CHECK(c.anchor == i % 9 && c.x == 10 && c.y == -5 && c.scale == 1.5f);
    auto r = layout(c, 10, 4, 990, 640, 2);
    CHECK(r.pixel == 6 && r.width == 390 && r.height == 240);
    unsigned x = i % 3, y = i / 3 % 3;
    constexpr int scaledX[] = {36, 300, 564}, scaledY[] = {36, 200, 364};
    CHECK(r.x == scaledX[x] + 20 && r.y == scaledY[y] - 10);
    auto defaults = parse("fps", names[i], nullptr, nullptr, warn);
    auto base = layout(defaults, 10, 4, 730, 480, 1);
    constexpr int baseX[] = {12, 300, 588}, baseY[] = {12, 200, 388};
    CHECK(base.x == baseX[x] && base.y == baseY[y]);
    for (int offset : {-4096, 4096}) {
      c.x = c.y = offset;
      auto edge = layout(c, 10, 4, 990, 640, 2);
      CHECK(edge.x == (offset < 0 ? 0 : 600) && edge.y == (offset < 0 ? 0 : 400));
    }
    auto tiny = layout(c, 47, 7, 2, 1, 1);
    CHECK(tiny.x >= 0 && tiny.y >= 0 && tiny.width > 0 && tiny.height > 0);
    CHECK(tiny.x + tiny.width <= 2 && tiny.y + tiny.height <= 1);
  }
  CHECK(warnings == 15 && !layout(cfg, 1, 1, 0, 100, 1).width);
  CHECK(layout(cfg, 2, 1, 800, 600, 0).pixel == 8);

  Intervals history;
  uint64_t now = 1;
  CHECK(!history.sample(now) && !history.low());
  for (int i = 0; i < 99; ++i)
    CHECK(history.sample(now += 10000000) == 10);
  history.sample(now += 40000000);
  CHECK(history.low() == 25);
  history.sample(now += 10000000);
  CHECK(history.low() == 40);
  for (int i = 0; i < 300; ++i)
    history.sample(now += 20000000);
  CHECK(history.count == 300 && history.low() == 50);
  CHECK(!history.sample(now) && !history.count);
  CHECK(!history.sample(--now));
  CHECK(!history.sample(now += 1000000001));

  Display d(cfg, appProfileFor(AppProfileId::Swtor));
  auto row = [&](unsigned index) {
    std::string result;
    for (unsigned i = 1; i < d.count; ++i) {
      auto q = d.quads[i];
      CHECK(q.x >= 3 && q.y >= 3 && q.x + 5 <= d.quads[0].x && q.y + 7 <= d.quads[0].y);
      if (q.y == 3 + 9 * index) {
        result.resize(size_t((q.x - 3) / 6), ' ');
        result += char(q.glyph);
      }
    }
    return result;
  };
  d.update(now, 0, 1, 0, 0x0123abcd);
  CHECK(d.rows == 7 && row(2) == "GPU N/A" && row(6) == "D9MT 0123ABCD");
  for (unsigned i = 1; i <= 24; ++i)
    d.update(now += 10000000, i, 2, 5, 0);
  CHECK(row(0) == "FPS N/A");
  d.update(now += 10000000, 67, 2, 5, 0);
  CHECK(row(0) == "FPS 100.0" && row(1) == "10.00 MS  1% LOW 100.0");
  CHECK(row(2) == "GPU 5.00 MS" && row(3) == "DRAWS 43" && row(4) == "CPU PRESENT 2.00 MS");
  CHECK(has(row(5), "SWTOR FLUSH 1"));
  CHECK(std::string(Display(cfg, appProfileFor(AppProfileId::Swg)).switches) == "SWG FLUSH 0 PREFETCH 1 LEAD 0");
  CHECK(std::string(Display(cfg, appProfileFor(AppProfileId::Generic)).switches) == "GENERIC FLUSH 0 PREFETCH 1 LEAD 0");
  d.reset();
  d.update(++now, 100, 1, 9, 0);
  CHECK(!d.intervals.count && row(0) == "FPS N/A" && row(2) == "GPU N/A" && row(3) == "DRAWS N/A");
}

static void testOverlayFeedback() {
  auto active = [](std::initializer_list<OverlayCommit> commits) {
    OverlayTiming timing = {};
    auto& frame = timing.frames[1];
    for (auto c : commits)
      overlay_complete(&frame, overlay_reserve(&frame, 1), c.start, c.end);
    return overlay_span(&timing, 2);
  };
  CHECK(active({{1, 2}}) == 1000);
  CHECK(active({{1, 2}, {5, 7}}) == 3000);
  CHECK(active({{8, 9}, {3, 5}, {1, 4}, {2, 3}}) == 5000);
  for (OverlayCommit invalid : {OverlayCommit{0, 1}, {2, 2}, {2, 1}, {NAN, 1}, {1, INFINITY}})
    CHECK(!active({{1, 2}, invalid}));

  OverlayTiming ring = {};
  auto& frame = ring.frames[1];
  auto a = overlay_reserve(&frame, 1);
  auto b = overlay_reserve(&frame, 1);
  overlay_complete(&frame, b, 1.002, 1.006);
  CHECK(!overlay_span(&ring, 2));
  overlay_complete(&frame, a, 1, 1.004);
  CHECK(std::abs(overlay_span(&ring, 2) - 6) < 1e-8);
  auto& next = ring.frames[2];
  auto delayed = overlay_reserve(&next, 2);
  CHECK(std::abs(overlay_span(&ring, 3) - 6) < 1e-8);
  CHECK(!overlay_reserve(&next, 10));
  overlay_complete(&next, delayed, 2, 3);
  CHECK(!overlay_reserve(&next, 10) && !overlay_span(&ring, 11));
  overlay_complete(&next, overlay_reserve(&next, 18), 0, 3);
  CHECK(!overlay_span(&ring, 19));
  for (unsigned i = 0; i < 64; ++i)
    overlay_complete(&next, overlay_reserve(&next, 26), 65 - i, 65.01 - i);
  CHECK(std::abs(overlay_span(&ring, 27) - 640) < 1e-8);
  CHECK(!overlay_reserve(&next, 26) && !overlay_span(&ring, 27));
}

static void testDelivery() {
  using screen::Record;
  using screen::Skip;
  auto delivery = std::make_unique<screen::Delivery>();
  screen::Delivery& d = *delivery;
  CHECK(has(d.take(0, 0), "frames=0/0 requests=0/0 ") && has(d.take(0, 0), " last=n/a lastShown=n/a presentedTime=n/a"));

  // Frame 10 shown, 11 late, 12 presented after a break marker and not shown, 13 on the GPU
  d.presented(false, 10, 100);
  d.skipped(Skip::Late);
  d.presented(true, 12, 103);
  d.presented(false, 13, 105);
  const Record first[] = { { 1, 5.0, 5.25 }, { 2, -1.0, -1.0 }, { 3, 5.1, 0.0 } };
  d.retire(first, 3, 0);
  std::string line = d.take(1, 104);
  std::printf("%s\n", line.c_str());
  CHECK(has(line, "DELIVERY t=1 frames=4/4 ") && has(line, " skipped=1/1 late=1/1 "));
  CHECK(has(line, " presented=3/3 shown=1/1 dropped=1/1 lost=0/0 pend=1 gpuPend=1 completed=104"
                  " last=13@105 lastShown=10@100 presentedTime=5.2500"));

  // The record of 13 arrives in the next interval; 14's (seq 5) is lost, 15's follows it
  d.presented(false, 14, 107);
  d.presented(false, 15, 109);
  const Record second[] = { { 4, 6.0, 6.5 }, { 6, 6.2, 6.75 } };
  d.retire(second, 2, 1);
  line = d.take(2, 109);
  CHECK(has(line, "frames=2/6 ") && has(line, " presented=2/5 shown=2/3 dropped=0/1 lost=1/1 pend=0 gpuPend=0 "));
  CHECK(has(line, " last=15@109 lastShown=15@109 presentedTime=6.7500"));

  // Nobody drains the stream for longer than the bridge's ring: the oldest are lost, not leaked
  for (uint32_t i = 0; i < screen::Delivery::Capacity + 10; ++i)
    d.presented(false, 16 + i, 110 + i);
  line = d.take(3, 110);
  CHECK(has(line, " presented=2058/2063 shown=0/3 dropped=0/1 lost=10/11 pend=2048 gpuPend=2048 "));
  d.retire(second, 0, screen::Delivery::Capacity + 10);
  CHECK(has(d.take(4, 5000), " lost=2048/2059 pend=0 gpuPend=0 "));
}

int main() {
  testDelivery();
  testOverlay();
  testOverlayFeedback();
  testPresentDeadline();
  testPromotion();
  testFrameLead();
  {
    using screen::TraceMode;
    CHECK(screen::parseTrace(nullptr) == TraceMode::Off);
    CHECK(screen::parseTrace("0") == TraceMode::Off);
    CHECK(screen::parseTrace("1") == TraceMode::On);
    for (auto value : { "", "01", "10", "-1", "1 ", " 1", "true", "2" })
      CHECK(screen::parseTrace(value) == TraceMode::Invalid);

    int ticks = 0, calls = 0, samples = 0;
    for (auto mode : { TraceMode::Invalid, TraceMode::Off, TraceMode::On }) {
      screen::timePresent(mode == TraceMode::On, [&] { return ++ticks; }, [&] { ++calls; },
        [&](int start, int end) { CHECK(start == 1 && end == 2 && calls == 3); ++samples; });
    }
    CHECK(ticks == 2 && calls == 3 && samples == 1);
  }

  {
    screen::PresentTrace trace;
    screen::Window w;
    screen::Record recs[10];
    for (uint64_t id = 1; id <= 10; id++) {
      trace.dequeue(id, 2000000);
      trace.acquired(id * 100000);
      trace.submitted(false, 5000000, id + 7, 7);
      trace.returned(id, 1000000, 1000000 + id * 1000000);
      recs[id - 1] = { id, 1000.0 + id, 1000.01 + id };
      w.add(recs[id - 1]);
    }
    w.traceBatch(trace, recs, 10, 0);
    auto line = w.takeTrace(1, 0, 0);
    CHECK(has(line, "matched=10 shown=10"));
    CHECK(has(line, "app=5.00/9.00/10.00 dequeue=1.00/1.00/1.00 acquire=0.50/0.90/1.00"));
    CHECK(has(line, "submit=3.00/3.00/3.00 outstanding=5/9/10 display=10.00/10.00/10.00 total=14.00/14.00/14.00"));
    w.take(1, 60, R60, 0);
    CHECK(has(w.takeTrace(2, 0, 0), "app=n/a dequeue=n/a acquire=n/a"));
  }

  const double P60 = 1.0 / 60.0;

  // 1. steady 60 fps on 60 Hz, swap interval 1, latency 25 ms, 60 frames: one interval less than
  //    frames in the first window (no previous frame)
  {
    screen::Window w;
    double t0 = 1000.0;
    for (int i = 0; i < 60; i++)
      w.add({ uint64_t(i + 1), t0 + i * P60 - 0.025, t0 + i * P60 });
    std::string line = w.take(1.0, 60.0, screen::requestedMs(1u, 0.0, R60), 2u);
    std::printf("%s\n", line.c_str());
    CHECK(has(line, "SCREEN t=1 shown=60 dropped=0 pend=2 lost=0"));
    CHECK(has(line, "onscreen=16.7/0.00/16.7 refreshes=59/0/0 late=0 req=16.7"));
    CHECK(has(line, "lat=25.0/25.0"));
    CHECK(has(line, "hz=60"));

    // 2. next window: one frame held for an extra refresh (33.3 ms), one dropped; the first
    //    interval is measured from the previous window's last frame
    double p = t0 + 59 * P60;
    for (int i = 0; i < 59; i++) {
      p += (i == 20) ? 2 * P60 : P60;
      w.add({ uint64_t(61 + i), p - 0.020, p });
    }
    w.add({ 120u, p, 0.0 });
    line = w.take(2.0, 60.0, screen::requestedMs(1u, 0.0, R60), 0u);
    std::printf("%s\n", line.c_str());
    CHECK(has(line, "shown=59 dropped=1 pend=0"));
    CHECK(has(line, "/33.3 refreshes=58/1/0 late=1 req=16.7"));
    CHECK(has(line, "onscreen=16.7/"));
    CHECK(has(line, "lat=20.0/20.0"));
  }

  // 3. a sustained 33.3 ms on a 60 Hz display (a compositor slowdown, not one repeated frame):
  //    with swap interval 1 every interval is late, and the histogram shows them all at 2x;
  //    the same cadence asked for with swap interval 2 is not late
  {
    for (uint32_t interval : { 1u, 2u }) {
      screen::Window w;
      double p = 20.0;
      for (int i = 0; i < 31; i++) {
        p += 2 * P60;
        w.add({ uint64_t(i + 1), p - 0.030, p });
      }
      std::string line = w.take(3.0, 60.0, screen::requestedMs(interval, 0.0, R60), 0u);
      std::printf("%s\n", line.c_str());
      CHECK(has(line, "onscreen=33.3/0.00/33.3 refreshes=0/30/0"));
      CHECK(has(line, interval == 1u ? "late=30 req=16.7" : "late=0 req=33.3"));
    }
  }

  // 4. 60 fps on a 120 Hz display: with swap interval 1 the game asked for 120, so every frame is
  //    late (2 refreshes each); capped at 60 (presentAfterMinimumDuration 16.7 ms) none is; a
  //    25 ms interval (3 refreshes) is late either way
  {
    for (int capped = 0; capped < 2; capped++) {
      screen::Window w;
      const double R = 1.0 / 120.0;
      double p = 50.0;
      for (int i = 0; i < 61; i++) {
        p += (i == 30) ? 3 * R : 2 * R;
        w.add({ uint64_t(i + 1), p - 0.010, p });
      }
      std::string line = w.take(5.0, 120.0, screen::requestedMs(1u, capped ? 1000.0 / 60.0 : 0.0, R120), 0u);
      std::printf("%s\n", line.c_str());
      CHECK(has(line, "onscreen=16.7/"));
      CHECK(has(line, "refreshes=0/59/1"));
      CHECK(has(line, capped ? "late=1 req=16.7" : "late=60 req=8.3"));
      CHECK(has(line, "hz=120"));
    }
  }

  // 5. jitter without repeats: alternating 15/18.3 ms on 60 Hz: sd > 0, no late frames;
  //    latency quantiles from 1..10 ms
  {
    screen::Window w;
    double p = 10.0;
    for (int i = 0; i < 40; i++) {
      p += (i % 2) ? 0.0183 : 0.0150;
      w.add({ uint64_t(i + 1), p - 0.001 * double(i % 10 + 1), p });
    }
    std::string line = w.take(7.0, 60.0, screen::requestedMs(1u, 0.0, R60), 0u);
    std::printf("%s\n", line.c_str());
    CHECK(has(line, "refreshes=39/0/0 late=0"));
    CHECK(!has(line, "/0.00/"));
    CHECK(has(line, "lat=5.0/9.0"));
  }

  // 6. no records: n/a fields; pend is the stream's (passed in), lost is what the drains of
  //    this window reported; hz outside 20-1000 → judged against 60, printed as "?"; a
  //    requested cadence <= 0 → 1 refresh
  {
    screen::Window w;
    w.addLost(2u);
    std::string line = w.take(3.0, 0.0, 0.0, 3u);
    std::printf("%s\n", line.c_str());
    CHECK(has(line, "shown=0 dropped=0 pend=3 lost=2 onscreen=n/a refreshes=0/0/0 late=0 req=16.7 lat=n/a hz=?"));
    line = w.take(4.0, 0.0, 0.0, 3u);
    CHECK(has(line, "pend=3 lost=0"));
  }

  // 7. one frame only: no interval yet. A seq gap (a lost present between) breaks the chain: no
  //    interval across it; the chain goes on after it. A break marker (times -1) breaks it too,
  //    and is no frame. A dropped frame (presentedTime 0) doesn't break it.
  {
    screen::Window w;
    w.add({ 1u, 0.0, 20.0 });
    std::string line = w.take(1.0, 60.0, R60, 0u);
    CHECK(has(line, "onscreen=n/a"));
    CHECK(has(line, "lat=n/a"));
    w.add({ 3u, 20.0 + 2 * P60 - 0.01, 20.0 + 2 * P60 });   // seq 2 lost: no 2-refresh interval
    w.add({ 4u, 20.0 + 3 * P60 - 0.01, 20.0 + 3 * P60 });
    w.addLost(1u);
    line = w.take(2.0, 60.0, R60, 0u);
    std::printf("%s\n", line.c_str());
    CHECK(has(line, "shown=2 dropped=0 pend=0 lost=1 onscreen=16.7/0.00/16.7 refreshes=1/0/0 late=0"));
    w.add({ 5u, -1.0, -1.0 });                                // a break marker
    w.add({ 6u, 30.0 - 0.01, 30.0 });
    w.add({ 7u, 30.0 + P60, 0.0 });                           // dropped: the frame at 30.0 stays up
    w.add({ 8u, 30.0 + 2 * P60 - 0.01, 30.0 + 2 * P60 });
    line = w.take(3.0, 60.0, R60, 0u);
    std::printf("%s\n", line.c_str());
    CHECK(has(line, "shown=2 dropped=1 pend=0 lost=0 onscreen=33.3/0.00/33.3 refreshes=0/1/0 late=1"));
  }

  // 8. review 2 #1: A -> B -> A (the swapchain's presenters are cached per window). The counts are
  //    the streams' (pend passed in, lost from the drains), so returning to A reports nothing
  //    stale; the rebinds only break the chain: no interval spans a switch.
  {
    screen::Window w;
    CHECK(w.bindStream(1u));
    double p = 100.0;
    for (int i = 0; i < 100; i++) { p += P60; w.add({ uint64_t(i + 1), p - 0.02, p }); }
    std::string line = w.take(1.0, 60.0, R60, 0u);
    CHECK(has(line, "shown=100 dropped=0 pend=0 lost=0"));
    CHECK(!w.bindStream(1u));                   // same stream: nothing changes
    CHECK(w.bindStream(2u));                    // window B's presenter
    double q = 500.0;
    for (int i = 0; i < 60; i++) { q += P60; w.add({ uint64_t(i + 1), q - 0.02, q }); }
    line = w.take(2.0, 60.0, R60, 0u);
    std::printf("%s\n", line.c_str());
    CHECK(has(line, "shown=60 dropped=0 pend=0 lost=0 onscreen=16.7/0.00/16.7 refreshes=59/0/0"));
    CHECK(w.bindStream(1u));                    // back on A: its seq goes on from 100
    p += 30.0;
    for (int i = 0; i < 60; i++) { p += P60; w.add({ uint64_t(101 + i), p - 0.02, p }); }
    line = w.take(3.0, 60.0, R60, 0u);
    std::printf("%s\n", line.c_str());
    CHECK(has(line, "shown=60 dropped=0 pend=0 lost=0 onscreen=16.7/0.00/16.7 refreshes=59/0/0 late=0"));
  }

  // 9. D3DPRESENT_INTERVAL_* in refreshes, and the requested cadence
  {
    CHECK(screen::d3dIntervalRefreshes(0u) == 0u);
    CHECK(screen::d3dIntervalRefreshes(1u) == 1u);
    CHECK(screen::d3dIntervalRefreshes(2u) == 2u);
    CHECK(screen::d3dIntervalRefreshes(4u) == 3u);  // D3DPRESENT_INTERVAL_THREE
    CHECK(screen::d3dIntervalRefreshes(8u) == 4u);  // D3DPRESENT_INTERVAL_FOUR
    CHECK(screen::requestedMs(0u, 0.0, R60) == R60);          // immediate: 1 refresh
    CHECK(screen::requestedMs(3u, 0.0, R60) == 3 * R60);
    CHECK(screen::requestedMs(1u, 33.3, R60) == 33.3);        // the cap is longer
  }

  // 10. SCREEN-INFO
  {
    screen::Info i;
    i.displaySync = true; i.drawables = 3u; i.hz = 60.0; i.d3dWindowed = true;
    std::string a = screen::formatInfo(i);
    std::printf("%s\n", a.c_str());
    CHECK(a == "SCREEN-INFO displaySync=1 drawables=3 interval=1 cap=off hz=60.0 screenMaxFps=?"
               " refreshInterval=? nsFullscreen=? d3dWindowed=1 forceComposited=0");
    i.screenValid = true; i.nsFullscreen = true; i.screenMaxFps = 120.0; i.interval = 2u;
    i.minIntervalMs = 1000.0 / 120.0; i.maxIntervalMs = 1000.0 / 24.0; i.capMs = 33.3;
    i.forceComposited = true;
    std::string b = screen::formatInfo(i);
    std::printf("%s\n", b.c_str());
    CHECK(b == "SCREEN-INFO displaySync=1 drawables=3 interval=2 cap=33.3 hz=60.0 screenMaxFps=120"
               " refreshInterval=8.3-41.7 nsFullscreen=1 d3dWindowed=1 forceComposited=1");

    // Wine's display mode not known (0, or NaN from a 0/0 mode), and a window without a screen
    // (AppKit answers valid with zeros): "?", never 0 or a guess
    i.hz = 0.0;
    CHECK(has(screen::formatInfo(i), " hz=? screenMaxFps=120 "));
    i.hz = std::nan("");
    CHECK(has(screen::formatInfo(i), " hz=? "));
    i.hz = 120.0; i.screenMaxFps = 0.0; i.minIntervalMs = 0.0; i.maxIntervalMs = 0.0;
    i.nsFullscreen = false;
    std::string c = screen::formatInfo(i);
    std::printf("%s\n", c.c_str());
    CHECK(has(c, " hz=120.0 screenMaxFps=? refreshInterval=? nsFullscreen=0 "));

    // the SCREEN line with the mode not known: judged against 60 Hz, printed as "?"
    screen::Window w;
    for (int k = 0; k < 4; k++)
      w.add({ uint64_t(k + 1), 0.0, 10.0 + k * P60 });
    std::string d = w.take(1.0, 0.0, screen::requestedMs(1u, 0.0, R60), 0u);
    std::printf("%s\n", d.c_str());
    CHECK(has(d, "refreshes=3/0/0 late=0 req=16.7"));
    CHECK(has(d, " hz=?") && !has(d, "hz=60"));
  }

  // 11. the unprofiled SCREEN-INFO cadence: which Presents read, and which reads may write
  {
    auto run = [] (screen::InfoCadence& c, int from, int to, int knownFrom,
                   std::vector<int>& reads, std::vector<int>& writes, bool restartEach = false) {
      for (int p = from; p <= to; p++) {
        if (restartEach)
          c.restart();
        if (c.due()) {
          reads.push_back(p);
          if (c.mayWrite(knownFrom > 0 && p >= knownFrom))
            writes.push_back(p);
        }
      }
    };

    // the values known from the start: the first two reads only ask (the values may be stale
    // or another window's, whose request may still be pending), the third writes, then every
    // 512th Present
    {
      screen::InfoCadence c;
      std::vector<int> reads, writes;
      run(c, 1, 1200, 1, reads, writes);
      CHECK((reads  == std::vector<int>{ 1, 65, 129, 641, 1153 }));
      CHECK((writes == std::vector<int>{ 129, 641, 1153 }));
    }

    // known only from the 200th Present (AppKit answered late): fast reads until then
    {
      screen::InfoCadence c;
      std::vector<int> reads, writes;
      run(c, 1, 800, 200, reads, writes);
      CHECK((reads  == std::vector<int>{ 1, 65, 129, 193, 257, 769 }));
      CHECK((writes == std::vector<int>{ 257, 769 }));
    }

    // never known: no line at the fast cadence, one at the 9th read (the 513th Present), then
    // the slow cadence, which writes known values only
    {
      screen::InfoCadence c;
      std::vector<int> reads, writes;
      run(c, 1, 1600, 0, reads, writes);
      CHECK(reads.size() == 11u && reads[8] == 513 && reads[9] == 1025 && reads[10] == 1537);
      CHECK((writes == std::vector<int>{ 513 }));
      screen::InfoCadence k;
      reads.clear(); writes.clear();
      run(k, 1, 1600, 1100, reads, writes); // known from the 1100th: written at the next read
      CHECK((writes == std::vector<int>{ 513, 1537 }));
    }

    // a Reset at the 700th Present (slow, next read due at 1153): the fast cadence again, its
    // first two reads only asking
    {
      screen::InfoCadence c;
      std::vector<int> reads, writes;
      run(c, 1, 699, 1, reads, writes);
      c.restart();
      reads.clear(); writes.clear();
      run(c, 700, 1500, 1, reads, writes);
      CHECK((reads  == std::vector<int>{ 763, 827, 891, 1403 }));
      CHECK((writes == std::vector<int>{ 891, 1403 }));
    }

    // restarts at every Present (a game presenting to two windows in turn): still a read every
    // 64th Present at most, and none of them writes
    {
      screen::InfoCadence c;
      std::vector<int> reads, writes;
      run(c, 1, 640, 1, reads, writes, true);
      CHECK(reads.size() == 10u && reads[0] == 1 && reads[1] == 65);
      CHECK(writes.empty());
    }
  }

  std::printf("%s (%d failures)\n", g_fail ? "FAILED" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
