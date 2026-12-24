// Native unit test of the context's commit path at process detach (#63). The driver's own
// commitRecorded, abandonRecording, commitPrefix and submit (driver/backend/mtl_context_record.cpp;
// test/native/commit_guard_extract.py cuts them out by their anchors) are compiled against a fake
// device that counts what reaches the queue, the submission tracker and the canaries:
//  - normal submit: the residency commit, then one queue commit, a serial, the retirement batch,
//    the wait, the canary check;
//  - the residency commit couldn't be made (process detach, a thread ExitProcess ended holds the
//    tracker's lock): no queue commit, no serial (no signalEvent), no retirement, no wait, no
//    canary check, no retirement processing; the submissions are abandoned, one "detach: skipped
//    submit" line is logged, and the command buffers and what they keep alive are leaked;
//  - a carried prefix (commitPrefix) that can't commit: abandoned the same way, no retireAfter;
//    the destructor's completing submit(true) that follows does nothing either, logs nothing more;
//  - a normal prefix: committed, its command buffer retired after the serial;
//  - the GPU hung: no queue commit, the rest of submit as before #63;
//  - the destructor (also extracted): its allocators, whose command memory a committed prefix may
//    still run from, are released with the context normally, and leaked once the submissions were
//    abandoned (by its own completing submit(true), or before it).
// It builds against a tree without #63 too (commit_path_sig.h), where the detach cases fail.
//   scripts/test-residency.sh (builds it with the extraction; also against another tree's driver/)
#include <array>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "../../bridge/winemetal.h"
#include "../../driver/mtl/mtl_ab.h"
#include "../../driver/mtl/mtl_app_profile.h"
#include "../../driver/mtl/mtl_metalfx.h"
#include "../../driver/util/util_exit_trace.h"
#include "commit_path_sig.h"

#define unlikely(x) __builtin_expect(bool(x), 0)

static int g_fail = 0;

// Checks every render pass a fake context emits, in the order the GPU runs them.
struct PassRules {
  std::set<obj_handle_t> sampled;   // by the draws of the pass being emitted
  std::set<std::pair<obj_handle_t, unsigned>> dropped;   // aspects (0 colour, 1 depth, 2 stencil) memory doesn't hold

  const char* validateRenderPassInfo(const WMTRenderPassInfo& p, bool present) {
    const auto resolves = [] (WMTStoreAction a) {
      return a == WMTStoreActionMultisampleResolve || a == WMTStoreActionStoreAndMultisampleResolve;
    };
    // MTL_DEBUG_LAYER: "mixing MTLStoreActionStoreAndMultisampleResolve and
    // MTLStoreActionMultisampleResolve store actions for the depth and stencil render pass
    // attachments is not allowed". Without it the GPU corrupts whole blocks of samples.
    if (p.depth.texture && p.stencil.texture && resolves(p.depth.store_action)
     && resolves(p.stencil.store_action) && p.depth.store_action != p.stencil.store_action)
      return "mixed depth and stencil resolve store actions";
    if (!present) {
      for (const auto& c : p.colors) {
        if (c.resolve_texture && sampled.count(c.resolve_texture))
          return "resolves colour into a texture its draws sample";
      }
      if (sampled.count(p.ds_resolve.depth_texture) || sampled.count(p.ds_resolve.stencil_texture))
        return "resolves depth-stencil into a texture its draws sample";
    }
    const char* error = nullptr;
    const auto use = [&] (const auto& a, unsigned aspect) {
      if (!a.texture)
        return;
      if (a.load_action == WMTLoadActionLoad && dropped.count({ a.texture, aspect }))
        error = "loads what an earlier pass dropped";
      if (a.store_action == WMTStoreActionStore || a.store_action == WMTStoreActionStoreAndMultisampleResolve)
        dropped.erase({ a.texture, aspect });
      else
        dropped.insert({ a.texture, aspect });
    };
    for (const auto& c : p.colors)
      use(c, 0u);
    use(p.depth, 1u);
    use(p.stencil, 2u);
    return error;
  }
};

struct Counts {
  uint32_t timed = 0, fxRejects = 0;
  uint32_t queueCommits = 0u, residencyCommits = 0u, onSubmit = 0u, retireBatch = 0u, retireAfter = 0u;
  uint32_t waits = 0u, processed = 0u, serialRetired = 0u, canaryChecks = 0u, canaryArms = 0u;
  uint32_t abandons = 0u, logs = 0u, cmdbufReleases = 0u, newCmdbufs = 0u, ringSubmits = 0u, allocReleases = 0u;
};
static Counts g;

static obj_handle_t g_nextCmdbuf = 0xc100u;

extern "C" void MTL4CommandBuffer_endCommandBuffer(obj_handle_t) { }
extern "C" void MTL4CommandBuffer_beginCommandBuffer(obj_handle_t, obj_handle_t) { }
extern "C" obj_handle_t MTLDevice_newMTL4CommandBuffer(obj_handle_t) { g.newCmdbufs++; return g_nextCmdbuf++; }
extern "C" void MTLCommandEncoder_endEncoding(obj_handle_t) { }
extern "C" void NSObject_release(obj_handle_t) { }
static std::vector<obj_handle_t> committed;
extern "C" void MTL4CommandQueue_commit(obj_handle_t, const obj_handle_t* buffers, uint64_t count) {
  g.queueCommits++;
  committed.assign(buffers, buffers + count);
}

extern "C" void MTL4CommandQueue_commitTimed(obj_handle_t queue, const obj_handle_t* buffers, uint64_t count,
                                            WMTOverlayTiming*) {
  g.timed++;
  MTL4CommandQueue_commit(queue, buffers, count);
}

