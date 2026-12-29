#include "mtl_device_impl.h"
#include "mtl_profiler.h"
#include "wmt_handle.h"

#include "../mtl/mtl_context.h"
#include "../mtl/mtl_metalfx.h"
#include "../mtl/mtl_presenter.h"
#include "../util/log/log.h"
#include "../util/util_exit_trace.h"
#include "../util/thread.h"
#include "../util/util_env.h"
#include "../util/util_log_limit.h"
#include "../util/util_string.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include "../util/util_fatal_log.h"

namespace dxvk::backend {

  namespace {
    using Clock = std::chrono::steady_clock;

    WMTPixelFormat wmtFormat(MtlFormat f) { return WMTPixelFormat(uint32_t(f)); }

    // nextDrawable calls slower than this are logged by the acquirer thread.
    constexpr int64_t kSlowAcquireLogMs = 50;
    // A geometry change the main thread hasn't applied yet is re-sent after this.
    constexpr int64_t kGeometryResendMs = 500;
    // lateDrawableBackpressure: the longest a frame waits for its drawable while the GPU works, how
    // long the GPU may go without completing a submission meanwhile, and how often that is checked.
    constexpr std::chrono::milliseconds kBusyWaitCap   = std::chrono::milliseconds(150);
    constexpr std::chrono::milliseconds kBusyWaitStuck = std::chrono::milliseconds(50);
    constexpr std::chrono::milliseconds kBusyWaitSlice = std::chrono::milliseconds(4);
    constexpr uint64_t kVisUnknown      = ~0ull;

    int64_t msSince(Clock::time_point t0, Clock::time_point t1) {
      return std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
    }

    // D9MT_DRAWABLE_TIMEOUT_MS=<n>: max CS-thread wait for a drawable
    // (default max(3 refresh intervals, 50 ms)).
    int64_t drawableTimeoutOverrideMs() {
      static const int64_t s_ms = [] {
        std::string v = env::getEnvVar("D9MT_DRAWABLE_TIMEOUT_MS");
        return v.empty() ? int64_t(-1) : int64_t(std::strtol(v.c_str(), nullptr, 10));
      } ();
      return s_ms;
    }
  }

  class MtlPresenterImpl : public MtlPresenter {

  public:

    MtlPresenterImpl(const Rc<MtlDevice>& device, const MtlPresenterDesc& desc)
    : m_device(device), m_desc(desc) {
      m_backend   = static_cast<MtlDeviceImpl*>(device.ptr());
      m_wmtDevice = m_backend ? m_backend->wmtDevice() : 0u;
      m_lateBackpressure = m_backend && m_backend->appProfile().lateDrawableBackpressure;

      obj_handle_t layer = 0u;
      m_view  = CreateMetalViewFromHWND(desc.hwnd, m_wmtDevice, &layer);
      m_layer = layer;
      if (!m_layer)
        Logger::err("MtlPresenterImpl: CreateMetalViewFromHWND returned no layer");
      setRefreshRate(0.0);
      applyProps("create");

      // D9MT_PROFILE: this presenter's presented-time stream (SCREEN line)
      if (prof::g_profEnabled || desc.presentTrace) {
        static std::atomic<uint64_t> s_nextStreamId = { 0u };
        m_screenStream   = MetalPresentStream_create();
        m_screenStreamId = m_screenStream ? ++s_nextStreamId : 0u;
        if (m_screenStream)
          m_delivery = std::make_unique<screen::Delivery>();
        if (desc.presentTrace && m_screenStream)
          m_trace = std::make_unique<screen::PresentTrace>();
      }

      attachLayerResidency();
    }

