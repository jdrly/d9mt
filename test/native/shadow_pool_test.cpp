// Native unit test of the shadow-map backing pool (ADR-0009): compiles the driver's real
// MtlDeviceImpl::createImageView and MtlContextImpl::renameShadowTexture (extracted by
// test/native/shadow_pool_extract.py) against a thread-safe mock Metal handle table and
// mock SubmissionTracker, verifying:
//   1. ADR-0001 view handle retirement on rename when multiple views share a key (both views
//      created before the pool existed and views created after pool initialization): no handle
//      is released while in flight, and every retired handle is checked and released once its
//      serial retires.
//   2. Thread safety (ThreadSanitizer + ASan/UBSan): an app thread concurrently creating and
//      destroying views while the CS thread grows ShadowBackingPool and renames across backings.
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#define unlikely(x) __builtin_expect(bool(x), 0)

using obj_handle_t = uint64_t;

static std::atomic<int> g_fail{0};

#define CHECK(expr) do { \
  if (!(expr)) { \
    std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); \
    std::abort(); \
  } \
} while (false)

// Thread-safe mock Objective-C / Metal texture handle reference count and lifetime tracker.
namespace mock_mtl {

  struct HandleState {
    int      refs = 0;
    uint64_t lastUseSerial = 0u;
    bool     checked = false;
    obj_handle_t backing = 0u;
  };

  static std::mutex g_mu;
  static std::unordered_map<obj_handle_t, HandleState> g_handles;
  static std::atomic<obj_handle_t> g_nextHandle{0x1000u};
  static std::atomic<uint64_t>     g_completed{0u};

  obj_handle_t allocHandle(obj_handle_t backing = 0u) {
    obj_handle_t h = g_nextHandle.fetch_add(1u, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(g_mu);
    g_handles[h] = { 1, 0u, false, backing };
    return h;
  }

  void retain(obj_handle_t h) {
    if (!h)
      return;
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_handles.find(h);
    if (it == g_handles.end() || it->second.refs <= 0) {
      g_fail++;
      std::printf("FAIL retain of dead handle %llu\n", (unsigned long long)h);
      return;
    }
    it->second.refs++;
  }

  void stampUse(obj_handle_t h, uint64_t serial) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_handles.find(h);
    if (it != g_handles.end() && serial > it->second.lastUseSerial)
      it->second.lastUseSerial = serial;
  }

  void checkRelease(obj_handle_t h, const char* what) {
    if (!h)
      return;
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_handles.find(h);
    if (it == g_handles.end())
      return;
    it->second.checked = true;
    if (it->second.refs == 1) {
      uint64_t done = g_completed.load(std::memory_order_acquire);
      if (it->second.lastUseSerial > done) {
        g_fail++;
        std::printf("FAIL early checkRelease(%s) handle=%llu lastUse=%llu completed=%llu\n",
          what, (unsigned long long)h, (unsigned long long)it->second.lastUseSerial,
          (unsigned long long)done);
      }
    }
  }

  void release(obj_handle_t h, bool fromWmtDtor = false) {
    if (!h)
      return;
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_handles.find(h);
    if (it == g_handles.end() || it->second.refs <= 0) {
      g_fail++;
      std::printf("FAIL double release of handle %llu\n", (unsigned long long)h);
      return;
    }
    if (it->second.refs == 1) {
      uint64_t done = g_completed.load(std::memory_order_acquire);
      if (it->second.lastUseSerial > done) {
        g_fail++;
        std::printf("FAIL ADR-0001 premature release (%s) handle=%llu lastUse=%llu completed=%llu\n",
          fromWmtDtor ? "WmtTexture dtor" : "NSObject_release",
          (unsigned long long)h, (unsigned long long)it->second.lastUseSerial,
          (unsigned long long)done);
      }
    }
    it->second.refs--;
  }

