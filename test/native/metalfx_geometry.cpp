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
    fx::blitBoxes({300, 0, 3240, 2160}, {0, 0, width, width * 2 / 3}, dst, src);
    assert(dst[0].x == 300 && dst[0].y == 0 && dst[1].x == 3540 && dst[1].y == 2160);
    assert(src[0].x == 0 && src[1].x == int32_t(width));
  }

  auto checkClamp = [](int32_t l, int32_t t, int32_t r, int32_t b, dxvk::MtlRect want) {
    const auto got = fx::clampRect(l, t, r, b, 800, 600);
    assert(got.x == want.x && got.y == want.y && got.width == want.width && got.height == want.height);
  };
  checkClamp(0, 0, 800, 600, {0, 0, 800, 600});
  checkClamp(100, 50, 500, 350, {100, 50, 400, 300});
  checkClamp(-10, -10, 900, 700, {0, 0, 800, 600});
  checkClamp(700, 500, 900, 700, {700, 500, 100, 100});
  checkClamp(800, 0, 900, 600, {0, 0, 800, 600});  // nothing of the image: all of it
  checkClamp(500, 0, 100, 600, {0, 0, 800, 600});
}

static void testPool() {
  struct Slot { uint64_t serial; } slots[] = {{1}, {2}, {3}, {4}};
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
  assert(pool.acquire(key, 0, create) == &slots[3]);
  assert(!pool.acquire(key, 0, create));
  assert(pool.acquire(key, 1, create) == &slots[0] && attempts == 4);

  fx::Pool<Slot*> scenePool;
  Slot sceneSlots[] = {{1}, {2}, {3}};
  int sceneAttempts = 0;
  auto createScene = [&](Slot*) { return &sceneSlots[sceneAttempts++]; };
  fx::Key sceneKey = {2560, 1440, 3840, 2160};
  assert(scenePool.acquire(sceneKey, 0, createScene) == &sceneSlots[0]);
  assert(pool.acquire(key, 2, create) == &slots[0] && attempts == 4);
  assert(scenePool.acquire(sceneKey, 1, createScene) == &sceneSlots[0] && sceneAttempts == 1);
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

static void testSceneScale() {
  using dxvk::MtlExtent2D;
  using fx::SceneScalePhase;
  assert(!fx::parseSceneScale(nullptr));
  for (auto v : {"", "0", "0.499", "0.91", "nan", "inf", "0.67x"})
    assert(!fx::parseSceneScale(v));
  assert(fx::parseSceneScale("0.67") == 0.67f);
  auto dims = [](unsigned w, unsigned h, float scale, unsigned x, unsigned y) {
    auto d = fx::computeSceneScaleDims(w, h, scale);
    assert(d.width == x && d.height == y);
  };
  dims(3840, 2160, .5f, 1920, 1080);
  dims(3840, 2160, .67f, 2560, 1440);
  dims(3840, 2160, .75f, 2880, 1620);
  dims(2560, 1600, .75f, 1920, 1200);
  dims(2880, 1800, .5f, 1440, 900);
  dims(3456, 2234, .5f, 1728, 1118);
  dims(3456, 2234, .75f, 2592, 1676);
  dims(1280, 720, .5f, 640, 360);
  dims(1281, 721, .5f, 642, 362);
  dims(1279, 720, .75f, 0, 0);
  dims(1280, 719, .75f, 0, 0);
  for (float v : {0.f, .49f, .91f, NAN})
    dims(3840, 2160, v, 0, 0);
  assert(fx::sceneEligible(1728, 1118, 3456, 2234));
  assert(!fx::eligible(1728, 1118, 3456, 2234));
  assert(!fx::sceneEligible(1728, 1116, 3456, 2234));
  dims(1512, 949, .5f, 756, 476);
  dims(1512, 945, .5f, 768, 480);
  dims(1728, 1117, .5f, 864, 560);
  for (float scale : {.5f, .67f, .75f, .9f}) {
    auto check = [scale](uint32_t w, uint32_t h) {
      auto d = fx::computeSceneScaleDims(w, h, scale);
      assert(d.width >= 640 && d.height >= 360 && !(d.width & 1) && !(d.height & 1));
      assert(fx::sceneEligible(d.width, d.height, w, h));
      auto old = [scale](uint32_t n) { return 2u * uint32_t(double(n) * scale / 2 + 0.5); };
      const uint32_t g = std::gcd(w, h), rw = w / g, rh = h / g;
      MtlExtent2D before = {std::clamp(old(w), 640u, w - 2), std::clamp(old(h), 360u, h - 2)};
      if (rw <= 64 && rh <= 64) {
        const auto factor = std::max(2 * std::max((319 + rw) / rw, (179 + rh) / rh), old(g));
        before = {rw * factor, rh * factor};
      }
      assert(d == before || !fx::sceneEligible(before.width, before.height, w, h));
      assert(d == before || scale == .5f);
    };
    for (auto size : {MtlExtent2D{1512, 949}, {1512, 945}, {1728, 1117}, {1800, 1169}, {1800, 1125},
                      {2056, 1329}, {2056, 1285}, {1920, 1080}, {2560, 1440}, {3024, 1898},
                      {3024, 1964}, {3840, 2160}, {5120, 2880}})
      check(size.width, size.height);
    for (uint32_t w = 1280; w <= 5120; w += 7)
      for (uint32_t h = 720; h <= 2880; h += 5)
        check(w, h);
  }

  fx::SceneScale scene;
  scene.reset({3840, 2160}, 4, .5f);
  scene.bindScaled();
  assert(!scene.active() && !scene.inScene() && scene.msaaBlocked);
  scene.reset({800, 600}, 4, .5f);
  assert(!scene.active() && !scene.msaaBlocked);
  scene.reset({3840, 2160}, 4, 0);
  assert(!scene.active() && !scene.msaaBlocked);
  scene.reset({3840, 2160}, 1, .5f);
  assert(!scene.msaaBlocked);
  assert(scene.mirrorClear() && !scene.clearStencil());
  assert(!scene.drawBackbuffer(false, -1) && !scene.finish());
  assert(scene.phase == SceneScalePhase::Idle);
  scene.bindScaled();
  assert(!scene.mirrorClear() && scene.phase == SceneScalePhase::Scene3D);
  assert(!scene.drawBackbuffer(false, -1));
  assert(scene.inScene() && scene.phase == SceneScalePhase::PostComposite);
  assert(!scene.drawBackbuffer(true, 0));
  assert(scene.clearStencil() && scene.drawBackbuffer(false, 0) && scene.drawBackbuffer(true, -.5f));
  assert(scene.finish() && scene.phase == SceneScalePhase::NativeUI);
  scene.bindScaled();
  assert(!scene.inScene() && !scene.finish());
  assert(!scene.finish(true) && scene.phase == SceneScalePhase::Idle);
  for (bool composite : {false, true}) {
    scene.bindScaled();
    if (composite)
      assert(!scene.drawBackbuffer(false, 0));
    assert(scene.finish(true) && scene.phase == SceneScalePhase::Idle);
  }
  scene.bindScaled();
  scene.reset({2560, 1600}, 1, .75f);
  assert(scene.mirrorClear() && scene.scaled.width == 1920);
  scene.reset({800, 600}, 1, .75f);
  assert(!scene.active() && !scene.inScene());

  MtlExtent2D size{3840, 2160}, scaled{1920, 1080};
  dxvk::MtlViewport vp{.5f, .5f, 3840, 2160, 0, 1, {0, 0, 3840, 2160}};
  fx::scaleViewport(vp, size, scaled);
  assert(vp.originX == .25f && vp.width == 1920 && vp.height == 1080 && vp.scissor.height == 1080);
  vp = {100.5f, 40.5f, 800, 600, 0, 1, {110, 50, 80, 60}};
  fx::scaleViewport(vp, size, scaled);
  assert(vp.originX == 50.25f && vp.originY == 20.25f && vp.width == 400 && vp.height == 300);
  assert(vp.scissor.x == 55 && vp.scissor.y == 25 && vp.scissor.width == 40 && vp.scissor.height == 30);
  auto rect = fx::scaleRect({3800, 2140, UINT32_MAX, UINT32_MAX}, size, scaled);
  assert(rect.x == 1900 && rect.y == 1070 && rect.width == 20 && rect.height == 10);
  vp.scissor = {UINT32_MAX, 0, 20, 10};
  fx::scaleViewport(vp, size, scaled);
  assert(vp.scissorEmpty);
}

int main() {
  testSceneScale();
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
