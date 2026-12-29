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
//   scripts/test-residency.sh (builds it with the extraction; also against another tree's driver/)
#include <array>
#include <cstdint>
#include <cstdio>
#include <algorithm>
#include <functional>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "../../bridge/winemetal.h"
#include "../../driver/mtl/mtl_metalfx.h"
#include "../../driver/mtl/mtl_render_stats.h"
#include "../../driver/util/util_exit_trace.h"

#define unlikely(x) __builtin_expect(bool(x), 0)

static int g_fail = 0;

// Checks every render pass a fake context emits, in the order the GPU runs them.
struct PassRules {
  std::set<obj_handle_t> sampled;   // by the draws of the pass being emitted
  std::set<std::pair<obj_handle_t, unsigned>> dropped;   // aspects (0 colour, 1 depth, 2 stencil) memory doesn't hold

  const char* validateRenderPassInfo(const WMTRenderPassInfo& p) {
    const auto resolves = [] (WMTStoreAction a) {
      return a == WMTStoreActionMultisampleResolve || a == WMTStoreActionStoreAndMultisampleResolve;
    };
    // MTL_DEBUG_LAYER: "mixing MTLStoreActionStoreAndMultisampleResolve and
    // MTLStoreActionMultisampleResolve store actions for the depth and stencil render pass
    // attachments is not allowed". Without it the GPU corrupts whole blocks of samples.
    if (p.depth.texture && p.stencil.texture && resolves(p.depth.store_action)
     && resolves(p.stencil.store_action) && p.depth.store_action != p.stencil.store_action)
      return "mixed depth and stencil resolve store actions";
    for (const auto& c : p.colors) {
      if (c.resolve_texture && sampled.count(c.resolve_texture))
        return "resolves colour into a texture its draws sample";
    }
    if (sampled.count(p.ds_resolve.depth_texture) || sampled.count(p.ds_resolve.stencil_texture))
      return "resolves depth-stencil into a texture its draws sample";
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
                                            WMTOverlayTiming* timing) {
  g.timed++;
  timing->done_count = 1u;
  timing->done[0] = { timing->number, 2.5, WMTFrameTimeOk, 0u };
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
    static bool g_profEnabled = false;
  }
  namespace rstore { enum class Reason { Resolve }; }
  namespace lifetime {
    static inline void checkSubmitSerial(uint64_t, uint64_t) { }
    static inline void beginTeardown() { }
  }

  static void gpuCaptureBeforeCommit(obj_handle_t) { }
  static void gpuCaptureAfterCommit() { }

  enum : uint32_t { DirtyPso = 1, DirtyViewport = 2, DirtyEverything = ~0u };