  int refCount(obj_handle_t h) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_handles.find(h);
    return it == g_handles.end() ? -1 : it->second.refs;
  }

  int liveHandleCount() {
    std::lock_guard<std::mutex> lk(g_mu);
    int n = 0;
    for (const auto& kv : g_handles)
      if (kv.second.refs > 0)
        n++;
    return n;
  }

  void reset() {
    std::lock_guard<std::mutex> lk(g_mu);
    g_handles.clear();
    g_completed.store(0u, std::memory_order_release);
  }

}

static inline void NSObject_release(obj_handle_t h) { mock_mtl::release(h, false); }

namespace dxvk {

  // Minimal intrusive Rc matching DXVK's Rc API used by createImageView/renameShadowTexture.
  class RcObject {
  public:
    virtual ~RcObject() = default;
    void incRef() { m_ref.fetch_add(1u, std::memory_order_relaxed); }
    void decRef() {
      if (m_ref.fetch_sub(1u, std::memory_order_acq_rel) == 1u)
        delete this;
    }
  private:
    std::atomic<uint32_t> m_ref{0u};
  };

  template <typename T>
  class Rc {
  public:
    Rc() = default;
    Rc(std::nullptr_t) : m_p(nullptr) { }
    Rc(T* p) : m_p(p) { if (m_p) m_p->incRef(); }
    Rc(const Rc& o) : m_p(o.m_p) { if (m_p) m_p->incRef(); }
    Rc(Rc&& o) noexcept : m_p(std::exchange(o.m_p, nullptr)) { }
    template <typename U>
    Rc(const Rc<U>& o) : m_p(o.ptr()) { if (m_p) m_p->incRef(); }
    template <typename U>
    Rc(Rc<U>&& o) noexcept : m_p(o.release()) { }
    ~Rc() { if (m_p) m_p->decRef(); }
    Rc& operator = (const Rc& o) {
      if (o.m_p) o.m_p->incRef();
      if (m_p) m_p->decRef();
      m_p = o.m_p;
      return *this;
    }
    Rc& operator = (Rc&& o) noexcept {
      if (this != &o) {
        if (m_p) m_p->decRef();
        m_p = std::exchange(o.m_p, nullptr);
      }
      return *this;
    }
    T* ptr() const { return m_p; }
    T* operator -> () const { return m_p; }
    T* release() { return std::exchange(m_p, nullptr); }
    bool operator == (std::nullptr_t) const { return m_p == nullptr; }
    bool operator != (std::nullptr_t) const { return m_p != nullptr; }
  private:
    T* m_p = nullptr;
  };

}

namespace dxvk::backend {

  namespace lifetime {
    inline void checkRelease(obj_handle_t h, const char* what) {
      mock_mtl::checkRelease(h, what);
    }
  }

  class WmtTexture {
  public:
    WmtTexture() = default;
    WmtTexture(WmtTexture&& o) noexcept : m_h(std::exchange(o.m_h, 0u)) { }
    WmtTexture& operator = (WmtTexture&& o) noexcept {
      if (this != &o) {
        reset();
        m_h = std::exchange(o.m_h, 0u);
      }
      return *this;
    }
    WmtTexture(const WmtTexture&) = delete;
    WmtTexture& operator = (const WmtTexture&) = delete;
    ~WmtTexture() { reset(); }

    static WmtTexture adopt(obj_handle_t h) { WmtTexture r; r.m_h = h; return r; }
    static WmtTexture retain(obj_handle_t h) {
      mock_mtl::retain(h);
      WmtTexture r;
      r.m_h = h;
      return r;
    }
    void reset() {
      if (m_h) {
        mock_mtl::release(m_h, true);
        m_h = 0u;
      }
    }
    obj_handle_t detach() { return std::exchange(m_h, 0u); }
    obj_handle_t handle() const { return m_h; }
    explicit operator bool () const { return m_h != 0u; }
  private:
    obj_handle_t m_h = 0u;
  };

  struct MtlObjectHandle {
    obj_handle_t raw = 0u;
    MtlObjectHandle() = default;
    explicit MtlObjectHandle(obj_handle_t h) : raw(h) { }
  };

  struct MtlTextureHandle {
    MtlObjectHandle tex;
    uint32_t generation = 0u;
  };

