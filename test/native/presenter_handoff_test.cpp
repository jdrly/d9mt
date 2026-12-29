// Native unit test of the drawable handoff between the presenter's acquirer thread, the CS thread
// and the app thread, and of the DELIVERY counts it keeps. The driver's own code runs here:
// presenter_handoff_extract.py cuts recreate, acquireNextImage, takeDrawable and the acquirer out
// of mtl_presenter_impl.cpp, and the CS thread's present task out of d3d9_swapchain.cpp. Only the
// layer, the command context, the GPU's progress and the presented-time stream are fakes.
// Every test runs under each app profile; the ones for a slow GPU say what lateDrawableBackpressure
// changes.
//   scripts/run-native-tests.sh (ThreadSanitizer)
#include "../../driver/mtl/mtl_app_profile.h"
#include "../../driver/mtl/mtl_presenter.h"
#include "../../driver/mtl/mtl_metalfx.h"
#include "../../driver/mtl/mtl_render_stats.h"
#include "../../driver/util/util_exit_trace.h"
#include "../../driver/util/util_log_limit.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

using namespace std::chrono_literals;

// ---- the layer ----

namespace layer {
  std::mutex mutex;
  std::condition_variable cond;
  std::deque<bool> answers;            // what the next nextDrawable calls return: a drawable or none
  std::map<uint64_t, uint32_t> live;   // unreleased drawables and the width they were made with
  uint64_t next = 0u;
  uint32_t calls = 0u, inCall = 0u, width = 100u;
  bool noTexture = false;

  void reset() {
    std::lock_guard<std::mutex> lock(mutex);
    answers.clear();
    live.clear();
    calls = 0u;
    width = 100u;
    noTexture = false;
  }

  void answer(bool drawable, uint32_t n = 1u) {
    std::lock_guard<std::mutex> lock(mutex);
    answers.insert(answers.end(), n, drawable);
    cond.notify_all();
  }

  uint32_t callCount() { std::lock_guard<std::mutex> lock(mutex); return calls; }
  size_t liveCount() { std::lock_guard<std::mutex> lock(mutex); return live.size(); }
}

obj_handle_t MetalLayer_nextDrawable(obj_handle_t) {
  std::unique_lock<std::mutex> lock(layer::mutex);
  layer::calls++;
  CHECK(++layer::inCall == 1u);        // never two acquisitions at once
  layer::cond.wait(lock, [] { return !layer::answers.empty(); });
  const bool drawable = layer::answers.front();
  layer::answers.pop_front();
  layer::inCall--;
  if (!drawable)
    return 0u;
  layer::live[++layer::next] = layer::width;
  return layer::next;
}

void NSObject_release(obj_handle_t drawable) {
  std::lock_guard<std::mutex> lock(layer::mutex);
  CHECK(layer::live.erase(drawable) == 1u);
}

obj_handle_t MetalDrawable_textureInfo(obj_handle_t drawable, bool* framebufferOnly, uint32_t* format) {
  *framebufferOnly = false;
  *format = uint32_t(dxvk::MtlFormat::BGRA8Unorm);
  return layer::noTexture ? 0u : drawable;
}

uint64_t MTLTexture_width(obj_handle_t texture) {
  std::lock_guard<std::mutex> lock(layer::mutex);
  return layer::live.at(texture);
}
uint64_t MTLTexture_height(obj_handle_t) { return 100u; }

namespace dxvk {

  static std::atomic<uint32_t> g_warnings = { 0u };
  struct Logger {
    static void warn(const std::string&) { g_warnings++; }
    static void debug(const std::string&) { }
  };

  namespace str {
    template<typename... Args> static std::string format(const Args&... args) {
      std::ostringstream out;
      (out << ... << args);
      return out.str();
    }
  }

  namespace env { static void setThreadName(const char*) { } }
  namespace fatal { static void breadcrumb(const char*) { } }
  namespace hitch { static bool g_enabled = true; }
  namespace lifetime { static void markDrawable(obj_handle_t) { } }
  namespace this_thread { static bool isInModuleDetachment() { return false; } }

