// Native unit test for the discardDepthAtPresent guard (C7, no Wine, no Metal):
//   clang++ -std=c++17 -g -fsanitize=address,undefined -fno-sanitize-recover=all -I driver/d3d9 test/native/ds_discard_test.cpp -o /tmp/dsd && /tmp/dsd
#include "d3d9_ds_discard.h"

#include <cstdio>

using namespace dxvk;
using Use = DsDiscardGuard::Use;
using At  = DsDiscardGuard::AtPresent;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

static const uint32_t N = DsDiscardGuard::kFramesBeforeDiscard;

// `frames` frames whose first use of the implicit depth-stencil is `use`; the result of the last Present.
static At run(DsDiscardGuard& g, uint32_t frames, Use use, bool autoBound = true) {
  At r = At::Keep;
  for (uint32_t i = 0; i < frames; i++) {
    CHECK(g.watching() == g.enabled());   // watching exactly while the field is on and not fallen back
    if (use != Use::None) {
      g.noteUse(use);
      CHECK(!g.watching());           // later uses in the frame cost the draw path nothing
      g.noteUse(Use::Other);          // and don't change the frame's first use
    }
    r = g.windowEnd(autoBound);
  }
  return r;
}

static void testOff() {
  DsDiscardGuard g;                   // the generic app profile
  CHECK(!g.watching());
  g.noteUse(Use::Other);
  CHECK(g.windowEnd(true) == At::Keep);
  CHECK(run(g, 200, Use::FullClear) == At::Keep);
  CHECK(!g.watching());
}

static void testEngages() {
  DsDiscardGuard g(true);
  CHECK(g.watching() && !g.discarding());
  CHECK(run(g, N - 1, Use::FullClear) == At::Keep);   // not yet: N - 1 frames
  CHECK(!g.discarding());
  CHECK(run(g, 1, Use::FullClear) == At::Discard);    // the N-th frame's Present discards
  CHECK(g.discarding());
  CHECK(run(g, 500, Use::FullClear) == At::Discard);
  // a frame that doesn't use it doesn't count against the guard, and the discard goes on
  CHECK(run(g, 3, Use::None) == At::Discard);
  // only while it is the bound depth-stencil
  CHECK(run(g, 1, Use::FullClear, false) == At::Keep);
  CHECK(g.discarding());
  CHECK(run(g, 1, Use::FullClear) == At::Discard);
}

static void testUnusedFramesDontCount() {
  DsDiscardGuard g(true);
  CHECK(run(g, N - 1, Use::FullClear) == At::Keep);
  CHECK(run(g, 10, Use::None) == At::Keep);           // not counted
  CHECK(run(g, 1, Use::FullClear) == At::Discard);
}

static void testMissBeforeEngaging() {
  DsDiscardGuard g(true);
  CHECK(run(g, 10, Use::FullClear) == At::Keep);
  CHECK(run(g, 1, Use::Other) == At::FellBack);       // off for the session, nothing was discarded yet
  CHECK(!g.enabled() && !g.watching());
  CHECK(run(g, 200, Use::FullClear) == At::Keep);
}

static void testMissAfterEngaging() {
  DsDiscardGuard g(true);
  CHECK(run(g, N, Use::FullClear) == At::Discard);
  CHECK(run(g, 1, Use::Other) == At::FellBack);       // the miss frame: its own Present keeps the surface
  CHECK(run(g, 200, Use::FullClear) == At::Keep);     // and every later one
  CHECK(!g.watching());
}

static void testReset() {
  DsDiscardGuard g(true);
  CHECK(run(g, N, Use::FullClear) == At::Discard);
  g.reset();                                           // a new implicit depth-stencil
  CHECK(g.watching());
  CHECK(run(g, N - 1, Use::FullClear) == At::Keep);
  CHECK(run(g, 1, Use::FullClear) == At::Discard);
  // a reset doesn't revive a guard that fell back
  CHECK(run(g, 1, Use::Other) == At::FellBack);
  g.reset();
  CHECK(!g.watching());
  CHECK(run(g, 200, Use::FullClear) == At::Keep);
  // a use noted before the reset doesn't carry over into the new surface's first frame
  DsDiscardGuard h(true);
  h.noteUse(Use::Other);
  h.reset();
  CHECK(h.watching());
  CHECK(run(h, N, Use::FullClear) == At::Discard);
}

