#include "d3d9_swapchain.h"
#include "d3d9_surface.h"
#include "d3d9_monitor.h"

#include "d3d9_window.h"
#include "d3d9_diag_burn.h"
#include "d3d9_present_resolve.h"
#include "../mtl/mtl_metalfx.h"

#include "../util/util_sleep.h"
#include "../util/util_time.h"
#include "../util/util_log_limit.h"

#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <thread>
#include <tuple>
#include <chrono>
#include "../util/util_fatal_log.h"

namespace dxvk {

  namespace {

    // D9MT_FPS_CAP, D9MT_FPS_CAP_ALIGN, D9MT_FPS_CAP_SPIN_US (d3d9_frame_cap.h), read once
    struct FrameCapEnv {
      uint32_t    fps;
      bool        align;
      uint64_t    spinNs;
      std::string raw;
    };

    // (a function-local static: initialized once, thread-safe, also across devices)
    const FrameCapEnv& frameCapEnv() {
      static const FrameCapEnv s_env = [] {
        FrameCapEnv e;
        e.raw    = env::getEnvVar("D9MT_FPS_CAP");
        bool invalid = false;
        e.fps    = framecap::capFromEnv(e.raw.c_str(), &invalid);
        e.align  = env::getEnvVar("D9MT_FPS_CAP_ALIGN") != "0";
        e.spinNs = framecap::spinNsFromEnv(env::getEnvVar("D9MT_FPS_CAP_SPIN_US").c_str());
        if (invalid)
          Logger::warn(str::format("D9MT: D9MT_FPS_CAP=", e.raw, " ignored (0 for none, or 20 to 1000)"));
        return e;
      } ();
      return s_env;
    }

    void traceFx(const MtlPresentTarget& target, MtlSize src, MtlSize dst, MtlRect fit,
                 bool full, bool copied, WMTFXStatus status) {
      auto state = std::make_tuple(target.generation, target.clientW, target.clientH,
        target.width, target.height, target.scale, src.width, src.height, dst.width, dst.height,
        fit.width, fit.height, full, copied, status);
      static thread_local decltype(state) last;
      static thread_local LogLimiter limit(10, std::chrono::seconds(1));
      uint32_t dropped;
      if (state == last || !limit.allow(&dropped))
        return;
      last = state;
      const bool bars = fit.width != dst.width || fit.height != dst.height;
      const char* reasons[] = { "-", "unsupported", "invalid", "creation", "pressure", "encode" };
      const char* reason = copied ? "-" : !full ? "partial"
        : fit.width <= src.width || fit.height <= src.height ? "no-upscale"
        : fit.width > 2ull * src.width || fit.height > 2ull * src.height ? "over-2x"
        : !backend::fx::eligible(src.width, src.height, fit.width, fit.height) ? "aspect"
        : uint32_t(status) < std::size(reasons) ? reasons[status] : "unknown";
      Logger::info(str::format("D9MT-FX: gen=", target.generation,
        " B=", src.width, "x", src.height, " C=", target.clientW, "x", target.clientH,
        " P=", target.width, "x", target.height, " D=", dst.width, "x", dst.height,
        " V=", fit.x, ",", fit.y, "+", fit.width, "x", fit.height, " scale=", target.scale,
        " route=", copied ? "copy" : status == WMTFXSuccess ? "fx" : "linear",
        bars ? "+bars" : "", " reason=", reason));
    }