  struct MtlTextureViewHandle {
    MtlObjectHandle tex;
  };

  struct MtlImageCreateInfo {
    uint32_t category = 0u;
    uint32_t format = 260u;
  };

  struct MtlImageViewKey {
    uint32_t format = 260u;
    uint32_t usage  = 0u;
    bool operator == (const MtlImageViewKey& o) const {
      return format == o.format && usage == o.usage;
    }
  };

  struct MtlSamplerKey { };
  class MtlSamplerState : public RcObject { };

  using MtlMemCategory = uint32_t;
  class MtlDeviceImpl;
  struct MtlResidencyTracker {
    std::atomic<uint64_t> pending{0};
    uint64_t pendingBytes() const { return pending.load(); }
    uint64_t estimated = 0;
    void accountUnreportedBytes(uint64_t bytes) { estimated += bytes; }
    void serialRetired(uint64_t) { }
    uint32_t beforeSubmitCalls = 0u;
    bool beforeSubmit(uint64_t serial) { CHECK(serial == 0u); beforeSubmitCalls++; return true; }
    void releaseCommitted(uint64_t) { }
  };

#include "shadow_pool.inc"

  class MtlTextureViewImpl;

  class MtlTexture : public RcObject {
  public:
    MtlTextureHandle texture;
    uint64_t trackingSerial() const { return 1u; }
  };

  class MtlTextureView : public RcObject {
  public:
    MtlTextureViewHandle view;
    Rc<MtlTexture>       image;
    MtlImageViewKey      key;
    uint64_t             gpuResourceId = 0u;
    uint8_t              kind = 0xFEu;
  };

  class SubmissionTracker {
  public:
    uint64_t completedSerial() const {
      return mock_mtl::g_completed.load(std::memory_order_acquire);
    }
    uint64_t completedSerialCached() const {
      return completedSerial();
    }
    uint64_t nextSerial() const {
      return m_nextSerial.load(std::memory_order_acquire);
    }
    void setNextSerial(uint64_t s) {
      m_nextSerial.store(s, std::memory_order_release);
    }
    bool failRetirement = false;
    void retireAfter(uint64_t serial, std::function<void()> fn) {
      std::lock_guard<std::mutex> lk(m_mu);
      if (std::exchange(failRetirement, false))
        throw std::bad_alloc();
      m_pending.push_back({ serial, std::move(fn) });
    }
    void advanceCompleted(uint64_t serial) {
      mock_mtl::g_completed.store(serial, std::memory_order_release);
      std::vector<std::function<void()>> ready;
      {
        std::lock_guard<std::mutex> lk(m_mu);
        auto it = m_pending.begin();
        while (it != m_pending.end()) {
          if (it->first <= serial) {
            ready.push_back(std::move(it->second));
            it = m_pending.erase(it);
          } else {
            ++it;
          }
        }
      }
      for (auto& fn : ready)
        fn();
    }
    size_t pendingCount() {
      std::lock_guard<std::mutex> lk(m_mu);
      return m_pending.size();
    }
  private:
    std::mutex m_mu;
    std::vector<std::pair<uint64_t, std::function<void()>>> m_pending;
    std::atomic<uint64_t> m_nextSerial{1u};
  };

  class MtlTextureImpl : public MtlTexture {
  public:
    WmtTexture         owned;
    uint64_t           gpuResourceId = 0u;
    uint64_t           bytes = 16u << 20;
    MtlImageCreateInfo info;
    MtlDeviceImpl*     residencyDevice = nullptr;
    bool               renameable = true;
    uint64_t           fxBytes = 0;
    struct { uint32_t width = 2048, height = 2048; } extent;
    std::vector<MtlTextureViewImpl*> liveViews;
    std::shared_ptr<ShadowBackingPool> shadowPool = std::make_shared<ShadowBackingPool>();
#include "shadow_stamp.inc"
    ~MtlTextureImpl() override;
  };

  class MtlTextureViewImpl : public MtlTextureView {
  public:
    WmtTexture     owned;
    MtlDeviceImpl* residencyDevice = nullptr;
    ~MtlTextureViewImpl() override;
  };

