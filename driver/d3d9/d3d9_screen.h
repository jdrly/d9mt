#pragma once

// D9MT_PROFILE: one warn-level SCREEN line per second, right after PACE (app thread): when the
// frames d9mt presented actually reached the screen, from each drawable's presentedTime
// (MTLDrawable addPresentedHandler, d9mt #153). PACE and STATS time Present calls; this times
// what the display showed, so it also sees what macOS's compositor does to the frames
// (a frame held for an extra refresh, frames dropped, a longer path to the screen).
//
//   SCREEN t=63 shown=60 dropped=0 pend=2 lost=0 onscreen=16.7/0.21/18.1 refreshes=59/0/0 late=0
//     req=16.7 lat=24.1/26.3 hz=60
//
//   t         seconds since the first Present (as PACE and STATS)
//   shown     drawables retired in the window with a presentedTime
//   dropped   drawables retired with presentedTime 0: macOS reported the
//             drawable as not shown (dropped, or a presentation path that reports no time).
//             Data, not missing data: `pend` and `lost` are the presents without data
//   pend      this stream's presents not yet retired at the window's end (handlers in flight,
//             or an earlier one the reader is holding for)
//   lost      presents retired in the window without a record: overwritten before they were
//             read, given up by a handler that found its slot busy, or unresolved past the
//             bridge's hold bound (should stay 0)
//   onscreen  interval between consecutive shown frames' presentedTime: median / sd / max ms.
//             Records arrive strictly in present order (the bridge retires them by present seq,
//             present_ring.h), so an interval spans exactly the frames between two presents. The
//             chain carries over from the previous window, through dropped frames (the previous
//             frame stayed up), but breaks at a lost present (a seq gap), at a break marker (a
//             record with times -1 that the presenter puts in before its first present after a
//             window switch back to it, or after presents it skipped) and when the swapchain
//             switches to another window's stream: no interval is computed across those
//   refreshes on-screen intervals by length in refreshes: about 1 / about 2 / 3 or more (an
//             interval counts as k refreshes when it rounds to k; under 1.5: 1). A sustained
//             33 ms on a 60 Hz display shows as 0/59/0, 60 fps on 120 Hz as 0/59/0 too
//   late      intervals of at least the requested cadence + half a refresh: a frame stayed on
//             screen at least one refresh longer than the game asked for (a repeated frame, a
//             missed vsync). The requested cadence is the game's swap interval in refreshes, or
//             the D9MT_FPS_CAP minimum duration if longer, and 1 refresh with an immediate swap
//             interval. So 60 fps with swap interval 1 on a 120 Hz display is late every frame
//             (it asked for 120), and with the cap at 60 it isn't
//   req       that requested cadence, ms
//   lat       presentedTime minus the moment present was called on the drawable (the render
//             thread's present, after the frame's command buffer was committed): median / p90 ms
//   hz        the display refresh rate these were judged against; "?" when Wine's display mode
//             isn't known, and the line is then judged against 60 Hz
//
// A SCREEN-INFO line comes before the first SCREEN line and again whenever one of its values
// changes. Without D9MT_PROFILE the swapchain writes it too, from Present at InfoCadence's
// Presents (below): the first line once the screen's values are known, then a line whenever
// one changes (another screen, another mode, Low Power Mode switched):
//
//   SCREEN-INFO displaySync=1 drawables=3 interval=1 cap=off hz=60.0 screenMaxFps=120
//     refreshInterval=8.3-41.7 nsFullscreen=1 d3dWindowed=1 forceComposited=0
//
//   displaySync, drawables   the CAMetalLayer's displaySyncEnabled and maximumDrawableCount
//   interval   the game's swap interval (vsyncs per frame; 0 = immediate)
//   cap        off, or the presentAfterMinimumDuration in ms (D9MT_FPS_CAP)
//   hz         the refresh rate d9mt paces to (Wine's display mode); "?" when Wine doesn't
//              know it. A cached value, re-read mainly on a window or fullscreen change, so it
//              can lag after the window moves to another display or the mode changes
//   screenMaxFps, refreshInterval  the window's NSScreen: maximumFramesPerSecond, and
//              minimumRefreshInterval-maximumRefreshInterval in ms (a range: adaptive sync);
//              "?" until AppKit answered, or when the window has no screen
//   nsFullscreen  the window is in macOS fullscreen (its own Space); "?" until AppKit answered
//   d3dWindowed   the game's D3DPRESENT_PARAMETERS.Windowed
//   forceComposited  D9MT_FORCE_COMPOSITED=1: the bridge requests composition (a 1x1-point
//              sublayer; for a direct-vs-composited A/B). The request, not the measured present
//              mode: verify with the Metal HUD
//
// Each presenter has its own stream (the bridge's ring, present_ring.h), which keeps its own
// accounting (pending, lost): switching between windows (A -> B -> A, presenters cached) or a
// recreated or second device never mixes counts. bindStream only breaks the interval chain.
//
// Off (D9MT_PROFILE unset): no SCREEN line, the Window is never fed, and drawables are presented
// without a handler; only SCREEN-INFO is written, at InfoCadence's Presents. Header-only and
// dependency-free so the statistics, the format and the cadence can be unit-tested natively
// (test/native/screen_test.cpp).