namespace dxvk {
  namespace str {
    template<typename... T> std::string format(const T&... args) { std::ostringstream s; (s << ... << args); return s.str(); }
  }
  // driver/util/util_fatal_log.h (#155): the commit path marks its step for the fatal-exception log
  namespace fatal { inline void breadcrumb(const char*) { } }
  struct Logger {
    static void err(const std::string&) { }
    static void warn(const std::string& m) {
      if (m.find("MetalFX: rejected") != std::string::npos) {
        g.fxRejects++;
        return;
      }
      g.logs++;
      if (m.find("detach: skipped submit") == std::string::npos) {
        g_fail++;
        std::printf("FAIL unexpected log line: %s\n", m.c_str());
      }
    }
  };
}

namespace dxvk::backend {

  namespace prof {
    enum Zone { Submit, PrepareDraw };
    enum Counter { CntPassCloseBlit, CntPassCloseSubmit, CntPassCloseRt, CntPassCloseClear, CntPassCloseXfer };
    struct Scope { explicit Scope(Zone) { } };
    static inline void bump(Counter) { }
    static int abCause(bool, bool, uint32_t, uint32_t, uint32_t) { return 0; }
    static void countAbFlush(uint32_t, int) { }
    static bool g_profEnabled = false;
  }
  namespace rstats { enum { CmdBufs, FlushesCarried, CarryCapped, CarryRefused, ClearPasses, ClearsPending, VisitsKept, PresentFallback, AbAvoidVs, AbAvoidPs, Count }; }
  namespace rstore { enum class Reason { Resolve }; }
  namespace lifetime {
    static inline void checkSubmitSerial(uint64_t, uint64_t) { }
    static inline void beginTeardown() { }
  }

  static void gpuCaptureBeforeCommit(obj_handle_t) { }
  static void gpuCaptureAfterCommit() { }

  enum : uint32_t { DirtyPso = 1, DirtyViewport = 2, DirtyResources = 4, DirtyEverything = ~0u };

  // WmtRef<CommandBufferTag>: counts releases of a live handle.
  class WmtCommandBuffer {
  public:
    WmtCommandBuffer() = default;
    static WmtCommandBuffer adopt(obj_handle_t h) { WmtCommandBuffer r; r.m_h = h; return r; }
    WmtCommandBuffer(WmtCommandBuffer&& o) noexcept : m_h(std::exchange(o.m_h, 0u)) { }
    WmtCommandBuffer& operator = (WmtCommandBuffer&& o) noexcept { reset(); m_h = std::exchange(o.m_h, 0u); return *this; }
    ~WmtCommandBuffer() { reset(); }
    void reset() { if (m_h) { g.cmdbufReleases++; m_h = 0u; } }
    obj_handle_t detach() { return std::exchange(m_h, 0u); }
    obj_handle_t handle() const { return m_h; }
    explicit operator bool () const { return m_h != 0u; }
  private:
    obj_handle_t m_h = 0u;
  };

  // WmtRef<Mtl4AllocatorTag>: what the context owns; counts releases of a live handle.
  class WmtAllocator {
  public:
    WmtAllocator() = default;
    static WmtAllocator adopt(obj_handle_t h) { WmtAllocator r; r.m_h = h; return r; }
    WmtAllocator(WmtAllocator&& o) noexcept : m_h(std::exchange(o.m_h, 0u)) { }
    WmtAllocator& operator = (WmtAllocator&& o) noexcept { reset(); m_h = std::exchange(o.m_h, 0u); return *this; }
    ~WmtAllocator() { reset(); }
    void reset() { if (m_h) { g.allocReleases++; m_h = 0u; } }
    obj_handle_t detach() { return std::exchange(m_h, 0u); }
    obj_handle_t handle() const { return m_h; }
    explicit operator bool () const { return m_h != 0u; }
  private:
    obj_handle_t m_h = 0u;
  };

  struct WmtBuffer {
    obj_handle_t h = 0u;
    obj_handle_t detach() { return std::exchange(h, 0u); }
    explicit operator bool () const { return h != 0u; }
  };

  struct FakeResource {
    uint64_t serial = 0u;
    void setTrackingSerial(uint64_t s) { serial = s; }
  };

  struct RetireBatch {
    WmtCommandBuffer initCmdbuf, cmdbuf;
    std::vector<std::shared_ptr<FakeResource>> keepAlive;
    bool empty() const { return !initCmdbuf && !cmdbuf && keepAlive.empty(); }
  };

  struct FakeSubmissions {
    bool hung = false, isAbandoned = false;
    uint64_t next = 1u;
    std::vector<std::function<void()>> retirements;
    bool gpuHung() const { return hung; }
    bool abandoned() const { return isAbandoned; }
    void abandon() { g.abandons++; isAbandoned = true; }
    uint64_t onSubmit(obj_handle_t) { g.onSubmit++; return next++; }
    uint64_t nextSerial() const { return next; }
    std::vector<std::unique_ptr<RetireBatch>> held;
    bool hold = false;
    std::unique_ptr<RetireBatch> retireBatch(uint64_t, std::unique_ptr<RetireBatch>&& batch) {
      g.retireBatch++;
      if (hold)
        held.push_back(std::move(batch));
      return std::make_unique<RetireBatch>();
    }
    void retireAfter(uint64_t, std::function<void()> f) { g.retireAfter++; retirements.push_back(std::move(f)); }
    void waitFor(uint64_t) { g.waits++; }
    uint64_t completedSerialCached() { return 0u; }
    uint64_t completedSerial() { return hold ? 0u : next - 1u; }
    void processRetirements(uint64_t) { g.processed++; }
  };
  struct FakeResidency {
    bool commits = true;
    // Before #63 its caller discards the result.
    uint64_t commitSerial = 0;
    bool beforeSubmit(uint64_t serial) { commitSerial = serial; g.residencyCommits++; return commits; }
    void serialRetired(uint64_t) { g.serialRetired++; }
    void allocDestroyed(obj_handle_t, void*, uint64_t, uint64_t) { }
  };
  struct FakeRing {
    uint64_t current = 128;
    bool inCurrentChunk(uint64_t address) const { return address == current; }
    void onSubmit(uint64_t) { g.ringSubmits++; }
    void onComplete(uint64_t) { }
  };
  struct FakeDevice {
    AppProfile profile;
    const AppProfile& appProfile() const { return profile; }
    FakeSubmissions subs;
    FakeResidency   res;
    FakeRing        ring;
    FakeSubmissions& submissions() { return subs; }
    FakeResidency&   residency()   { return res; }
    FakeRing&        uploadRing()  { return ring; }
    obj_handle_t wmtDevice() const { return 0xd1u; }
    obj_handle_t wmtQueue()  const { return 0x9u; }
    bool carryOpen = false;
    void setCarryOpen(bool open) { carryOpen = open; }
  };