  // The driver's WmtRef<Tag>, counting the releases of a live handle.
  template<uint32_t Counts::*Releases>
  class CountedRef {
  public:
    CountedRef() = default;
    static CountedRef adopt(obj_handle_t h) { CountedRef r; r.m_h = h; return r; }
    CountedRef(CountedRef&& o) noexcept : m_h(std::exchange(o.m_h, 0u)) { }
    CountedRef& operator = (CountedRef&& o) noexcept { reset(); m_h = std::exchange(o.m_h, 0u); return *this; }
    ~CountedRef() { reset(); }
    void reset() { if (m_h) { (g.*Releases)++; m_h = 0u; } }
    obj_handle_t detach() { return std::exchange(m_h, 0u); }
    obj_handle_t handle() const { return m_h; }
    explicit operator bool () const { return m_h != 0u; }
  private:
    obj_handle_t m_h = 0u;
  };
  using WmtCommandBuffer = CountedRef<&Counts::cmdbufReleases>;
  using WmtAllocator     = CountedRef<&Counts::allocReleases>;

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
    WmtCommandBuffer cmdbuf;
    std::vector<std::shared_ptr<FakeResource>> keepAlive;
    bool empty() const { return !cmdbuf && keepAlive.empty(); }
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
    uint64_t completedSerial() { return hold ? 0u : next - 1u; }
    uint64_t completedSerialCached() { return 0u; }
    void processRetirements(uint64_t) { g.processed++; }
  };
  struct FakeResidency {
    bool commits = true;
    uint64_t commitSerial = 0;
    bool beforeSubmit(uint64_t serial) { commitSerial = serial; g.residencyCommits++; return commits; }
    void serialRetired(uint64_t) { g.serialRetired++; }
    void allocDestroyed(obj_handle_t, void*, uint64_t, uint64_t) { }
  };
  struct FakeRing {
    void onSubmit(uint64_t) { g.ringSubmits++; }
    void onComplete(uint64_t) { }
  };
  struct FakeDevice {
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
    rstats::GpuTimes times;
    rstats::GpuTimes& gpuTimes() { return times; }
  };

  namespace d9mtdbg { enum { NoSameViewSkip = 1 }; int flags() { return 0; } }
  using SubmissionTracker = FakeSubmissions;
  using MtlFeedbackLoopMask = uint32_t;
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
    struct { int format = 0; uint32_t baseMip = 0, baseLayer = 0; } key;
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
  struct MtlContextImpl {
    struct HeldCopy { Rc<MtlTexture> dst; int dstSub = 0, srcSub = 0, dstOff = 0, srcOff = 0, extent = 0; };
    void copyTexture(const Rc<MtlTexture>&, int, int, const Rc<MtlTexture>&, int, int, int) { std::abort(); }
    struct PendingPass {
      MtlRenderTargets targets;
      bool active = false, pending = false, clearDepth = false, clearStencil = false, clearColor[4] = {};
      bool discardDs = false;
      uint32_t discardMask = 0, epoch = 0, openCauses = 0;
      bool queried = false, synced = false;
      rstats::CopySpan openCopies;
      obj_handle_t encoder = 0;
      Rc<MtlTexture> resolveTo[4];
      Rc<MtlTexture> resolveDs;
      HeldCopy resolveDsCopy;
      std::vector<int> rectClears;
    } m_pass, m_visit;
    struct StageBinding { uint32_t pushExtent = 0u, pushDirtyHi = 0u; uint64_t abGpuAddress = 0u; };

    FakeDevice*      m_device = nullptr;
    WmtCommandBuffer m_cmdbuf;
    obj_handle_t     m_fxPrefix = 0u;
    obj_handle_t     m_allocator = 0xa1u;
    std::vector<uint64_t> m_allocatorSerial = std::vector<uint64_t>(4u, 0u);
    uint32_t         m_allocatorSlot = 0u;
    WMTOverlayTiming m_overlayTiming = {};
    std::vector<bool> timedEnds;
    void endTimedFrame(bool whole) { timedEnds.push_back(whole); }
    uint64_t         m_currentSerial = 1u;
    uint64_t         m_frameLastSerial = 0u;
    uint32_t         m_carries = 0u;
    uint32_t         m_dirty = 0u;
    bool             m_prefixWork = true, m_serialPrefixCommitted = false, m_completePending = false, m_frameEnding = false, m_frameBoundaryFlush = false;
    uint64_t         m_rs[rstats::Count] = { };
    std::array<StageBinding, 2> m_bindings = { };
    std::vector<std::shared_ptr<FakeResource>> m_keepAlive;
    std::unique_ptr<RetireBatch> m_retire = std::make_unique<RetireBatch>();

    // What the destructor reaches.
    std::vector<WmtAllocator> m_allocators;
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
    void endEncoder(obj_handle_t e, uint64_t after) {
      emitProducerBarrier(e, after);
      MTLCommandEncoder_endEncoding(e);
      NSObject_release(e);
    }
    static constexpr uint32_t kMaxCarriesPerSerial = 2, kAttDepth = 4;
    bool m_keepPassOverVisit = true, m_earlyCommit = true, m_attOpt = true;
    bool m_earlyCommitAlways = false;
    bool m_visitPending = false, m_argTablesBound = false;
    uint32_t m_visitFeedback = 0, m_passFeedbackLoop = 0, m_visitCauses = 0, m_attEpoch = 0;
    rstats::SplitWatch m_split;
    uint64_t loads = 0;   // what the next pass encoder loads
    bool skipPass = false;   // the pass ends without an encoder
    static constexpr uint64_t kEarlyCommitMinBytes = 8ull << 20;
    uint64_t firstWork = 0;
    const char* m_submitReason = nullptr;
    std::vector<int> m_activeOcclusion;
    struct { bool scissorEmpty = false; } m_viewport;
    struct { void reset() {} int approxBytes() { return 0; } } m_cmdChunk;
    static constexpr int kCmdChunkFlushBytes = 1;
    uint64_t attBytes(MtlTexture* t, uint32_t) { return t->bytes; }
    void beginRecording() {
      m_currentSerial = m_device->subs.nextSerial();
      m_cmdbuf = WmtCommandBuffer::adopt(++g_nextCmdbuf);
      m_prefixWork = false;
    }
    void ensureCommandBuffer() { firstWork = m_currentSerial; }
    void materializePass() { firstWork = m_currentSerial; }
    void open() { m_pass.active = true; m_pass.pending = false; m_pass.openCauses = m_split.causes(); }
    bool createPassEncoder(bool, bool dry = false) {
      if (skipPass)
        return false;
      if (!dry && prof::g_profEnabled)
        splitCheck(loads);
      return !dry;
    }
    void closePass() { closePass(rstats::Cause::None); }
    void flushCommandList(const char* reason, bool deferrable) {
      flushCommandList(reason, deferrable, rstats::Cause::SubmitOther);
    }
    void flushCmdChunk() {}
    void flushPendingClears() {}
    void markVertexHazards() {}
    void attApplyAfter() {}
    void ensureVisBuffer() { firstWork = m_currentSerial; }
    struct FxSlot {};
    std::array<bool, 2> m_fxRejected = {};
    void logFx(WMTFXStatus) { g.fxRejects++; }
    void attRead(MtlTexture*, rstore::Reason) {}
    void attWrite(MtlTexture*, rstore::Reason) {}
    WMTRenderPassInfo encoded = {};
    obj_handle_t newRenderEncoder(obj_handle_t, WMTRenderPassInfo* info) { encoded = *info; return 1; }
    template<typename F> void encodeDirect(F&& encode) { encode(m_cmdbuf.handle()); }
    void resolvePass(const Rc<MtlTexture>& dst, const Rc<MtlTexture>& src, MtlResolveRegion region) {
      auto* d = dst.ptr();
      auto* s = src.ptr();
      const auto srcExtent = s->extent;
#include "resolve_pass.inc"
    }
#include "held_work_off.inc"
#include "carry.inc"
    void armCanary() { g.canaryArms++; }
    void checkCanaries(uint64_t) { g.canaryChecks++; }

    bool commitRecorded();
    void abandonRecording();
    void commitSceneScale();
    void commitPrefix();
    void submit(bool waitCompleted, rstats::Cause origin);
    void submit(bool waitCompleted) { submit(waitCompleted, rstats::Cause::SubmitOther); }
  };