    ~MtlPresenterImpl() {
      stopAcquirer();
      // Frames that wrote this layer's drawables can still be on the GPU: the queue keeps
      // the layer's residency set until they have retired (the set is retained, the view
      // and layer can go now).
      if (m_backend && m_layer) {
        if (obj_handle_t set = m_backend->residency().detachLayer(m_layer)) {
          MtlResidencyTracker* residency = &m_backend->residency();
          SubmissionTracker& st = m_backend->submissions();
          st.retireAfter(st.nextSerial(), [residency, set] () { residency->removeLayerSet(set); });
        }
      }
      if (m_view)
        ReleaseMetalView(m_view);
      // presented handlers still pending keep the stream alive until they have run
      if (m_screenStream)
        MetalPresentStream_release(m_screenStream);
    }

    void recreate(const MtlPresenterDesc& desc) override {
      { std::lock_guard<dxvk::mutex> lock(m_descMutex);
        m_desc = desc;
      }
      m_recreates.fetch_add(1u);
      // A parked drawable has the old size/format.
      const bool dropped = dropParkedDrawable();
      applyProps("recreate", m_managedHost);
      // The CS thread may be waiting for the result dropped here, or, while stalled, only
      // polls for it: without a new request nothing would ever answer it. Not while the
      // window is hidden: no frame takes a drawable then, and nextDrawable can block for 1 s.
      if (dropped && isVisible()) {
        std::lock_guard<dxvk::mutex> lock(m_acqMutex);
        requestDrawable(Clock::now());
      }
    }

    void setSyncInterval(uint32_t syncInterval) override {
      bool vsync = syncInterval != 0u;

      if (m_desc.vsync != vsync) {
        { std::lock_guard<dxvk::mutex> lock(m_descMutex);
          m_desc.vsync = vsync;
        }
        applyProps(vsync ? "vsync on" : "vsync off", m_metalFX);
      }
    }

    void syncLayerGeometry(uint32_t clientWidth, uint32_t clientHeight) override {
      if (!m_layer || !clientWidth || !clientHeight)
        return;

      WMTLayerProps cur = { };
      cur.query_backing = m_metalFX;
      MetalLayer_getProps(m_layer, &cur);

      double w = double(clientWidth);
      double h = double(clientHeight);
      double scale = 0.0;
      if (m_metalFX) {
        const auto& backing = cur.backing;
        const double factor = backing.backing_scale;
        const double pw = std::round(backing.bounds_width * factor);
        const double ph = std::round(backing.bounds_height * factor);
        const auto limit = m_device->deviceInfo().maxTextureSize2D;
        const auto& host = backing.host;
        m_managedHost = host.active && host.host_w <= limit && host.host_h <= limit;
        if (m_managedHost) {
          w = host.host_w;
          h = host.host_h;
          scale = host.backing_scale;
        } else if (factor == 1.0 || (factor > 1.0 && pw == w && ph == h)) {
          scale = factor;
        } else if (factor > 1.0 && pw > 0 && ph > 0 && pw <= limit && ph <= limit
                && fx::eligible(clientWidth, clientHeight, uint32_t(pw), uint32_t(ph))) {
          w = pw;
          h = ph;
          scale = factor;
        }

        if (m_fxTrace) {
          const auto generation = m_managedHost ? host.generation : 0u;
          const auto targetScale = scale ? scale : cur.contents_scale;
          const auto& last = m_traceTarget;
          if (!last || last->generation != generation || last->clientW != clientWidth
           || last->clientH != clientHeight || last->width != w || last->height != h
           || last->scale != targetScale)
            m_traceTarget = std::make_shared<MtlPresentTarget>(MtlPresentTarget{
              generation, clientWidth, clientHeight, uint32_t(w), uint32_t(h), targetScale });
        }
      }

      if (cur.drawable_width == w && cur.drawable_height == h
       && (!scale || cur.contents_scale == scale)) {
        m_geomReqW = m_geomReqH = 0.0;
        m_geomSeenW = w;
        m_geomSeenH = h;
        return;
      }

      // setProps applies on the main thread asynchronously: while it is
      // queued (main thread busy) the layer still reports the old size, so
      // don't queue another full property set every frame.
      auto now = Clock::now();
      if (m_geomReqW == w && m_geomReqH == h && m_geomReqScale == scale
       && msSince(m_geomReqAt, now) < kGeometryResendMs)
        return;

      // The layer changed size without us asking (AppKit/winemac resize).
      bool external = m_geomSeenW != 0.0
        && (cur.drawable_width != m_geomSeenW || cur.drawable_height != m_geomSeenH);

      logLayer(str::format("MtlPresenter: drawableSize ", cur.drawable_width, "x", cur.drawable_height,
        " -> ", w, "x", h,
        external ? " (layer was resized externally)" : "",
        m_geomReqW != 0.0 ? " (previous request not applied yet)" : ""));

      m_geomReqW  = w;
      m_geomReqH  = h;
      m_geomReqScale = scale;
      m_geomReqAt = now;
      m_geomSeenW = m_geomSeenH = 0.0;

      WMTLayerProps props = cur;
      if (m_metalFX)
        props.display_sync_enabled = m_desc.vsync;
      if (scale)
        props.contents_scale = scale;
      props.drawable_width  = w;
      props.drawable_height = h;
      MetalLayer_setProps(m_layer, &props);
    }

