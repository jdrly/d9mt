// Native unit test of the device's teardown after a dropped submit (#63). The driver's own
// MtlDeviceImpl destructor (driver/backend/mtl_device_impl.cpp; test/native/device_teardown_extract.py
// cuts it out by its anchors) runs on a fake device that owns sampler and depth-stencil caches,
// and the test counts their releases after member teardown:
//  - normal teardown: every sampler and depth-stencil state is released (after the drain);
//  - a context dropped a submit at process detach (the submissions are abandoned): none is, since
//    a committed prefix of the dropped serial, covered by no signal, may still reference them.
// It builds against a tree without #63 too, where the abandoned case fails.
//   scripts/test-residency.sh (builds it with the extraction; also against another tree's driver/)
#include "../../bridge/unix/exit_trace.h"
#include "../../driver/util/util_exit_trace.h"

#include <cassert>
#include <cstdlib>
#include <string_view>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <memory>
#include <unordered_map>
#include <utility>

#define unlikely(x) __builtin_expect(bool(x), 0)

static int g_fail = 0;
static uint32_t g_samplerReleases = 0u, g_dssReleases = 0u, g_drains = 0u;

namespace dxvk::backend {

  struct FakeTracker {
    bool isAbandoned = false;
    bool abandoned() const { return isAbandoned; }
    void drainAndStopPump() { g_drains++; }
  };
  namespace lifetime { static inline void detach(FakeTracker*) { } }

  struct MtlStateCache { void shutdown() { } };
  struct FakeWorkers { };

  // Rc<MtlSamplerStateImpl>: the last reference releases the sampler.
  struct FakeSampler { ~FakeSampler() { g_samplerReleases++; } };
  // WmtDepthStencil: releases a live handle.
  struct FakeDss {
    uint64_t h = 0u;
    explicit FakeDss(uint64_t handle) : h(handle) { }
    FakeDss(FakeDss&& o) noexcept : h(std::exchange(o.h, 0u)) { }
    FakeDss& operator = (FakeDss&& o) noexcept { if (h) g_dssReleases++; h = std::exchange(o.h, 0u); return *this; }
    ~FakeDss() { if (h) g_dssReleases++; }
  };

  struct MtlDeviceImpl {
    std::unique_ptr<FakeTracker> m_tracker;
    std::unordered_map<int, std::shared_ptr<FakeSampler>> m_samplerCache;
    std::unordered_map<int, FakeDss> m_dssoCache;
    std::unique_ptr<FakeWorkers> m_compileWorkers = std::make_unique<FakeWorkers>();
    MtlStateCache* stateCache() const { return nullptr; }
    ~MtlDeviceImpl();
  };

#include "device_dtor.inc"

}

using namespace dxvk::backend;

static exit_trace timeline = {};

static void mark(const char* event) {
  exit_record(&timeline, 100 + timeline.next, 7, 42, event);
}

static std::string_view record(unsigned slot) {
  return {timeline.lines[slot], EXIT_WIDTH};
}

static void testTrace() {
  mark("disabled");
  assert(timeline.next == 0 && !timeline.lines);

  char path[] = "/tmp/d9mt-test-XXXXXX";
  if (exit_trace_open(&timeline, path))
    std::abort();
  unlink(path);
  { dxvk::ExitScope scope("off enter", "off leave"); }
  assert(timeline.next == 0);
  dxvk::exitSink = mark;
  {
    dxvk::ExitScope device("device-body enter", "device-body leave");
    dxvk::ExitScope workers("compile-stop enter", "compile-stop leave");
  }
  dxvk::exitSink = nullptr;
  assert(timeline.next == 4);
  assert(record(0).find("#0000000000 00000000000000000100 0000000007 0000000042 device-body enter ") == 0);
  assert(record(1).find("compile-stop enter") != std::string_view::npos);
  assert(record(2).find("compile-stop leave") != std::string_view::npos);
  assert(record(3).find("device-body leave") != std::string_view::npos);

  for (auto [result, text] : { std::pair{EXIT_ATTEMPTED, "archive enter attempted"},
                               std::pair{EXIT_COMPLETED, "archive leave completed"},
                               std::pair{EXIT_EMPTY, "archive skipped empty"},
                               std::pair{EXIT_BUSY, "archive leave busy"},
                               std::pair{EXIT_FAILED, "archive leave failed"},
                               std::pair{EXIT_ASYNC, "archive async"},
                               std::pair{EXIT_TIMEOUT, "archive-wait timeout"} }) {
    mark(exit_flush_result(result));
    assert(record(timeline.next - 1).find(text) != std::string_view::npos);
  }

  while (timeline.next < EXIT_LINES)
    mark("fill");
  exit_record(&timeline, UINT64_MAX, UINT32_MAX, UINT32_MAX,
              "long event that must be truncated before crossing a slot boundary");
  assert(record(0).find("#0000000128 18446744073709551615 4294967295 4294967295 long event") == 0);
  assert(record(0).back() == '\n' && record(1).find("#0000000001 ") == 0);
  timeline.tags[1] = 3;
  mark("busy");
  assert(record(1).find("#0000000001 ") == 0);
  timeline.tags[2] = 6;
  mark("stale");
  assert(record(2).find("#0000000002 ") == 0);
  munmap(timeline.lines, EXIT_LINES * EXIT_WIDTH);
  timeline = {};
}

int main() {
  testTrace();
  for (bool abandoned : { false, true }) {
    g_samplerReleases = g_dssReleases = g_drains = 0u;
    { auto dev = std::make_unique<MtlDeviceImpl>();
      dev->m_tracker = std::make_unique<FakeTracker>();
      dev->m_tracker->isAbandoned = abandoned;
      dev->m_samplerCache.emplace(1, std::make_shared<FakeSampler>());
      dev->m_samplerCache.emplace(2, std::make_shared<FakeSampler>());
      dev->m_dssoCache.emplace(1, FakeDss(0xd501u));
      dev->m_dssoCache.emplace(2, FakeDss(0xd502u));
      dev.reset();                           // the production destructor, then member teardown
    }
    const char* what = abandoned ? "detach teardown (abandoned)" : "device teardown";
    const uint32_t want = abandoned ? 0u : 2u;
    if (g_samplerReleases != want || g_dssReleases != want || g_drains != 1u) {
      g_fail++;
      std::printf("FAIL %s: %u sampler and %u depth-stencil releases (want %u each), %u drains\n",
        what, g_samplerReleases, g_dssReleases, want, g_drains);
    }
  }
  std::printf("%s\n", g_fail ? "FAIL" : "ok");
  return g_fail ? 1 : 0;
}