  class MtlDeviceImpl : public MtlResidencyTracker {
  public:
    ShadowBudget shadowBudget;
    uint64_t shadowCapBytes = 512u << 20;
    MtlDeviceImpl& memoryProfile() { return *this; }
    SubmissionTracker& submissions() { return m_submissions; }

    std::function<void()> duringAllocation;
    WmtTexture createRawTexture(const MtlImageCreateInfo&, uint64_t, uint64_t* outGpuId) {
      if (duringAllocation)
        duringAllocation();
      obj_handle_t h = mock_mtl::allocHandle();
      if (outGpuId)
        *outGpuId = h;
      return WmtTexture::adopt(h);
    }

    WmtTexture createRawTextureView(obj_handle_t backing, const MtlImageCreateInfo&,
                                    const MtlImageViewKey&, uint64_t* outGpuId, uint8_t* outKind) {
      if (++m_rawViewsCreated == failView)
        return {};
      obj_handle_t h = mock_mtl::allocHandle(backing);
      if (outGpuId)
        *outGpuId = h;
      if (outKind)
        *outKind = 0u;
      return WmtTexture::adopt(h);
    }

    Rc<MtlTextureView> createImageView(const Rc<MtlTexture>& image, const MtlImageViewKey& key);

    uint32_t failView = 0u;
    uint64_t refunded = 0u;
    uint64_t destroyed = 0u;
    void memSub(uint32_t, uint64_t bytes) { refunded += bytes; }
    MtlDeviceImpl& residency() { return *this; }
    void allocDestroyed(obj_handle_t h, void*, uint64_t serial, uint64_t bytes) {
      destroyed += bytes;
      CHECK(destroyed == refunded || destroyed == refunded + estimated);
      pending += bytes;
      auto release = [this, h, bytes] {
        lifetime::checkRelease(h, "texture");
        NSObject_release(h);
        pending -= bytes;
      };
      if (serial > submissions().completedSerial())
        submissions().retireAfter(serial, release);
      else
        release();
    }
    std::atomic<uint32_t> m_rawViewsCreated{0u};
  private:
    SubmissionTracker m_submissions;
  };

#include "shadow_retire.inc"

  enum : uint32_t { DirtyResources = 1u << 0 };

  struct StageBindings {
    std::array<Rc<MtlTextureView>, 4> textures;
    uint32_t dirtyTextures = 0u;
  };

  class MtlContextImpl {
  public:
    MtlDeviceImpl* m_device = nullptr;
    uint32_t       m_shadowPoolSize = 12u;
    uint64_t       m_currentSerial = 1u;
    uint32_t       m_dirty = 0u;
    std::array<StageBindings, 2> m_bindings;
    std::vector<Rc<MtlTexture>>  m_keepAlive;

    enum class ShadowFallbackReason { Pool, Allocation };
    ShadowFallbackReason reason = ShadowFallbackReason::Pool;
    void noteReorderFallback(ShadowFallbackReason r) { reason = r; }
    void ensureCommandBuffer() { }
    struct FxSlot { Rc<MtlTextureView> output; };
    struct { std::array<FxSlot*, 3> slots = {}; } m_fx;
    bool shadowFrameFits();
    bool admitShadowFrame(uint64_t completed);
    bool renameShadowTexture(MtlTextureImpl* img);
  };

#include "create_image_view.inc"
#include "rename_shadow_texture.inc"

}

using namespace dxvk;
using namespace dxvk::backend;

static Rc<MtlTextureImpl> makeShadowTex(MtlDeviceImpl& dev) {
  Rc<MtlTextureImpl> img = new MtlTextureImpl();
  uint64_t gid = 0u;
  img->owned = dev.createRawTexture(img->info, img->bytes, &gid);
  img->texture.tex = MtlObjectHandle(img->owned.handle());
  img->gpuResourceId = gid;
  img->residencyDevice = &dev;
  img->renameable = true;
  return img;
}

