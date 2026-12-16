#pragma once

#include <cstdint>

namespace dxvk {

  // The app profile's discardDepthAtPresent (C7): the implicit depth-stencil is treated as discarded at
  // EndScene and at Present, as D3DPRESENTFLAG_DISCARD_DEPTHSTENCIL makes it at Present, for a game that
  // clears all of it at the start of every frame without setting the flag. EndScene is a discard point
  // because its flush can end the frame's last pass before Present (the store is decided then).
  //
  // The guard watches windows: each EndScene and each Present ends one, and a window's first use of the
  // surface is a full clear of every aspect it has, another use (a draw, a partial clear, a copy, a
  // lock), or none. The discard applies only after kFramesBeforeDiscard windows that began with a full
  // clear and none that began with another use, and only while the surface is the bound depth-stencil.
  // The first window that begins with another use turns the guard off for the session: a game that draws
  // a second scene without clearing never gets the discard. If that window comes after the discard
  // started, it is wrong: it reads depth and stencil the last discard point dropped.
  //
  // Header-only and dependency-free for test/native/ds_discard_test.cpp.
  class DsDiscardGuard {
  public:
    // Windows that began with a full clear: with one scene per frame, one second at 60 fps. The game's
    // own start-up frames and the frames after a Reset pass before the first discard.
    static constexpr uint32_t kFramesBeforeDiscard = 60u;

    enum class Use : uint8_t { None, FullClear, Other };
    enum class AtPresent : uint8_t { Keep, Discard, FellBack };

    explicit DsDiscardGuard(bool enabled = false)
    : m_enabled(enabled), m_watching(enabled) { }

    // True while this window's first use of the implicit depth-stencil isn't known yet: the only check
    // on the draw path.
    bool watching() const { return m_watching; }

    // The window's first use of the implicit depth-stencil (later ones don't matter). True: a use that
    // isn't a full clear, while a discard may still be pending in an open pass (since the last discard,
    // no window began with a full clear). The caller takes that discard back first (keepDepthStencil):
    // if the pass the discard hit is still open, it keeps its contents and stores them; if it already
    // ended, this window reads what the discard dropped.
    bool noteUse(Use use) {
      if (!m_watching || use == Use::None)
        return false;
      m_first = use;
      m_watching = false;
      return use == Use::Other && m_takeBack;
    }

    // At a discard point (EndScene, Present): what to do with the implicit depth-stencil. `autoBound`: it
    // is the bound depth-stencil.
    AtPresent windowEnd(bool autoBound) {
      if (!m_enabled)
        return AtPresent::Keep;
      const Use first = m_first;
      m_first = Use::None;
      m_watching = true;
      if (first == Use::Other) {
        m_enabled = false;
        m_watching = false;
        m_takeBack = false;
        return AtPresent::FellBack;
      }
      if (first == Use::FullClear) {
        m_takeBack = false;   // the clear replaced everything a pending discard dropped
        if (m_cleared < kFramesBeforeDiscard)
          m_cleared++;
      }
      const bool discard = autoBound && m_cleared >= kFramesBeforeDiscard;
      m_takeBack = m_takeBack || discard;   // kept across windows without a use or a discard
      return discard ? AtPresent::Discard : AtPresent::Keep;
    }

    // Reset recreates the implicit depth-stencil: count again. A guard that fell back stays off.
    void reset() {
      m_cleared = 0u;
      m_takeBack = false;
      m_first = Use::None;
      m_watching = m_enabled;
    }

    bool enabled() const { return m_enabled; }
    bool discarding() const { return m_enabled && m_cleared >= kFramesBeforeDiscard; }

  private:
    bool     m_enabled  = false;
    bool     m_watching = false;
    Use      m_first    = Use::None;
    bool     m_takeBack = false;  // a discard since the last window that began with a full clear
    uint32_t m_cleared  = 0u;   // windows whose first use was a full clear, up to kFramesBeforeDiscard
  };

  // Whether a Clear of the implicit depth-stencil clears all of it: every aspect its format has (depth,
  // and stencil when it has one: D24S8 yes, D16 no), with no rectangles and a viewport (after the
  // scissor) covering the whole surface.
  inline bool dsClearIsFull(bool clearsDepth, bool clearsStencil, bool hasStencil, bool rects,
                            int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t surfaceW, uint32_t surfaceH) {
    return clearsDepth && (clearsStencil || !hasStencil) && !rects
        && x == 0 && y == 0 && w >= surfaceW && h >= surfaceH;
  }

}