  namespace d9mtdbg { enum { NoSameViewSkip = 1 }; int flags() { return 0; } }
  using SubmissionTracker = FakeSubmissions;
  using MtlFeedbackLoopMask = uint32_t;
  struct MtlSubmitStatus { uint64_t submissionId; bool completed; };
  template<typename T> struct Rc : std::shared_ptr<T> {
    using std::shared_ptr<T>::shared_ptr;
    Rc(T* p) : std::shared_ptr<T>(p) {}
    T* ptr() const { return this->get(); }
  };
  struct FakeImageInfo {
    MtlImageType type = MtlImageType::e2D;
    uint32_t sampleCount = 1, numLayers = 1, usage = MtlTextureUsageShaderWrite;
  };
  struct MtlTexture {
    uint64_t bytes = 0;
    uint32_t attVisitEpoch = 0;
    MtlFormat format = MtlFormat::BGRA8Unorm;
    MtlSize extent = {};
    FakeImageInfo desc = {};
    struct { obj_handle_t tex = 0; } texture = {};
    const FakeImageInfo& info() const { return desc; }
    void setTrackingSerial(uint64_t) {}
  };
  using MtlTextureImpl = MtlTexture;
  struct MtlTextureView {
    Rc<MtlTexture> image;
    struct { int format = 0; } key;
  };
  struct MtlRenderTargets {
    static constexpr uint32_t MaxColorTargets = 4;
    Rc<MtlTextureView> color[4], depthStencil;
  };
  enum class MtlQueryType { Occlusion };
  struct MtlQuery { uint64_t serial = 0; FakeSubmissions* tracker; MtlQueryType type = MtlQueryType::Occlusion; };
  using MtlBackendQuery = MtlQuery;
  using MtlEvent = MtlQuery;
  using MtlBackendEvent = MtlEvent;
  struct MtlBuffer {};
  struct MtlAllocation {};
  static bool sameAttachment(const Rc<MtlTextureView>& a, const Rc<MtlTextureView>& b) { return a == b; }

  struct MtlContextImpl {
    struct HeldCopy { Rc<MtlTexture> dst; int dstSub = 0, srcSub = 0, dstOff = 0, srcOff = 0, extent = 0; };
    void copyTexture(const Rc<MtlTexture>&, int, int, const Rc<MtlTexture>&, int, int, int) { std::abort(); }
    struct PendingPass {
      MtlRenderTargets targets;
      bool active = false, pending = false, clearDepth = false, clearStencil = false, clearColor[4] = {};
      bool presentResolve = false, discardDs = false, hasReorderedVisits = false;
      uint32_t discardMask = 0, epoch = 0;
      obj_handle_t encoder = 0;
      Rc<MtlTexture> resolveTo[4];
      Rc<MtlTexture> resolveDs;
      HeldCopy resolveDsCopy;
    } m_pass, m_visit;
    struct StageBinding {
      uint32_t pushExtent = 0u, pushDirtyHi = 0u;
      uint64_t abGpuAddress = 0u, abSerial = 0u, abFnId = 0u;
      uint32_t dirtyCbvs = 0u, dirtyTextures = 0u, dirtySamplers = 0u;
      std::array<int, 8> cbvs = {};
      std::vector<uint64_t> abShadowWords;
    };

    FakeDevice*      m_device = nullptr;
    WmtCommandBuffer m_cmdbuf, m_initCmdbuf;
    obj_handle_t     m_fxPrefix = 0u;
    obj_handle_t     m_initEncoder = 0u;
    obj_handle_t     m_allocator = 0xa1u;
    std::vector<uint64_t> m_allocatorSerial = std::vector<uint64_t>(4u, 0u);
    uint32_t         m_allocatorSlot = 0u;
    WMTOverlayTiming m_overlayTiming = {};
    uint64_t         m_currentSerial = 1u;
    uint64_t         m_frameLastSerial = 0u;
    uint32_t         m_carries = 0u;
    uint32_t         m_dirty = 0u;
    bool             m_abUsedMask = false;
    bool             m_abSkipEqual = false;
    bool             m_prefixWork = true, m_serialPrefixCommitted = false, m_completePending = false, m_frameEnding = false;
    uint64_t         m_rs[rstats::Count] = { };
    std::array<StageBinding, 2> m_bindings = { };
    std::vector<std::shared_ptr<FakeResource>> m_keepAlive;
    std::unique_ptr<RetireBatch> m_retire = std::make_unique<RetireBatch>();