static void testDuplicateKeyRetirement() {
  mock_mtl::reset();
  MtlDeviceImpl dev;
  MtlContextImpl ctx;
  ctx.m_device = &dev;
  ctx.m_shadowPoolSize = 4u;
  ctx.m_currentSerial = 10u;
  dev.submissions().setNextSerial(10u);

  Rc<MtlTextureImpl> img = makeShadowTex(dev);
  MtlImageViewKey kDsv{260u, 1u};
  // Two views sharing one key created BEFORE the pool exists (like m_dsvReadWrite + m_dsvReadOnly).
  Rc<MtlTextureView> v1 = dev.createImageView(Rc<MtlTexture>(img.ptr()), kDsv);
  Rc<MtlTextureView> v2 = dev.createImageView(Rc<MtlTexture>(img.ptr()), kDsv);
  obj_handle_t h1 = static_cast<MtlTextureViewImpl*>(v1.ptr())->owned.handle();
  obj_handle_t h2 = static_cast<MtlTextureViewImpl*>(v2.ptr())->owned.handle();
  if (h1 == h2) {
    g_fail++;
    std::printf("FAIL expected distinct pre-pool view handles\n");
  }
  // Both handles are used in flight on serial 10.
  mock_mtl::stampUse(h1, 10u);
  mock_mtl::stampUse(h2, 10u);

  if (!ctx.renameShadowTexture(img.ptr())) {
    g_fail++;
    std::printf("FAIL first renameShadowTexture failed\n");
  }
  // Neither pre-pool handle may have been released while serial 10 is still in flight.
  if (mock_mtl::refCount(h1) <= 0 || mock_mtl::refCount(h2) <= 0) {
    g_fail++;
    std::printf("FAIL pre-pool handle released before serial 10 retired (refs h1=%d h2=%d)\n",
      mock_mtl::refCount(h1), mock_mtl::refCount(h2));
  }

  // Create a third view with the same key AFTER the pool exists: must reuse active backing's cached view.
  const uint32_t rawBefore = dev.m_rawViewsCreated.load();
  Rc<MtlTextureView> v3 = dev.createImageView(Rc<MtlTexture>(img.ptr()), kDsv);
  if (dev.m_rawViewsCreated.load() != rawBefore) {
    g_fail++;
    std::printf("FAIL createImageView created duplicate raw view when active backing already cached key\n");
  }
  obj_handle_t h3 = static_cast<MtlTextureViewImpl*>(v3.ptr())->owned.handle();
  mock_mtl::stampUse(h3, 11u);

  ctx.m_currentSerial = 11u;
  dev.submissions().setNextSerial(11u);
  if (!ctx.renameShadowTexture(img.ptr())) {
    g_fail++;
    std::printf("FAIL second renameShadowTexture failed\n");
  }
  if (mock_mtl::refCount(h3) <= 0) {
    g_fail++;
    std::printf("FAIL post-pool handle released before serial 11 retired\n");
  }

  // Drop references and retire everything.
  v1 = nullptr;
  v2 = nullptr;
  v3 = nullptr;
  ctx.m_keepAlive.clear();
  img = nullptr;
  dev.submissions().advanceCompleted(100u);

  if (mock_mtl::liveHandleCount() != 0) {
    g_fail++;
    std::printf("FAIL leaked %d Metal handles after retirement\n", mock_mtl::liveHandleCount());
  }
}

static void checkViews(MtlTextureImpl* img) {
  std::lock_guard<std::mutex> lock(img->shadowPool->viewMutex);
  std::lock_guard<std::mutex> handles(mock_mtl::g_mu);
  CHECK(img->owned.handle() == img->texture.tex.raw);
  CHECK(img->gpuResourceId == img->owned.handle());
  for (auto* v : img->liveViews) {
    CHECK(v->owned.handle() == v->view.tex.raw);
    CHECK(v->gpuResourceId == v->owned.handle());
    CHECK(mock_mtl::g_handles.at(v->owned.handle()).backing == img->owned.handle());
  }
}