#include "../mtl/mtl_present_trace.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace dxvk::screen {

  template<typename Clock, typename Present, typename RecordTimes>
  inline void timePresent(bool enabled, Clock clock, Present present, RecordTimes record) {
    if (!enabled) {
      present();
      return;
    }
    const auto enter = clock();
    present();
    record(enter, clock());
  }

  struct PromotionPacing {
    bool displaySync = true;
    double minDurationS = 0.0;
  };

  inline PromotionPacing promotionPacing(uint32_t interval, bool foreground, bool stalled,
                                         bool capped, double fpsLimit, bool screenValid,
                                         double minIntervalS, double maxIntervalS) {
    if (interval == 1 && foreground && !stalled && !capped && screenValid
     && minIntervalS > 0.0 && minIntervalS < maxIntervalS && std::isfinite(maxIntervalS)
     && !(fpsLimit > 0.0 && fpsLimit * minIntervalS < 1.0))
      return { false, minIntervalS };
    return { };
  }

  struct Record {
    uint64_t seq        = 0u;
    double   submitS    = 0.0; // host time, s
    double   presentedS = 0.0; // host time, s; 0 = dropped
  };

  struct Info {
    bool     displaySync   = true;
    uint32_t drawables     = 0u;
    uint32_t interval      = 1u;  // swap interval (0 = immediate)
    double   capMs         = 0.0; // 0 = off
    double   hz            = 0.0;
    bool     screenValid   = false;
    bool     nsFullscreen  = false;
    double   screenMaxFps  = 0.0;
    double   minIntervalMs = 0.0;
    double   maxIntervalMs = 0.0;
    bool     d3dWindowed   = true;
    bool     forceComposited = false;
  };

  // A refresh rate d9mt can judge against (false for 0, unknown, NaN).
  inline bool hzKnown(double hz) {
    return hz >= 20.0 && hz <= 1000.0;
  }

  inline double deadlineInterval(uint32_t interval, double hz, bool promotion,
                                 double minDuration, bool hidden, bool stalled) {
    return interval == 1 && hzKnown(hz) && !promotion && minDuration == 0.0 && !hidden && !stalled
      ? 1.0 / hz : 0.0;
  }

  inline std::string formatInfo(const Info& i) {
    char cap[32];
    if (i.capMs > 0.0)
      std::snprintf(cap, sizeof(cap), "%.1f", i.capMs);
    else
      std::snprintf(cap, sizeof(cap), "off");
    char hz[32] = "?";
    if (hzKnown(i.hz))
      std::snprintf(hz, sizeof(hz), "%.1f", i.hz);
    // the window without a screen answers valid with zeros
    char maxFps[32] = "?", range[64] = "?", fullscreen[8] = "?";
    if (i.screenValid) {
      if (i.screenMaxFps > 0.0)
        std::snprintf(maxFps, sizeof(maxFps), "%.0f", i.screenMaxFps);
      if (i.minIntervalMs > 0.0 && i.maxIntervalMs > 0.0)
        std::snprintf(range, sizeof(range), "%.1f-%.1f", i.minIntervalMs, i.maxIntervalMs);
      std::snprintf(fullscreen, sizeof(fullscreen), "%d", int(i.nsFullscreen));
    }
    char buf[320];
    std::snprintf(buf, sizeof(buf),
      "SCREEN-INFO displaySync=%d drawables=%u interval=%u cap=%s hz=%s screenMaxFps=%s"
      " refreshInterval=%s nsFullscreen=%s d3dWindowed=%d forceComposited=%d",
      int(i.displaySync), i.drawables, i.interval, cap, hz, maxFps, range, fullscreen,
      int(i.d3dWindowed), int(i.forceComposited));
    return buf;
  }

  // Without D9MT_PROFILE: at which Presents the swapchain reads the screen's state for
  // SCREEN-INFO, and whether that read may write the line (it is written only when it changed).
  // The read never waits: it returns the values AppKit published last and asks the main thread
  // for fresh ones, unless a request is still pending (one at a time, process-wide: possibly
  // another window's). So the first two reads after a (re)start only ask, and the third (the
  // 129th Present) is the first that may write. Then every 64th Present until the values are
  // known (the first line), every 512th after it, writing only known values. Values that stay
  // unknown are written once, at the 9th read (the 513th Present).
  class InfoCadence {

  public:

    static constexpr uint32_t FastPresents = 64u;
    static constexpr uint32_t SlowPresents = 512u;
    static constexpr uint32_t AskReads     = 2u;  // reads that only ask
    static constexpr uint32_t FastReads    = 8u;  // reads that wait for known values

    // Every Present: true when this one reads.
    bool due() {
      if (--m_countdown != 0u)
        return false;
      m_countdown = m_slow ? SlowPresents : FastPresents;
      return true;
    }

    // After a due() read: true when the line may be written. `known`: the screen's values are.
    bool mayWrite(bool known) {
      if (m_slow)
        return known;
      if (++m_reads <= AskReads || (!known && m_reads <= FastReads))
        return false;
      m_slow = true;
      m_countdown = SlowPresents;
      return true; // known, or the unknown line once
    }

    // The swapchain was reset, or presents to another window: back to the fast cadence, its
    // first two reads only asking. Never sooner than the next fast read, so restarts at every Present
    // still read every 64th Present at most.
    void restart() {
      m_countdown = std::min(m_countdown, FastPresents);
      m_reads     = 0u;
      m_slow      = false;
    }

  private:

    uint32_t m_countdown = 1u;
    uint32_t m_reads     = 0u;
    bool     m_slow      = false;

  };

  // D3DPRESENT_INTERVAL_* (ONE 1, TWO 2, THREE 4, FOUR 8; 0 here = immediate) in refreshes.
  inline uint32_t d3dIntervalRefreshes(uint32_t interval) {
    switch (interval) {
      case 4u: return 3u;
      case 8u: return 4u;
      default: return interval;
    }
  }

  // The game's requested on-screen cadence, ms: the swap interval in refreshes, or the cap's
  // minimum duration if longer; 1 refresh for an immediate swap interval.
  inline double requestedMs(uint32_t interval, double capMs, double refreshMs) {
    return std::max(refreshMs * double(std::max(interval, 1u)), capMs);
  }

  class Window {

  public:

    // The swapchain presents into this stream (its id, 0 = none). Another stream than before
    // breaks the interval chain (no interval across a switch of windows); the counts are the
    // streams' own and need no reset. Returns true on a switch.
    bool bindStream(uint64_t streamId) {
      if (streamId == m_streamId)
        return false;
      m_streamId = streamId;
      breakChain();
      return true;
    }

    // A record retired by the stream, in present order.
    void add(const Record& r) {
      if (m_lastSeq && r.seq != m_lastSeq + 1u)
        breakChain(); // a lost present between: no interval across it
      m_lastSeq = r.seq;
      if (r.presentedS < 0.0) {
        // a break marker (window switch back to this stream, or skipped presents): not a frame
        m_lastShownS = 0.0;
        return;
      }
      if (r.presentedS > 0.0) {
        m_shown++;
        if (m_lastShownS > 0.0 && r.presentedS > m_lastShownS)
          m_iv.push_back((r.presentedS - m_lastShownS) * 1e3);
        m_lastShownS = r.presentedS;
        if (r.submitS > 0.0 && r.presentedS >= r.submitS)
          m_latMs.push_back((r.presentedS - r.submitS) * 1e3);
      } else {
        m_dropped++; // the chain goes on: the previous frame stayed on screen
      }
    }

    // Presents the stream retired as lost (a drain's count).
    void addLost(uint64_t n) {
      m_lost += n;
    }

    template<typename RecordType>
    void traceBatch(PresentTrace& trace, const RecordType* records, uint32_t n, uint64_t lost) {
      uint32_t i = 0;
      trace.retire(n + lost, [&](const PresentTrace::Task& task, const PresentTrace::App* app) {
        if (app) {
          m_app.push_back(double(app->returned - app->enter) / 1e6);
          if (task.dequeue >= app->enter)
            m_dequeue.push_back(double(task.dequeue - app->enter) / 1e6);
        } else {
          ++m_appLost;
        }
        if (!task.hidden)
          m_wait.push_back(double(task.waitNs) / 1e6);
        if (!task.seq) {
          task.hidden ? ++m_hidden : ++m_noDrawable;
          return;
        }
        m_submit.push_back(double(task.submit - task.dequeue) / 1e6);
        m_outstanding.push_back(double(task.outstanding));
        while (i < n && records[i].seq < task.seq)
          ++i;
        if (!app || i == n || records[i].seq != task.seq || records[i].presentedS < 0.0)
          return;
        ++m_matched;
        const auto& r = records[i];
        if (task.submit >= app->enter && r.submitS > 0.0 && r.presentedS >= r.submitS)
          m_total.push_back(double(task.submit - app->enter) / 1e6 + (r.presentedS - r.submitS) * 1e3);
      });
    }

    std::string takeTrace(double tSec, uint64_t pending, uint32_t overflow) {
      char buf[256];
      std::snprintf(buf, sizeof(buf),
        "PRESENT-TRACE t=%.0f matched=%u shown=%u dropped=%u pend=%llu lost=%llu"
        " hidden=%u noDrawable=%u overflow=%u appLost=%u",
        tSec, m_matched, m_shown, m_dropped, (unsigned long long)pending,
        (unsigned long long)m_lost, m_hidden, m_noDrawable, overflow, m_appLost);
      std::string line = buf;
      auto report = [&](const char* key, std::vector<double>& values, bool counts = false) {
        line += key;
        if (values.empty()) {
          line += "n/a";
          return;
        }
        std::sort(values.begin(), values.end());
        const size_t n = values.size();
        std::snprintf(buf, sizeof(buf), counts ? "%.0f/%.0f/%.0f" : "%.2f/%.2f/%.2f",
          values[(n - 1) / 2], values[(9 * n - 1) / 10], values.back());
        line += buf;
      };
      report(" app=", m_app);
      report(" dequeue=", m_dequeue);
      report(" acquire=", m_wait);
      report(" submit=", m_submit);
      report(" outstanding=", m_outstanding, true);
      report(" display=", m_latMs);
      report(" total=", m_total);
      report(" onscreen=", m_iv);
      m_app.clear();
      m_dequeue.clear();
      m_wait.clear();
      m_submit.clear();
      m_outstanding.clear();
      m_total.clear();
      m_matched = m_hidden = m_noDrawable = m_appLost = 0;
      return line;
    }

    // The line for the window that ends now; starts the next one. `pending`: the stream's
    // presents not yet retired, `hz`: the display refresh rate (not hzKnown: judged against 60,
    // printed as "?"), `reqMs`: the requested cadence (requestedMs; <= 0: 1 refresh).
    std::string take(double tSec, double hz, double reqMs, uint64_t pending) {
      const bool known = hzKnown(hz);
      if (!known)
        hz = 60.0;
      const double refreshMs = 1e3 / hz;
      if (!(reqMs > 0.0))
        reqMs = refreshMs;

      char buf[384];
      int len = std::snprintf(buf, sizeof(buf), "SCREEN t=%.0f shown=%u dropped=%u pend=%llu lost=%llu",
        tSec, m_shown, m_dropped, (unsigned long long)pending, (unsigned long long)m_lost);

      const std::vector<double>& iv = m_iv;
      if (!iv.empty()) {
        double mean = 0.0, mx = 0.0;
        for (double v : iv) { mean += v; mx = std::max(mx, v); }
        mean /= double(iv.size());
        double var = 0.0;
        for (double v : iv) var += (v - mean) * (v - mean);
        const double sd = iv.size() > 1u ? std::sqrt(var / double(iv.size())) : 0.0;
        const double med = quantile(iv, 0.5);
        uint32_t late = 0u, hist[3] = { 0u, 0u, 0u };
        for (double v : iv) {
          late += v >= reqMs + 0.5 * refreshMs ? 1u : 0u;
          const double k = std::round(v / refreshMs);
          hist[k >= 3.0 ? 2 : k >= 2.0 ? 1 : 0]++;
        }
        len += std::snprintf(buf + len, sizeof(buf) - size_t(len),
          " onscreen=%.1f/%.2f/%.1f refreshes=%u/%u/%u late=%u req=%.1f", med, sd, mx,
          hist[0], hist[1], hist[2], late, reqMs);
      } else {
        len += std::snprintf(buf + len, sizeof(buf) - size_t(len),
          " onscreen=n/a refreshes=0/0/0 late=0 req=%.1f", reqMs);
      }

      if (!m_latMs.empty())
        len += std::snprintf(buf + len, sizeof(buf) - size_t(len), " lat=%.1f/%.1f",
          quantile(m_latMs, 0.5), quantile(m_latMs, 0.9));
      else
        len += std::snprintf(buf + len, sizeof(buf) - size_t(len), " lat=n/a");

      if (known)
        std::snprintf(buf + len, sizeof(buf) - size_t(len), " hz=%.0f", hz);
      else
        std::snprintf(buf + len, sizeof(buf) - size_t(len), " hz=?");

      m_iv.clear();
      m_latMs.clear();
      m_shown   = 0u;
      m_dropped = 0u;
      m_lost    = 0u;
      return buf;
    }

  private:

    void breakChain() {
      m_lastShownS = 0.0;
      m_lastSeq    = 0u;
    }

    // nearest-rank on a sorted copy (q in [0, 1])
    static double quantile(std::vector<double> v, double q) {
      std::sort(v.begin(), v.end());
      size_t i = size_t(std::ceil(q * double(v.size())));
      i = i ? i - 1u : 0u;
      return v[std::min(i, v.size() - 1u)];
    }

    std::vector<double> m_app, m_dequeue, m_wait, m_submit, m_outstanding, m_total;
    uint32_t            m_matched = 0, m_hidden = 0, m_noDrawable = 0, m_appLost = 0;
    std::vector<double> m_iv;
    std::vector<double> m_latMs;
    uint32_t            m_shown      = 0u;
    uint32_t            m_dropped    = 0u;
    uint64_t            m_lost       = 0u;
    uint64_t            m_streamId   = 0u;
    uint64_t            m_lastSeq    = 0u; // the last record's seq (0: chain broken)
    double              m_lastShownS = 0.0;

  };

}