    // What the destructor reaches.
    std::vector<WmtAllocator> m_allocators, m_initAllocators;
    struct FxScaler { obj_handle_t scaler = 0u; };
    std::map<int, FxScaler> m_fxScalers;
    static constexpr uint32_t kVisSlots = 4u, kCanarySlots = 4u;
    WmtBuffer m_visBuffer, m_canaryBuffer;
    void*     m_visCpu = nullptr;
    uint64_t* m_canaryCpu = nullptr;
    std::shared_ptr<int> m_nullBuffer, m_nullImage2D, m_nullImageCube, m_nullImage3D, m_nullView2D, m_nullViewCube, m_nullView3D, m_nullSampler;
    uint64_t  m_canaryLost = 0u;
    enum class CanaryState : uint8_t { Unused, Armed, On, Failed };
    CanaryState m_canaryState = CanaryState::On;

    ~MtlContextImpl();

    RetireBatch& retireBatch() { return *m_retire; }
    void emitProducerBarrier(obj_handle_t, uint64_t, uint64_t = 0u) { }
#if HAS_CLEAR_CARRY
    static constexpr uint32_t kMaxCarriesPerSerial = 2, kMaxCarriesPerSerialReorder = 64, kAttDepth = 4;
    enum class ShadowFallbackReason { Other, Transfer, Query, VisitColor, VisitSamples, EarlyEnc };
    bool m_clearVisitCarry = true, m_keepPassOverVisit = true, m_earlyCommit = true, m_attOpt = true;
    bool m_reorderShadowVisits = false, m_reorderFallback = false, m_earlyCommitAlways = false;
    bool m_visitPending = false, m_visitDrawing = false, m_argTablesBound = false, m_narrowBarrier = false;
    uint32_t m_visitFeedback = 0, m_passFeedbackLoop = 0, m_visitClears = 0, m_attEpoch = 0;
    uint32_t m_splitClears = 0, m_splitXfers = 0;
    uint64_t m_earlyCommitMinBytes = 8ull << 20, firstWork = 0;
    const char* m_submitReason = nullptr;
    std::vector<int> m_activeOcclusion;
    struct { PendingPass pass; uint32_t feedbackLoop; } m_savedScene;
    struct { bool scissorEmpty = false; } m_viewport;
    struct { void reset() {} int approxBytes() { return 0; } } m_cmdChunk;
    static constexpr int kCmdChunkFlushBytes = 1;
    bool deferredPassesEnabled() { return false; }
    uint64_t attBytes(MtlTexture* t, uint32_t) { return t->bytes; }
    enum class Kind { Cbv, Texture, Sampler };
    struct Word { Kind kind; uint8_t reg; };
    struct Shader {
      uint64_t library = 1;
      std::array<int8_t, 8> cbvSlotMap = {};
      std::array<Word, 1> abWords = {{ { Kind::Cbv, 1 } }};
      uint32_t abCbvMask = ab::Unknown;
    } shader;

    bool needsAbUpload(uint32_t dirty, uint64_t value) {
      const auto* fn = &shader;
      const uint32_t st = 0;
      auto& b = m_bindings[st];
      b.dirtyCbvs = dirty;
      auto resolve = [&](uint32_t, uint64_t& word) { word = value; return true; };
#include "ab_flush.inc"
      return false;
    }

    void beginRecording() {
      m_currentSerial = m_device->subs.nextSerial();
      m_cmdbuf = WmtCommandBuffer::adopt(++g_nextCmdbuf);
      m_prefixWork = false;
    }
    void ensureCommandBuffer() { firstWork = m_currentSerial; }
    void materializePass() { firstWork = m_currentSerial; }
    bool createPassEncoder(bool, bool dry = false) { return !dry; }
    void flushCmdChunk() {}
    void flushPendingClears() {}
    void recordPassEntry() {}
    void splitNoteClosed() {}
    void markVertexHazards() {}
    void attApplyAfter() {}
    bool tryBeginDrawingVisit() { std::abort(); }
    void finishDrawingVisit() { std::abort(); }
    void abortDrawingVisit(ShadowFallbackReason) { std::abort(); }
    void noteReorderFallback(ShadowFallbackReason) { std::abort(); }
    bool drawWritesAnyColor(const PendingPass&) { return false; }
    bool drawSamplesTarget(const PendingPass&, const MtlTexture*) { return false; }
    void ensureVisBuffer() { firstWork = m_currentSerial; }
    struct FxSlot {};
    std::array<bool, 2> m_fxRejected = {};
    void logFx(WMTFXStatus) { g.fxRejects++; }
    bool hoistAllowed(bool on) {
#include "hoist.inc"
      return true;
    }
    void attRead(MtlTexture*, rstore::Reason) {}
    void attWrite(MtlTexture*, rstore::Reason) {}
    void noteTransferRead(MtlTexture*) {}
    WMTRenderPassInfo encoded = {};
    obj_handle_t newRenderEncoder(obj_handle_t, WMTRenderPassInfo* info) { encoded = *info; return 1; }
    template<typename F> void encodeDirect(F&& encode) { encode(m_cmdbuf.handle()); }
    void resolvePass(const Rc<MtlTexture>& dst, const Rc<MtlTexture>& src, MtlResolveRegion region) {
      auto* d = dst.ptr();
      auto* s = src.ptr();
      const auto srcExtent = s->extent;
#include "resolve_pass.inc"
    }
#include "carry.inc"
#else
    void closePass() { }
    void realizeVisit() { }   // no visit (keepPassOverClearVisit) in these cases
#endif
    void flushFramePasses() { }
    void armCanary() { g.canaryArms++; }
    void checkCanaries(uint64_t) { g.canaryChecks++; }

    COMMIT_RECORDED_RET commitRecorded();
#if HAS_ABANDON_RECORDING
    void abandonRecording();
#endif
    void commitSceneScale();
    void commitPrefix();
    void submit(bool waitCompleted);
  };

#include "commit_path.inc"
#include "context_dtor.inc"

}