  using mutex = std::mutex;
  using thread = std::thread;

  // The steady clock, or while a VirtualTime lives, a time of the test's own: only the test thread's
  // waits move it, and they run what is due on the way. How busy the machine is doesn't show in it.
  struct TestClock {
    using duration   = std::chrono::steady_clock::duration;
    using time_point = std::chrono::steady_clock::time_point;
    static inline std::atomic<bool>          fake = { false };
    static inline std::atomic<duration::rep> elapsed = { 0 };
    static inline std::map<duration, std::function<void()>> due;

    static time_point now() { return fake ? time_point(duration(elapsed)) : std::chrono::steady_clock::now(); }
    static void advance(duration until) {
      while (!due.empty() && due.begin()->first <= until) {
        auto event = due.extract(due.begin());
        elapsed = event.key().count();
        event.mapped()();
      }
      elapsed = until.count();
    }
  };

  struct VirtualTime {
    VirtualTime() { TestClock::elapsed = 0; TestClock::fake = true; }
    ~VirtualTime() { TestClock::due.clear(); TestClock::fake = false; }
  };

  // Runs `beforeRelock` once between a waiter's wakeup and its next look at the state: another
  // thread that takes the mutex first, on demand.
  struct condition_variable : std::condition_variable {
    std::function<void()> beforeRelock;

    template<typename Duration>
    void wait_for(std::unique_lock<std::mutex>& lock, Duration left) {
      if (TestClock::fake) {
        lock.unlock();
        TestClock::advance(TestClock::duration(TestClock::elapsed) + left);
        lock.lock();
        return;
      }
      if (std::condition_variable::wait_for(lock, left) == std::cv_status::timeout)
        return;
      if (auto hook = std::exchange(beforeRelock, nullptr)) {
        lock.unlock();
        std::thread(hook).join();
        lock.lock();
      }
    }
  };

  struct WmtTexture { static int retain(obj_handle_t) { return 0; } };
  struct MtlTextureImpl : MtlTexture { int owned = 0; bool drawable = false; };
  struct MtlTextureViewImpl : MtlTextureView { };

  // ---- the GPU ----

  namespace prof { static std::atomic<uint64_t> g_allocatorWaits = { 0u }; }

  // Runs what is submitted one after the other, each for its `work`. Stopped, it completes nothing,
  // and waitFor ends as the driver's does when a test parks it: reported, then back to the caller
  // (submission_abandon_test.cpp has the driver's own).
  class SubmissionTracker {
    using Clock = TestClock;
  public:
    std::atomic<bool>     stopped = { false };
    std::atomic<uint32_t> hangs   = { 0u };

    uint64_t submit(std::chrono::milliseconds work) {
      std::lock_guard<std::mutex> lock(m_mutex);
      const auto now = Clock::now();
      m_done.push_back((m_done.empty() ? now : std::max(now, m_done.back())) + work);
      return m_done.size();
    }
    uint64_t lastSubmittedSerial() { std::lock_guard<std::mutex> lock(m_mutex); return m_done.size(); }
    uint64_t completedSerial() {
      std::lock_guard<std::mutex> lock(m_mutex);
      return stopped ? 0u : uint64_t(std::upper_bound(m_done.begin(), m_done.end(), Clock::now()) - m_done.begin());
    }
    uint64_t unfinished() { const uint64_t done = completedSerial(); return lastSubmittedSerial() - done; }
    void waitFor(uint64_t serial) {
      if (stopped) {
        hangs++;
        return;
      }
      Clock::time_point done;
      { std::lock_guard<std::mutex> lock(m_mutex);
        done = m_done.at(serial - 1u);
      }
      if (done > Clock::now())
        Clock::advance(done.time_since_epoch());
    }
  private:
    std::mutex                     m_mutex;
    std::vector<Clock::time_point> m_done;
  };

  struct Backend {
    SubmissionTracker tracker;
    SubmissionTracker& submissions() { return tracker; }
  };

  // ---- the presenter ----