    uint64_t clockNs() {
      return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        high_resolution_clock::now().time_since_epoch()).count());
    }

    uint64_t clockNs(high_resolution_clock::time_point t) {
      return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count());
    }

  }

  static void DumpBackbufferIfRequested(
          MtlContext*          ctx,
    const Rc<MtlDevice>&       device,
    const Rc<MtlTexture>&      image,
          uint32_t             paramsW,
          uint32_t             paramsH) {
    if (ctx == nullptr || device == nullptr || image == nullptr)
      return;

    // The trigger file was probed with fopen (NtCreateFile through Wine's
    // path lookup) on the CS thread every present. A manual trigger only
    // needs ~1 s latency: probe once per second, and only when
    // D9MT_DUMP_TRIGGER=1 is set.
    static const bool enabled = [] {
      const char* v = std::getenv("D9MT_DUMP_TRIGGER");
      return v != nullptr && v[0] == '1';
    }();
    if (likely(!enabled))
      return;
    static auto s_lastProbe = std::chrono::steady_clock::time_point();
    const auto now = std::chrono::steady_clock::now();
    if (now - s_lastProbe < std::chrono::seconds(1))
      return;
    s_lastProbe = now;

    FILE* trig = std::fopen("C:/d9mt-test/DUMP", "rb");
    if (trig == nullptr)
      return;
    std::fclose(trig);
    std::remove("C:/d9mt-test/DUMP");

    uint32_t w = uint32_t(image->extent.width);
    uint32_t h = uint32_t(image->extent.height);
    if (!w || !h) { w = image->info().extent.width;  h = image->info().extent.height; }
    if (!w || !h) { w = paramsW;                      h = paramsH; }
    if (!w || !h) {
      Logger::warn("D3D9 dump: zero extent, aborting");
      return;
    }

    const uint64_t rowBytes   = uint64_t(w) * 4u;
    const uint64_t imageBytes = rowBytes * h;

    MtlBufferCreateInfo bi = { };
    bi.size      = imageBytes;
    bi.usage     = MtlUsage::Staging;
    bi.cpuAccess = MtlCpuAccess::Read;
    Rc<MtlBuffer> readback = device->createBuffer(bi);
    if (readback == nullptr) {
      Logger::warn("D3D9 dump: createBuffer failed");
      return;
    }

    ctx->copyTextureToBuffer(
      readback, 0u, rowBytes, imageBytes, image->format,
      image, MtlSubresourceLayers{ }, MtlOrigin{ },
      MtlSize{ w, h, 1u });

    ctx->flushCommandList("backbuffer-dump", nullptr);
    std::this_thread::sleep_for(std::chrono::milliseconds(250));

    const void* src = readback->mapPtr(0u);
    if (src == nullptr) {
      Logger::warn("D3D9 dump: readback buffer not host-mapped");
      return;
    }

    FILE* out = std::fopen("C:/d9mt-test/rt_dump.bin", "wb");
    if (out == nullptr) {
      Logger::warn("D3D9 dump: could not open rt_dump.bin for write");
      return;
    }
    std::fwrite(&w, sizeof(uint32_t), 1u, out);
    std::fwrite(&h, sizeof(uint32_t), 1u, out);
    std::fwrite(src, 1u, size_t(imageBytes), out);
    std::fclose(out);
    Logger::info(str::format("D3D9 dump: wrote rt_dump.bin ", w, "x", h,
      " (", imageBytes, " bytes) fmt=", uint32_t(image->format)));
  }

  static uint16_t MapGammaControlPoint(float x) {
    if (x < 0.0f) x = 0.0f;
    if (x > 1.0f) x = 1.0f;
    return uint16_t(65535.0f * x);
  }

  D3D9SwapChainEx::D3D9SwapChainEx(
          D3D9DeviceEx*          pDevice,
          D3DPRESENT_PARAMETERS* pPresentParams,
    const D3DDISPLAYMODEEX*      pFullscreenDisplayMode,
          bool                   EnableLatencyTracking)
    : D3D9SwapChainExBase(pDevice)
    , m_device           (pDevice->GetDXVKDevice())
    , m_frameLatencyCap  (pDevice->GetOptions()->maxFrameLatency)
    , m_frameLead        (FrameLead::create(m_device->appProfile().limitFrameLead))
    , m_latencyTracking  (EnableLatencyTracking) {
    this->NormalizePresentParameters(pPresentParams);
    m_presentParams = *pPresentParams;
    m_window = m_presentParams.hDeviceWindow;

    static const bool trace = [] {
      const auto mode = screen::parseTrace(std::getenv("D9MT_PRESENT_TRACE"));
      if (mode == screen::TraceMode::Invalid)
        Logger::warn("D9MT: invalid D9MT_PRESENT_TRACE ignored (expected 0 or 1)");
      return mode == screen::TraceMode::On;
    }();
    if (m_device->overlayConfig().lines)
      m_overlay = std::make_shared<overlay::Display>(m_device->overlayConfig(), m_device->appProfile());
    m_presentTrace = trace;
    m_screenEnabled = trace || hitch::g_enabled;
    UpdateWindowCtx();

    UpdatePresentRegion(nullptr, nullptr);

    if (FAILED(CreateBackBuffers(m_presentParams.BackBufferCount, m_presentParams.Flags)))
      throw DxvkError("D3D9: Failed to create swapchain backbuffers");

    InitRamp();

    if (!m_presentParams.Windowed && FAILED(EnterFullscreenMode(pPresentParams, pFullscreenDisplayMode)))
      throw DxvkError("D3D9: Failed to set initial fullscreen state");
  }


  D3D9SwapChainEx::~D3D9SwapChainEx() {
    if (this_thread::isInModuleDetachment())
      return;

    if (m_frameLead)
      m_frameLead->reset(true);

    {
      D3D9DeviceLock lock = m_parent->LockDevice();

      if (m_parent->GetMostRecentlyUsedSwapchain() == this) {
        m_parent->ResetMostRecentlyUsedSwapchain();
      }
    }

    DestroyBackBuffers();

    RestoreDisplayMode(m_monitor);

    for (auto& p : m_presenters) {
      p.second.presenter = nullptr;
    }

    m_parent->DecrementLosableCounter();
  }


  HRESULT STDMETHODCALLTYPE D3D9SwapChainEx::QueryInterface(REFIID riid, void** ppvObject) {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown)
     || riid == __uuidof(IDirect3DSwapChain9)
     || (GetParent()->IsExtended() && riid == __uuidof(IDirect3DSwapChain9Ex))) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(IDirect3DSwapChain9), riid)) {
      Logger::warn("D3D9SwapChainEx::QueryInterface: Unknown interface query");
      Logger::warn(str::format(riid));
    }

    return E_NOINTERFACE;
  }


  HRESULT STDMETHODCALLTYPE D3D9SwapChainEx::Present(
    const RECT*    pSourceRect,
    const RECT*    pDestRect,
          HWND     hDestWindowOverride,
    const RGNDATA* pDirtyRegion,
          DWORD    dwFlags) {
    (void)pDirtyRegion;
    fatal::breadcrumb("Present");
    PresentThrottle throttle = { };
    HRESULT hr;
    high_resolution_clock::time_point until = { };
    uint64_t capUntilNs = 0u;

    // D9MT_DIAG_BURN_US (d3d9_diag_burn.h): a spin on this thread before the frame is handed over.
    // First, before any test of hitch::g_enabled: after the call, GCC can no longer fold
    // LockDevice's test into the one below and reads the flag a second time (x64 objdump, #199).
    if (unlikely(m_parent->DiagBurnTicks()))
      diagburn::spin(m_parent->DiagBurnTicks());

    if (unlikely(hitch::g_enabled))
      m_parent->PaceEntry();

    { hitch::Scope hs(m_parent->Hitch(), hitch::Present, true);

      { D3D9DeviceLock lock = m_parent->LockDevice();
        uint64_t ticket = 0;
        if (unlikely(m_frameLead != nullptr)) {
          if (this_thread::isInModuleDetachment())
            return D3DERR_DEVICELOST;
          while (!m_parent->IsDeviceLost() && !(ticket = m_frameLead->tryReserve())) {
            auto lead = m_frameLead;
            auto device = m_device;
            lock = { };
            if (m_parent->m_multithread.heldByCaller())
              return D3DERR_WASSTILLDRAWING;
            const auto result = lead->waitForRoom(
              [&] (uint64_t serial) { return device->waitFrameSlice(serial); },
              this_thread::isInModuleDetachment);
            if (result != FrameWait::Complete)
              return result == FrameWait::Pending ? D3DERR_WASSTILLDRAWING : D3DERR_DEVICELOST;
            lock = m_parent->LockDevice();
          }
        }
        hr = PresentLocked(pSourceRect, pDestRect, hDestWindowOverride, dwFlags, throttle, ticket);
        if (unlikely(ticket != 0))
          m_frameLead->resolve(ticket, 0);
        until = UpdateBackgroundThrottle(throttle);
        capUntilNs = std::exchange(m_capUntilNs, 0u);
      }

      // Sleep without the device lock; the CS thread never needs it. (framecap's Sleeper, not
      // DXVK's Sleep: that one spins for 4 ms and more of every sleep. One per thread: Present
      // can run on several threads of a multithreaded device at once.)
      if (until != high_resolution_clock::time_point() || capUntilNs) {
        const bool bg = until != high_resolution_clock::time_point();
        hitch::Scope ss(m_parent->Hitch(), bg ? hitch::BgSleep : hitch::CapSleep);
        auto& sleeper = framecap::threadSleeper(frameCapEnv().spinNs, m_device->appProfile().lowSpin, bg);
        sleeper.sleepUntil(clockNs(), bg ? clockNs(until) : capUntilNs, [] { return clockNs(); });
      }
    }

    if (unlikely(hitch::g_enabled))
      m_parent->HitchFrameEnd();
    return hr;
  }


  high_resolution_clock::time_point D3D9SwapChainEx::UpdateBackgroundThrottle(const PresentThrottle& Throttle) {
    const uint32_t Fps = Throttle.fps;

    if (Fps != m_bgFps || Throttle.reason != m_bgReason) {
      uint32_t dropped = 0u;
      if (m_bgLog.allow(&dropped)) {
        std::string suppressed = dropped
          ? str::format(" [", dropped, " earlier lines suppressed]") : std::string();
        if (Fps) {
          Logger::warn(str::format("D9MT: ", wallClockStamp(), " ", Throttle.reason,
            ", throttling Present to ", Fps, " fps", suppressed));
        } else {
          Logger::warn(str::format("D9MT: ", wallClockStamp(), " presenting normally again (was: ",
            m_bgReason ? m_bgReason : "-", ")", suppressed));
        }
      }
      if (Fps != m_bgFps)
        m_bgDeadline = high_resolution_clock::now();
      m_bgFps    = Fps;
      m_bgReason = Throttle.reason;
    }

    if (!Fps)
      return { };

    // Fixed cadence from the previous deadline (no drift); if a frame overran
    // it, restart from now instead of letting frames through to catch up.
    auto now = high_resolution_clock::now();
    m_bgDeadline += std::chrono::duration_cast<high_resolution_clock::duration>(
      std::chrono::nanoseconds(1000000000ull / Fps));

    if (m_bgDeadline <= now || (m_device->appProfile().lowSpin
        && framecap::exceedsMaxWait(clockNs(now), clockNs(m_bgDeadline)))) {
      m_bgDeadline = now;
      return { };
    }

    return m_bgDeadline;
  }


  HRESULT D3D9SwapChainEx::PresentLocked(
    const RECT*    pSourceRect,
    const RECT*    pDestRect,
          HWND     hDestWindowOverride,
          DWORD    dwFlags,
          PresentThrottle& Throttle,
          uint64_t& ticket) {
    // D9MT_BG_FPS: cap while the window is occluded / on another space
    // (default 30, 0 = off); D9MT_BG_FPS_MINIMIZED: cap while minimized
    // (default 10, 0 = use D9MT_BG_FPS); D9MT_STALL_PACE=0: don't pace to the
    // display rate while presents are skipped transiently (no drawable, or
    // during the first second of being hidden).
    static const bool s_stallPace = env::getEnvVar("D9MT_STALL_PACE") != "0";
    static const uint32_t s_bgFps = [] {
      std::string v = env::getEnvVar("D9MT_BG_FPS");
      return v.empty() ? 30u : uint32_t(std::strtoul(v.c_str(), nullptr, 10));
    } ();
    static const uint32_t s_minFps = [] {
      std::string v = env::getEnvVar("D9MT_BG_FPS_MINIMIZED");
      uint32_t n = v.empty() ? 10u : uint32_t(std::strtoul(v.c_str(), nullptr, 10));
      return s_bgFps ? (n ? std::min(n, s_bgFps) : s_bgFps) : 0u;
    } ();

    if (unlikely(m_parent->m_scene.active()) && this == m_parent->m_implicitSwapchain.ptr())
      m_parent->FinishSceneScale("present", true);

    m_parent->DebugOnPresent();
    m_parent->ProfApi(rstore::Api::Present);

    m_parent->SetMostRecentlyUsedSwapchain(this);
    m_parent->BeginPresent();

    if (unlikely(m_parent->IsDeviceLost())) {
      m_overlayBreak = true;
      return D3DERR_DEVICELOST;
    }

    if (m_backBuffers.empty()) {
      m_overlayBreak = true;
      return D3D_OK;
    }

    uint32_t presentInterval = m_presentParams.PresentationInterval;

    presentInterval = std::max(presentInterval, 1u);

    if (presentInterval == D3DPRESENT_INTERVAL_IMMEDIATE || (dwFlags & D3DPRESENT_FORCEIMMEDIATE))
      presentInterval = 0;

    auto options = m_parent->GetOptions();

    if (options->presentInterval >= 0)
      presentInterval = options->presentInterval;

    HWND window = m_presentParams.hDeviceWindow;

    if (hDestWindowOverride != nullptr)
      window = hDestWindowOverride;

    const auto& profile = m_device->appProfile();
    const bool promotion = profile.promotion;
    if (m_window != window) {
      m_overlayBreak = true;
      if (promotion && m_wctx && m_wctx->presenter)
        m_wctx->presenter->setSyncInterval(1u);
      m_window = window;
      m_displayRefreshRateDirty = true;
      m_screenInfoCadence.restart();
    }

    if (!UpdateWindowCtx()) {
      m_overlayBreak = true;
      return D3D_OK;
    }

    UpdatePresentRegion(pSourceRect, pDestRect);
    UpdatePresentParameters();

    if (m_wctx->presenter != nullptr) {
      if (!promotion)
        m_wctx->presenter->setSyncInterval(presentInterval);

      RECT client = { };
      if (::GetClientRect(m_window, &client)) {
        m_wctx->presenter->syncLayerGeometry(
          uint32_t(client.right - client.left),
          uint32_t(client.bottom - client.top));
      }
    }

    const bool minimized = wsi::isMinimized(m_window);
#ifdef _WIN32
    const bool useGDIFallback = m_partialCopy && !SwapWithFrontBuffer();
#else
    const bool useGDIFallback = false;
#endif
    if (promotion && (minimized || useGDIFallback) && m_wctx->presenter) {
      m_wctx->presenter->setSyncInterval(1u);
      m_screenCapMs = 0.0;
      m_pacingScreen = m_wctx->presenter->screenState();
    }
    if (minimized) {
      m_overlayBreak = true;
      Throttle = { s_minFps, "window minimized" };
      return D3D_OK;
    }

    // Presents that the CS thread skips don't wait for vsync, so without
    // this the game renders uncapped. Display-rate pacing covers transient
    // skips (drawable stall, brief occlusion flips); after a second hidden
    // the background cap applies.
    if (m_wctx->presenter != nullptr) {
      const double hz = (m_displayRefreshRate >= 20.0 && m_displayRefreshRate <= 1000.0)
        ? m_displayRefreshRate : 60.0;
      const uint32_t displayFps = uint32_t(hz + 0.5);

      // Same signal the CS thread uses to skip the present (cached flags, cheap).
      if (!m_wctx->presenter->isVisible()) {
        auto now = high_resolution_clock::now();
        if (m_hiddenSince == high_resolution_clock::time_point())
          m_hiddenSince = now;

        if (s_stallPace && now - m_hiddenSince < std::chrono::seconds(1))
          Throttle = { displayFps, "window not visible (first second)" };
        else
          Throttle = { s_bgFps, s_bgFps ? "window hidden" : nullptr };
      } else {
        m_hiddenSince = high_resolution_clock::time_point();

        if (s_stallPace && m_wctx->presenter->isDrawableStalled())
          Throttle = { displayFps, "no drawable (presents skipped)" };
      }
    }

    if (!SwapWithFrontBuffer() && m_parent->GetOptions()->extraFrontbuffer) {
      const auto& backbuffer = m_backBuffers[0];
      const auto& frontbuffer = GetFrontBuffer();
      if (FAILED(m_parent->StretchRect(backbuffer.ptr(), nullptr, frontbuffer.ptr(), nullptr, D3DTEXF_NONE))) {
        Logger::err("Failed to blit to front buffer");
      }
    }

#ifdef _WIN32
    if (useGDIFallback)
      return PresentImageGDI(m_window);
#endif

    try {
      UpdateWindowedRefreshRate();
      // D9MT_FPS_CAP: not while Present is throttled (window hidden, no drawable), and not at
      // or above the present interval's ceiling; then DXVK's limiter as without the cap
      const bool capped = !Throttle.fps && UpdateFrameCap(presentInterval);
      if (!capped)
        m_capCadence.reset();
      if (m_wctx->presenter != nullptr) {
        // A capped frame may wait for a drawable that stays on screen for N refreshes: the
        // presenter's drawable timeout follows the capped rate.
        const double hz = capped && m_capPlan.refreshes
          ? m_displayRefreshRate / double(m_capPlan.refreshes) : m_displayRefreshRate;
        m_wctx->presenter->setRefreshRate(hz);
      }
      UpdateTargetFrameRate(presentInterval);
      double minDuration = capped ? m_capPlan.minDurationS : 0.0;
      double deadlineS = 0.0;
      bool syncChanged = false;
      if (unlikely(promotion) && m_wctx->presenter) {
        const auto& presenter = m_wctx->presenter;
        const auto st = presenter->screenState();
        syncChanged = st.displaySync != m_pacingScreen.displaySync;
        m_pacingScreen = st;
        double fpsLimit = m_targetFrameRate;
        if (fpsLimit <= 0.0 && !m_presentParams.Windowed)
          fpsLimit = m_presentParams.FullScreen_RefreshRateInHz;
        if (m_capPlan.fps && (fpsLimit <= 0.0 || m_capPlan.fps < fpsLimit))
          fpsLimit = m_capPlan.fps;
        const auto pacing = screen::promotionPacing(presentInterval,
          st.foreground && m_hiddenSince == high_resolution_clock::time_point(),
          Throttle.fps || presenter->isDrawableStalled(), capped, fpsLimit,
          st.windowValid, st.minIntervalS, st.maxIntervalS);
        presenter->setSyncInterval(pacing.displaySync ? 1u : 0u);
        if (!pacing.displaySync)
          minDuration = pacing.minDurationS;
      }
      if (unlikely(profile.presentDeadline) && m_wctx->presenter) {
        const auto& presenter = m_wctx->presenter;
        const double targetInterval = screen::deadlineInterval(presentInterval, m_displayRefreshRate,
          promotion, minDuration, m_hiddenSince != high_resolution_clock::time_point(),
          Throttle.fps || presenter->isDrawableStalled());
        if (targetInterval > 0.0) {
          const auto st = presenter->screenState(targetInterval);
          if (st.displaySync)
            deadlineS = st.deadlineS;
        }
      }
      // SCREEN-INFO: every second under D9MT_PROFILE (LogScreen), otherwise at the cadence's
      // Presents (one decrement and compare per Present; d3d9_screen.h)
      const bool screenInfoDue = !m_screenEnabled && (m_screenInfoCadence.due() || syncChanged);
      if (unlikely(m_screenEnabled || screenInfoDue)) {
        m_screenCapMs    = minDuration * 1e3;
        // the game's D3DPRESENT_INTERVAL_* in refreshes; d3d9.presentInterval counts refreshes
        m_screenInterval = m_parent->GetOptions()->presentInterval >= 0
          ? presentInterval : screen::d3dIntervalRefreshes(presentInterval);
      }
      if (unlikely(screenInfoDue) && m_wctx->presenter != nullptr)
        LogScreenInfo(m_wctx->presenter, !syncChanged);
      screen::timePresent(unlikely(m_presentTrace), screen::PresentTrace::now, [&] {
        PresentImage(deadlineS, minDuration, ticket);
      }, [&](uint64_t enter, uint64_t end) {
        if (auto* trace = m_wctx->presenter->trace())
          trace->returned(m_wctx->frameId, enter, end);
        if (!m_traceStart)
          m_traceStart = m_traceLast = enter;
        if (end - m_traceLast >= 1000000000ull) {
          m_traceLast = end;
          LogScreen(double(end - m_traceStart) / 1e9);
        }
      });
      if (capped)
        m_capUntilNs = m_capCadence.next(clockNs(), m_capPlan.intervalNs, m_device->appProfile().lowSpin);
      else if (!minDuration)
        m_fpsLimiter.delay();
      return D3D_OK;
    } catch (const DxvkError& e) {
      Logger::err(e.message());
#ifdef _WIN32
      return PresentImageGDI(m_window);
#else
      return D3DERR_DEVICEREMOVED;
#endif
    }
  }

