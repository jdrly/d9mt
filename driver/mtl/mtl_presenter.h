#pragma once

#include <cstdint>

#include <memory>

#include "mtl_present_delivery.h"
#include "mtl_present_trace.h"
#include "mtl_types.h"
#include "mtl_resource.h"

#include "../util/rc/util_rc.h"
#include "../util/rc/util_rc_ptr.h"

namespace dxvk {

  class MtlDevice;

  struct MtlAcquiredDrawable {
    Rc<MtlTexture>  texture = nullptr;
    Rc<MtlTextureView> view = nullptr;
    MtlObjectHandle drawable = MtlNullHandle;
    MtlPresenterSync sync   = { };
    bool            framebufferOnly = true;
    bool            valid   = false;
  };

  // D9MT_PROFILE (SCREEN line, d9mt #153): when a tracked drawable reached the screen.
  struct MtlPresentedRecord {
    uint64_t seq        = 0u;
    double   submitS    = 0.0; // host time, s, when present was called
    double   presentedS = 0.0; // MTLDrawable.presentedTime; 0 = never shown
  };

  struct MtlScreenState {
    bool     displaySync   = true;
    uint32_t drawables     = 0u;  // CAMetalLayer.maximumDrawableCount
    bool     windowValid   = false;
    bool     fullscreen    = false;
    double   screenMaxFps  = 0.0;
    double   minIntervalS  = 0.0;
    double   maxIntervalS  = 0.0;
  };

  struct MtlPresenterDesc {
    MtlExtent2D imageExtent  = { };
    MtlFormat   imageFormat  = MtlFormat::BGRA8Unorm;
    bool        vsync        = true;
    bool        presentTrace = false;
    intptr_t    hwnd         = 0;
  };

  class MtlPresenter : public RcObject {

  public:

    bool managedHost() const { return m_managedHost; }
    const auto& traceTarget() const { return m_traceTarget; }

    screen::PresentTrace* trace() const { return m_trace.get(); }

    // Non-null with a presented-time stream only (DELIVERY line, mtl_present_delivery.h).
    screen::Delivery* delivery() const { return m_delivery.get(); }

    // The last submission serial the GPU has completed (DELIVERY line).
    virtual uint64_t completedSerial() { return 0u; }

    virtual ~MtlPresenter() { }

    virtual void recreate(const MtlPresenterDesc& desc) = 0;

    virtual void setSyncInterval(uint32_t syncInterval) = 0;

    // Must be called every Present: macdrv resizes the NSView asynchronously,
    // so a size latched at create/Reset goes stale for an unknown number of
    // frames, and sizing from the backbuffer instead of the live contentsScale
    // renders into the top-left quarter on Retina (scale 2).
    virtual void syncLayerGeometry(uint32_t clientWidth, uint32_t clientHeight) = 0;

    virtual MtlAcquiredDrawable acquireNextImage(uint64_t frameId) = 0;

    virtual MtlExtent2D getImageExtent() const = 0;

    // False when macOS isn't compositing the layer (occluded, other Space,
    // miniaturized): presented drawables never retire while uncomposited, so
    // acquiring anyway drains the pool and nextDrawable starts blocking ~1s
    // per frame, a backlog that persists after the window returns. Win32
    // focus doesn't substitute for this — it doesn't track Spaces.
    virtual bool isVisible() = 0;

    // Display refresh rate (Hz, 0 = unknown); bounds how long the CS thread
    // waits for a drawable before skipping the present.
    virtual void setRefreshRate(double hz) { (void)hz; }

    // True while presents are being skipped because no drawable arrived in
    // time (WindowServer not latching). The app thread paces Present to the
    // display rate meanwhile, since nothing else does.
    virtual bool isDrawableStalled() const { return false; }

    // CS thread, for a visible frame skipped without a drawable: after its last submit, before its
    // latency signal. Returns once fewer than `latency` (2 to 4) earlier frames of the same run of
    // skips are unfinished on the GPU, which nothing else limits: they present nothing. Only under
    // the app profile's lateDrawableBackpressure. A presented or hidden frame ends the run.
    virtual void boundSkippedFrames(uint32_t latency) { (void)latency; }
    virtual void endSkippedFrames() { }

    // The window visibility (WMT_VISIBILITY_*) the last isVisible() saw, without checking again
    // (~0: not checked yet). For log lines (HITCH).
    virtual uint64_t lastVisibility() const { return ~0ull; }

    // D9MT_PROFILE only: copies up to `max` presented records out of this presenter's stream (the
    // render thread presents with a presented handler while profiling), strictly in present
    // order; `pending`: the stream's presents not yet retired, `lostNew`: presents this call
    // retired as lost.
    virtual uint32_t drainPresented(MtlPresentedRecord* out, uint32_t max,
                                    uint64_t* pending, uint64_t* lostNew) {
      (void)out; (void)max; *pending = 0u; *lostNew = 0u; return 0u;
    }

    // The layer's and its window's present-relevant state (never blocks: the window's values are
    // the ones AppKit published last, and each call asks the main thread for fresh ones). Read
    // for SCREEN-INFO: every second under D9MT_PROFILE, otherwise at InfoCadence's Presents.
    virtual MtlScreenState screenState() { return MtlScreenState(); }

    // D9MT_PROFILE only: identifies this presenter's stream (unique in the process, never reused;
    // 0 = no stream), so the SCREEN window breaks its interval chain when the presenter changes.
    virtual uint64_t screenStreamId() const { return 0u; }

    // D9MT_PROFILE only, CS thread: the next tracked present puts a break marker into the stream
    // first (a window switch back to this presenter, or presents skipped in between).
    virtual void markScreenBreak() { }

  protected:

    bool m_managedHost = false;
    std::shared_ptr<const MtlPresentTarget> m_traceTarget;
    std::unique_ptr<screen::PresentTrace> m_trace;
    std::unique_ptr<screen::Delivery> m_delivery;
  };

  Rc<MtlPresenter> createMtlPresenter(const Rc<MtlDevice>& device, const MtlPresenterDesc& desc);

}