// Two discard points per frame, EndScene then Present: the window before EndScene begins with the
// clear, the one from EndScene to Present uses nothing.
static void testSceneAndPresent() {
  DsDiscardGuard g(true);
  for (uint32_t i = 0; i + 1 < N; i++) {
    CHECK(run(g, 1, Use::FullClear) == At::Keep);   // EndScene
    CHECK(run(g, 1, Use::None) == At::Keep);        // Present
  }
  CHECK(run(g, 1, Use::FullClear) == At::Discard);  // the N-th frame's EndScene
  CHECK(run(g, 1, Use::None) == At::Discard);       // and its Present
  // a second scene that draws without clearing: off for the session
  CHECK(run(g, 1, Use::FullClear) == At::Discard);
  CHECK(run(g, 1, Use::Other) == At::FellBack);
  CHECK(run(g, 100, Use::FullClear) == At::Keep);
  // the same game from the start never gets the discard
  DsDiscardGuard h(true);
  CHECK(run(h, 1, Use::FullClear) == At::Keep);
  CHECK(run(h, 1, Use::Other) == At::FellBack);
  CHECK(run(h, 2 * N, Use::FullClear) == At::Keep);
}

// A use that isn't a full clear after a discard asks to take that discard back; nothing else does.
static void testTakeBack() {
  DsDiscardGuard g(true);
  CHECK(run(g, N - 1, Use::FullClear) == At::Keep);
  CHECK(!g.noteUse(Use::Other));                     // no discard yet: nothing to take back
  DsDiscardGuard h(true);
  CHECK(run(h, N, Use::FullClear) == At::Discard);
  CHECK(!h.noteUse(Use::FullClear));                 // the expected clear
  CHECK(h.windowEnd(true) == At::Discard);
  CHECK(!h.noteUse(Use::None) && h.watching());      // None isn't a use
  CHECK(h.noteUse(Use::Other));                      // a draw first: take the discard back
  CHECK(!h.noteUse(Use::Other));                     // once
  CHECK(h.windowEnd(true) == At::FellBack);
  CHECK(!h.noteUse(Use::Other));                     // off: nothing more
  // a discard point that kept the surface (not bound), or a window without a use, doesn't forget a
  // discard that an open pass may still carry
  DsDiscardGuard k(true);
  CHECK(run(k, N, Use::FullClear) == At::Discard);
  CHECK(k.windowEnd(false) == At::Keep);
  CHECK(k.windowEnd(true) == At::Discard);
  CHECK(k.windowEnd(false) == At::Keep);
  CHECK(k.noteUse(Use::Other));
  // a window that began with a full clear does: nothing dropped is needed after it
  DsDiscardGuard c(true);
  CHECK(run(c, N, Use::FullClear) == At::Discard);
  CHECK(!c.noteUse(Use::FullClear));
  CHECK(c.windowEnd(false) == At::Keep);
  CHECK(!c.noteUse(Use::Other));
  // nor does a reset
  DsDiscardGuard r(true);
  CHECK(run(r, N, Use::FullClear) == At::Discard);
  r.reset();
  CHECK(!r.noteUse(Use::Other));
}

static void testFullClear() {
  const uint32_t W = 3840, H = 2160;
  // D24S8: depth and stencil, no rectangles, the whole surface
  CHECK(dsClearIsFull(true, true, true, false, 0, 0, W, H, W, H));
  CHECK(!dsClearIsFull(true, false, true, false, 0, 0, W, H, W, H));    // stencil kept: not all of it
  CHECK(!dsClearIsFull(false, true, true, false, 0, 0, W, H, W, H));    // depth kept
  // D16: no stencil, so depth alone is all of it
  CHECK(dsClearIsFull(true, false, false, false, 0, 0, W, H, W, H));
  CHECK(!dsClearIsFull(false, false, false, false, 0, 0, W, H, W, H));
  // rectangles that don't reduce to the whole viewport
  CHECK(!dsClearIsFull(true, true, true, true, 0, 0, W, H, W, H));
  // a viewport or scissor short of the surface on any side
  CHECK(!dsClearIsFull(true, true, true, false, 1, 0, W - 1, H, W, H));
  CHECK(!dsClearIsFull(true, true, true, false, 0, 1, W, H - 1, W, H));
  CHECK(!dsClearIsFull(true, true, true, false, 0, 0, W - 1, H, W, H));
  CHECK(!dsClearIsFull(true, true, true, false, 0, 0, W, H - 1, W, H));
  // a viewport larger than the surface still covers it
  CHECK(dsClearIsFull(true, true, true, false, 0, 0, W + 64, H + 64, W, H));
  // a clear starting left of or above the surface is one the encoder skips
  CHECK(!dsClearIsFull(true, true, true, false, -1, 0, W + 1, H, W, H));
  CHECK(!dsClearIsFull(true, true, true, false, 0, -1, W, H + 1, W, H));
}

int main() {
  testOff();
  testEngages();
  testUnusedFramesDontCount();
  testMissBeforeEngaging();
  testMissAfterEngaging();
  testReset();
  testSceneAndPresent();
  testTakeBack();
  testFullClear();
  if (g_fail)
    return 1;
  std::printf("ok\n");
  return 0;
}
