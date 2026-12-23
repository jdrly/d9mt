#pragma once

#include "d3d9_stats.h"
#include "../util/util_flush.h"

namespace dxvk {

  // The app profile's frameFlushPacing: between two Presents that flush, EndScene's strong hint
  // doesn't submit, nor does SetRenderTarget(0)'s once a render target change has submitted. Weak
  // hints, synchronization and forced flushes are never held. Under the device lock.
  class FlushPacer {

  public:

    explicit FlushPacer(bool enabled = false)
    : m_enabled(enabled) { }

    bool hold(GpuFlushType type, stats::FlushOrigin origin) {
      if (!m_active || type != GpuFlushType::ImplicitStrongHint)
        return false;
      const bool hold = origin == stats::FlushOrigin::EndScene
                    || (origin == stats::FlushOrigin::RenderTarget && m_rtFlushed);
      m_held |= hold;
      return hold;
    }

    // A hint was held since the last flush: a poll on work recorded since then has to submit it, or
    // it could wait for a Present that only comes after the poll.
    bool held() const {
      return m_held;
    }

    void noteFlush(stats::FlushOrigin origin) {
      m_held = false;
      if (origin == stats::FlushOrigin::Present) {
        m_active    = m_enabled;
        m_rtFlushed = false;
      } else if (origin == stats::FlushOrigin::RenderTarget) {
        m_rtFlushed = true;
      }
    }

    // Before a Present's flush. A Present can return without one (a minimized window): nothing is
    // held then, or that window's work would pile up in one command buffer.
    void beginPresent() {
      m_active = false;
    }

  private:

    bool m_enabled   = false;
    bool m_active    = false;
    bool m_rtFlushed = false;
    bool m_held      = false;

  };

}