static void testFailedRename() {
  mock_mtl::reset();
  MtlDeviceImpl dev;
  MtlContextImpl ctx;
  ctx.m_device = &dev;
  ctx.m_shadowPoolSize = 2u;
  auto img = makeShadowTex(dev);
  auto a = dev.createImageView(img, {260u, 1u});
  auto b = dev.createImageView(img, {260u, 1u});
  auto c = dev.createImageView(img, {260u, 2u});
  ctx.m_bindings[0].textures[1] = a;
  ctx.m_bindings[1].textures[2] = c;
  const auto original = img->gpuResourceId;
  const auto ha = a->gpuResourceId, hb = b->gpuResourceId, hc = c->gpuResourceId;
  dev.failView = dev.m_rawViewsCreated + 2u;
  bool renamed = ctx.renameShadowTexture(img.ptr());
  checkViews(img.ptr());
  CHECK(ctx.reason == MtlContextImpl::ShadowFallbackReason::Allocation);
  CHECK(dev.refunded == img->bytes && img->shadowPool->backings.empty() && dev.shadowBudget.pools.empty());
  CHECK(!renamed && img->texture.generation == 0u && img->gpuResourceId == original);
  CHECK(a->gpuResourceId == ha && b->gpuResourceId == hb && c->gpuResourceId == hc);
  CHECK(!ctx.m_dirty && ctx.m_keepAlive.empty() && !dev.submissions().pendingCount());
  CHECK(mock_mtl::liveHandleCount() == 4);

  const auto before = dev.m_rawViewsCreated.load();
  CHECK(ctx.renameShadowTexture(img.ptr()));
  checkViews(img.ptr());
  CHECK(dev.m_rawViewsCreated == before + 2u && a->gpuResourceId == b->gpuResourceId);
  CHECK(ctx.m_bindings[0].dirtyTextures == 2u && ctx.m_bindings[1].dirtyTextures == 4u);
  CHECK(!ctx.renameShadowTexture(img.ptr()));
  CHECK(ctx.reason == MtlContextImpl::ShadowFallbackReason::Pool);
  CHECK(img->texture.generation == 1u && mock_mtl::refCount(hb) > 0);
  dev.submissions().advanceCompleted(1u);
  CHECK(mock_mtl::refCount(hb) == 0);
  ctx.m_currentSerial = 2u;
  dev.submissions().setNextSerial(2u);
  auto d = dev.createImageView(img, {260u, 3u});
  auto e = dev.createImageView(img, {260u, 4u});
  dev.failView = dev.m_rawViewsCreated + 2u;
  const auto live = mock_mtl::liveHandleCount();
  CHECK(!ctx.renameShadowTexture(img.ptr()));
  CHECK(ctx.reason == MtlContextImpl::ShadowFallbackReason::Allocation);
  CHECK(img->shadowPool->activeIdx == 1u && img->texture.generation == 1u);
  CHECK(mock_mtl::liveHandleCount() == live);
  checkViews(img.ptr());
  dev.submissions().failRetirement = true;
  CHECK(!ctx.renameShadowTexture(img.ptr()));
  CHECK(img->shadowPool->activeIdx == 1u && img->texture.generation == 1u);
  CHECK(!dev.submissions().pendingCount() && mock_mtl::liveHandleCount() == live);
  checkViews(img.ptr());
  CHECK(ctx.renameShadowTexture(img.ptr()));
  checkViews(img.ptr());
  ctx.m_bindings = {};
  a = b = c = d = e = nullptr;
  ctx.m_keepAlive.clear();
  img = nullptr;
  dev.submissions().advanceCompleted(2u);
  CHECK(mock_mtl::liveHandleCount() == 0);
}