    MtlAcquiredDrawable acquireNextImage(uint64_t frameId) override {
      // CS thread; m_desc is written on the app thread (recreate, setSyncInterval).
      MtlPresenterDesc desc;
      { std::lock_guard<dxvk::mutex> lock(m_descMutex);
        desc = m_desc;
      }
      MtlAcquiredDrawable image = {};
      image.sync.frameId = frameId;

      if (!m_layer) {
        if (unlikely(m_delivery != nullptr))
          m_delivery->skipped(screen::Skip::Failed);
        return image;
      }

      attachLayerResidency();

      obj_handle_t drawable = takeDrawable(frameId);
      if (!drawable)
        return image;

      image.drawable = drawable;
      image.sync.drawable = drawable;
      image.sync.screenStream = m_screenStream;
      image.sync.delivery     = m_delivery.get();
      image.sync.screenBreak  = m_screenStream && m_screenBreak.exchange(false);

      Rc<MtlTextureImpl> tex = new MtlTextureImpl();
      tex->drawable    = true;
      uint32_t format = 0;
      obj_handle_t drawableTex = MetalDrawable_textureInfo(drawable, &image.framebufferOnly, &format);
      if (!drawableTex || !format) {
        NSObject_release(drawable);
        if (unlikely(m_delivery != nullptr))
          m_delivery->skipped(screen::Skip::Failed);
        return {};
      }
      lifetime::markDrawable(drawableTex);
      // A reference of the wrapper's own: copyTexture keeps the wrapper until the command
      // buffer that writes the drawable has retired, not only Core Animation's reference.
      tex->owned       = WmtTexture::retain(drawableTex);
      tex->texture.tex = drawableTex;
      tex->format      = MtlFormat(format);
      uint32_t dw = uint32_t(MTLTexture_width(drawableTex));
      uint32_t dh = uint32_t(MTLTexture_height(drawableTex));
      tex->extent      = { dw ? dw : desc.imageExtent.width,
                           dh ? dh : desc.imageExtent.height, 1u };
      tex->m_info.type        = MtlImageType::e2D;
      tex->m_info.format      = MtlFormat(format);
      tex->m_info.extent      = { tex->extent.width, tex->extent.height, 1u };
      tex->m_info.mipLevels   = 1u;
      tex->m_info.numLayers   = 1u;
      tex->m_info.sampleCount = 1u;
      tex->m_info.usage       = MtlTextureUsageRenderTarget;

      // (no reference of its own: the view holds the wrapper, whose reference lives until the
      // command buffer that writes the drawable has retired)
      Rc<MtlTextureViewImpl> view = new MtlTextureViewImpl();
      view->view.tex   = drawableTex;
      view->image      = tex.ptr();
      view->key.format = MtlFormat(format);

      image.texture    = tex;
      image.view       = view;
      image.valid      = true;
      return image;
    }