#ifdef _WIN32
  #define DCX_USESTYLE 0x00010000

  HRESULT D3D9SwapChainEx::PresentImageGDI(HWND Window) {
    m_overlayBreak = true;
    m_parent->EndFrame(nullptr);
    m_parent->Flush(stats::FlushOrigin::Present);

    if (!std::exchange(m_warnedAboutGDIFallback, true))
      Logger::warn("Using GDI for swapchain presentation. This will impact performance.");

    HDC hDC;
    HRESULT result = m_backBuffers[0]->GetDC(&hDC);
    if (result) {
      Logger::err("D3D9SwapChainEx::BlitGDI Surface GetDC failed");
      return D3DERR_DEVICEREMOVED;
    }

    HDC dstDC = GetDCEx(Window, 0, DCX_CACHE | DCX_USESTYLE);
    if (!dstDC) {
      Logger::err("D3D9SwapChainEx::BlitGDI: GetDCEx failed");
      m_backBuffers[0]->ReleaseDC(hDC);
      return D3DERR_DEVICEREMOVED;
    }

    bool success = StretchBlt(dstDC, m_dstRect.left, m_dstRect.top, m_dstRect.right - m_dstRect.left,
            m_dstRect.bottom - m_dstRect.top, hDC, m_srcRect.left, m_srcRect.top,
            m_srcRect.right - m_srcRect.left, m_srcRect.bottom - m_srcRect.top, SRCCOPY);

    m_backBuffers[0]->ReleaseDC(hDC);
    ReleaseDC(Window, dstDC);

    if (!success) {
      Logger::err("D3D9SwapChainEx::BlitGDI: StretchBlt failed");
      return D3DERR_DEVICEREMOVED;
    }

    return S_OK;
  }