  static AppProfileId g_profile = AppProfileId::Generic;

  #include "presenter_limits.inc"

  struct Presenter {
    using Clock = TestClock;
    static constexpr int64_t kSlowAcquireLogMs = 50;
    static int64_t msSince(Clock::time_point a, Clock::time_point b) {
      return std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count();
    }

    MtlPresenterDesc m_desc;
    dxvk::mutex      m_descMutex;
    bool             m_managedHost = false;
    obj_handle_t     m_layer = 1u;
    obj_handle_t     m_screenStream = 1u;
    std::atomic<bool> m_screenBreak = { false };
    std::unique_ptr<screen::PresentTrace> m_trace;
    std::unique_ptr<screen::Delivery>     m_delivery = std::make_unique<screen::Delivery>();
    std::atomic<bool> visible = { true };
    Backend          backend;
    Backend*         m_backend = &backend;

    #include "presenter_handoff.inc"

    void attachLayerResidency() { }
    void applyProps(const char*, bool) {
      std::lock_guard<std::mutex> lock(layer::mutex);
      layer::width = m_desc.imageExtent.width;
    }
    void resize(uint32_t width) {
      MtlPresenterDesc desc;
      desc.imageExtent = { width, 100u };
      recreate(desc);
    }

    screen::PresentTrace* trace() { return m_trace.get(); }
    screen::Delivery* delivery() { return m_delivery.get(); }
    bool isVisible() { return visible; }
    void markScreenBreak() { m_screenBreak = true; }

    explicit Presenter(int64_t timeoutUs) {
      m_acquireTimeoutUs = timeoutUs;
      m_lateBackpressure = appProfileFor(g_profile).lateDrawableBackpressure;
    }
    ~Presenter() { stopAcquirer(); }

    bool parked() { std::lock_guard<dxvk::mutex> lock(m_acqMutex); return m_acqReady; }
    // The answer to an outstanding request has been handed over (false: none came).
    bool waitParked() {
      for (int i = 0; i < 2000 && !parked(); i++)
        std::this_thread::sleep_for(1ms);
      return parked();
    }
  };

  // ---- the command context and the presented-time stream ----

  struct Record { uint64_t seq; double submitS, presentedS; };

  struct Context {
    uint64_t serial = 100u, seq = 0u;
    std::vector<uint64_t> frames, drawables;
    std::vector<uint32_t> widths;
    std::vector<Record> records;       // of presents the stream hasn't handed out yet
    uint32_t skipFlushes = 0u;
    SubmissionTracker* gpu = nullptr;
    std::chrono::milliseconds work = 0ms;   // of each frame on the GPU

    void flushCommandList(const char*, bool deferrable, rstats::Cause origin) {
      CHECK(!deferrable && origin == rstats::Cause::SubmitDrawable);
      skipFlushes++;
      gpu->submit(work);
    }

    void synchronizeWsi(MtlPresenterSync sync) {
      serial++;
      gpu->submit(work);
      if (sync.screenBreak)
        records.push_back({ ++seq, -1.0, -1.0 });
      sync.delivery->presented(sync.screenBreak, sync.frameId, serial);
      records.push_back({ ++seq, double(seq), double(seq) + 0.5 });
      frames.push_back(sync.frameId);
      drawables.push_back(sync.drawable);
      widths.push_back(uint32_t(MTLTexture_width(sync.drawable)));
      NSObject_release(sync.drawable);
    }

    // How the present task last read the back buffer: the copy's origin and extent, or the blit's
    // source box ("copy 0,0 100x100").
    std::string read;