    MtlExtent2D getImageExtent() const override { return m_desc.imageExtent; }

    bool isVisible() override {
      if (!m_view)
        return true;

      uint64_t vis  = MetalView_visibility(m_view);
      uint64_t prev = m_lastVis.exchange(vis);

      if (unlikely(prev != vis && prev != kVisUnknown)) {
        std::lock_guard<dxvk::mutex> lock(m_logMutex);
        uint32_t dropped = 0u;
        if (m_visLog.allow(&dropped)) {
          Logger::warn(str::format("MtlPresenter: ", wallClockStamp(),
            " visibility 0x", std::hex, prev, " -> 0x", vis, std::dec,
            " (visible=", (vis & WMT_VISIBILITY_VISIBLE) != 0u,
            " activeSpace=", (vis & WMT_VISIBILITY_ON_ACTIVE_SPACE) != 0u,
            " miniaturized=", (vis & WMT_VISIBILITY_MINIATURIZED) != 0u, ")",
            dropped ? str::format(" [", dropped, " earlier lines suppressed]") : std::string()));
          if (m_delivery != nullptr && !onScreen(prev) && onScreen(vis))
            logReturn();
        }
      }

      return onScreen(vis);
    }

    void setRefreshRate(double hz) override {
      int64_t overrideMs = drawableTimeoutOverrideMs();
      int64_t us;

      if (overrideMs > 0) {
        us = overrideMs * 1000;
      } else {
        if (!(hz >= 20.0 && hz <= 1000.0))
          hz = 60.0;
        // Generous enough for a GPU-bound frame plus a vblank; a WindowServer
        // that stopped latching is held for ~1 s, far beyond this.
        us = std::max(int64_t(3.0e6 / hz), int64_t(50000));
      }

      m_acquireTimeoutUs.store(us);
    }

    uint32_t drainPresented(MtlPresentedRecord* out, uint32_t max,
                            uint64_t* pending, uint64_t* lostNew) override {
      static_assert(sizeof(MtlPresentedRecord) == sizeof(WMTPresentRecord));
      static_assert(offsetof(MtlPresentedRecord, presentedS) == offsetof(WMTPresentRecord, presented_s));
      return MetalPresentStream_drain(m_screenStream, reinterpret_cast<WMTPresentRecord*>(out), max,
        pending, lostNew);
    }

    uint64_t screenStreamId() const override { return m_screenStreamId; }

    uint64_t completedSerial() override {
      return m_backend ? m_backend->submissions().completedSerial() : 0u;
    }

    uint64_t lastVisibility() const override { return m_lastVis.load(); }

    void markScreenBreak() override {
      if (m_screenStream)
        m_screenBreak.store(true);
    }

    MtlScreenState screenState() override {
      MtlScreenState st;
      if (m_layer) {
        WMTLayerProps props = { };
        MetalLayer_getProps(m_layer, &props);
        st.displaySync = props.display_sync_enabled;
        st.drawables   = props.maximum_drawable_count;
      }
      if (m_view) {
        WMTViewPresentInfo info = { };
        MetalView_presentInfo(m_view, &info);
        st.windowValid  = info.valid != 0u;
        st.fullscreen   = info.fullscreen != 0u;
        st.screenMaxFps = info.screen_max_fps;
        st.minIntervalS = info.screen_min_interval_s;
        st.maxIntervalS = info.screen_max_interval_s;
      }
      return st;
    }

    bool isDrawableStalled() const override {
      return m_stalledFlag.load(std::memory_order_relaxed);
    }

