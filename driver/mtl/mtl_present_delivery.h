#pragma once

// D9MT_PROFILE or D9MT_PRESENT_TRACE: one DELIVERY line per second, right after SCREEN, that
// accounts for every frame the CS thread handled in a presenter's stream. The presenter's log
// lines are rate-limited; these counts are not. The fields are in docs/configuration.md
// (Delivery accounting). Each count is written as <since the last line>/<since the presenter was
// created>. The counts are taken under one lock, so in every line, with both numbers of a count:
//   frames  = presented + skipped
//   skipped = late + empty + hidden + failed
// and in the totals:
//   requests  = ready + none + (0 or 1 outstanding)
//   ready     = acquired + discarded + (0 or 1 parked)
//   acquired  = presented + failed + (0 or 1 being recorded), while the layer exists
//   presented = shown + dropped + lost + pend
//
// Header-only and free of dependencies: test/native/screen_test.cpp and
// test/native/presenter_handoff_test.cpp.

#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>

namespace dxvk::screen {

  enum class Skip {
    Late,   // the drawable request was still outstanding when the frame stopped waiting
    Empty,  // the request came back without a drawable
    Hidden, // the window wasn't visible: no drawable asked for
    Failed, // no layer, or a drawable without a texture
  };

  class Delivery {

  public:

    static constexpr uint32_t Capacity = 2048u;

    // Drawable requests: posted, answered, and an answer thrown away before a frame took it.
    void requested() {
      std::lock_guard<std::mutex> lock(m_mutex);
      m_now.requests++;
    }

    void answered(bool drawable) {
      std::lock_guard<std::mutex> lock(m_mutex);
      (drawable ? m_now.ready : m_now.none)++;
    }

    void discarded() {
      std::lock_guard<std::mutex> lock(m_mutex);
      m_now.discarded++;
    }

    // CS thread.
    void acquired() {
      std::lock_guard<std::mutex> lock(m_mutex);
      m_now.acquired++;
    }

    void skipped(Skip why) {
      std::lock_guard<std::mutex> lock(m_mutex);
      m_now.skipped++;
      switch (why) {
        case Skip::Late:   m_now.late++;   break;
        case Skip::Empty:  m_now.empty++;  break;
        case Skip::Hidden: m_now.hidden++; break;
        case Skip::Failed: m_now.failed++; break;
      }
    }

    // Right before the tracked present, so before its presented handler can run. `marker`: the
    // stream numbers a break marker first (present_ring.h). `serial`: the last submitted one.
    void presented(bool marker, uint64_t frameId, uint64_t serial) {
      std::lock_guard<std::mutex> lock(m_mutex);
      m_seq += marker ? 2u : 1u;
      if (m_written - m_read == Capacity) {
        m_read++; // the bridge's smaller ring has lost its record by now
        m_now.lost++;
      }
      m_last = { m_seq, frameId, serial };
      m_frames[m_written++ % Capacity] = m_last;
      m_now.presented++;
    }

    // The stream's reader: one drain's records, in present order, and the presents it lost.
    template<typename RecordType>
    void retire(const RecordType* records, uint32_t n, uint64_t lost) {
      std::lock_guard<std::mutex> lock(m_mutex);
      m_retired += n + lost;
      uint32_t i = 0u;
      for (; m_read != m_written; m_read++) {
        const Frame& frame = m_frames[m_read % Capacity];
        if (frame.seq > m_retired)
          break;
        while (i < n && records[i].seq < frame.seq)
          i++;
        if (i == n || records[i].seq != frame.seq) {
          m_now.lost++;
        } else if (records[i].presentedS > 0.0) {
          m_now.shown++;
          m_lastShown  = frame;
          m_lastShownS = records[i].presentedS;
        } else {
          m_now.dropped++;
        }
      }
    }

    // The line; starts the next interval. `completed`: the last serial the GPU completed.
    std::string take(double tSec, uint64_t completed) {
      std::lock_guard<std::mutex> lock(m_mutex);
      const Counts& a = m_now;
      const Counts& b = m_reported;
      char buf[96];
      std::snprintf(buf, sizeof(buf), "DELIVERY t=%.0f", tSec);
      std::string line = buf;
      auto put = [&] (const char* key, uint64_t now, uint64_t before) {
        std::snprintf(buf, sizeof(buf), " %s=%llu/%llu", key,
          (unsigned long long)(now - before), (unsigned long long)now);
        line += buf;
      };
      put("frames", a.presented + a.skipped, b.presented + b.skipped);
      put("requests",  a.requests,  b.requests);
      put("ready",     a.ready,     b.ready);
      put("none",      a.none,      b.none);
      put("discarded", a.discarded, b.discarded);
      put("acquired",  a.acquired,  b.acquired);
      put("skipped",   a.skipped,   b.skipped);
      put("late",      a.late,      b.late);
      put("empty",     a.empty,     b.empty);
      put("hidden",    a.hidden,    b.hidden);
      put("failed",    a.failed,    b.failed);
      put("presented", a.presented, b.presented);
      put("shown",     a.shown,     b.shown);
      put("dropped",   a.dropped,   b.dropped);
      put("lost",      a.lost,      b.lost);

      uint64_t gpu = 0u;
      for (uint64_t i = m_read; i != m_written; i++)
        gpu += m_frames[i % Capacity].serial > completed ? 1u : 0u;
      std::snprintf(buf, sizeof(buf), " pend=%llu gpuPend=%llu completed=%llu",
        (unsigned long long)(m_written - m_read), (unsigned long long)gpu, (unsigned long long)completed);
      line += buf;

      if (m_last.seq)
        std::snprintf(buf, sizeof(buf), " last=%llu@%llu",
          (unsigned long long)m_last.frameId, (unsigned long long)m_last.serial);
      else
        std::snprintf(buf, sizeof(buf), " last=n/a");
      line += buf;
      if (m_lastShown.seq)
        std::snprintf(buf, sizeof(buf), " lastShown=%llu@%llu presentedTime=%.4f",
          (unsigned long long)m_lastShown.frameId, (unsigned long long)m_lastShown.serial, m_lastShownS);
      else
        std::snprintf(buf, sizeof(buf), " lastShown=n/a presentedTime=n/a");
      line += buf;

      m_reported = m_now;
      return line;
    }

  private:

    struct Counts {
      uint64_t requests = 0u, ready = 0u, none = 0u, discarded = 0u, acquired = 0u;
      uint64_t skipped = 0u, late = 0u, empty = 0u, hidden = 0u, failed = 0u;
      uint64_t presented = 0u, shown = 0u, dropped = 0u, lost = 0u;
    };

    struct Frame {
      uint64_t seq = 0u, frameId = 0u, serial = 0u;
    };

    std::mutex m_mutex;
    Counts     m_now;
    Counts     m_reported;
    Frame      m_frames[Capacity];
    uint64_t   m_read = 0u, m_written = 0u; // presented, not retired yet
    uint64_t   m_seq = 0u;                  // the stream's, as the bridge numbers it
    uint64_t   m_retired = 0u;              // positions the stream's reader has passed
    Frame      m_last, m_lastShown;
    double     m_lastShownS = 0.0;

  };

}