    template<typename Texture, typename Image>
    void copyTexture(const Texture&, MtlSubresourceLayers, MtlOrigin, const Image&, MtlSubresourceLayers,
                     MtlOrigin from, MtlSize size) {
      read = str::format("copy ", from.x, ",", from.y, " ", size.width, "x", size.height);
    }
    template<typename... Args> void resolveTexture(Args&&...) { }
    template<typename Dst, typename Src>
    bool blitTextureView(const Dst&, const MtlOffset3D[2], const Src&, const MtlOffset3D from[2],
                         MtlSamplerFilter filter, bool) {
      read = str::format("blit ", from[0].x, ",", from[0].y, " ", from[1].x - from[0].x, "x", from[1].y - from[0].y,
        filter == MtlSamplerFilter::Linear ? " linear" : " nearest");
      return true;
    }
    template<typename... Args> WMTFXStatus presentUpscale(Args&&...) { upscales++; return WMTFXInvalid; }
    uint32_t upscales = 0u;
    template<typename... Args> void drawOverlay(Args&&...) { }
  };

  struct Overlay { void reset() { } };
  struct Signal {
    uint64_t value = 0u, mostUnfinished = 0u;   // the GPU's backlog when a signal was given, at most
    SubmissionTracker* gpu = nullptr;
    void signal(uint64_t v) {
      CHECK(v == value + 1u);
      value = v;
      mostUnfinished = std::max(mostUnfinished, gpu->unfinished());
    }
  };

  template<typename... Args> static void DumpBackbufferIfRequested(Args&&...) { }
  template<typename... Args> static void traceFx(Args&&...) { }
  static uint64_t clockNs() { return 0u; }

  struct Run {
    Presenter presenter;
    Context   context;
    Signal    signal;
    uint64_t  frameId = 0u;
    Rc<MtlTextureView> srcView;          // the back buffer, and the part of it to present
    struct { int32_t left, top, right, bottom; } cSrcRect = { 0, 0, 100, 100 };

    explicit Run(int64_t timeoutUs) : presenter(timeoutUs) { context.gpu = signal.gpu = &presenter.backend.tracker; }

    // The driver's present task for the next frame; true if it presented.
    bool frame() {
      Presenter* const cPresenter = &presenter;
      Signal* const cSignal = &signal;
      const uint64_t cFrameId = ++frameId;
      const std::shared_ptr<Overlay> cOverlay;
      const std::shared_ptr<const MtlPresentTarget> cTarget;
      const Rc<MtlTexture> cSrcImage, cResolveImage;
      const Rc<MtlTextureView> cSrcView = srcView, cResolveView;
      const int cDevice = 0;
      const uint32_t cParamsW = 100u, cParamsH = 100u, cLatency = 2u;
      const bool cManaged = false, cBreak = false, cScreenBreak = false;
      const bool cFullFrame = !srcView || (!cSrcRect.left && !cSrcRect.top
        && uint32_t(cSrcRect.right) == srcView->image->extent.width
        && uint32_t(cSrcRect.bottom) == srcView->image->extent.height);
      const double cMinDuration = 0.0;
      const size_t before = context.frames.size();
      auto task = [&] (Context* ctx) {
        #include "present_task.inc"
      };
      task(&context);
      const bool presented = context.frames.size() != before;
      CHECK(context.frames.size() == before + (presented ? 1u : 0u));
      CHECK(!presented || context.frames.back() == cFrameId);
      CHECK(signal.value == cFrameId);
      return presented;
    }

    std::string line(double t, uint64_t completed = 0u) {
      presenter.m_delivery->retire(context.records.data(), uint32_t(context.records.size()), 0u);
      context.records.clear();
      return presenter.m_delivery->take(t, completed);
    }
  };

  static uint64_t total(const std::string& line, const char* key) {
    const size_t at = line.find(std::string(" ") + key + "=");
    CHECK(at != std::string::npos);
    return std::strtoull(line.c_str() + line.find('/', at) + 1u, nullptr, 10);
  }

  static void checkSums(const std::string& l) {
    CHECK(total(l, "frames") == total(l, "presented") + total(l, "skipped"));
    CHECK(total(l, "skipped") == total(l, "late") + total(l, "empty") + total(l, "hidden") + total(l, "failed"));
    CHECK(total(l, "acquired") == total(l, "presented") + total(l, "failed"));
    CHECK(total(l, "requests") - total(l, "ready") - total(l, "none") <= 1u);
    CHECK(total(l, "ready") - total(l, "acquired") - total(l, "discarded") <= 1u);
  }