    void boundSkippedFrames(uint32_t latency) override {
      if (!m_lateBackpressure)
        return;
      const uint32_t recreates = m_recreates.load();
      if (m_skipRecreates != recreates) {
        m_skipRecreates = recreates;
        m_skipCount     = 0u;
      }
      SubmissionTracker& st = m_backend->submissions();
      const uint64_t serial = st.lastSubmittedSerial();
      const uint32_t depth  = std::clamp(latency, 2u, uint32_t(m_skipSerials.size()));
      if (m_skipCount >= depth)
        st.waitFor(m_skipSerials[(m_skipCount - depth) % m_skipSerials.size()]);
      m_skipSerials[m_skipCount++ % m_skipSerials.size()] = serial;
    }

    void endSkippedFrames() override { m_skipCount = 0u; }

  private:

    Rc<MtlDevice>    m_device;
    MtlPresenterDesc m_desc;      // written on the app thread only; m_descMutex for the CS reader
    dxvk::mutex      m_descMutex;
    MtlDeviceImpl*   m_backend   = nullptr;
    obj_handle_t     m_wmtDevice = 0u;
    obj_handle_t     m_view      = 0u;
    obj_handle_t     m_layer     = 0u;
    bool             m_layerResidencyAttached = false;
    bool             m_layerAttachWarned      = false;
    obj_handle_t     m_screenStream   = 0u; // D9MT_PROFILE (SCREEN line)
    uint64_t         m_screenStreamId = 0u;
    std::atomic<bool> m_screenBreak   = { false };

    // Drawable acquisition runs on its own thread so that a WindowServer
    // that stops latching (nextDrawable then blocks until Core Animation's
    // 1 s timeout) never blocks the CS thread. At most one request is
    // outstanding and at most one drawable is parked, so the number of
    // acquired-but-unpresented drawables stays at one, as before.
    dxvk::thread              m_acqThread;
    dxvk::mutex               m_acqMutex;
    dxvk::condition_variable  m_acqCond;      // acquirer: request / stop
    dxvk::condition_variable  m_acqDoneCond;  // CS: result ready
    bool                      m_acqStop    = false;
    bool                      m_acqPending = false;
    bool                      m_acqReady   = false;
    obj_handle_t              m_acqDrawable = 0u;
    Clock::time_point         m_acqRequestedAt = { };
    std::atomic<int64_t>      m_acquireTimeoutUs = { 50000 };
    std::atomic<uint32_t>     m_recreates = { 0u };
    bool                      m_lateBackpressure = false;  // the app profile's, set once

    // CS thread only (except m_stalledFlag).
    bool                      m_stalled = false;
    Clock::time_point         m_stallStart = { };
    uint64_t                  m_stallSkipped = 0u;
    std::array<uint64_t, 4>   m_skipSerials = { };  // the last serials of the run's latest frames
    uint64_t                  m_skipCount = 0u;
    uint32_t                  m_skipRecreates = 0u;
    std::atomic<bool>         m_stalledFlag = { false };
    LogLimiter                m_stallLog = { 20u, std::chrono::seconds(10) };
    LogLimiter                m_acqLog   = { 20u, std::chrono::seconds(10) };

    std::atomic<uint64_t>     m_lastVis = { kVisUnknown };
    dxvk::mutex               m_logMutex;
    LogLimiter                m_visLog   = { 40u, std::chrono::seconds(10) };
    LogLimiter                m_layerLog = { 20u, std::chrono::seconds(10) };

    // App thread only (syncLayerGeometry / applyProps).
    const bool                m_metalFX = fx::enabled(std::getenv("D9MT_METALFX"));
    const bool                m_fxTrace = m_metalFX && fx::enabled(std::getenv("D9MT_METALFX_TRACE"));
    double                    m_geomReqW  = 0.0;
    double                    m_geomReqH  = 0.0;
    double                    m_geomReqScale = 0.0;
    Clock::time_point         m_geomReqAt = { };
    double                    m_geomSeenW = 0.0;
    double                    m_geomSeenH = 0.0;

