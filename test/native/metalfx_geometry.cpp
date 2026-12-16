#include "../../driver/mtl/mtl_metalfx.h"
#include "../../bridge/winemetal_thunks.h"

#include <cassert>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <memory>

using dxvk::MtlPresentTarget;

using namespace dxvk::backend;

static_assert(sizeof(WMTMetalFXHostSnapshot) == 56);
static_assert(offsetof(WMTMetalFXHostSnapshot, backing_scale) == 48);
static_assert(offsetof(WMTLayerBacking, host) == 24);
static_assert(sizeof(WMTLayerProps) == 128);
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
  bool m_managedHost = false;
  std::shared_ptr<const MtlPresentTarget> m_traceTarget;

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
    current.backing = { scale, bw, bh, current.backing.host };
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

static void testFit() {
  auto check = [](uint32_t w, uint32_t h, uint32_t dw, uint32_t dh,
                  uint32_t x, uint32_t y, uint32_t fw, uint32_t fh, bool eligible) {
    auto fit = fx::computeFitRect(w, h, dw, dh);
    assert(fit.x == x && fit.y == y && fit.width == fw && fit.height == fh);
    assert(fx::eligible(w, h, fw, fh) == eligible);
  };
  check(2560, 1440, 3840, 2160, 0, 0, 3840, 2160, true);
  check(1920, 1080, 3840, 2160, 0, 0, 3840, 2160, true);
  check(3200, 1800, 3840, 2160, 0, 0, 3840, 2160, true);
  check(1920, 1280, 3840, 2160, 300, 0, 3240, 2160, true);
  check(1920, 1080, 3456, 2234, 0, 145, 3456, 1944, true);
  check(1920, 1080, 3456, 2160, 0, 108, 3456, 1944, true);
  check(1280, 720, 3840, 2160, 0, 0, 3840, 2160, false);
  check(1920, 1080, 1921, 1080, 0, 0, 1920, 1080, false);
  check(1920, 1080, 3457, 2235, 0, 145, 3457, 1944, false);
  check(1920, 1280, 3841, 2160, 300, 0, 3240, 2160, true);
  check(0, 100, 200, 200, 0, 0, 0, 0, false);
  check(100, 100, 200, 0, 0, 0, 0, 0, false);
  check(UINT32_MAX, 1, 1, 2, 0, 0, 1, 1, false);
  check(1u << 31, 1u << 31, UINT32_MAX, UINT32_MAX, 0, 0, UINT32_MAX, UINT32_MAX, true);
  check(UINT32_MAX, UINT32_MAX - 2, UINT32_MAX, UINT32_MAX,
        0, 1, UINT32_MAX, UINT32_MAX - 2, false);
  for (auto width : {1920u, 3240u}) {
    dxvk::MtlOffset3D dst[2], src[2];
    fx::blitBoxes({300, 0, 3240, 2160}, width, width * 2 / 3, dst, src);
    assert(dst[0].x == 300 && dst[0].y == 0 && dst[1].x == 3540 && dst[1].y == 2160);
    assert(src[0].x == 0 && src[1].x == int32_t(width));
  }
}

static void testPool() {
  struct Slot { uint64_t serial; } slots[] = {{1}, {2}, {3}};
  fx::Pool<Slot*> pool;
  fx::Key key = {1920, 1280, 3240, 2160};
  int attempts = 0;
  auto create = [&](Slot*) { return &slots[attempts++]; };
  assert(!pool.acquire(key, 0, [&](Slot*) { return pool.fail(WMTFXPressure); }));
  assert(!pool.acquire(key, 0, create) && !attempts);
  for (unsigned i = 0; i < 16 && !attempts; i++)
    pool.acquire(key, 0, create);
  assert(attempts == 1);
  assert(pool.acquire(key, 0, create) == &slots[1]);
  assert(pool.acquire(key, 0, create) == &slots[2]);
  assert(!pool.acquire(key, 0, create));
  assert(pool.acquire(key, 1, create) == &slots[0] && attempts == 3);
}

static void testHost() {
  WMTMetalFXHostSnapshot host = { 0x4858464Du, 1, 1, 7, 1920, 1280, 3840, 2160, 300, 0, 3240, 2160, 2 };
  assert(WMTFXValidHost(&host, 7));
  assert(!WMTFXValidHost(nullptr, 0) && !WMTFXValidHost(&host, 8));
  for (auto field : { &WMTMetalFXHostSnapshot::magic, &WMTMetalFXHostSnapshot::version,
                      &WMTMetalFXHostSnapshot::active, &WMTMetalFXHostSnapshot::generation,
                      &WMTMetalFXHostSnapshot::client_w, &WMTMetalFXHostSnapshot::host_h,
                      &WMTMetalFXHostSnapshot::fit_w }) {
    auto bad = host;
    bad.*field = 0;
    assert(!WMTFXValidHost(&bad, 0));
  }
  auto bad = host;
  bad.fit_x = UINT32_MAX;
  assert(!WMTFXValidHost(&bad, 0));
  for (double scale : {0.0, -1.0, double(NAN), double(INFINITY)}) {
    bad = host;
    bad.backing_scale = scale;
    assert(!WMTFXValidHost(&bad, 0));
  }

  Presenter p;
  p.current.backing.host = host;
  p.check(1920, 1280, 2, 960, 640, 3840, 2160, 2);
  assert(p.m_managedHost);
  assert(bool(p.m_traceTarget) == p.m_fxTrace);
  if (p.m_fxTrace)
    assert(p.m_traceTarget->generation == 7 && p.m_traceTarget->width == 3840);
  p.current.backing.host = { host.magic, 1, 1, 8, 1920, 1280, 1920, 1080, 150, 0, 1620, 1080, 1 };
  p.check(1920, 1280, 2, 960, 640, 1920, 1080, 1);
  host.generation = 9;
  p.current.backing.host = host;
  p.check(1920, 1280, 1, 1920, 1280, 3840, 2160, 2);
  p.current.backing.host = {};
  p.check(1920, 1280, 1, 1920, 1280, 1920, 1280, 1);
  assert(!p.m_managedHost && (!p.m_traceTarget || !p.m_traceTarget->generation));
}

static void testGeometry() {
  Presenter p;
  p.current.contents_scale = 1;
  p.current.drawable_width = 1920;
  p.current.drawable_height = 1080;
  if (!fx::enabled(std::getenv("D9MT_METALFX"))) {
    p.check(1920, 1080, 2, 1920, 1080, 1920, 1080, 1);
    assert(p.writes == 0);
    p.current.contents_scale = 2;
    p.check(1280, 720, 2, 1280, 720, 1280, 720, 2);
    return;
  }
  testHost();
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

int main() {
  testFit();
  testPool();
#ifdef _WIN32
  testGeometry();
#else
  unsetenv("D9MT_METALFX");
  testGeometry();
  setenv("D9MT_METALFX", "0", 1);
  testGeometry();
  setenv("D9MT_METALFX", "1", 1);
  testGeometry();
  setenv("D9MT_METALFX_TRACE", "1", 1);
  testGeometry();
#endif
}