  static bool has(const std::string& line, const char* part) {
    if (line.find(part) != std::string::npos)
      return true;
    std::printf("no \"%s\" in %s\n", part, line.c_str());
    return false;
  }

}

using namespace dxvk;

// A drawable that arrives after the frame gave up: later frames poll the same request, and the
// first one after the arrival presents it, once.
static void testStraddle() {
  layer::reset();
  Run run(2000000);
  layer::answer(true);
  CHECK(run.frame());
  run.presenter.m_acquireTimeoutUs = 5000;
  CHECK(!run.frame());                         // 2: waits, gives up
  CHECK(run.presenter.isDrawableStalled());
  CHECK(!run.frame() && !run.frame());         // 3, 4: poll
  CHECK(layer::callCount() == 2u);             // all on frame 2's request
  layer::answer(true);
  CHECK(run.presenter.waitParked());
  CHECK(run.frame());                          // 5
  CHECK(!run.presenter.isDrawableStalled());
  run.presenter.m_acquireTimeoutUs = 2000000;
  layer::answer(true, 2u);
  CHECK(run.frame() && run.frame());
  CHECK((run.context.frames == std::vector<uint64_t>{ 1, 5, 6, 7 }));
  CHECK((run.context.drawables.size() == 4u && run.context.skipFlushes == 3u));
  for (size_t i = 1u; i < run.context.drawables.size(); i++)
    CHECK(run.context.drawables[i] > run.context.drawables[i - 1u]);

  std::string l = run.line(1.0, 103u);
  std::printf("%s\n", l.c_str());
  CHECK(has(l, "DELIVERY t=1 frames=7/7 requests=4/4 ready=4/4 none=0/0 discarded=0/0 acquired=4/4"
               " skipped=3/3 late=3/3 empty=0/0 hidden=0/0 failed=0/0 presented=4/4 shown=4/4"));
  CHECK(has(l, " last=7@104 lastShown=7@104 presentedTime=5.5000"));
  checkSums(l);
  l = run.line(2.0);
  CHECK(has(l, "frames=0/7") && has(l, "skipped=0/3") && has(l, "shown=0/4"));
}

// nextDrawable gave up and returned nothing. The frame that sees that is skipped; the next one
// presents if the layer has a drawable by then.
static void testEmpty() {
  layer::reset();
  Run run(2000000);
  layer::answer(false);
  CHECK(!run.frame());
  CHECK(run.presenter.isDrawableStalled());
  layer::answer(true);
  CHECK(run.presenter.waitParked());
  CHECK(run.frame());
  CHECK(!run.presenter.isDrawableStalled());
  const std::string l = run.line(1.0);
  CHECK(has(l, "frames=2/2 requests=2/2 ready=1/1 none=1/1 ") && has(l, "skipped=1/1 late=0/0 empty=1/1"));
  checkSums(l);
}

// The app thread recreates the layer between the acquirer's handover and the waiting CS thread's
// wakeup: the old drawable is thrown away, and the frame gets its replacement instead of waiting
// out the timeout with no request outstanding.
static void testRecreateWhileWaiting() {
  layer::reset();
  Run run(2000000);
  run.presenter.m_acqDoneCond.beforeRelock = [&] {
    run.presenter.resize(200u);
    layer::answer(true);
  };
  layer::answer(true);                         // handed over once the CS thread waits: it holds the mutex until then
  CHECK(run.frame());
  CHECK(!run.presenter.m_acqDoneCond.beforeRelock);
  CHECK((run.context.widths == std::vector<uint32_t>{ 200u }));
  CHECK(!run.presenter.isDrawableStalled());
  const std::string l = run.line(1.0);
  CHECK(has(l, "requests=2/2 ready=2/2 none=0/0 discarded=1/1 acquired=1/1 skipped=0/0"));
  checkSums(l);
}