    void attachLayerResidency() {
      if (m_layerResidencyAttached || !m_backend || !m_layer)
        return;
      m_layerResidencyAttached = m_backend->residency().attachLayer(m_layer);
      if (!m_layerResidencyAttached && !m_layerAttachWarned) {
        m_layerAttachWarned = true;
        Logger::warn("MtlPresenterImpl: the layer's residency set could not be attached to the queue: its drawables may not be resident when frames are copied into them");
      }
    }

    static bool onScreen(uint64_t vis) {
      return (vis & WMT_VISIBILITY_VISIBLE)
          && (vis & WMT_VISIBILITY_ON_ACTIVE_SPACE)
          && !(vis & WMT_VISIBILITY_MINIATURIZED);
    }

    // The window is back on screen: what may slow the GPU's first frames.
    void logReturn() {
      const uint32_t power = D9MT_powerState();
      SubmissionTracker& st = m_backend->submissions();
      Logger::warn(str::format("PRESENT-RETURN at=", wallClockStamp(),
        " thermal=", power & D9MTPowerThermalMask, " lowPower=", (power & D9MTPowerLowPowerMode) ? 1 : 0,
        " allocMiB=", m_device->allocatedBytes() >> 20u,
        " submitted=", st.lastSubmittedSerial(), " completed=", st.completedSerial(),
        " allocWaits=", prof::g_allocatorWaits.load()));
    }

    void logLayer(const std::string& msg) {
      std::lock_guard<dxvk::mutex> lock(m_logMutex);
      uint32_t dropped = 0u;
      if (m_layerLog.allow(&dropped)) {
        Logger::warn(str::format(msg, " at ", wallClockStamp(),
          dropped ? str::format(" [", dropped, " earlier lines suppressed]") : std::string()));
      }
    }

    void startAcquirer() {
      if (m_acqThread.joinable())
        return;
      m_acqThread = dxvk::thread([this] { acquirerLoop(); });
    }

    void stopAcquirer() {
      ExitScope trace("stopAcquirer enter", "stopAcquirer leave");
      if (!m_acqThread.joinable())
        return;

      // Process exit: the thread is already gone (possibly holding the lock).
      if (this_thread::isInModuleDetachment()) {
        m_acqThread.detach();
        return;
      }

      { std::lock_guard<dxvk::mutex> lock(m_acqMutex);
        m_acqStop = true;
        m_acqCond.notify_all();
      }

      // May wait out an in-flight nextDrawable (<= ~1 s).
      m_acqThread.join();
      dropParkedDrawable();
    }

    // m_acqMutex held. Posts a request unless one is outstanding or answered already.
    void requestDrawable(Clock::time_point now) {
      if (m_acqReady || m_acqPending)
        return;
      m_acqPending     = true;
      m_acqRequestedAt = now;
      m_acqCond.notify_one();
      if (unlikely(m_delivery != nullptr))
        m_delivery->requested();
    }

    // True if a result (a drawable, or none) was parked.
    bool dropParkedDrawable() {
      obj_handle_t drawable = 0u;
      bool parked = false;

      { std::lock_guard<dxvk::mutex> lock(m_acqMutex);
        if (m_acqReady) {
          parked      = true;
          drawable    = m_acqDrawable;
          m_acqDrawable = 0u;
          m_acqReady  = false;
          if (unlikely(m_delivery != nullptr && drawable))
            m_delivery->discarded();
        }
      }

      // Releasing an unpresented drawable returns it to the layer's pool.
      if (drawable)
        NSObject_release(drawable);
      return parked;
    }

