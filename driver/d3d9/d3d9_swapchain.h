#pragma once

#include "d3d9_device_child.h"
#include "d3d9_device.h"
#include "d3d9_format.h"
#include "d3d9_frame_cap.h"
#include "d3d9_frame_lead.h"
#include "d3d9_screen.h"

#include "../mtl/mtl_presenter.h"

#include "../util/sync/sync_signal.h"
#include "../util/util_fps_limiter.h"
#include "../util/util_log_limit.h"

#include "../wsi/wsi_window.h"
#include "../wsi/wsi_monitor.h"

#include <memory>
#include <vector>

namespace dxvk {

  class D3D9Surface;
  class D3D9SwapChainEx;

  struct D3D9WindowContext {
    Rc<MtlPresenter>               presenter;

    uint64_t                       frameId = D3D9DeviceEx::MaxFrameLatency;
    Rc<sync::Fence>                frameLatencySignal;

    uint32_t                       deviceResetCounter = 0u;
  };

  using D3D9SwapChainExBase = D3D9DeviceChild<IDirect3DSwapChain9Ex>;
  class D3D9SwapChainEx final : public D3D9SwapChainExBase {
    static constexpr uint32_t NumControlPoints = 256;

  public:

    D3D9SwapChainEx(
            D3D9DeviceEx*          pDevice,
            D3DPRESENT_PARAMETERS* pPresentParams,
      const D3DDISPLAYMODEEX*      pFullscreenDisplayMode,
            bool                   EnableLatencyTracking);

    ~D3D9SwapChainEx();

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject);

    HRESULT STDMETHODCALLTYPE Present(
      const RECT*    pSourceRect,
      const RECT*    pDestRect,
            HWND     hDestWindowOverride,
      const RGNDATA* pDirtyRegion,
            DWORD    dwFlags);

#ifdef _WIN32
    HRESULT PresentImageGDI(HWND Window);
#endif

    HRESULT STDMETHODCALLTYPE GetFrontBufferData(IDirect3DSurface9* pDestSurface);

    HRESULT STDMETHODCALLTYPE GetBackBuffer(
            UINT                iBackBuffer,
            D3DBACKBUFFER_TYPE  Type,
            IDirect3DSurface9** ppBackBuffer);

    HRESULT STDMETHODCALLTYPE GetRasterStatus(D3DRASTER_STATUS* pRasterStatus);

    HRESULT STDMETHODCALLTYPE GetDisplayMode(D3DDISPLAYMODE* pMode);

