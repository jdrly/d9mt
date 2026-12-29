#pragma once

// Present's pacing decisions that depend on the app profile: the even hand-out, the frame latency
// and the background throttle's rates. The swapchain supplies the clock and does the sleeping.
//
// The even hand-out: with a full queue, Present returns whenever Core Animation gives a drawable
// back, and at 120 Hz those come in pairs (3.8 ms, then 13.3 ms). SWTOR moves the world by the time
// between two returns, so its motion is uneven at an even 120 fps on screen. A return that comes
// early is held until one refresh after the last one.
//
// Header-only, no dependency but d3d9_frame_cap.h, so it can be unit-tested natively
// (test/native/present_pacing_test.cpp).

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <string>

#include "d3d9_frame_cap.h"

namespace dxvk::pacing {

  // The refresh rate to pace by, 0 = unknown. modeHz: the display mode's, which is read again only
  // when the window or fullscreen changes. screenHz: the window's screen's, 0 = not known yet. When
  // they differ, the window is on another display than the mode's.
  inline double refreshHz(double modeHz, double screenHz) {
    if (!framecap::usableHz(modeHz))
      return 0.0;
    if (screenHz > 0.0 && std::fabs(screenHz - modeHz) > 0.05 * modeHz)
      return 0.0;
    return modeHz;
  }

  // One refresh in ns if this Present's return may be held, else 0. syncInterval: in refreshes.
  // capped: D9MT_FPS_CAP paces. skipped: the window is hidden or the background throttle paces.
  // limiterFps: the DXVK limiter's rate (<= 0: none, or only a fallback at the refresh rate).
  inline uint64_t handOutRefreshNs(bool enabled, uint32_t syncInterval, bool capped, bool skipped,
                                   double limiterFps, double hz) {
    if (!enabled || syncInterval != 1u || capped || skipped || limiterFps > 0.0 || !framecap::usableHz(hz))
      return 0u;
    return uint64_t(1e9 / hz + 0.5);
  }

  class HandOut {

  public:

    // The frame latency wait began at enteredNs and ended at nowNs. Returns the time to hold Present
    // until, 0 for no hold.
    uint64_t next(uint64_t enteredNs, uint64_t nowNs, uint64_t refreshNs) {
      if (refreshNs != m_refreshNs) {
        reset();
        m_refreshNs = refreshNs;
      }

      const double refresh = double(refreshNs);
      m_waitAvgNs += 0.25 * (double(nowNs - enteredNs) - m_waitAvgNs);

      // A little less than a refresh, so that the queue refills and the hold costs no frame.
      const uint64_t due = m_lastOutNs + uint64_t(0.98 * refresh);
      uint64_t until = 0u;
      // Without a wait the queue isn't full: the game is the slower one, and a hold would slow it more.
      if (m_lastOutNs && m_waitAvgNs > 0.2 * refresh && nowNs < due)
        until = std::min(due, nowNs + uint64_t(0.8 * refresh));

      m_lastOutNs = until ? until : nowNs;
      return until;
    }

    void reset() { *this = HandOut(); }

  private:

    uint64_t m_refreshNs = 0u;
    uint64_t m_lastOutNs = 0u;
    double   m_waitAvgNs = 0.0;

  };

  // Frames in flight. gameMax: SetMaximumFrameLatency's. userMax: d3d9.maxFrameLatency, 0 = unset.
  // oneAtLowHz: 1 at up to 75 Hz, where a queued frame is 13 to 17 ms of input lag.
  inline uint32_t frameLatency(uint32_t gameMax, uint32_t userMax, uint32_t backBuffers,
                               bool oneAtLowHz, double hz) {
    if (oneAtLowHz && !userMax && framecap::usableHz(hz) && hz <= 75.0)
      return 1u;
    if (userMax)
      gameMax = std::min(gameMax, userMax);
    return std::min(gameMax, backBuffers + 1u);
  }

  // The background throttle's rates, 0 = off.
  struct BackgroundFps {
    uint32_t hidden    = 0u;
    uint32_t minimized = 0u;
  };

  // hiddenEnv: D9MT_BG_FPS, minimizedEnv: D9MT_BG_FPS_MINIMIZED, empty = the default.
  inline BackgroundFps backgroundFps(const std::string& hiddenEnv, const std::string& minimizedEnv, bool slowHidden) {
    auto rate = [] (const std::string& v, uint32_t preset) {
      return v.empty() ? preset : uint32_t(std::strtoul(v.c_str(), nullptr, 10));
    };
    BackgroundFps fps;
    fps.hidden = rate(hiddenEnv, slowHidden ? 10u : 30u);
    const uint32_t minimized = rate(minimizedEnv, 10u);
    fps.minimized = minimized ? std::min(minimized, fps.hidden) : fps.hidden;
    return fps;
  }

}