    void acquirerLoop() {
      env::setThreadName("d9mt-drawable");

      std::unique_lock<dxvk::mutex> lock(m_acqMutex);

      while (true) {
        m_acqCond.wait(lock, [this] { return m_acqStop || (m_acqPending && !m_acqReady); });

        if (m_acqStop)
          break;

        Clock::time_point requested = m_acqRequestedAt;
        lock.unlock();
        const GpuState before = m_delivery != nullptr ? gpuState() : GpuState();

        auto t0 = Clock::now();
        fatal::breadcrumb("drawable acquire");
        obj_handle_t drawable = MetalLayer_nextDrawable(m_layer);
        auto t1 = Clock::now();
        int64_t ms = msSince(t0, t1);

        if (unlikely(ms >= kSlowAcquireLogMs)) {
          uint32_t dropped = 0u;
          if (m_acqLog.allow(&dropped)) {
            Logger::warn(str::format("MtlPresenter: ", wallClockStamp(),
              " nextDrawable blocked ", ms, " ms (got=", drawable != 0u,
              ", requested ", msSince(requested, t1), " ms ago)",
              m_delivery != nullptr ? gpuStateChange(before, gpuState()) : std::string(),
              dropped ? str::format(" [", dropped, " earlier lines suppressed]") : std::string()));
          }
        }

        lock.lock();
        m_acqDrawable = drawable;
        m_acqReady    = true;
        m_acqPending  = false;
        if (unlikely(m_delivery != nullptr))
          m_delivery->answered(drawable != 0u);
        m_acqDoneCond.notify_all();
      }
    }

    // For the slow-acquire line (D9MT_PROFILE, D9MT_PRESENT_TRACE).
    struct GpuState { uint64_t submitted = 0u, completed = 0u, allocatorWaits = 0u; };

    GpuState gpuState() {
      SubmissionTracker& st = m_backend->submissions();
      return { st.lastSubmittedSerial(), st.completedSerial(), prof::g_allocatorWaits.load() };
    }

    static std::string gpuStateChange(const GpuState& a, const GpuState& b) {
      return str::format(" submitted=", a.submitted, "->", b.submitted, " completed=", a.completed, "->",
        b.completed, " allocWaits=", b.allocatorWaits - a.allocatorWaits);
    }

    // CS thread, m_acqMutex held by `lock`. Waits on for the requested drawable while the GPU works
    // through what was submitted: a slow GPU, not a WindowServer that stopped latching, holds it back.
    void waitWhileGpuBusy(std::unique_lock<dxvk::mutex>& lock, Clock::time_point t0) {
      SubmissionTracker& st = m_backend->submissions();
      const uint32_t recreates = m_recreates.load();
      const uint64_t submitted = st.lastSubmittedSerial();
      uint64_t completed  = st.completedSerial();
      auto     progressAt = Clock::now();

      while (!m_acqReady && !m_acqStop && completed < submitted
          && m_recreates.load() == recreates && isVisible()) {
        const auto now = Clock::now();
        if (now >= t0 + kBusyWaitCap || now >= progressAt + kBusyWaitStuck)
          break;
        m_acqDoneCond.wait_for(lock, std::min(kBusyWaitSlice,
          std::chrono::duration_cast<std::chrono::milliseconds>(t0 + kBusyWaitCap - now)
            + std::chrono::milliseconds(1)));
        const uint64_t value = st.completedSerial();
        if (value > completed) {
          completed  = value;
          progressAt = Clock::now();
        }
      }
    }