    HRESULT STDMETHODCALLTYPE GetPresentParameters(D3DPRESENT_PARAMETERS* pPresentationParameters);

    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* pLastPresentCount);

    HRESULT STDMETHODCALLTYPE GetPresentStats(D3DPRESENTSTATS* pPresentationStatistics);

    HRESULT STDMETHODCALLTYPE GetDisplayModeEx(D3DDISPLAYMODEEX* pMode, D3DDISPLAYROTATION* pRotation);

    HRESULT Reset(
            D3DPRESENT_PARAMETERS* pPresentParams,
            D3DDISPLAYMODEEX*      pFullscreenDisplayMode);

    HRESULT WaitForVBlank();

    void    SetGammaRamp(
            DWORD         Flags,
      const D3DGAMMARAMP* pRamp);

    void    GetGammaRamp(D3DGAMMARAMP* pRamp);

    void    Invalidate(HWND hWindow);

    void SetCursorTexture(UINT Width, UINT Height, uint8_t* pCursorBitmap);

    void SetCursorPosition(int32_t X, int32_t Y, UINT Width, UINT Height);

    HRESULT SetDialogBoxMode(bool bEnableDialogs);

    D3D9Surface* GetBackBuffer(UINT iBackBuffer);

    const D3DPRESENT_PARAMETERS* GetPresentParams() const { return &m_presentParams; }

    void SyncFrameLatency();

    void DestroyBackBuffers();

    bool UpdateWindowCtx();

    // D9MT_PROFILE: logs the SCREEN line for the second that ends now (and SCREEN-INFO first
    // and whenever it changes); `t` is PACE's t (d3d9_screen.h).
    void LogScreen(double t);
    void LogProfileScreen(double t) {
      if (!m_presentTrace)
        LogScreen(t);
    }

    // SCREEN-INFO (d3d9_screen.h): reads `presenter`'s screen state (never blocks) and writes
    // the line when it changed. `cadence`: Present's unprofiled call, which InfoCadence decides
    // to write or not; false: LogScreen's (the presenter it drained), which always may.
    void LogScreenInfo(const Rc<MtlPresenter>& presenter, bool cadence);

    // D9MT_PROFILE: the presenter's state for a HITCH line (lastVisibility, isDrawableStalled);
    // false without a presenter.
    bool PresenterState(uint64_t* vis, bool* stalled) const;

  private:

    enum BindingIds : uint32_t {
      Image = 0,
      Gamma = 1,
    };

    D3DPRESENT_PARAMETERS     m_presentParams;
    D3DGAMMARAMP              m_ramp;

    Rc<MtlDevice>             m_device;

    std::unordered_map<
      HWND,
      D3D9WindowContext>      m_presenters;

    D3D9WindowContext*        m_wctx = nullptr;

    std::vector<Com<D3D9Surface, false>> m_backBuffers;

    Com<D3D9Surface, false>   m_resolveBuffer;
    std::shared_ptr<bool>     m_csPresentFolded;

    RECT                      m_srcRect;
    RECT                      m_dstRect;
    MtlExtent2D               m_swapchainExtent = { 0u, 0u };
    bool                      m_partialCopy = false;
    std::shared_ptr<overlay::Display> m_overlay;
    bool                      m_overlayBreak = true;
    bool                      m_firstPresentAfterReset = false;

    uint32_t                  m_frameLatencyCap = 0;
    std::shared_ptr<FrameLead> m_frameLead;

    HWND                      m_window   = nullptr;
    HMONITOR                  m_monitor  = nullptr;

    wsi::DxvkWindowState      m_windowState;

    HWND                      m_fullscreenWindow   = nullptr;
    LONG                      m_savedWindowStyle   = 0;
    LONG                      m_savedWindowExStyle = 0;

    double                    m_targetFrameRate = 0.0;

    // Used instead of presentAfterMinimumDuration: Apple documents that API as
    // holding drawables longer than necessary, which is fatal here since a held
    // drawable never retires while the layer is uncomposited. (D9MT_FPS_CAP's
    // vsync-aligned mode uses it, for visible windows only.)
    FpsLimiter                m_fpsLimiter;

    double                    m_displayRefreshRate = 0.0;
    bool                      m_displayRefreshRateDirty = true;

    bool                      m_warnedAboutGDIFallback = false;

    bool                      m_latencyTracking = false;
    Rc<MtlLatencyTracker>     m_latencyTracker = nullptr;

    // Hidden/minimized windows skip the present, so vsync no longer paces the
    // game; Present() then sleeps (outside the device lock) to this cadence.
    // Also used at the display rate while presents are skipped transiently.
    struct PresentThrottle {
      uint32_t    fps    = 0u;       // 0 = no throttle
      const char* reason = nullptr;  // static string, for the log
    };

    uint32_t                  m_bgFps = 0u;
    const char*               m_bgReason = nullptr;
    high_resolution_clock::time_point m_bgDeadline = { };
    high_resolution_clock::time_point m_hiddenSince = { };
    LogLimiter                m_bgLog = { 20u, std::chrono::seconds(10) };

    // D9MT_FPS_CAP (d3d9_frame_cap.h): the plan for the current refresh rate and vsync, its
    // cadence, and the time Present() sleeps to after the frame (outside the device lock).
    framecap::Plan            m_capPlan;
    bool                      m_capPlanned = false;
    framecap::Cadence         m_capCadence;
    uint64_t                  m_capUntilNs = 0u;
    LogLimiter                m_capLog = { 20u, std::chrono::seconds(10) };

    // D9MT_PROFILE (LogScreen): the SCREEN window; the last SCREEN-INFO line, the cap's
    // minimum duration (ms, 0 = none) and the swap interval of the last Present (with or without
    // D9MT_PROFILE, LogScreenInfo), and without it the Presents that read for SCREEN-INFO
    bool                      m_presentTrace = false;
    bool                      m_screenEnabled = false;
    uint64_t                  m_traceStart = 0;
    uint64_t                  m_traceLast = 0;
    MtlScreenState            m_pacingScreen;
    screen::Window            m_screenWindow;
    screen::InfoCadence       m_screenInfoCadence;
    std::string               m_screenInfo;
    double                    m_screenCapMs = 0.0;
    uint32_t                  m_screenInterval = 1u;
    uint64_t                  m_screenPresentId = 0u; // the stream the last Present went to

    HRESULT PresentLocked(
      const RECT*    pSourceRect,
      const RECT*    pDestRect,
            HWND     hDestWindowOverride,
            DWORD    dwFlags,
            PresentThrottle& Throttle,
            uint64_t& ticket);

    high_resolution_clock::time_point UpdateBackgroundThrottle(const PresentThrottle& Throttle);

    void PresentImage(UINT PresentInterval, double MinDuration, uint64_t& ticket);

    // D9MT_FPS_CAP's plan for this Present (m_capPlan, logged when it changes); true if it
    // caps.
    bool UpdateFrameCap(uint32_t SyncInterval);

    Rc<MtlPresenter> CreatePresenter(
            HWND                Window,
            Rc<sync::Signal>    Signal);

    HRESULT CreateBackBuffers(
            uint32_t            NumBackBuffers,
            DWORD               Flags);

    void DestroyLatencyTracker();

    void InitRamp();

    void UpdateTargetFrameRate(uint32_t SyncInterval);

    double GetPresentMinimumDuration(uint32_t SyncInterval) const;

    uint32_t GetActualFrameLatency();

    MtlFormat GetSurfaceFormat();

    void NormalizePresentParameters(D3DPRESENT_PARAMETERS* pPresentParams);

    void UpdateWindowedRefreshRate();

    HRESULT EnterFullscreenMode(
            D3DPRESENT_PARAMETERS*  pPresentParams,
      const D3DDISPLAYMODEEX*       pFullscreenDisplayMode);

    HRESULT LeaveFullscreenMode();

    HRESULT ChangeDisplayMode(
            D3DPRESENT_PARAMETERS*  pPresentParams,
      const D3DDISPLAYMODEEX*       pFullscreenDisplayMode);

    HRESULT RestoreDisplayMode(HMONITOR hMonitor);

    void UpdatePresentRegion(const RECT* pSourceRect, const RECT* pDestRect);

    void UpdatePresentParameters();

    MtlExtent2D GetPresentExtent();

    std::string GetApiName();

    bool IsDeviceReset(D3D9WindowContext* wctx);

    const Com<D3D9Surface, false>& GetFrontBuffer() const {
      return m_backBuffers.back();
    }

    bool SwapWithFrontBuffer() const {
      if (m_presentParams.SwapEffect == D3DSWAPEFFECT_COPY)
        return false;

      // Empirically, DISCARD with 1 backbuffer in windowed mode behaves like
      // COPY: blit to the front buffer again instead of swapping buffers.
      if (m_presentParams.SwapEffect == D3DSWAPEFFECT_DISCARD && m_presentParams.BackBufferCount == 1 && m_presentParams.Windowed)
        return false;

      return true;
    }
  };

}