using namespace dxvk::backend;

#define EXPECT(what, field, want) do { if (g.field != (want)) { g_fail++; \
  std::printf("FAIL %s: %s %u (want %u)\n", what, #field, g.field, uint32_t(want)); } } while (0)

struct Setup {
  FakeDevice dev;
  MtlContextImpl ctx;
  std::weak_ptr<FakeResource> kept;
  explicit Setup(bool residencyCommits, bool withInit) {
    dev.res.commits = residencyCommits;
    ctx.m_device = &dev;
    ctx.m_cmdbuf = WmtCommandBuffer::adopt(0xc001u);
    if (withInit) {
      ctx.m_initCmdbuf = WmtCommandBuffer::adopt(0xc000u);
      ctx.m_initEncoder = 0xe0u;
    }
    auto res = std::make_shared<FakeResource>();
    kept = res;
    ctx.m_keepAlive.push_back(std::move(res));
    g = Counts();
  }
};

#if HAS_CLEAR_CARRY
static void testAbUploads() {
  using namespace dxvk;
  for (bool mask : { false, true }) {
    for (bool equal : { false, true }) {
      Setup s(true, false);
      auto& c = s.ctx;
      s.dev.profile.abUsedMask = c.m_abUsedMask = mask;
      s.dev.profile.abSkipEqual = c.m_abSkipEqual = equal;
      auto* m_program = &c;
      auto* m_fn = &c.shader;
#include "ab_mask.inc"
      auto flush = [&](uint32_t dirty, uint64_t value) {
        const bool upload = c.needsAbUpload(dirty, value);
        if (upload)
          c.m_bindings[0].abGpuAddress = s.dev.ring.current;
        return upload;
      };
      assert(flush(2, 42));
      assert(flush(2, 42) == !equal);
      assert(c.shader.abCbvMask == (mask || equal ? 2u : ab::Unknown));
      assert(flush(2, 43));
      if (mask)
        assert(!flush(1, 99));
      if (!equal)
        continue;
      s.dev.ring.current += 128;
      assert(flush(2, 43));
      c.shader.library++;
      assert(flush(2, 43));
      c.commitPrefix();
      assert(flush(2, 43));
      c.submit(false);
      c.beginRecording();
      assert(flush(2, 43));
    }
  }
}

static MtlRenderTargets targets(uint64_t bytes = 8ull << 20) {
  MtlRenderTargets t;
  t.depthStencil = new MtlTextureView();
  t.depthStencil->image = new MtlTexture{bytes, 0};
  return t;
}

static void testClearCarry() {
  prof::g_profEnabled = true;
  enum Case { Keep, Draw, Overlap, Feedback, Query, Transfer, Lock, Flush, Cap, Small, Idle, Always, ActiveQuery, Off };
  for (Case test : { Keep, Draw, Overlap, Feedback, Query, Transfer, Lock, Flush, Cap, Small, Idle, Always, ActiveQuery, Off }) {
    Setup s(true, false);
    auto& c = s.ctx;
    c.m_pass.active = true;
    c.m_pass.targets = targets(c.m_earlyCommitMinBytes - (test == Small));
    c.m_currentSerial = s.dev.subs.next = 2;
    c.m_frameLastSerial = 1;
    s.dev.subs.hold = test != Idle && test != Always;
    c.m_earlyCommitAlways = test == Always;
    c.m_clearVisitCarry = test != Off;
    if (test == ActiveQuery)
      c.m_activeOcclusion.push_back(1);
    c.flushCommandList("rt", nullptr, true);
    if (test == Small || test == Idle || test == ActiveQuery) {
      assert(!c.m_completePending && g.onSubmit == 1 && c.m_rs[rstats::CarryRefused] == (test == Idle));
      continue;
    }
    assert(c.m_completePending && c.m_currentSerial == 2 && g.onSubmit == 0 && g.queueCommits == 1);
    auto visit = targets();
    if (test == Overlap)
      visit.depthStencil->image = c.m_pass.targets.depthStencil->image;
    c.bindRenderTargets(std::move(visit), test == Feedback);
    if (test != Overlap && test != Feedback && test != Off) {
      assert(c.m_visitPending && c.m_pass.active);
      c.m_visit.clearDepth = true;
      c.flushCommandList("rt", nullptr, true);
      assert(c.m_currentSerial == 2 && c.m_visitPending && c.m_rs[rstats::FlushesCarried] == 2);
      if (test == Keep || test == Always) {
        c.bindRenderTargets(MtlRenderTargets(c.m_pass.targets), 0);
        assert(c.m_pass.active && !c.m_visitPending && c.m_completePending && c.m_rs[rstats::VisitsKept] == 1);
        c.invalidateBuffer(nullptr, new MtlAllocation());
        Rc<MtlEvent> event = new MtlEvent();
        c.signalGpuEvent(event);
        assert(c.m_pass.active && s.dev.carryOpen && event->serial == 2 && !g.onSubmit);
        c.flushCommandList(nullptr, nullptr, false);
        assert(!s.dev.carryOpen && g.onSubmit == 1 && event->serial < s.dev.subs.next);
        continue;
      }
      if (test == Draw) c.prepareDraw();
      if (test == Transfer) c.prepareDirectEncode(prof::CntPassCloseXfer);
      if (test == Lock) c.invalidateBuffer(nullptr, new MtlAllocation());
      if (test == Query) c.beginQuery(new MtlQuery());
      if (test == Flush || test == Cap) {
        c.flushCommandList(nullptr, nullptr, test == Cap);
        assert(c.m_rs[rstats::CarryCapped] == (test == Cap));
      } else {
        assert(c.firstWork == 3);
      }
    }
    assert(!c.m_pass.active && !c.m_visitPending && !c.m_completePending && c.m_currentSerial == 3 && g.onSubmit == 1);
  }
  prof::g_profEnabled = false;
}

static void testCarryGuards() {
  enum Guard { None, OpenFeedback, VisitFeedback, Query };
  for (bool clearCarry : { false, true }) {
    for (Guard guard : { None, OpenFeedback, VisitFeedback, Query }) {
      auto prepare = [&](Setup& s) {
        auto& c = s.ctx;
        c.m_pass.active = true;
        c.m_pass.targets = targets(c.m_earlyCommitMinBytes);
        c.m_currentSerial = s.dev.subs.next = 2;
        c.m_frameLastSerial = 1;
        s.dev.subs.hold = true;
        c.m_clearVisitCarry = clearCarry;
        c.m_passFeedbackLoop = guard == OpenFeedback;
        if (guard == Query)
          c.m_activeOcclusion.push_back(1);
      };
      const bool allowed = clearCarry && guard == None;

      { Setup s(true, false);
        auto& c = s.ctx;
        prepare(s);
        c.bindRenderTargets(targets(), guard == VisitFeedback);
        assert(c.m_visitPending && c.m_pass.active);
        assert(!c.hoistAllowed(false) && c.hoistAllowed(true));
        c.bindRenderTargets(MtlRenderTargets(c.m_pass.targets), guard == OpenFeedback);
        assert(!c.m_visitPending && c.m_pass.active && !g.onSubmit);
        if (clearCarry) {
          c.flushCommandList("rt", nullptr, true);
          assert(c.m_completePending == (guard == None || guard == VisitFeedback));
        }
      }
      { Setup s(true, false);
        auto& c = s.ctx;
        prepare(s);
        c.bindRenderTargets(targets(), guard == VisitFeedback);
        assert(c.m_visitPending);
        c.flushCommandList(nullptr, nullptr, true);
        assert(c.m_completePending == allowed && c.m_visitPending == allowed && g.onSubmit == !allowed);
      }
      { Setup s(true, false);
        auto& c = s.ctx;
        prepare(s);
        c.flushCommandList(nullptr, nullptr, true);
        assert(c.m_completePending && c.m_pass.active && !g.onSubmit);
        c.bindRenderTargets(targets(), guard == VisitFeedback);
        assert(c.m_visitPending == allowed && c.m_completePending == allowed && g.onSubmit == !allowed);
        assert(c.hoistAllowed(true) == !allowed);
      }
    }
  }
}

static void testPresentFallback() {
  for (bool present : { false, true }) {
    for (bool fold : { false, true }) {
      Setup s(true, false);
      s.dev.profile.presentFoldResolve = fold;
      Rc<MtlTexture> dst = new MtlTexture(), src = new MtlTexture();
      src->texture.tex = 1;
      dst->texture.tex = 2;
      dxvk::MtlResolveRegion region;
      region.present = present;
      s.ctx.resolvePass(dst, src, region);
      const auto& color = s.ctx.encoded.colors[0];
      assert(color.texture == 1 && color.resolve_texture == 2);
      assert(color.load_action == WMTLoadActionLoad);
      assert(color.store_action
        == (present ? WMTStoreActionMultisampleResolve : WMTStoreActionStoreAndMultisampleResolve));
    }
  }
}

static void testUpscaleRejection() {
  using namespace dxvk;
  for (bool direct : { false, true }) {
    for (unsigned bad = 0; bad < 5; bad++) {
      if (bad == 4 && !direct)
        continue;
      Setup s(true, false);
      Rc<MtlTexture> src = new MtlTexture();
      Rc<MtlTextureView> dst = new MtlTextureView();
      dst->image = new MtlTexture();
      src->extent = { 1920, 1080, 1 };
      dst->image->extent = { 3840, 2160, 1 };
      if (bad == 1) src->extent.width = 1918;
      if (bad == 2) dst->image->format = MtlFormat::RGBA8Unorm;
      if (bad == 3) src->desc.sampleCount = 4;
      if (bad == 4) dst->image->desc.usage = 0;
      fx::Pool<Rc<MtlContextImpl::FxSlot>> pool;
      for (unsigned frame = 0; frame < 3; frame++) {
        auto status = s.ctx.encodeUpscale(pool, src, dst, { 0, 0, 3840, 2160 }, false, direct);
        assert(status == (bad ? WMTFXInvalid : WMTFXSuccess));
      }
      assert(g.fxRejects == (bad != 0));
      if (bad) {
        s.ctx.encodeUpscale(pool, src, dst, { 0, 0, 100, 100 }, false, !direct);
        assert(g.fxRejects == 2);
      }
    }
  }
}
#endif

struct Slot : FakeResource {
  std::shared_ptr<int> scaler;
  std::shared_ptr<int> output;
};

static void testMetalFX() {
  assert(!fx::enabled(nullptr));
  for (auto v : { "", "0", "01", "true", "1 ", "2" })
    assert(!fx::enabled(v));
  assert(fx::enabled("1"));
  assert(fx::eligible(1920, 1080, 3840, 2160));
  assert(!fx::eligible(1920, 1080, 1920, 1080));
  assert(!fx::eligible(1920, 1080, 3840, 2200));
  assert(!fx::eligible(1920, 1080, 1280, 720));
  assert(!fx::eligible(0, 0, 3840, 2160));
  assert(fx::copyAllowed(false, 80, 80));
  assert(!fx::copyAllowed(true, 80, 80));
  assert(!fx::copyAllowed(false, 80, 81));

  using Ref = std::shared_ptr<Slot>;
  using Frame = std::vector<std::shared_ptr<void>>;
  FakeDevice device;
  device.subs.hold = true;
  std::weak_ptr<FakeResource> sources[5], drawables[5];
  std::weak_ptr<int> outputs[5], scalers[5];
  std::shared_ptr<FakeResource> boundInput;
  std::shared_ptr<int> boundOutput;
  {
    MtlContextImpl ctx;
    ctx.m_device = &device;
    fx::Pool<Ref> pool;
    for (unsigned i = 0; i < 5; i++) {
      auto input = std::make_shared<FakeResource>();
      auto drawable = std::make_shared<FakeResource>();
      auto slot = pool.acquire({1920, 1080, 3840 + i / 2 * 16, 2160 + i / 2 * 9}, 0,
        [](const Ref& first) {
          return std::make_shared<Slot>(Slot{{}, first ? first->scaler : std::make_shared<int>(), std::make_shared<int>()});
        });
      assert(slot);
      boundInput = input;
      boundOutput = slot->output;
      sources[i] = input;
      drawables[i] = drawable;
      outputs[i] = slot->output;
      scalers[i] = slot->scaler;
      ctx.m_currentSerial = i + 1;
      ctx.m_initCmdbuf = WmtCommandBuffer::adopt(1);
      ctx.m_initEncoder = 4;
      ctx.m_fxPrefix = 2;
      ctx.m_cmdbuf = WmtCommandBuffer::adopt(3);
      fx::record(ctx.m_keepAlive, input, drawable, slot, ctx.m_currentSerial);
      if (i == 0) {
        const auto continuation = g_nextCmdbuf;
        ctx.commitSceneScale();
        assert((committed == std::vector<obj_handle_t>{1, 2, 3}));
        assert(!ctx.m_fxPrefix && ctx.m_cmdbuf.handle() == continuation);
        assert(device.subs.nextSerial() == 1 && device.subs.held.empty());
        assert(device.subs.retirements.size() == 2 && ctx.m_keepAlive.size() == 3);
        ctx.commitSceneScale();
        assert(ctx.m_cmdbuf.handle() == continuation);
        ctx.submit(false);
        assert((committed == std::vector<obj_handle_t>{continuation}));
      } else {
        ctx.submit(false);
        assert((committed == std::vector<obj_handle_t>{1, 2, 3}));
      }
      assert(!ctx.m_fxPrefix && input->serial == i + 1 && drawable->serial == i + 1);
    }
    assert(scalers[0].lock() == scalers[1].lock());
    assert(outputs[0].lock() != outputs[1].lock());
    assert(scalers[1].lock() != scalers[2].lock());
  }
  boundInput.reset();
  boundOutput.reset();
  for (unsigned i = 0; i < 5; i++) {
    assert(!sources[i].expired() && !drawables[i].expired());
    assert(!outputs[i].expired() && !scalers[i].expired());
    device.subs.held.at(i).reset();
    assert(sources[i].expired() && drawables[i].expired() && outputs[i].expired());
    assert(scalers[i].expired() == (i % 2 == 1 || i == 4));
  }

  fx::Pool<Ref> pool;
  fx::Key key{1920, 1080, 3840, 2160};
  int attempts = 0;
  auto create = [&](const Ref&) { ++attempts; return std::make_shared<Slot>(); };
  fx::Pool<Ref> missingSelector;
  assert(!missingSelector.acquire(key, 0, [&](const Ref&) { return missingSelector.fail(WMTFXUnsupported); }));
  assert(!missingSelector.acquire({1280, 720, 1920, 1080}, 0, create) && !attempts);
  assert(!pool.acquire({1280, 720, 1920, 1080}, 0, [&](const Ref&) { return pool.fail(WMTFXCreationFailed); }));
  assert(!pool.acquire({1280, 720, 1920, 1080}, 0, create) && !attempts);
  Frame held;
  auto first = pool.acquire(key, 0, create);
  fx::record(held, first, first, first, 1);
  assert(pool.acquire(key, 1, create) == first && attempts == 1);
  for (unsigned i = 2; i <= 5; ++i) {
    auto slot = pool.acquire(key, 1, create);
    assert(slot);
    fx::record(held, slot, slot, slot, i);
  }
  assert(!pool.acquire(key, 1, create));
  assert(pool.acquire(key, 5, create) == first && attempts == 4);
  key[2] += 16;
  key[3] += 9;
  const uint64_t bytes = 40ull << 20;
  std::weak_ptr<Slot> old = first;
  first.reset();
  assert(!old.expired());
  assert(WMTFXFits(0, WMT_FX_HEAP_BYTES));
  const uint64_t output4k = 3840ull * 2160 * 4;
  assert(WMTFXFits(3 * output4k, output4k) && !WMTFXFits(4 * output4k, output4k));
  assert(!WMTFXFits(UINT64_MAX, 1));
  assert(!WMTFXFits(0, UINT64_MAX));
  assert(!pool.acquire(key, 5, [&](const Ref& ref) {
    return WMTFXFits(3 * bytes, bytes) ? create(ref) : pool.fail(WMTFXPressure);
  }));
  held.clear();
  assert(old.expired());
  assert(!pool.acquire(key, 5, create) && attempts == 4);
  key[2] += 16;
  key[3] += 9;
  assert(pool.acquire(key, 5, create));
}

#if HAS_DEPTH_FOLD
#include "resolve_fold_cases.h"
#endif

int main(int argc, char** argv) {
  testMetalFX();
  if (argc == 2 && std::string(argv[1]) == "--metalfx")
    return 0;
#if HAS_CLEAR_CARRY
  testAbUploads();
  testClearCarry();
  testCarryGuards();
  testPresentFallback();
  testUpscaleRejection();
#endif
#if HAS_DEPTH_FOLD
  foldtest::test();
#endif
  for (bool withInit : { false, true }) {
    const char* tag = withInit ? " (with hoisted uploads)" : "";
    char what[128];

    { // A normal submit.
      std::snprintf(what, sizeof(what), "submit%s", tag);
      Setup s(true, withInit);
      s.ctx.m_overlayTiming.frame = withInit;
      s.ctx.m_bindings[0].abGpuAddress = 128;
      s.ctx.submit(true);
      assert(!s.ctx.m_bindings[0].abGpuAddress);
      EXPECT(what, timed, unsigned(withInit));
      EXPECT(what, residencyCommits, 1u); EXPECT(what, queueCommits, 1u); EXPECT(what, onSubmit, 1u);
      EXPECT(what, retireBatch, 1u); EXPECT(what, waits, 1u); EXPECT(what, canaryChecks, 1u);
      EXPECT(what, abandons, 0u); EXPECT(what, logs, 0u);
    }

    { // The residency commit can't be made: the submit is abandoned at once.
      std::snprintf(what, sizeof(what), "detach submit%s", tag);
      Setup s(false, withInit);
      s.ctx.submit(true);
      EXPECT(what, queueCommits, 0u); EXPECT(what, onSubmit, 0u); EXPECT(what, retireBatch, 0u);
      EXPECT(what, waits, 0u); EXPECT(what, canaryChecks, 0u); EXPECT(what, processed, 0u);
      EXPECT(what, serialRetired, 0u); EXPECT(what, ringSubmits, 0u);
      EXPECT(what, abandons, 1u); EXPECT(what, logs, 1u); EXPECT(what, cmdbufReleases, 0u);
      if (s.kept.expired()) { g_fail++; std::printf("FAIL %s: a kept-alive resource was released\n", what); }
    }

    { // A carried prefix that can't commit, then the destructor's completing submit(true).
      std::snprintf(what, sizeof(what), "detach prefix%s", tag);
      Setup s(false, withInit);
      s.ctx.commitPrefix();
      EXPECT(what, queueCommits, 0u); EXPECT(what, retireAfter, 0u); EXPECT(what, abandons, 1u);
      EXPECT(what, logs, 1u); EXPECT(what, cmdbufReleases, 0u); EXPECT(what, newCmdbufs, 1u);
      std::snprintf(what, sizeof(what), "detach prefix, then submit(true)%s", tag);
      s.ctx.submit(true);
      EXPECT(what, queueCommits, 0u); EXPECT(what, onSubmit, 0u); EXPECT(what, retireBatch, 0u);
      EXPECT(what, waits, 0u); EXPECT(what, canaryChecks, 0u); EXPECT(what, processed, 0u);
      EXPECT(what, logs, 1u); EXPECT(what, cmdbufReleases, 0u);
      if (s.kept.expired()) { g_fail++; std::printf("FAIL %s: a kept-alive resource was released\n", what); }
    }

    for (bool skipEqual : { false, true }) {
      std::snprintf(what, sizeof(what), "prefix%s", tag);
      Setup s(true, withInit);
      s.ctx.m_abUsedMask = !skipEqual;
      s.ctx.m_abSkipEqual = skipEqual;
      s.ctx.m_bindings[1].abGpuAddress = 128;
      s.ctx.commitPrefix();
      assert(s.dev.res.commitSerial == s.dev.subs.nextSerial());
      assert(!s.ctx.m_bindings[1].abGpuAddress && (s.ctx.m_dirty & DirtyResources));
      EXPECT(what, queueCommits, 1u); EXPECT(what, retireAfter, withInit ? 2u : 1u);
      EXPECT(what, newCmdbufs, 1u); EXPECT(what, abandons, 0u); EXPECT(what, logs, 0u);
    }

    { // The GPU hung: nothing committed, the rest as before.
      std::snprintf(what, sizeof(what), "GPU hung%s", tag);
      Setup s(true, withInit);
      s.dev.subs.hung = true;
      s.ctx.submit(true);
      EXPECT(what, queueCommits, 0u); EXPECT(what, residencyCommits, 0u); EXPECT(what, onSubmit, 1u);
      EXPECT(what, waits, 1u); EXPECT(what, abandons, 0u); EXPECT(what, logs, 0u);
    }
  }

  // The destructor and the allocators it owns: released normally, leaked once abandoned.
  struct DtorCase { const char* what; bool residencyCommits, prefixPending, abandonedBefore; uint32_t wantReleases; };
  for (const DtorCase& d : { DtorCase { "context teardown", true, true, false, 3u },
                             DtorCase { "context teardown, nothing pending", true, false, false, 3u },
                             DtorCase { "detach teardown (its completing submit dropped)", false, true, false, 0u },
                             DtorCase { "detach teardown (abandoned before)", true, false, true, 0u } }) {
    g = Counts();
    { FakeDevice dev;
      dev.res.commits = d.residencyCommits;
      dev.subs.isAbandoned = d.abandonedBefore;
      auto ctx = std::make_unique<MtlContextImpl>();
      ctx->m_device = &dev;
      ctx->m_cmdbuf = WmtCommandBuffer::adopt(0xc001u);
      ctx->m_serialPrefixCommitted = d.prefixPending;
      ctx->m_allocators.push_back(WmtAllocator::adopt(0xa1u));
      ctx->m_allocators.push_back(WmtAllocator::adopt(0xa2u));
      ctx->m_initAllocators.push_back(WmtAllocator::adopt(0xa3u));
      ctx->m_initAllocators.emplace_back();
      ctx.reset();                           // the production destructor, then member teardown
    }
    if (g.allocReleases != d.wantReleases) {
      g_fail++;
      std::printf("FAIL %s: %u allocator releases (want %u)\n", d.what, g.allocReleases, d.wantReleases);
    }
  }

  std::printf("%s\n", g_fail ? "FAIL" : "ok");
  return g_fail ? 1 : 0;
}