    // CS thread. Returns a retained drawable, or 0 to skip this present.
    obj_handle_t takeDrawable(uint64_t frameId) {
      startAcquirer();

      auto t0 = Clock::now();
      obj_handle_t drawable = 0u;
      bool gotResult = false;
      int64_t pendingMs = 0;

      { std::unique_lock<dxvk::mutex> lock(m_acqMutex);

        requestDrawable(t0);

        // While stalled, don't wait at all: the app thread paces Present to
        // the display rate, and the drawable is used once it arrives.
        if (!m_acqReady && !m_stalled) {
          auto deadline = t0 + std::chrono::microseconds(m_acquireTimeoutUs.load());

          while (!m_acqReady) {
            auto now = Clock::now();
            if (now >= deadline)
              break;
            auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
                      + std::chrono::milliseconds(1);
            m_acqDoneCond.wait_for(lock, left);
          }

          if (!m_acqReady && m_lateBackpressure)
            waitWhileGpuBusy(lock, t0);
        }

        if (m_acqReady) {
          gotResult     = true;
          drawable      = m_acqDrawable;
          m_acqDrawable = 0u;
          m_acqReady    = false;
          // nextDrawable gave up without one: ask again now. A request posted by the next
          // frame could not be answered before that frame, which doesn't wait while stalled,
          // looks at it, so it would always be skipped too.
          if (!drawable)
            requestDrawable(Clock::now());
        } else {
          pendingMs = msSince(m_acqRequestedAt, Clock::now());
        }
      }

      auto t1 = Clock::now();
      if (unlikely(m_trace != nullptr))
        m_trace->acquired(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());

      if (unlikely(m_delivery != nullptr)) {
        if (drawable)
          m_delivery->acquired();
        else
          m_delivery->skipped(gotResult ? screen::Skip::Empty : screen::Skip::Late);
      }

      if (drawable) {
        if (unlikely(m_stalled)) {
          m_stalled = false;
          m_stalledFlag.store(false, std::memory_order_relaxed);
          uint32_t dropped = 0u;
          if (m_stallLog.allow(&dropped)) {
            Logger::warn(str::format("MtlPresenter: ", wallClockStamp(),
              " drawable stall over after ", msSince(m_stallStart, t1), " ms (",
              m_stallSkipped, " presents skipped, frame ", frameId, ")",
              dropped ? str::format(" [", dropped, " earlier lines suppressed]") : std::string()));
          }
        }
        return drawable;
      }

      if (!m_stalled) {
        m_stalled      = true;
        m_stallStart   = t0;
        m_stallSkipped = 0u;
        m_stalledFlag.store(true, std::memory_order_relaxed);
        uint32_t dropped = 0u;
        if (m_stallLog.allow(&dropped)) {
          Logger::warn(str::format("MtlPresenter: ", wallClockStamp(),
            " no drawable for frame ", frameId, " after ", msSince(t0, t1), " ms (",
            gotResult ? "nextDrawable timed out" : str::format("request pending ", pendingMs, " ms"),
            "), skipping presents and pacing Present to the display rate",
            dropped ? str::format(" [", dropped, " earlier lines suppressed]") : std::string()));
        }
      }

      m_stallSkipped += 1u;
      return 0u;
    }

    void applyProps(const char* why, bool keepSize = false) {
      if (!m_layer)
        return;
      WMTLayerProps props = {};
      props.device               = m_wmtDevice;
      props.contents_scale       = 0.0;
      props.drawable_width       = keepSize ? 0.0 : double(m_desc.imageExtent.width);
      props.drawable_height      = keepSize ? 0.0 : double(m_desc.imageExtent.height);
      props.opaque               = true;
      props.display_sync_enabled = m_desc.vsync;
      /* The present path copies into the drawable via a compute encoder
       * (MTL4 has no blit encoder); a framebufferOnly drawable rejects that. */
      props.framebuffer_only     = false;
      props.pixel_format         = wmtFormat(m_desc.imageFormat);

      logLayer(str::format("MtlPresenter: layer props (", why, "): drawable ",
        m_desc.imageExtent.width, "x", m_desc.imageExtent.height,
        " vsync=", m_desc.vsync, " format=", uint32_t(m_desc.imageFormat)));

      if (props.drawable_width > 0.0 && props.drawable_height > 0.0) {
        m_geomReqW  = props.drawable_width;
        m_geomReqH  = props.drawable_height;
        m_geomReqScale = 0.0;
        m_geomReqAt = Clock::now();
        m_geomSeenW = m_geomSeenH = 0.0;
      }

      MetalLayer_setProps(m_layer, &props);
    }
  };

}

namespace dxvk {
  Rc<MtlPresenter> createMtlPresenter(const Rc<MtlDevice>& device, const MtlPresenterDesc& desc) {
    return new backend::MtlPresenterImpl(device, desc);
  }
}