// The same with the old drawable parked during a stall: it is never presented, and its
// replacement is there for the next frame, which doesn't wait.
static void testRecreateParked() {
  layer::reset();
  Run run(2000);
  CHECK(!run.frame());
  layer::answer(true);
  CHECK(run.presenter.waitParked());
  run.presenter.resize(300u);
  CHECK(layer::liveCount() == 0u);
  layer::answer(true);
  CHECK(run.presenter.waitParked());
  CHECK(run.frame());
  CHECK((run.context.widths == std::vector<uint32_t>{ 300u }));
  run.presenter.resize(400u);                  // nothing parked: no request without a frame
  std::this_thread::sleep_for(5ms);
  CHECK(layer::callCount() == 2u);
  const std::string l = run.line(1.0);
  CHECK(has(l, "discarded=1/1 acquired=1/1 skipped=1/1 late=1/1"));
  checkSums(l);
}

// Hidden, a resize still throws the parked result away, but asks the layer for nothing.
static void testRecreateHidden() {
  layer::reset();
  Run run(2000);
  CHECK(!run.frame());
  layer::answer(true);
  CHECK(run.presenter.waitParked());
  run.presenter.visible = false;
  layer::answer(true);
  for (uint32_t width : { 200u, 300u, 400u }) {
    run.presenter.resize(width);
    CHECK(!run.frame());
    std::this_thread::sleep_for(5ms);
  }
  CHECK(layer::callCount() == 1u && layer::liveCount() == 0u);
  run.presenter.visible = true;
  run.frame();                                 // still stalled: posts the request, may be too early
  CHECK(run.context.frames.size() == 1u || (run.presenter.waitParked() && run.frame()));
  CHECK((run.context.widths == std::vector<uint32_t>{ 400u }));
  checkSums(run.line(1.0));
  layer::answer(true, 4u);                     // so that a failure doesn't leave the destructor waiting
}

static void testHiddenAndFailed() {
  layer::reset();
  Run run(2000000);
  run.presenter.visible = false;
  CHECK(!run.frame() && !run.frame());
  CHECK(layer::callCount() == 0u);
  run.presenter.visible = true;
  layer::noTexture = true;
  layer::answer(true);
  CHECK(!run.frame());
  CHECK(layer::liveCount() == 0u);
  layer::noTexture = false;
  layer::answer(true);
  CHECK(run.frame());
  const std::string l = run.line(1.0);
  CHECK(has(l, "acquired=2/2 skipped=3/3 late=0/0 empty=0/0 hidden=2/2 failed=1/1 presented=1/1 shown=1/1"));
  checkSums(l);
}

// Present's source rectangle: only that part of the back buffer reaches the drawable (100x100),
// and MetalFX and the whole-image copy are for a whole image.
static void testSourceRect() {
  layer::reset();
  Run run(2000000);
  Rc<MtlTextureImpl> image = new MtlTextureImpl();
  image->format = MtlFormat::BGRA8Unorm;
  Rc<MtlTextureViewImpl> view = new MtlTextureViewImpl();
  view->image = image;
  run.srcView = view;

  auto present = [&] (uint32_t w, uint32_t h, int32_t l, int32_t t, int32_t r, int32_t b) {
    image->extent = { w, h, 1u };
    run.cSrcRect = { l, t, r, b };
    run.context.read.clear();
    run.context.upscales = 0u;
    layer::answer(true);
    CHECK(run.frame());
    return run.context.read;
  };
  CHECK(present(100u, 100u, 0, 0, 100, 100) == "copy 0,0 100x100");
  CHECK(present(200u, 200u, 0, 0, 200, 200) == "blit 0,0 200x200 linear" && run.context.upscales == 1u);
  CHECK(present(100u, 100u, 10, 20, 60, 70) == "blit 10,20 50x50 linear" && run.context.upscales == 0u);
  CHECK(present(200u, 200u, 50, 60, 150, 160) == "copy 50,60 100x100");
  CHECK(present(200u, 200u, 150, 150, 300, 300) == "blit 150,150 50x50 linear");
}