#include "commit_path.inc"
#include "context_dtor.inc"

}

using namespace dxvk::backend;
namespace rstats = dxvk::rstats;

#define EXPECT(what, field, want) do { if (g.field != (want)) { g_fail++; \
  std::printf("FAIL %s: %s %u (want %u)\n", what, #field, g.field, uint32_t(want)); } } while (0)

struct Setup {
  FakeDevice dev;
  MtlContextImpl ctx;
  std::weak_ptr<FakeResource> kept;
  explicit Setup(bool residencyCommits) {
    dev.res.commits = residencyCommits;
    ctx.m_device = &dev;
    ctx.m_cmdbuf = WmtCommandBuffer::adopt(0xc001u);
    auto res = std::make_shared<FakeResource>();
    kept = res;
    ctx.m_keepAlive.push_back(std::move(res));
    g = Counts();
  }
};

static MtlRenderTargets targets(uint64_t bytes = 8ull << 20) {
  MtlRenderTargets t;
  t.depthStencil = new MtlTextureView();
  t.depthStencil->image = new MtlTexture{bytes, 0};
  return t;
}

static void openPass(Setup& s, uint64_t bytes = 8ull << 20) {
  s.ctx.m_pass.active = true;
  s.ctx.m_pass.targets = targets(bytes);
  s.ctx.m_currentSerial = s.dev.subs.next = 2;
  s.ctx.m_frameLastSerial = 1;
  s.dev.subs.hold = true;
}

// A deferrable flush in the middle of a pass (G1, docs/g1-early-commit.md).
static void testCarry() {
  prof::g_profEnabled = true;
  enum Case { Keep, Always, Switch, Transfer, Cap, Small, Idle };
  for (Case test : { Keep, Always, Switch, Transfer, Cap, Small, Idle }) {
    Setup s(true);
    auto& c = s.ctx;
    openPass(s, c.kEarlyCommitMinBytes - (test == Small));
    s.dev.subs.hold = test != Idle && test != Always;
    c.m_earlyCommitAlways = test == Always;
    c.flushCommandList(nullptr, true);
    if (test == Small || test == Idle) {
      assert(!c.m_completePending && g.onSubmit == 1 && c.m_rs[rstats::CarryRefused] == (test == Idle));
      continue;
    }
    assert(c.m_completePending && c.m_pass.active && c.m_currentSerial == 2 && g.onSubmit == 0 && g.queueCommits == 1);
    if (test == Keep || test == Always) {
      c.bindRenderTargets(MtlRenderTargets(c.m_pass.targets), 0);
      c.invalidateBuffer(nullptr, new MtlAllocation());
      Rc<MtlEvent> event = new MtlEvent();
      c.signalGpuEvent(event);
      assert(c.m_pass.active && s.dev.carryOpen && event->serial == 2 && !g.onSubmit);
      c.flushCommandList(nullptr, false);
      assert(!s.dev.carryOpen && g.onSubmit == 1 && event->serial < s.dev.subs.next);
      continue;
    }
    // The pass's end completes the flush: no visit is held over it.
    if (test == Switch) c.bindRenderTargets(targets(), 0);
    if (test == Transfer) c.prepareDirectEncode(prof::CntPassCloseXfer, rstats::Cause::XferTexture);
    if (test == Cap) {
      c.flushCommandList(nullptr, true);
      assert(c.m_pass.active && c.m_completePending && c.m_rs[rstats::FlushesCarried] == 2);
      c.flushCommandList(nullptr, true);
      assert(c.m_rs[rstats::CarryCapped] == 1);
    }
    assert(!c.m_pass.active && !c.m_visitPending && !c.m_completePending && c.m_currentSerial == 3 && g.onSubmit == 1);
  }
  prof::g_profEnabled = false;
}

// What became of each flush, by origin, from the driver's own decision (the CARRY line).
static void testCarryOutcomes() {
  using rstats::Cause;
  using rstats::CarryOutcome;
  constexpr uint32_t outcomes = uint32_t(CarryOutcome::Count);
  const auto run = [] (bool profile, uint32_t test, bool prefix, bool always, Cause origin, auto&& check) {
    prof::g_profEnabled = profile;
    Setup s(true);
    auto& c = s.ctx;
    const CarryOutcome outcome = CarryOutcome(test);
    openPass(s, c.kEarlyCommitMinBytes - (outcome == CarryOutcome::Small));
    c.m_prefixWork = prefix;
    c.m_earlyCommitAlways = always;
    s.dev.subs.hold = outcome != CarryOutcome::FrameDone && !always;
    if (outcome == CarryOutcome::NoCmdBuf) c.m_cmdbuf.reset();
    if (outcome == CarryOutcome::Off)      c.m_earlyCommit = false;
    if (outcome == CarryOutcome::NoPass)   c.m_pass.active = false;
    if (outcome == CarryOutcome::Encoder)  c.m_pass.encoder = 7u;
    if (outcome == CarryOutcome::Cap)      c.m_carries = c.kMaxCarriesPerSerial;
    if (outcome == CarryOutcome::Visit)    c.bindRenderTargets(targets(), 0);
    c.flushCommandList(nullptr, outcome != CarryOutcome::NotDeferrable, origin);
    check(c);
  };
  const auto at = [] (const uint64_t* rs, uint32_t origin, uint32_t outcome) {
    return rs + rstats::CarryOutcomes + (origin * outcomes + outcome) * 2u;
  };
  for (uint32_t origin = 0; origin < rstats::kSubmitCauseCount; origin++) {
    for (uint32_t test = 0; test < outcomes; test++) {
      for (bool prefix : { false, true }) {
        const bool carried = CarryOutcome(test) == CarryOutcome::Carried;
        const bool counted = prefix && CarryOutcome(test) != CarryOutcome::NoCmdBuf;   // submit() leaves m_prefixWork set
        for (bool always : { false, true }) {
          if (always && !carried)
            continue;
          uint32_t submits = 0, commits = 0;
          run(true, test, prefix, always, Cause(origin), [&] (MtlContextImpl& c) {
            const uint64_t* rs = c.m_rs;
            for (uint32_t i = 0; i < rstats::kSubmitCauseCount * outcomes; i++) {
              const bool here = i == origin * outcomes + test;
              assert(rs[rstats::CarryOutcomes + i * 2u] == here && rs[rstats::CarryOutcomes + i * 2u + 1u] == (here && counted));
            }
            assert(c.m_completePending == carried && g.onSubmit == (!carried && CarryOutcome(test) != CarryOutcome::NoCmdBuf));
            assert(rs[rstats::CauseSeen + origin] == g.onSubmit);
            assert(rs[rstats::FlushesCarried] == carried && rs[rstats::CarryPrefixes] == (carried && prefix));
            assert(rs[rstats::CarryCapped] == (CarryOutcome(test) == CarryOutcome::Cap));
            assert(rs[rstats::CarryRefused] == (CarryOutcome(test) == CarryOutcome::FrameDone));
            submits = g.onSubmit;
            commits = g.queueCommits;
          });
          run(false, test, prefix, always, Cause(origin), [&] (MtlContextImpl& c) {   // the same without counting
            assert(c.m_completePending == carried && g.onSubmit == submits && g.queueCommits == commits);
            for (uint64_t v : c.m_rs) assert(!v);
          });
        }
      }
    }
  }

  // A serial's life: two carried flushes, the cap, then forced ones. Every flush has one outcome, and
  // those that submitted are the origin's serials.
  prof::g_profEnabled = true;
  Setup s(true);
  auto& c = s.ctx;
  openPass(s);
  for (int i = 0; i < 3; i++)
    c.flushCommandList(nullptr, true, Cause::SubmitChunk);
  c.flushCommandList(nullptr, true, Cause::SubmitChunk);
  c.flushCommandList(nullptr, false, Cause::SubmitPresent);
  const uint32_t chunk = uint32_t(Cause::SubmitChunk), present = uint32_t(Cause::SubmitPresent);
  const auto flushes = [&] (uint32_t origin, CarryOutcome o) { return *at(c.m_rs, origin, uint32_t(o)); };
  assert(flushes(chunk, CarryOutcome::Carried) == 2 && at(c.m_rs, chunk, 0)[1] == 1);   // the second had no prefix
  assert(flushes(chunk, CarryOutcome::Cap) == 1 && flushes(chunk, CarryOutcome::NoPass) == 1);
  assert(flushes(present, CarryOutcome::NotDeferrable) == 1);
  assert(c.m_rs[rstats::CauseSeen + chunk] == 2 && c.m_rs[rstats::CauseSeen + present] == 1);
  prof::g_profEnabled = false;
}

// keepPassOverClearVisit without a carried flush.
static void testVisit() {
  prof::g_profEnabled = true;
  enum Case { Keep, Draw, Transfer, Query, Flush, Overlap };
  for (Case test : { Keep, Draw, Transfer, Query, Flush, Overlap }) {
    Setup s(true);
    auto& c = s.ctx;
    openPass(s);
    auto visit = targets();
    if (test == Overlap)
      visit.depthStencil->image = c.m_pass.targets.depthStencil->image;
    c.bindRenderTargets(std::move(visit), 0);
    assert(c.m_visitPending == (test != Overlap) && c.m_pass.active == (test != Overlap));
    if (test == Keep) {
      c.m_visit.clearDepth = true;
      c.bindRenderTargets(MtlRenderTargets(c.m_pass.targets), 0);
      assert(c.m_pass.active && !c.m_visitPending && c.m_rs[rstats::VisitsKept] == 1);
      c.flushCommandList(nullptr, true);
      assert(c.m_completePending && !g.onSubmit);
      continue;
    }
    if (test == Draw) c.prepareDraw();
    if (test == Transfer) c.prepareDirectEncode(prof::CntPassCloseXfer, rstats::Cause::XferTexture);
    if (test == Query) c.beginQuery(new MtlQuery());
    if (test == Flush) c.flushCommandList(nullptr, true);   // not carried: it ends the pass
    assert(!c.m_pass.active && !c.m_visitPending && !c.m_completePending && g.onSubmit == (test == Flush));
  }
  prof::g_profEnabled = false;
}

// The causes of a pass's end and of a split, through the driver's own flush, carry, transfer and
// pass-end functions.
static void testCauses() {
  using rstats::Cause;
  prof::g_profEnabled = true;
  constexpr uint64_t bytes = 1000;
  const auto at = [] (uint32_t table, uint32_t i) { return table + i; };
  const auto seen   = [&] (Cause i) { return at(rstats::CauseSeen, uint32_t(i)); };
  const auto closed = [&] (Cause i) { return at(rstats::CauseClosed, uint32_t(i)); };
  const auto splits = [&] (uint32_t i) { return at(rstats::CauseSplits, i); };
  const auto sums = [&] (const uint64_t* rs) {
    uint64_t n = 0, b = 0;
    for (uint32_t i = 0; i < rstats::CauseBuckets; i++) {
      n += rs[rstats::CauseSplits + i];
      b += rs[rstats::CauseSplitBytes + i];
    }
    return n == rs[rstats::Splits] && b == rs[rstats::SplitBytes];
  };
  enum Case { Submit, TwoSubmits, SubmitXfer, Xfer, View, Carried, CarriedXfer, CarriedPresent, OtherTargets, Frame, FrameOpen, FrameSkipped, Off };
  for (Case test : { Submit, TwoSubmits, SubmitXfer, Xfer, View, Carried, CarriedXfer, CarriedPresent, OtherTargets, Frame, FrameOpen, FrameSkipped, Off }) {
    prof::g_profEnabled = test != Off;
    Setup s(true);
    auto& c = s.ctx;
    auto& rs = c.m_rs;
    openPass(s);
    c.m_keepPassOverVisit = false;
    c.loads = bytes;
    const MtlRenderTargets same = c.m_pass.targets;
    uint32_t bucket = uint32_t(Cause::None), aggregate = rstats::SplitsSubmit;
    if (test == Submit || test == TwoSubmits || test == SubmitXfer || test == Off)
      c.flushCommandList(nullptr, false, Cause::SubmitRt);
    if (test == TwoSubmits)
      c.flushCommandList(nullptr, false, Cause::SubmitWait);
    if (test == Submit) {
      bucket = uint32_t(Cause::SubmitRt);
      assert(rs[closed(Cause::SubmitRt)] == 1 && rs[seen(Cause::SubmitRt)] == 1);
    }
    if (test == TwoSubmits) {   // the second one advanced a serial with no pass open
      bucket = rstats::MixedSubmit;
      assert(rs[closed(Cause::SubmitWait)] == 0 && rs[seen(Cause::SubmitWait)] == 1);
    }
    if (test == Xfer || test == SubmitXfer) {
      c.prepareDirectEncode(prof::CntPassCloseXfer, Cause::XferTexture);
      bucket = test == Xfer ? uint32_t(Cause::XferTexture) : rstats::MixedSubmit;
      aggregate = test == Xfer ? rstats::SplitsXfer : rstats::SplitsSubmit;
      assert(rs[closed(Cause::XferTexture)] == (test == Xfer) && rs[seen(Cause::XferTexture)] == 1);
    }
    if (test == View || test == OtherTargets) {
      c.bindRenderTargets(targets(), 0);
      aggregate = rstats::Count;
      assert(rs[closed(Cause::None)] == 1);
    }
    if (test == Carried || test == CarriedXfer || test == CarriedPresent) {
      c.flushCommandList(nullptr, true, Cause::SubmitEndScene);
      assert(c.m_pass.active && rs[rstats::CarryPrefixes] == 1 && rs[rstats::FlushesCarried] == 1);
      assert(!rs[seen(Cause::SubmitEndScene)] && !rs[closed(Cause::SubmitEndScene)]);
      const Cause end = test == Carried ? Cause::None : test == CarriedXfer ? Cause::XferTexture : Cause::SubmitPresent;
      if (test == Carried)
        c.closePass();
      if (test == CarriedXfer)
        c.prepareDirectEncode(prof::CntPassCloseXfer, end);
      if (test == CarriedPresent)
        c.flushCommandList(nullptr, false, end);
      // the carried flush completes at the pass's end, unless a later flush submits first
      assert(rs[closed(end)] == 1 && rs[seen(Cause::SubmitCarried)] == (test != CarriedPresent));
      assert(!rs[closed(Cause::SubmitCarried)] && g.onSubmit == 1);
      bucket = test == Carried ? uint32_t(Cause::SubmitCarried)
             : test == CarriedXfer ? uint32_t(rstats::MixedSubmit) : uint32_t(Cause::SubmitPresent);
    }
    if (test == Frame || test == FrameOpen || test == FrameSkipped) {
      c.prepareDirectEncode(prof::CntPassCloseXfer, Cause::XferTexture);
      bucket = uint32_t(Cause::XferTexture);
      aggregate = rstats::SplitsXfer;
    }
    if (test == Frame)
      c.m_split.endFrame(c.m_pass.active);
    if (test == FrameSkipped) {   // the pass open at the frame's end drew nothing: Present's submit skips it
      c.open();
      c.m_split.endFrame(c.m_pass.active);
      c.m_frameBoundaryFlush = c.skipPass = true;
      c.flushCommandList(nullptr, false, Cause::SubmitPresent);
      c.skipPass = false;
      assert(!c.m_pass.active && !c.m_frameBoundaryFlush && !rs[closed(Cause::SubmitPresent)]);
    }

    c.m_pass.targets = same;
    if (test == OtherTargets) {   // another subresource than the pass that closed
      auto view = std::make_unique<MtlTextureView>();
      view->image = same.depthStencil->image;
      view->key.baseLayer = 7;
      c.m_pass.targets.depthStencil = view.release();
    }
    c.open();
    if (test == FrameOpen) {   // endFrame, then the frame's last flush: the split was in the frame
      c.m_split.endFrame(c.m_pass.active);
      c.m_frameBoundaryFlush = true;
    }
    if (test == View)
      c.m_split.note(rs, Cause::XferCopy);   // during the pass, not before it: not its cause
    if (test == Xfer) {   // not split by what only its own end does
      c.flushCommandList(nullptr, false, Cause::SubmitQuery);
    } else {
      c.closePass();
    }
    assert(sums(rs));
    if (test == Off) {
      for (uint64_t v : c.m_rs) assert(!v);
      assert(!c.m_split.causes());
      continue;
    }
    const bool split = test != OtherTargets && test != Frame && test != FrameSkipped;
    if (test == View)   // new targets were closed in between, but never opened: the same pass again
      assert(rs[rstats::SplitBytesOther] == bytes);
    assert(rs[rstats::Splits] == split && rs[splits(bucket)] == split);
    assert(rs[rstats::CauseSplitBytes + bucket] == split * bytes && rs[rstats::SplitBytes] == split * bytes);
    if (split && aggregate != rstats::Count)
      assert(rs[aggregate] == 1);
    if (test == FrameOpen) {   // nothing of the next frame is a split of this one's last pass
      c.open();
      c.closePass();
      assert(rs[rstats::Splits] == 1);
    }
  }
  prof::g_profEnabled = false;
}

static void testResolveStore() {
  for (bool present : { false, true }) {
    Setup s(true);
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

static void testUpscaleRejection() {
  using namespace dxvk;
  for (bool direct : { false, true }) {
    for (unsigned bad = 0; bad < 5; bad++) {
      if (bad == 4 && !direct)
        continue;
      Setup s(true);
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
      ctx.m_fxPrefix = 2;
      ctx.m_cmdbuf = WmtCommandBuffer::adopt(3);
      fx::record(ctx.m_keepAlive, input, drawable, slot, ctx.m_currentSerial);
      if (i == 0) {
        const auto continuation = g_nextCmdbuf;
        ctx.commitSceneScale();
        assert((committed == std::vector<obj_handle_t>{2, 3}));
        assert(!ctx.m_fxPrefix && ctx.m_cmdbuf.handle() == continuation);
        assert(device.subs.nextSerial() == 1 && device.subs.held.empty());
        assert(device.subs.retirements.size() == 1 && ctx.m_keepAlive.size() == 3);
        ctx.commitSceneScale();
        assert(ctx.m_cmdbuf.handle() == continuation);
        ctx.submit(false);
        assert((committed == std::vector<obj_handle_t>{continuation}));
      } else {
        ctx.submit(false);
        assert((committed == std::vector<obj_handle_t>{2, 3}));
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

#include "resolve_fold_cases.h"

int main(int argc, char** argv) {
  testMetalFX();
  testCauses();
  testCarryOutcomes();
  foldtest::testCauses();
  if (argc == 2 && std::string(argv[1]) == "--metalfx")
    return g_fail ? 1 : 0;
  testCarry();
  testVisit();
  testResolveStore();
  testUpscaleRejection();
  foldtest::test();
  const char* what;
  for (bool timed : { false, true }) { // A normal submit.
    what = timed ? "submit (timed)" : "submit";
    Setup s(true);
    s.ctx.m_overlayTiming.frame = timed;
    s.ctx.submit(true);
    EXPECT(what, timed, unsigned(timed));
    EXPECT(what, residencyCommits, 1u); EXPECT(what, queueCommits, 1u); EXPECT(what, onSubmit, 1u);
    EXPECT(what, retireBatch, 1u); EXPECT(what, waits, 1u); EXPECT(what, canaryChecks, 1u);
    EXPECT(what, abandons, 0u); EXPECT(what, logs, 0u);
    if (!s.dev.times.take().ms.empty()) { g_fail++; std::printf("FAIL %s: GPU times without D9MT_PROFILE\n", what); }
  }

  { // D9MT_PROFILE: every commit is timed, and what it hands back reaches STATS once. A skipped
    // present ends the frame, as no presented one; another flush doesn't.
    what = "GPU times";
    prof::g_profEnabled = true;
    Setup s(true);
    s.ctx.m_overlayTiming.frame = 1u;
    s.dev.times.endFrame(true);
    s.ctx.flushCommandList("test", false, rstats::Cause::SubmitPresent);
    if (!s.ctx.timedEnds.empty()) { g_fail++; std::printf("FAIL %s: a flush ended the frame\n", what); }
    s.ctx.flushCommandList("test", false, rstats::Cause::SubmitDrawable);
    if (s.ctx.timedEnds != std::vector<bool>{ false }) { g_fail++; std::printf("FAIL %s: a skipped present didn't end the frame\n", what); }
    EXPECT(what, timed, 2u); EXPECT(what, queueCommits, 2u);
    // the next one, with nothing recorded: no frame to end
    s.dev.times.endFrame(false);
    s.ctx.m_cmdbuf.reset();
    s.ctx.flushCommandList("test", false, rstats::Cause::SubmitDrawable);
    if (s.ctx.timedEnds.size() != 1u) { g_fail++; std::printf("FAIL %s: an empty skipped present ended a frame\n", what); }
    EXPECT(what, queueCommits, 2u);
    const auto w = s.dev.times.take();
    if (w.ms != std::vector<float>{ 2.5f, 2.5f } || w.first != 2u || w.last != 2u) { g_fail++; std::printf("FAIL %s: not forwarded\n", what); }
    prof::g_profEnabled = false;
  }

  { // The residency commit can't be made: the submit is abandoned at once.
    what = "detach submit";
    Setup s(false);
    s.ctx.submit(true);
    EXPECT(what, queueCommits, 0u); EXPECT(what, onSubmit, 0u); EXPECT(what, retireBatch, 0u);
    EXPECT(what, waits, 0u); EXPECT(what, canaryChecks, 0u); EXPECT(what, processed, 0u);
    EXPECT(what, serialRetired, 0u); EXPECT(what, ringSubmits, 0u);
    EXPECT(what, abandons, 1u); EXPECT(what, logs, 1u); EXPECT(what, cmdbufReleases, 0u);
    if (s.kept.expired()) { g_fail++; std::printf("FAIL %s: a kept-alive resource was released\n", what); }
  }

  { // A carried prefix that can't commit, then the destructor's completing submit(true).
    what = "detach prefix";
    Setup s(false);
    s.ctx.commitPrefix();
    EXPECT(what, queueCommits, 0u); EXPECT(what, retireAfter, 0u); EXPECT(what, abandons, 1u);
    EXPECT(what, logs, 1u); EXPECT(what, cmdbufReleases, 0u); EXPECT(what, newCmdbufs, 1u);
    what = "detach prefix, then submit(true)";
    s.ctx.submit(true);
    EXPECT(what, queueCommits, 0u); EXPECT(what, onSubmit, 0u); EXPECT(what, retireBatch, 0u);
    EXPECT(what, waits, 0u); EXPECT(what, canaryChecks, 0u); EXPECT(what, processed, 0u);
    EXPECT(what, logs, 1u); EXPECT(what, cmdbufReleases, 0u);
    if (s.kept.expired()) { g_fail++; std::printf("FAIL %s: a kept-alive resource was released\n", what); }
  }

  { // A normal prefix: committed, retired after the serial.
    what = "prefix";
    Setup s(true);
    s.ctx.commitPrefix();
    assert(s.dev.res.commitSerial == s.dev.subs.nextSerial());
    EXPECT(what, queueCommits, 1u); EXPECT(what, retireAfter, 1u);
    EXPECT(what, newCmdbufs, 1u); EXPECT(what, abandons, 0u); EXPECT(what, logs, 0u);
  }

  { // The GPU hung: nothing committed, the rest as before.
    what = "GPU hung";
    Setup s(true);
    s.dev.subs.hung = true;
    s.ctx.submit(true);
    EXPECT(what, queueCommits, 0u); EXPECT(what, residencyCommits, 0u); EXPECT(what, onSubmit, 1u);
    EXPECT(what, waits, 1u); EXPECT(what, abandons, 0u); EXPECT(what, logs, 0u);
  }

  // The destructor and the allocators it owns: released normally, leaked once abandoned.
  struct DtorCase { const char* what; bool residencyCommits, prefixPending, abandonedBefore; uint32_t wantReleases; };
  for (const DtorCase& d : { DtorCase { "context teardown", true, true, false, 2u },
                             DtorCase { "context teardown, nothing pending", true, false, false, 2u },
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