#endif

  HRESULT STDMETHODCALLTYPE D3D9SwapChainEx::GetFrontBufferData(IDirect3DSurface9* pDestSurface) {
    D3D9DeviceLock lock = m_parent->LockDevice();

    D3D9Surface* dst = static_cast<D3D9Surface*>(pDestSurface);

    if (unlikely(dst == nullptr))
      return D3DERR_INVALIDCALL;

    D3D9CommonTexture* dstTexInfo = dst->GetCommonTexture();

    if (unlikely(dstTexInfo->Desc()->Pool != D3DPOOL_SYSTEMMEM && dstTexInfo->Desc()->Pool != D3DPOOL_SCRATCH))
      return D3DERR_INVALIDCALL;

    if (unlikely(m_parent->IsDeviceLost()))
      return D3DERR_DEVICELOST;

    static bool s_errorShown = false;
    if (!std::exchange(s_errorShown, true))
      Logger::warn("D3D9SwapChainEx::GetFrontBufferData: PHASE-E stub (no readback)");

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9SwapChainEx::GetBackBuffer(
          UINT                iBackBuffer,
          D3DBACKBUFFER_TYPE  Type,
          IDirect3DSurface9** ppBackBuffer) {
    D3D9DeviceLock lock = m_parent->LockDevice();

    if (unlikely(ppBackBuffer == nullptr))
      return D3DERR_INVALIDCALL;

    if (unlikely(iBackBuffer >= m_presentParams.BackBufferCount)) {
      Logger::err(str::format("D3D9: GetBackBuffer: Invalid back buffer index: ", iBackBuffer));
      return D3DERR_INVALIDCALL;
    }

    if (m_backBuffers.empty()) {
      *ppBackBuffer = nullptr;
      return D3D_OK;
    }

    *ppBackBuffer = ref(m_backBuffers[iBackBuffer].ptr());
    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9SwapChainEx::GetRasterStatus(D3DRASTER_STATUS* pRasterStatus) {
    constexpr uint32_t vBlankLineCount = 20;

    if (unlikely(pRasterStatus == nullptr))
      return D3DERR_INVALIDCALL;

    D3DDISPLAYMODEEX mode;
    mode.Size = sizeof(mode);
    if (FAILED(this->GetDisplayModeEx(&mode, nullptr)))
      return D3DERR_INVALIDCALL;

    uint32_t scanLineCount = mode.Height + vBlankLineCount;

    auto nowUs = std::chrono::time_point_cast<std::chrono::microseconds>(
      dxvk::high_resolution_clock::now())
      .time_since_epoch();

    auto frametimeUs = std::chrono::microseconds(1000000u / mode.RefreshRate);
    auto scanLineUs  = frametimeUs / scanLineCount;

    pRasterStatus->ScanLine = (nowUs % frametimeUs) / scanLineUs;
    pRasterStatus->InVBlank = pRasterStatus->ScanLine >= mode.Height;

    if (pRasterStatus->InVBlank)
      pRasterStatus->ScanLine = 0;

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9SwapChainEx::GetDisplayMode(D3DDISPLAYMODE* pMode) {
    if (unlikely(pMode == nullptr))
      return D3DERR_INVALIDCALL;

    *pMode = D3DDISPLAYMODE();

    D3DDISPLAYMODEEX mode;
    mode.Size = sizeof(mode);
    HRESULT hr = this->GetDisplayModeEx(&mode, nullptr);

    if (FAILED(hr))
      return hr;

    pMode->Width       = mode.Width;
    pMode->Height      = mode.Height;
    pMode->Format      = mode.Format;
    pMode->RefreshRate = mode.RefreshRate;

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9SwapChainEx::GetPresentParameters(D3DPRESENT_PARAMETERS* pPresentationParameters) {
    if (unlikely(pPresentationParameters == nullptr))
      return D3DERR_INVALIDCALL;

    *pPresentationParameters = m_presentParams;

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9SwapChainEx::GetLastPresentCount(UINT* pLastPresentCount) {
    static bool s_errorShown = false;

    if (!std::exchange(s_errorShown, true))
      Logger::warn("D3D9SwapChainEx::GetLastPresentCount: Stub");

    if (likely(pLastPresentCount != nullptr))
      *pLastPresentCount = 0;

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9SwapChainEx::GetPresentStats(D3DPRESENTSTATS* pPresentationStatistics) {
    static bool s_errorShown = false;

    if (!std::exchange(s_errorShown, true))
      Logger::warn("D3D9SwapChainEx::GetPresentStats: Stub");

    if (likely(pPresentationStatistics != nullptr)) {
      D3DPRESENTSTATS presentationStatistics = { };
      *pPresentationStatistics = presentationStatistics;
    }

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9SwapChainEx::GetDisplayModeEx(D3DDISPLAYMODEEX* pMode, D3DDISPLAYROTATION* pRotation) {
    if (unlikely(pMode == nullptr && pRotation == nullptr))
      return D3DERR_INVALIDCALL;

    if (pRotation != nullptr)
      *pRotation = D3DDISPLAYROTATION_IDENTITY;

    if (pMode != nullptr) {
      if (unlikely(pMode->Size != sizeof(D3DDISPLAYMODEEX)))
        return D3DERR_INVALIDCALL;

      wsi::WsiMode devMode = { };

      if (!wsi::getCurrentDisplayMode(wsi::getDefaultMonitor(), &devMode)) {
        Logger::err("D3D9SwapChainEx::GetDisplayModeEx: Failed to enum display settings");
        return D3DERR_INVALIDCALL;
      }

      *pMode = ConvertDisplayMode(devMode);
    }

    return D3D_OK;
  }


  HRESULT D3D9SwapChainEx::Reset(
          D3DPRESENT_PARAMETERS* pPresentParams,
          D3DDISPLAYMODEEX*      pFullscreenDisplayMode) {
    D3D9DeviceLock lock = m_parent->LockDevice();

    if (m_frameLead)
      m_frameLead->reset();

    HRESULT hr = D3D_OK;
    m_screenInfoCadence.restart();

    this->NormalizePresentParameters(pPresentParams);

    bool changeFullscreen = m_presentParams.Windowed != pPresentParams->Windowed;

    if (pPresentParams->Windowed) {
      if (changeFullscreen)
        this->LeaveFullscreenMode();
    }
    else {
      m_parent->NotifyFullscreen(m_window, true);

      if (changeFullscreen) {
        hr = this->EnterFullscreenMode(pPresentParams, pFullscreenDisplayMode);
        if (FAILED(hr))
          return hr;
      }

      if (!changeFullscreen) {
        RECT rect = { };
        wsi::getDesktopCoordinates(m_monitor, &rect);

        ::SetWindowPos(m_window, HWND_TOP,
          rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
          SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_SHOWWINDOW);
      }
    }

    m_presentParams = *pPresentParams;

    if (changeFullscreen)
      SetGammaRamp(0, &m_ramp);

    Logger::info("D9MT-RESET: UpdatePresentParameters...");
    UpdatePresentParameters();

    Logger::info("D9MT-RESET: CreateBackBuffers...");
    hr = CreateBackBuffers(m_presentParams.BackBufferCount, m_presentParams.Flags);
    if (FAILED(hr))
      return hr;

    m_overlayBreak = true;
    m_firstPresentAfterReset = true;
    Logger::info("D9MT-RESET: done");
    return D3D_OK;
  }


  HRESULT D3D9SwapChainEx::WaitForVBlank() {
    static bool s_errorShown = false;

    if (!std::exchange(s_errorShown, true))
      Logger::warn("D3D9SwapChainEx::WaitForVBlank: Stub");

    return D3D_OK;
  }

  static bool validateGammaRamp(const WORD (&ramp)[256]) {
    if (ramp[0] >= ramp[std::size(ramp) - 1]) {
      Logger::warn("validateGammaRamp: ramp inverted or flat");
      return false;
    }

    for (size_t i = 1; i < std::size(ramp); i++) {
      if (ramp[i] < ramp[i - 1]) {
        Logger::warn("validateGammaRamp: ramp not monotonically increasing");
        return false;
      }
      if (ramp[i] - ramp[i - 1] >= UINT16_MAX / 2) {
        Logger::warn("validateGammaRamp: huuuge jump");
        return false;
      }
    }

    return true;
  }


  void    D3D9SwapChainEx::SetGammaRamp(
            DWORD         Flags,
      const D3DGAMMARAMP* pRamp) {
    D3D9DeviceLock lock = m_parent->LockDevice();

    if (unlikely(pRamp == nullptr))
      return;

    if (unlikely(!validateGammaRamp(pRamp->red)
              && !validateGammaRamp(pRamp->blue)
              && !validateGammaRamp(pRamp->green)))
      return;

    m_ramp = *pRamp;

    static bool s_rampLogged = false;
    if (unlikely(!s_rampLogged)) {
      for (uint32_t i = 0; i < NumControlPoints; i++) {
        const WORD identity = MapGammaControlPoint(float(i) / float(NumControlPoints - 1));
        if (pRamp->red[i] != identity || pRamp->green[i] != identity || pRamp->blue[i] != identity) {
          s_rampLogged = true;
          Logger::warn(str::format("D3D9SwapChainEx::SetGammaRamp: non-identity ramp ignored (not applied at present), i=", i,
            " r/g/b=", pRamp->red[i], "/", pRamp->green[i], "/", pRamp->blue[i], " identity=", identity));
          break;
        }
      }
    }
  }


  void    D3D9SwapChainEx::GetGammaRamp(D3DGAMMARAMP* pRamp) {
    D3D9DeviceLock lock = m_parent->LockDevice();

    if (likely(pRamp != nullptr))
      *pRamp = m_ramp;
  }


  void    D3D9SwapChainEx::Invalidate(HWND hWindow) {
    if (!hWindow)
      hWindow = m_parent->GetWindow();

    auto entry = m_presenters.find(hWindow);

    if (entry != m_presenters.end()) {
      if (entry->second.presenter) {
        entry->second.presenter = nullptr;

        if (m_presentParams.hDeviceWindow == hWindow)
          DestroyLatencyTracker();
      }

      if (m_wctx == &entry->second)
        m_wctx = nullptr;

      m_presenters.erase(entry);
    }
  }


  void D3D9SwapChainEx::SetCursorTexture(UINT Width, UINT Height, uint8_t* pCursorBitmap) {
    (void)Width; (void)Height; (void)pCursorBitmap;
  }


  void D3D9SwapChainEx::SetCursorPosition(int32_t X, int32_t Y, UINT Width, UINT Height) {
    (void)X; (void)Y; (void)Width; (void)Height;
  }


  HRESULT D3D9SwapChainEx::SetDialogBoxMode(bool bEnableDialogs) {
    return D3D_OK;
  }


  D3D9Surface* D3D9SwapChainEx::GetBackBuffer(UINT iBackBuffer) {
    if (iBackBuffer >= m_presentParams.BackBufferCount)
      return nullptr;

    return m_backBuffers[iBackBuffer].ptr();
  }


  void D3D9SwapChainEx::NormalizePresentParameters(D3DPRESENT_PARAMETERS* pPresentParams) {
    if (pPresentParams->hDeviceWindow == nullptr)
      pPresentParams->hDeviceWindow    = m_parent->GetWindow();

    pPresentParams->BackBufferCount    = std::max(pPresentParams->BackBufferCount, 1u);

    if (pPresentParams->Windowed) {
      wsi::getWindowSize(pPresentParams->hDeviceWindow,
        pPresentParams->BackBufferWidth  ? nullptr : &pPresentParams->BackBufferWidth,
        pPresentParams->BackBufferHeight ? nullptr : &pPresentParams->BackBufferHeight);
    }
    else {
      wsi::getMonitorClientSize(wsi::getDefaultMonitor(),
        pPresentParams->BackBufferWidth  ? nullptr : &pPresentParams->BackBufferWidth,
        pPresentParams->BackBufferHeight ? nullptr : &pPresentParams->BackBufferHeight);
    }

    if (pPresentParams->BackBufferFormat == D3DFMT_UNKNOWN)
      pPresentParams->BackBufferFormat = D3DFMT_X8R8G8B8;

    if (env::getEnvVar("DXVK_FORCE_WINDOWED") == "1")
      pPresentParams->Windowed         = TRUE;
  }


  bool D3D9SwapChainEx::PresenterState(uint64_t* vis, bool* stalled) const {
    if (m_wctx == nullptr || m_wctx->presenter == nullptr)
      return false;
    *vis     = m_wctx->presenter->lastVisibility();
    *stalled = m_wctx->presenter->isDrawableStalled();
    return true;
  }


  void D3D9SwapChainEx::LogScreen(double t) {
    if (m_wctx == nullptr || m_wctx->presenter == nullptr)
      return;
    const Rc<MtlPresenter>& presenter = m_wctx->presenter;
    // another window's presenter (cached per HWND: A -> B -> A) or a new device: the counts
    // are each stream's own; only the interval chain breaks at the switch
    if (m_screenWindow.bindStream(presenter->screenStreamId()))
      m_screenInfo.clear();

    // The bridge's ring holds 1024 records: a few drains a second at most
    MtlPresentedRecord recs[256];
    uint64_t pending = 0u, lostNew = 0u;
    for (uint32_t round = 0u; round < 8u; round++) {
      const uint32_t n = presenter->drainPresented(recs, 256u, &pending, &lostNew);
      if (auto* trace = presenter->trace())
        m_screenWindow.traceBatch(*trace, recs, n, lostNew);
      if (auto* delivery = presenter->delivery())
        delivery->retire(recs, n, lostNew);
      m_screenWindow.addLost(lostNew);
      for (uint32_t i = 0u; i < n; i++)
        m_screenWindow.add({ recs[i].seq, recs[i].submitS, recs[i].presentedS });
      if (n < 256u)
        break;
    }

    LogScreenInfo(presenter, false);
    // an unknown display mode: judged against 60 Hz, printed as "?" (take)
    const double hz = screen::hzKnown(m_displayRefreshRate) ? m_displayRefreshRate : 60.0;
    if (auto* trace = presenter->trace())
      Logger::warn(m_screenWindow.takeTrace(t, pending, trace->takeOverflow()));
    Logger::warn(m_screenWindow.take(t, m_displayRefreshRate,
      screen::requestedMs(m_screenInterval, m_screenCapMs, 1e3 / hz), pending));
    if (auto* delivery = presenter->delivery())
      Logger::warn(delivery->take(t, presenter->completedSerial()));
  }


  void D3D9SwapChainEx::LogScreenInfo(const Rc<MtlPresenter>& presenter, bool cadence) {
    // never blocks: the values AppKit published last (d3d9_screen.h, InfoCadence)
    const MtlScreenState st = m_device->appProfile().promotion ? m_pacingScreen : presenter->screenState();
    if (cadence && !m_screenInfoCadence.mayWrite(st.windowValid && st.screenMaxFps > 0.0))
      return;
    screen::Info info;
    info.displaySync   = st.displaySync;
    info.drawables     = st.drawables;
    info.interval      = m_screenInterval;
    info.capMs         = m_screenCapMs;
    info.hz            = m_displayRefreshRate;
    info.screenValid   = st.windowValid;
    info.nsFullscreen  = st.fullscreen;
    info.screenMaxFps  = st.screenMaxFps;
    info.minIntervalMs = st.minIntervalS * 1e3;
    info.maxIntervalMs = st.maxIntervalS * 1e3;
    info.d3dWindowed   = m_presentParams.Windowed != FALSE;
    static const bool s_forceComposited = env::getEnvVar("D9MT_FORCE_COMPOSITED") == "1";
    info.forceComposited = s_forceComposited;
    std::string infoLine = screen::formatInfo(info);
    if (infoLine != m_screenInfo) {
      Logger::warn(infoLine);
      m_screenInfo = std::move(infoLine);
    }
  }


  void D3D9SwapChainEx::PresentImage(double DeadlineS, double MinDuration, uint64_t& ticket) {
    Rc<MtlTexture>     swapImage     = m_backBuffers[0]->GetCommonTexture()->GetImage();
    Rc<MtlTextureView> swapImageView = m_backBuffers[0]->GetCommonTexture()->GetSampleView(false);

    Rc<MtlTexture>     resolveImage;
    Rc<MtlTextureView> resolveView;
    if (m_resolveBuffer != nullptr) {
      resolveImage = m_resolveBuffer->GetCommonTexture()->GetImage();
      resolveView  = m_resolveBuffer->GetCommonTexture()->GetSampleView(false);
    }

    const bool eligible = present::eligible(m_csPresentFolded != nullptr,
      m_firstPresentAfterReset, m_hiddenSince != high_resolution_clock::time_point(), m_partialCopy,
      m_srcRect, m_dstRect, resolveImage, swapImage);
    auto folded = eligible ? m_csPresentFolded : nullptr;
    present::finishFrame(m_parent, m_latencyTracker, folded, m_wctx->presenter,
      resolveImage, swapImage, [this] (auto command) { m_parent->EmitCs<false>(std::move(command)); });
    m_firstPresentAfterReset = false;

    m_wctx->frameId += 1;

    // D9MT_PROFILE (SCREEN line): back on a presenter after another window's (A -> B -> A): its
    // stream gets a break marker before the next present, so no interval spans the switch
    bool screenBreak = false;
    if (unlikely(m_screenEnabled) && m_wctx->presenter != nullptr) {
      const uint64_t id = m_wctx->presenter->screenStreamId();
      screenBreak = m_screenPresentId != 0u && id != m_screenPresentId;
      m_screenPresentId = id;
    }

    // The present (blit/signal/present/release) runs on the CS thread, which
    // takes the drawable from the presenter's acquirer thread with a bounded
    // wait (one drawable in flight at most: acquiring ahead on the producer
    // thread let drawables exceed maximumDrawableCount(3), deadlocking both
    // threads).
    auto presentFrame = [
      cPresenter    = m_wctx->presenter,
      cSrcView      = swapImageView,
      cSrcImage     = swapImage,
      cResolveView  = resolveView,
      cResolveImage = resolveImage,
      cFolded       = std::move(folded),
      cManaged      = m_wctx->presenter->managedHost(),
      cTarget       = m_wctx->presenter->traceTarget(),
      cFullFrame    = !m_partialCopy && swapImage && present::fullExtent(m_srcRect, swapImage->info().extent),
      cDevice       = m_device,
      cFrameId      = m_wctx->frameId,
      cParamsW      = uint32_t(m_presentParams.BackBufferWidth),
      cParamsH      = uint32_t(m_presentParams.BackBufferHeight),
      cSignal       = m_wctx->frameLatencySignal,
      cMinDuration  = MinDuration,
      cDeadlineS    = DeadlineS,
      cOverlay      = m_overlay,
      cBreak        = m_overlay && std::exchange(m_overlayBreak, false),
      cScreenBreak  = screenBreak
    ] (MtlContext* ctx) -> uint64_t {
      const uint64_t start = cOverlay ? clockNs() : 0;
      if (unlikely(cBreak))
        cOverlay->reset();
      auto* trace = cPresenter->trace();
      if (unlikely(trace != nullptr))
        trace->dequeue(cFrameId, screen::PresentTrace::now());
      if (unlikely(cScreenBreak))
        cPresenter->markScreenBreak();
      present::resolveAfterFlush(ctx, cFolded, cResolveImage, cSrcImage);
      const Rc<MtlTexture>&     cPresentImage = cResolveImage != nullptr ? cResolveImage : cSrcImage;
      const Rc<MtlTextureView>& cPresentView  = cResolveView  != nullptr ? cResolveView  : cSrcView;

      DumpBackbufferIfRequested(ctx, cDevice, cPresentImage, cParamsW, cParamsH);

      if (!cPresenter->isVisible()) {
        if (unlikely(trace != nullptr))
          trace->skipped(true);
        if (auto* delivery = cPresenter->delivery(); unlikely(delivery != nullptr))
          delivery->skipped(screen::Skip::Hidden);
        if (unlikely(hitch::g_enabled || trace))
          cPresenter->markScreenBreak();
        if (unlikely(cOverlay != nullptr))
          cOverlay->reset();
        ctx->flushCommandList("present-skipped-not-visible", nullptr);
        cPresenter->signalFrameLatency(cFrameId);
        if (cSignal != nullptr)
          cSignal->signal(cFrameId);
        return 0;
      }

      const bool recovering = unlikely(cDeadlineS > 0.0) && cPresenter->isDrawableStalled();
      MtlAcquiredDrawable cDrawable = cPresenter->acquireNextImage(cFrameId);
      if (!cDrawable.valid) {
        if (unlikely(trace != nullptr))
          trace->skipped(false);
        if (unlikely(hitch::g_enabled || trace))
          cPresenter->markScreenBreak();
        if (unlikely(cOverlay != nullptr))
          cOverlay->reset();
        ctx->flushCommandList("present-skipped-no-drawable", nullptr);
        cPresenter->signalFrameLatency(cFrameId);
        if (cSignal != nullptr)
          cSignal->signal(cFrameId);
        return 0;
      }

      bool written = false;
      if (cPresentView != nullptr && cPresentView->image != nullptr && cDrawable.texture != nullptr) {
        const MtlSize src = cPresentView->image->extent;
        const MtlSize dst = cDrawable.texture->extent;
        const bool sameSize = src.width == dst.width && src.height == dst.height;
        const bool copy = backend::fx::copyAllowed(cDrawable.framebufferOnly,
          cPresentView->image->format, cDrawable.texture->format);
        MtlRect fit = { 0, 0, dst.width, dst.height };
        WMTFXStatus status = WMTFXInvalid;
        if (sameSize && copy) {
          written = src.width && src.height;
          MtlSize extent = { src.width, src.height, 1u };
          ctx->copyTexture(
            cDrawable.texture,     MtlSubresourceLayers{ }, MtlOrigin{ },
            cPresentView->image,   MtlSubresourceLayers{ }, MtlOrigin{ }, extent);
        } else if (cDrawable.view != nullptr) {
          if (!sameSize && cFullFrame) {
            if (cManaged)
              fit = backend::fx::computeFitRect(src.width, src.height, dst.width, dst.height);
            status = ctx->presentUpscale(cDrawable, cPresentImage, fit);
          }
          written = status == WMTFXSuccess;
          if (!written) {
            MtlOffset3D dstBox[2], srcBox[2];
            backend::fx::blitBoxes(fit, src.width, src.height, dstBox, srcBox);
            written = ctx->blitTextureView(cDrawable.view, dstBox, cPresentView, srcBox,
              sameSize ? MtlSamplerFilter::Nearest : MtlSamplerFilter::Linear,
              fit.width != dst.width || fit.height != dst.height);
          }
        } else if (copy) {
          MtlSize extent = {
            std::min(src.width,  dst.width  ? dst.width  : src.width),
            std::min(src.height, dst.height ? dst.height : src.height),
            1u };
          if (extent.width && extent.height) {
            written = true;
            ctx->copyTexture(
              cDrawable.texture,     MtlSubresourceLayers{ }, MtlOrigin{ },
              cPresentView->image,   MtlSubresourceLayers{ }, MtlOrigin{ }, extent);
          }
        }
        if (unlikely(cTarget && written))
          traceFx(*cTarget, src, dst, fit, cFullFrame, copy && (sameSize || !cDrawable.view), status);
      }
      if (unlikely(cOverlay != nullptr)) {
        if (written)
          ctx->drawOverlay(cDrawable, *cOverlay, start);
        else
          cOverlay->reset();
      }
      // No pre-commit waitForDrawable: waiting on a drawable the display
      // never releases would block the queue timeline forever.
      // D9MT_FPS_CAP at refresh / N: presentAfterMinimumDuration, so the frame is latched at
      // the N-th vsync after the previous one (visible windows only: presents are skipped
      // above while hidden, where a held drawable would never retire).
      cDrawable.sync.minDuration = cMinDuration;
      if (unlikely(cDeadlineS > 0.0) && !recovering && written)
        cDrawable.sync.deadlineS = cDeadlineS;
      cDrawable.sync.trace = trace;
      const uint64_t submitted = ctx->synchronizeWsi(cDrawable.sync);
      cPresenter->present(cDrawable);
      Logger::debug("D3D9: frame presented");

      cPresenter->signalFrameLatency(cFrameId);
      if (cSignal != nullptr)
        cSignal->signal(cFrameId);
      return submitted;
    };

    if (unlikely(ticket != 0)) {
      m_parent->EmitCs([lead = m_frameLead, ticket, presentFrame = std::move(presentFrame)] (MtlContext* ctx) {
        lead->resolve(ticket, presentFrame(ctx));
      });
      ticket = 0;
    } else {
      m_parent->EmitCs(std::move(presentFrame));
    }

    m_parent->FlushCsChunk();

    { hitch::Scope hs(m_parent->Hitch(), hitch::Latency);
      SyncFrameLatency();
    }

    (void)0;

    m_parent->m_dirty.set(D3D9DeviceDirtyFlag::Framebuffer);
  }


  Rc<MtlPresenter> D3D9SwapChainEx::CreatePresenter(HWND Window, Rc<sync::Signal> Signal) {
    (void)Signal;

    MtlPresenterDesc desc = { };
    desc.imageExtent = m_swapchainExtent;
    desc.imageFormat = GetSurfaceFormat();
    desc.imageCount  = m_presentParams.BackBufferCount + 1u;
    desc.vsync       = true;
    desc.presentTrace = m_presentTrace;
    desc.hwnd        = reinterpret_cast<intptr_t>(Window);

    return createMtlPresenter(m_device, desc);
  }


  void D3D9SwapChainEx::DestroyBackBuffers() {
    for (auto& backBuffer : m_backBuffers)
      backBuffer->ClearContainer();

    m_backBuffers.clear();

    if (m_resolveBuffer != nullptr) {
      m_resolveBuffer->ClearContainer();
      m_resolveBuffer = nullptr;
      m_csPresentFolded.reset();
    }
  }


  bool D3D9SwapChainEx::UpdateWindowCtx() {
    if (!m_window)
      return false;

    auto entry = m_presenters.find(m_window);

    if (entry == m_presenters.end()) {
      entry = m_presenters.emplace(
        std::piecewise_construct,
        std::forward_as_tuple(m_window),
        std::forward_as_tuple()).first;

      entry->second.frameLatencySignal = new sync::Fence(entry->second.frameId);
      entry->second.presenter = CreatePresenter(m_window, entry->second.frameLatencySignal);
    }

    m_wctx = &entry->second;
    return true;
  }


  HRESULT D3D9SwapChainEx::CreateBackBuffers(uint32_t NumBackBuffers, DWORD Flags) {
    DestroyBackBuffers();

    const uint32_t frontBufferCount = (SwapWithFrontBuffer() || m_parent->GetOptions()->extraFrontbuffer) ? 1 : 0;
    const uint32_t bufferCount = NumBackBuffers + frontBufferCount;

    m_backBuffers.reserve(bufferCount);

    D3D9_COMMON_TEXTURE_DESC desc;
    desc.Width              = std::max(m_presentParams.BackBufferWidth,  1u);
    desc.Height             = std::max(m_presentParams.BackBufferHeight, 1u);
    desc.Depth              = 1;
    desc.MipLevels          = 1;
    desc.ArraySize          = 1;
    desc.Format             = EnumerateFormat(m_presentParams.BackBufferFormat);
    desc.MultiSample        = m_presentParams.MultiSampleType;
    desc.MultisampleQuality = m_presentParams.MultiSampleQuality;
    desc.Pool               = D3DPOOL_DEFAULT;
    desc.Usage              = D3DUSAGE_RENDERTARGET;
    desc.Discard            = FALSE;
    desc.IsBackBuffer       = TRUE;
    desc.IsAttachmentOnly   = FALSE;
    desc.IsLockable         = true;
    if (unlikely(m_parent->GetOptions()->sceneScale
        && m_presentParams.MultiSampleType == D3DMULTISAMPLE_NONE
        && (desc.Format == D3D9Format::A8R8G8B8 || desc.Format == D3D9Format::X8R8G8B8)
        && backend::fx::computeSceneScaleDims(desc.Width, desc.Height, m_parent->GetOptions()->sceneScale).width != 0))
      desc.ImageUsage |= MtlTextureUsageShaderWrite;

    for (uint32_t i = 0; i < bufferCount; i++) {
      D3D9Surface* surface;
      try {
        surface = new D3D9Surface(m_parent, &desc, m_parent->IsExtended(), this, nullptr);
        m_parent->IncrementLosableCounter();
      } catch (const DxvkError& e) {
        DestroyBackBuffers();
        Logger::err(e.message());
        return D3DERR_OUTOFVIDEOMEMORY;
      }

      m_backBuffers.emplace_back(surface);
    }

    if (m_presentParams.MultiSampleType != D3DMULTISAMPLE_NONE) {
      D3D9_COMMON_TEXTURE_DESC resolveDesc = desc;
      resolveDesc.MultiSample        = D3DMULTISAMPLE_NONE;
      resolveDesc.MultisampleQuality = 0;
      resolveDesc.IsResolveTarget    = m_device->appProfile().presentFoldResolve;
      try {
        m_resolveBuffer = new D3D9Surface(m_parent, &resolveDesc, m_parent->IsExtended(), this, nullptr);
        if (resolveDesc.IsResolveTarget)
          m_csPresentFolded = std::make_shared<bool>(false);
        m_parent->IncrementLosableCounter();
      } catch (const DxvkError& e) {
        DestroyBackBuffers();
        Logger::err(e.message());
        return D3DERR_OUTOFVIDEOMEMORY;
      }
    }

    small_vector<Rc<MtlTexture>, 4> images;

    for (size_t i = 0; i < m_backBuffers.size(); i++)
      images.push_back(m_backBuffers[i]->GetCommonTexture()->GetImage());

    if (m_resolveBuffer != nullptr)
      images.push_back(m_resolveBuffer->GetCommonTexture()->GetImage());

    m_parent->InjectCs([
      cImages = std::move(images)
    ] (MtlContext* ctx) {
      for (size_t i = 0; i < cImages.size(); i++) {
        ctx->initImage(cImages[i]);
      }
    });

    return D3D_OK;
  }


  void D3D9SwapChainEx::InitRamp() {
    for (uint32_t i = 0; i < NumControlPoints; i++) {
      DWORD identity = DWORD(MapGammaControlPoint(float(i) / float(NumControlPoints - 1)));

      m_ramp.red[i]   = identity;
      m_ramp.green[i] = identity;
      m_ramp.blue[i]  = identity;
    }
  }


  void D3D9SwapChainEx::DestroyLatencyTracker() {
    if (!m_latencyTracker)
      return;

    m_parent->InjectCs([
      cTracker = std::move(m_latencyTracker)
    ] (MtlContext* ctx) {
      ctx->endLatencyTracking(cTracker);
    });
  }


  void D3D9SwapChainEx::UpdateTargetFrameRate(uint32_t SyncInterval) {
    double frameRate = double(m_parent->GetOptions()->maxFrameRate);

    if (frameRate != -1.0) {
      if (frameRate == 0.0 && SyncInterval) {
        bool engageLimiter = SyncInterval > 1u || m_monitor;

        if (engageLimiter)
          frameRate = -m_displayRefreshRate / double(SyncInterval);
      }

      m_targetFrameRate = frameRate;
    }

    if (!m_presentParams.Windowed && m_presentParams.FullScreen_RefreshRateInHz) {
      double requested = double(m_presentParams.FullScreen_RefreshRateInHz);
      m_targetFrameRate = requested;

      // With vsync on a display that refreshes no faster than the requested mode, presentation
      // already runs at that rate. A hard limit of exactly one refresh interval on top only
      // beats against vsync: a frame the limiter wakes a hair late misses its refresh, the
      // following frames are timed from that one, and presentation latches at half rate until
      // timing noise tips it back (60 Hz displays: long runs of 33 ms frames after a hitch).
      // Keep the limiter as a fallback that engages only if frames do come faster than the
      // requested rate, as for the display refresh above.
      if (SyncInterval && m_displayRefreshRate > 0.0 && m_displayRefreshRate <= requested * 1.01)
        m_targetFrameRate = -requested / double(SyncInterval);
    }

    if (m_parent->GetOptions()->maxFrameRate > 0)
      m_targetFrameRate = double(m_parent->GetOptions()->maxFrameRate);

    m_fpsLimiter.setTargetFrameRate(m_targetFrameRate, GetActualFrameLatency());
  }


  bool D3D9SwapChainEx::UpdateFrameCap(uint32_t SyncInterval) {
    const FrameCapEnv& e = frameCapEnv();
    if (!e.fps)
      return false;

    const framecap::Plan plan = framecap::plan(e.fps, m_displayRefreshRate, SyncInterval, e.align);

    if (!m_capPlanned || plan != m_capPlan) {
      uint32_t dropped = 0u;
      if (m_capLog.allow(&dropped)) {
        Logger::warn(str::format("D9MT: ", wallClockStamp(), " ",
          framecap::describe(plan, m_displayRefreshRate),
          dropped ? str::format(" [", dropped, " earlier lines suppressed]") : std::string()));
      }
      m_capPlan    = plan;
      m_capPlanned = true;
    }

    return plan.mode != framecap::Mode::Off;
  }


  double D3D9SwapChainEx::GetPresentMinimumDuration(uint32_t SyncInterval) const {
    double refresh = m_targetFrameRate > 0.0
      ? m_targetFrameRate
      : m_displayRefreshRate;

    if (!SyncInterval || refresh < 20.0 || refresh > 1000.0)
      return 0.0;

    double duration = double(SyncInterval) / refresh;

    static bool s_logged = false;
    if (!s_logged) {
      s_logged = true;
      Logger::info(str::format("D3D9: present pacing ", duration * 1000.0,
        "ms (target ", refresh, "Hz, interval ", SyncInterval, ")"));
    }

    return duration;
  }


  void D3D9SwapChainEx::SyncFrameLatency() {
    m_wctx->frameLatencySignal->wait(m_wctx->frameId - GetActualFrameLatency());
  }

  uint32_t D3D9SwapChainEx::GetActualFrameLatency() {
    uint32_t maxFrameLatency = m_parent->GetFrameLatency();

    if (m_frameLatencyCap)
      maxFrameLatency = std::min(maxFrameLatency, m_frameLatencyCap);

    maxFrameLatency = std::min(maxFrameLatency, m_presentParams.BackBufferCount + 1);
    return maxFrameLatency;
  }


  MtlFormat D3D9SwapChainEx::GetSurfaceFormat() {
    D3D9Format format = EnumerateFormat(m_presentParams.BackBufferFormat);

    switch (format) {
      default:
        Logger::warn(str::format("D3D9SwapChainEx: Unexpected format: ", format));
        [[fallthrough]];

      case D3D9Format::A8R8G8B8:
      case D3D9Format::X8R8G8B8:
        return MtlFormat::BGRA8Unorm;

      case D3D9Format::A8B8G8R8:
      case D3D9Format::X8B8G8R8:
        return MtlFormat::RGBA8Unorm;

      case D3D9Format::A2R10G10B10:
        return MtlFormat::BGR10A2Unorm;

      case D3D9Format::A2B10G10R10:
        return MtlFormat::RGB10A2Unorm;

      case D3D9Format::R5G6B5:
        return MtlFormat::B5G6R5Unorm;

      case D3D9Format::A16B16G16R16F: {
        if (!m_parent->HasFormatsUnlocked()) {
          Logger::warn(str::format("D3D9SwapChainEx: Unexpected format: ", format));
          return MtlFormat::BGRA8Unorm;
        }

        return MtlFormat::RGBA16Float;
      }
    }
  }


  void D3D9SwapChainEx::UpdateWindowedRefreshRate() {
    if (!m_displayRefreshRateDirty || m_monitor)
      return;

    m_displayRefreshRate = 0.0;
    m_displayRefreshRateDirty = false;

    HMONITOR monitor = wsi::getWindowMonitor(m_window);

    if (!monitor)
      return;

    wsi::WsiMode mode = { };

    if (!wsi::getCurrentDisplayMode(monitor, &mode))
      return;

    if (mode.refreshRate.denominator) {
      m_displayRefreshRate = double(mode.refreshRate.numerator)
                           / double(mode.refreshRate.denominator);
    }
  }


  HRESULT D3D9SwapChainEx::EnterFullscreenMode(
          D3DPRESENT_PARAMETERS* pPresentParams,
    const D3DDISPLAYMODEEX*      pFullscreenDisplayMode) {
    m_monitor = wsi::getDefaultMonitor();

    RECT rect = { };
    wsi::getDesktopCoordinates(m_monitor, &rect);

    wsi::saveWindowState(m_window, &m_windowState, true);

    if (m_fullscreenWindow != m_window) {
      m_fullscreenWindow   = m_window;
      m_savedWindowStyle   = ::GetWindowLongW(m_window, GWL_STYLE);
      m_savedWindowExStyle = ::GetWindowLongW(m_window, GWL_EXSTYLE);

      LONG style   = (m_savedWindowStyle | WS_POPUP | WS_SYSMENU)
                   & ~(WS_CAPTION | WS_THICKFRAME);
      LONG exStyle = m_savedWindowExStyle & ~(WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE);

      ::SetWindowLongW(m_window, GWL_STYLE,   style);
      ::SetWindowLongW(m_window, GWL_EXSTYLE, exStyle);
    }

    ::SetWindowPos(m_window, HWND_TOP,
      rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
      SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_SHOWWINDOW);

    m_displayRefreshRateDirty = true;

    m_parent->NotifyFullscreen(m_window, true);

    return D3D_OK;
  }


  HRESULT D3D9SwapChainEx::LeaveFullscreenMode() {
    if (!wsi::isWindow(m_window))
      return D3DERR_INVALIDCALL;

    m_monitor = nullptr;

    if (m_fullscreenWindow == m_window) {
      LONG curStyle   = ::GetWindowLongW(m_window, GWL_STYLE)   & WS_VISIBLE;
      LONG curExStyle = ::GetWindowLongW(m_window, GWL_EXSTYLE) & WS_EX_TOPMOST;

      ::SetWindowLongW(m_window, GWL_STYLE,
        (m_savedWindowStyle   & ~WS_VISIBLE)     | curStyle);
      ::SetWindowLongW(m_window, GWL_EXSTYLE,
        (m_savedWindowExStyle & ~WS_EX_TOPMOST)  | curExStyle);

      ::SetWindowPos(m_window, nullptr, 0, 0, 0, 0,
        SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_NOZORDER |
        SWP_NOMOVE | SWP_NOSIZE);

      m_fullscreenWindow = nullptr;
    }

    wsi::restoreWindowState(m_window, &m_windowState, false);

    m_parent->NotifyFullscreen(m_window, false);

    return D3D_OK;
  }


  HRESULT D3D9SwapChainEx::ChangeDisplayMode(
          D3DPRESENT_PARAMETERS* pPresentParams,
    const D3DDISPLAYMODEEX*      pFullscreenDisplayMode) {
    D3DDISPLAYMODEEX mode;

    if (pFullscreenDisplayMode) {
      mode = *pFullscreenDisplayMode;
    } else {
      mode.Width            = pPresentParams->BackBufferWidth;
      mode.Height           = pPresentParams->BackBufferHeight;
      mode.Format           = pPresentParams->BackBufferFormat;
      mode.RefreshRate      = pPresentParams->FullScreen_RefreshRateInHz;
      mode.ScanLineOrdering = D3DSCANLINEORDERING_PROGRESSIVE;
      mode.Size             = sizeof(D3DDISPLAYMODEEX);
    }

    wsi::WsiMode wsiMode = ConvertDisplayMode(mode);

    HMONITOR monitor = wsi::getDefaultMonitor();

    if (!wsi::setWindowMode(monitor, m_window, &m_windowState, wsiMode))
      return D3DERR_NOTAVAILABLE;

    m_displayRefreshRate = 0.0;

    if (wsi::getCurrentDisplayMode(monitor, &wsiMode)) {
      m_displayRefreshRate = double(wsiMode.refreshRate.numerator)
                           / double(wsiMode.refreshRate.denominator);
    }

    m_displayRefreshRateDirty = false;
    return D3D_OK;
  }


  HRESULT D3D9SwapChainEx::RestoreDisplayMode(HMONITOR hMonitor) {
    if (hMonitor == nullptr)
      return D3DERR_INVALIDCALL;

    if (!wsi::restoreDisplayMode())
      return D3DERR_NOTAVAILABLE;

    m_displayRefreshRateDirty = true;
    return D3D_OK;
  }

  void D3D9SwapChainEx::UpdatePresentRegion(const RECT* pSourceRect, const RECT* pDestRect) {
    const bool isWindowed = m_presentParams.Windowed;

    if (pSourceRect == nullptr || !isWindowed) {
      m_srcRect.top    = 0;
      m_srcRect.left   = 0;
      m_srcRect.right  = m_presentParams.BackBufferWidth;
      m_srcRect.bottom = m_presentParams.BackBufferHeight;
    }
    else
      m_srcRect = *pSourceRect;


    UINT width, height;
    wsi::getWindowSize(m_window, &width, &height);

    RECT dstRect;
    if (pDestRect == nullptr || !isWindowed) {
      dstRect.top    = 0;
      dstRect.left   = 0;
      dstRect.right  = LONG(width);
      dstRect.bottom = LONG(height);
    }
    else
      dstRect = *pDestRect;

    m_partialCopy =
       dstRect.left != 0
    || dstRect.top != 0
    || dstRect.right  - dstRect.left != LONG(width)
    || dstRect.bottom - dstRect.top  != LONG(height);

    m_swapchainExtent = { width, height };
    m_dstRect = dstRect;
  }

  void D3D9SwapChainEx::UpdatePresentParameters() {
    if (m_wctx && m_wctx->presenter) {
      MtlExtent2D cur = m_wctx->presenter->getImageExtent();

      if (!(cur == m_swapchainExtent)) {
        MtlPresenterDesc desc = { };
        desc.imageExtent = m_swapchainExtent;
        desc.imageFormat = GetSurfaceFormat();
        desc.imageCount  = m_presentParams.BackBufferCount + 1u;
        desc.vsync       = true;
        m_wctx->presenter->recreate(desc);
      }
    }
  }

  MtlExtent2D D3D9SwapChainEx::GetPresentExtent() {
    return m_swapchainExtent;
  }


  std::string D3D9SwapChainEx::GetApiName() {
    if (this->GetParent()->Is9On12Device())
      return this->GetParent()->IsExtended() ? "D3D9On12Ex" : "D3D9On12";

    return this->GetParent()->IsD3D8Compatible() ? "D3D8" :
           this->GetParent()->IsExtended() ? "D3D9Ex" : "D3D9";
  }


  bool D3D9SwapChainEx::IsDeviceReset(D3D9WindowContext* wctx) {
    uint32_t counter = m_parent->GetResetCounter();

    if (counter == wctx->deviceResetCounter)
      return false;

    wctx->deviceResetCounter = counter;
    return true;
  }

}