// Far more stalls than the log limiter lets through: the lines stop, the counts don't.
static void testSuppressedLogs() {
  layer::reset();
  Run run(1000);
  const uint32_t before = g_warnings;
  for (uint32_t i = 0u; i < 50u; i++) {
    CHECK(!run.frame());
    layer::answer(true);
    CHECK(run.presenter.waitParked());
    CHECK(run.frame());
  }
  CHECK(g_warnings - before < 100u);           // of 100 stall lines
  const std::string l = run.line(1.0);
  CHECK(has(l, "frames=100/100 requests=50/50 ready=50/50 none=0/0 discarded=0/0 acquired=50/50"
               " skipped=50/50 late=50/50 empty=0/0 hidden=0/0 failed=0/0 presented=50/50 shown=50/50"));
  checkSums(l);
}

// Arrivals on both sides of the timeout, empty answers, and resizes from the app thread, all at
// once: no drawable is presented twice, released twice or lost.
static void testRaces() {
  layer::reset();
  std::string l;
  uint64_t presented = 0u;
  {
    Run run(300);
    std::atomic<bool> stop = { false };
    std::thread display([&] {
      for (uint32_t i = 0u; !stop; i++) {
        std::this_thread::sleep_for(std::chrono::microseconds(100u + 37u * (i % 13u)));
        layer::answer(i % 11u != 0u);
      }
    });
    std::thread app([&] {
      for (uint32_t i = 0u; !stop; i++) {
        std::this_thread::sleep_for(std::chrono::microseconds(150u + 53u * (i % 7u)));
        run.presenter.resize(100u + i % 50u);
      }
    });
    for (uint32_t i = 0u; i < 2000u; i++) {
      presented += run.frame() ? 1u : 0u;
      std::this_thread::sleep_for(100us);
    }
    stop = true;
    display.join();
    app.join();
    l = run.line(1.0);
    std::printf("%s\n", l.c_str());
    checkSums(l);
    CHECK(total(l, "frames") == 2000u && total(l, "presented") == presented && total(l, "shown") == presented);
    for (size_t i = 1u; i < run.context.drawables.size(); i++)
      CHECK(run.context.drawables[i] > run.context.drawables[i - 1u]);
    layer::answer(true);                       // for a request the destructor waits out
  }
  CHECK(layer::liveCount() == 0u);
}

// ---- a GPU slower than the display ----

static bool backpressure() { return appProfileFor(g_profile).lateDrawableBackpressure; }

// How long, in ms, one frame without a drawable takes to be skipped.
template<typename Setup>
static int64_t skipMs(Setup setup) {
  layer::reset();
  VirtualTime time;
  Run run(50000);
  setup(run);
  CHECK(!run.frame());
  const int64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(TestClock::now().time_since_epoch()).count();
  layer::answer(true, 2u);                     // for the requests the destructor waits out
  return ms;
}

// The frame before takes 80 ms on the GPU, and its drawable comes back with it.
static void testSlowGpu() {
  layer::reset();
  VirtualTime time;
  Run run(50000);
  run.presenter.backend.tracker.submit(80ms);
  TestClock::due[80ms] = [&] { layer::answer(true); CHECK(run.presenter.waitParked()); };
  const bool presented = run.frame();
  CHECK(presented == backpressure());
  CHECK(run.presenter.isDrawableStalled() == !presented);
  layer::answer(true);
}

