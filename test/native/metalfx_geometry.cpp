#include "../../driver/mtl/mtl_metalfx.h"
#include "../../bridge/winemetal_thunks.h"

#include <cassert>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdlib>

using namespace dxvk::backend;

static_assert(sizeof(WMTLayerProps) == 72);
static_assert(offsetof(WMTLayerProps, pixel_format) == 36);
static_assert(offsetof(WMTLayerProps, query_backing) == 44);
static_assert(offsetof(WMTLayerProps, backing) == 48);
static_assert(sizeof(unixcall_generic_obj_ptr_noret) == 16);
static_assert(sizeof(unixcall_generic_obj_constptr_noret) == 16);

struct Presenter {
  using Clock = std::chrono::steady_clock;
  static constexpr int kGeometryResendMs = 500;
  static int64_t msSince(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count();
  }

  Presenter* m_device = this;
  Presenter& appProfile() { return *this; }
  Presenter& deviceInfo() { return *this; }
  uint32_t maxTextureSize2D = 16384;
  bool promotion = false;
  struct { bool vsync = true; } m_desc;
  obj_handle_t m_layer = 1;
  WMTLayerProps current = {}, pending = {};
  unsigned writes = 0;

  void MetalLayer_getProps(obj_handle_t, WMTLayerProps* out) {
    assert(out->query_backing == fx::enabled(std::getenv("D9MT_METALFX")));
    *out = current;
  }
  void MetalLayer_setProps(obj_handle_t, const WMTLayerProps* in) {
    pending = *in;
    writes++;
  }

#define logLayer(...) ((void)external)
#include "sync.inc"
#undef logLayer

  void check(uint32_t w, uint32_t h, double scale, double bw, double bh,
             double expectedW, double expectedH, double expectedScale) {
    current.backing = { scale, bw, bh };
    const auto before = writes;
    syncLayerGeometry(w, h);
    syncLayerGeometry(w, h);
    if (writes != before)
      current = pending;
    assert(current.drawable_width == expectedW && current.drawable_height == expectedH);
    assert(current.contents_scale == expectedScale);
    syncLayerGeometry(w, h);
    assert(writes <= before + 1);
  }
};

int main() {
  Presenter p;
  p.current.contents_scale = 1;
  p.current.drawable_width = 1920;
  p.current.drawable_height = 1080;
  if (!fx::enabled(std::getenv("D9MT_METALFX"))) {
    p.check(1920, 1080, 2, 1920, 1080, 1920, 1080, 1);
    assert(p.writes == 0);
    p.current.contents_scale = 2;
    p.check(1280, 720, 2, 1280, 720, 1280, 720, 2);
    return 0;
  }
  p.check(1920, 1080, 2, 1920, 1080, 3840, 2160, 2);
  p.check(3840, 2160, 2, 1920, 1080, 3840, 2160, 2);
  p.check(1920, 1080, 1, 1920, 1080, 1920, 1080, 1);
  p.check(1920, 1080, 2, 1919.9, 1080.1, 3840, 2160, 2);
  p.current.contents_scale = 1;
  p.check(1920, 1080, 2, 1920, 1080, 3840, 2160, 2);
  p.check(1280, 720, 2, 1280, 720, 2560, 1440, 2);
  p.check(1280, 720, 2, 1280, 800, 1280, 720, 2);
  p.check(1280, 720, 2, 1920, 1080, 1280, 720, 2);
  p.check(10000, 6000, 2, 10000, 6000, 10000, 6000, 2);
  p.check(1280, 720, 0, 0, 0, 1280, 720, 2);
  p.check(1280, 720, 2, NAN, INFINITY, 1280, 720, 2);
}
