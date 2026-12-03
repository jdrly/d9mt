#pragma once

#include <cstdint>

namespace dxvk {

  // The app profile's discardDepthAtPresent (C7): the implicit depth-stencil is treated as discarded at
  // Present, as D3DPRESENTFLAG_DISCARD_DEPTHSTENCIL would make it, for a game that clears all of it at the
  // start of every frame without setting the flag. Guarded: the discard applies only after
  // kFramesBeforeDiscard frames in a row whose first use of the surface was a full clear of every aspect
  // it has, and only while it is the depth-stencil bound at Present. The first frame that uses it any other
  // way first (a draw, a partial clear, a copy, a lock) turns the guard off for the session. That frame
  // itself is wrong: it reads depth and stencil the last Present discarded.
  //
  // Header-only and dependency-free for test/native/ds_discard_test.cpp.
  class DsDiscardGuard {
  public:
    // One second at 60 fps: the game's own start-up frames and the frames after a Reset pass
    // before the first discard.
    static constexpr uint32_t kFramesBeforeDiscard = 60u;

    enum class Use : uint8_t { None, FullClear, Other };
    enum class AtPresent : uint8_t { Keep, Discard, FellBack };

    explicit DsDiscardGuard(bool enabled = false)
    : m_enabled(enabled), m_watching(enabled) { }

    // True while this frame's first use of the implicit depth-stencil isn't known yet: the only check
    // on the draw path.
    bool watching() const { return m_watching; }

    // The frame's first use of the implicit depth-stencil (later ones don't matter).
    void noteUse(Use use) {
      if (m_watching) {
        m_first = use;
        m_watching = false;
      }
    }

    // At Present: what to do with the implicit depth-stencil. `autoBound`: it is the bound depth-stencil.
    AtPresent present(bool autoBound) {
      if (!m_enabled)
        return AtPresent::Keep;
      const Use first = m_first;
      m_first = Use::None;
      m_watching = true;
      if (first == Use::Other) {
        m_enabled = false;
        m_watching = false;
        return AtPresent::FellBack;
      }
      if (first == Use::FullClear && m_cleared < kFramesBeforeDiscard)
        m_cleared++;
      return autoBound && m_cleared >= kFramesBeforeDiscard ? AtPresent::Discard : AtPresent::Keep;
    }

    // Reset recreates the implicit depth-stencil: count again. A guard that fell back stays off.
    void reset() {
      m_cleared = 0u;
      m_first = Use::None;
      m_watching = m_enabled;
    }

    bool enabled() const { return m_enabled; }

  private:
    bool     m_enabled  = false;
    bool     m_watching = false;
    Use      m_first    = Use::None;
    uint32_t m_cleared  = 0u;   // frames whose first use was a full clear, up to kFramesBeforeDiscard
  };

  // Whether a Clear of the implicit depth-stencil clears all of it: every aspect its format has (depth,
  // and stencil when it has one: D24S8 yes, D16 no), with no rectangles and a viewport (after the
  // scissor) covering the whole surface.
  inline bool dsClearIsFull(bool clearsDepth, bool clearsStencil, bool hasStencil, bool rects,
                            int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t surfaceW, uint32_t surfaceH) {
    return clearsDepth && (clearsStencil || !hasStencil) && !rects
        && x <= 0 && y <= 0 && int64_t(x) + w >= surfaceW && int64_t(y) + h >= surfaceH;
  }

}