// How long a frame without a drawable waits, by what the GPU does meanwhile. A wait may end one
// check (4 ms) late.
static void testWaitEnds() {
  const auto busy = [] (Run& run) {
    for (int i = 0; i < 40; i++)
      run.presenter.backend.tracker.submit(10ms);
  };
  const int64_t idleMs = skipMs([] (Run&) { });    // the GPU is done: the WindowServer's fault
  const int64_t busyMs = skipMs(busy);
  const int64_t stoppedMs = skipMs([] (Run& run) {
    run.presenter.backend.tracker.submit(1ms);
    run.presenter.backend.tracker.stopped = true;
  });
  const int64_t hiddenMs = skipMs([&] (Run& run) {
    busy(run);
    TestClock::due[70ms] = [&run] { run.presenter.visible = false; };
  });
  const int64_t recreatedMs = skipMs([&] (Run& run) {
    busy(run);
    TestClock::due[70ms] = [&run] { run.presenter.resize(200u); };
  });
  std::printf("%s, no drawable, ms: GPU idle %lld, busy %lld, stopped %lld, hidden %lld, recreated %lld\n",
    appProfileName(g_profile), (long long)idleMs, (long long)busyMs, (long long)stoppedMs,
    (long long)hiddenMs, (long long)recreatedMs);

  const auto within = [] (int64_t ms, int64_t end) { return ms >= end && ms <= end + 4; };
  CHECK(within(idleMs, 50));
  CHECK(within(busyMs, backpressure() ? 150 : 50));
  CHECK(within(stoppedMs, backpressure() ? 100 : 50));
  CHECK(within(hiddenMs, backpressure() ? 70 : 50));
  CHECK(within(recreatedMs, backpressure() ? 70 : 50));
}

// No drawable at all, and a GPU that takes 20 ms for each frame: the skipped frames it still has to
// render when each latency signal is given.
static void testSkippedFramesBounded() {
  layer::reset();
  VirtualTime time;
  Run run(1000);
  run.context.work = 20ms;
  for (int i = 0; i < 12; i++)
    CHECK(!run.frame());
  const uint64_t most = run.signal.mostUnfinished;
  std::printf("%s, skipped frames unfinished: %llu\n", appProfileName(g_profile), (unsigned long long)most);
  CHECK(backpressure() ? most == 2u : most == 12u);
  layer::answer(true);
}

// A presented frame, a hidden one and a recreate each start a new run: the next two skips wait for
// nothing. A stopped GPU ends in the tracker's hang report, not in a wait here.
static void testRunsAndHang() {
  layer::reset();
  VirtualTime time;
  Run run(1000);
  auto& gpu = run.presenter.backend.tracker;
  gpu.submit(0ms);
  gpu.stopped = true;
  auto skips = [&] (uint32_t n) { for (uint32_t i = 0u; i < n; i++) CHECK(!run.frame()); };
  skips(2u);
  CHECK(gpu.hangs == 0u);
  run.presenter.visible = false;
  skips(1u);
  run.presenter.visible = true;
  skips(2u);
  CHECK(gpu.hangs == 0u);
  run.presenter.resize(200u);
  skips(2u);
  CHECK(gpu.hangs == 0u);
  layer::answer(true);
  CHECK(run.presenter.waitParked() && run.frame());
  skips(2u);
  CHECK(gpu.hangs == 0u);
  skips(1u);
  CHECK(gpu.hangs == (backpressure() ? 1u : 0u));
  layer::answer(true);
}

// A drawable that arrived during a stall stays parked while the window is hidden, and the first
// frame after the return presents it.
static void testReturnWithParked() {
  layer::reset();
  Run run(1000);
  CHECK(!run.frame());
  layer::answer(true);
  CHECK(run.presenter.waitParked());
  run.presenter.visible = false;
  CHECK(!run.frame() && !run.frame());
  run.presenter.visible = true;
  CHECK(run.frame());
  CHECK(layer::callCount() == 1u && !run.presenter.isDrawableStalled());
}

static void testAll() {
  testSlowGpu();
  testWaitEnds();
  testSkippedFramesBounded();
  testRunsAndHang();
  testReturnWithParked();
  testStraddle();
  testEmpty();
  testRecreateWhileWaiting();
  testRecreateParked();
  testRecreateHidden();
  testHiddenAndFailed();
  testSourceRect();
  testSuppressedLogs();
  testRaces();
}

int main() {
  for (AppProfileId id : { AppProfileId::Generic, AppProfileId::Swg, AppProfileId::Swtor }) {
    g_profile = id;
    CHECK(backpressure() == (id == AppProfileId::Swtor));
    testAll();
  }
  std::printf("%s (%d failures)\n", g_fail ? "FAILED" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