static void testConcurrentGrowthAndViews() {
  mock_mtl::reset();
  MtlDeviceImpl dev;
  MtlContextImpl ctx;
  ctx.m_device = &dev;
  ctx.m_shadowPoolSize = 16u;
  ctx.m_currentSerial = 1u;
  dev.submissions().setNextSerial(1u);

  Rc<MtlTextureImpl> img = makeShadowTex(dev);
  Rc<MtlTextureView> anchor = dev.createImageView(Rc<MtlTexture>(img.ptr()), MtlImageViewKey{260u, 1u});
  std::atomic<bool> stop{false};
  dev.duringAllocation = [&] {
    std::thread([&] {
      anchor = dev.createImageView(img, {260u, 5u});
    }).join();
  };
  CHECK(ctx.renameShadowTexture(img.ptr()));
  dev.duringAllocation = {};
  checkViews(img.ptr());

  // App thread: continuously creates & drops duplicate-key and distinct-key views while pool grows.
  std::thread appThread([&] () {
    for (uint32_t i = 0u; i < 4000u && !stop.load(std::memory_order_relaxed); i++) {
      img->stampActiveBacking(1);
      MtlImageViewKey k{ 260u, i % 4u };
      Rc<MtlTextureView> v = dev.createImageView(Rc<MtlTexture>(img.ptr()), k);
      if (v == nullptr) {
        g_fail++;
        break;
      }
      // Also exercise creating two overlapping views with the same key.
      Rc<MtlTextureView> v2 = dev.createImageView(Rc<MtlTexture>(img.ptr()), k);
      (void)v2;
    }
  });

  // CS thread: grows pool from 1 -> 16 and cycles through recycled backings.
  for (uint32_t step = 0u; step < 500u; step++) {
    ctx.m_currentSerial = step + 2u;
    dev.submissions().setNextSerial(ctx.m_currentSerial);
    CHECK(ctx.renameShadowTexture(img.ptr()));
    if (step % 20 == 0) {
      dev.shadowBudget.cooldown = 1;
      ctx.admitShadowFrame(dev.submissions().completedSerial());
    }
    checkViews(img.ptr());
    if (step >= 8u)
      dev.submissions().advanceCompleted(ctx.m_currentSerial - 6u);
    ctx.m_keepAlive.clear();
  }
  stop.store(true, std::memory_order_relaxed);
  appThread.join();

  anchor = nullptr;
  ctx.m_keepAlive.clear();
  img = nullptr;
  dev.submissions().advanceCompleted(10000u);

  if (mock_mtl::liveHandleCount() != 0) {
    g_fail++;
    std::printf("FAIL concurrent test leaked %d Metal handles\n", mock_mtl::liveHandleCount());
  }
}

static void testAdmission() {
  mock_mtl::reset();
  MtlDeviceImpl dev;
  MtlContextImpl ctx;
  ctx.m_device = &dev;
  auto img = makeShadowTex(dev);
  dev.shadowCapBytes = img->bytes * 3;
  CHECK(ctx.renameShadowTexture(img.ptr()));
  CHECK(ctx.admitShadowFrame(0));
  CHECK(dev.shadowBudget.growth == img->bytes);
  auto output = makeShadowTex(dev);
  output->bytes = 0;
  MtlContextImpl::FxSlot slot{dev.createImageView(output, {80u, 1u})};
  MtlContextImpl::FxSlot directSlot{};
  ctx.m_fx.slots[0] = &slot;
  ctx.m_fx.slots[1] = &directSlot;
  CHECK(!ctx.shadowFrameFits());
  CHECK(!ctx.admitShadowFrame(0));
  CHECK(dev.shadowBudget.fx == img->bytes && dev.estimated == img->bytes);
  dev.submissions().advanceCompleted(1);
  ctx.m_fx.slots = {};
  slot.output = nullptr;
  output = nullptr;
  for (int i = 0; i < 7; ++i)
    CHECK(!ctx.admitShadowFrame(1));
  CHECK(ctx.admitShadowFrame(1));
  ctx.m_currentSerial = 2;
  dev.submissions().setNextSerial(2);
  CHECK(ctx.renameShadowTexture(img.ptr()));
  CHECK(ctx.renameShadowTexture(img.ptr()));
  CHECK(!ctx.admitShadowFrame(1));
  CHECK(dev.shadowBudget.growth == img->bytes * 2);
  std::thread destroy([image = std::move(img)] () mutable { image = nullptr; });
  ctx.admitShadowFrame(1);
  destroy.join();
  CHECK(!dev.shadowBudget.live && dev.pendingBytes() == dev.shadowCapBytes);
  dev.submissions().advanceCompleted(2);
  CHECK(!dev.pendingBytes() && !mock_mtl::liveHandleCount());
}

static void testBoundsAndTrim() {
  mock_mtl::reset();
  MtlDeviceImpl dev;
  MtlContextImpl ctx;
  ctx.m_device = &dev;
  auto img = makeShadowTex(dev);
  auto view = dev.createImageView(img, {260u, 1u});
  auto other = makeShadowTex(dev);
  const uint64_t bytes = img->bytes;
  dev.shadowCapBytes = 5 * bytes;
  auto fx = makeShadowTex(dev);
  fx->bytes = bytes / 2;
  MtlContextImpl::FxSlot slot{dev.createImageView(fx, {80u, 1u})};
  ctx.m_fx.slots[0] = &slot;
  CHECK(ctx.admitShadowFrame(0));
  CHECK(ctx.renameShadowTexture(img.ptr()));
  ctx.m_currentSerial = 2;
  dev.submissions().setNextSerial(2);
  CHECK(ctx.renameShadowTexture(img.ptr()));
  auto& budget = dev.shadowBudget;
  CHECK(budget.live == 3 * bytes && budget.fx == bytes / 2);
  CHECK(!ctx.renameShadowTexture(other.ptr()));
  CHECK(budget.highWater == 3 * bytes + bytes / 2);
  auto& pool = *img->shadowPool;
  const auto active = img->gpuResourceId, id = view->gpuResourceId;
  CHECK(!ctx.admitShadowFrame(0));
  CHECK(pool.backings.size() == 3 && pool.activeIdx == 2);
  dev.submissions().advanceCompleted(1);
  CHECK(!ctx.admitShadowFrame(1));
  CHECK(pool.backings.size() == 2 && pool.activeIdx == 1);
  CHECK(img->gpuResourceId == active && view->gpuResourceId == id);
  checkViews(img.ptr());
  img->stampActiveBacking(3);
  CHECK(pool.backings[1].lastUseSerial == 3);
  ctx.m_fx.slots = {};
  slot.output = nullptr;
  fx = nullptr;
  CHECK(!budget.fx && dev.pendingBytes() == bytes / 2);
  dev.submissions().advanceCompleted(2);
  for (int i = 0; i < 6; ++i)
    CHECK(!ctx.admitShadowFrame(2));
  CHECK(ctx.admitShadowFrame(2));
  CHECK(pool.activeIdx == 0 && pool.backings.size() == 1);
  CHECK(budget.live == bytes && !dev.pendingBytes());
  ctx.m_currentSerial = 3;
  dev.submissions().setNextSerial(3);
  CHECK(ctx.renameShadowTexture(img.ptr()));
  const auto finalId = view->gpuResourceId;
  dev.submissions().advanceCompleted(3);
  for (int i = 0; i < 119; ++i)
    CHECK(ctx.admitShadowFrame(3));
  CHECK(pool.backings.size() == 2);
  CHECK(ctx.admitShadowFrame(3));
  CHECK(pool.activeIdx == 0 && pool.backings.size() == 1 && view->gpuResourceId == finalId);
  CHECK(dev.beforeSubmitCalls > 0u);
  checkViews(img.ptr());
  view = nullptr;
  img = other = nullptr;
  dev.submissions().advanceCompleted(4);
  CHECK(ctx.admitShadowFrame(4) && budget.pools.empty() && !budget.live);
  CHECK(!mock_mtl::liveHandleCount());
}

int main() {
  testAdmission();
  testBoundsAndTrim();
  testFailedRename();
  testDuplicateKeyRetirement();
  testConcurrentGrowthAndViews();
  if (g_fail.load() != 0) {
    std::printf("shadow_pool_test: %d failed\n", g_fail.load());
    return 1;
  }
  std::printf("shadow_pool_test: ok\n");
  return 0;
}
