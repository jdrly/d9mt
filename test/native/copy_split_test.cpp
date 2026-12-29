// Native unit test of the buffer copies that run before the open pass instead of ending it, with
// D9MT_PROFILE off and on, and of its COPY line. The driver's own draws, copies, queries, fences, target
// changes and pass starts and ends (test/native/copy_split_extract.py cuts them out) run against a fake
// encoder that logs what is encoded, in order.
//   scripts/run-native-tests.sh
#include <array>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <initializer_list>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "../../bridge/winemetal.h"
#include "../../driver/backend/mtl_draw_bounds.h"
#include "../../driver/backend/mtl_texture_kind.h"
#include "../../driver/d3d9/d3d9_stats.h"
#include "../../driver/mtl/mtl_types.h"
#include "../../driver/util/util_bit.h"
#include "../../driver/util/util_likely.h"

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { if (g_fail++ < 20) std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

// What was encoded: "c" a compute encoder, "[s>d]" a buffer copy, "z" a fill, "b" the barrier after it,
// "P" a pass's encoder, "D" its commands, "f" the barrier after it, "e" an encoder's end, "X" a prefix commit.
static std::string g_log;
static uint32_t g_failEncoders = 0u;
static uint32_t g_errors = 0u;

extern "C" obj_handle_t MTL4CommandBuffer_computeCommandEncoder(obj_handle_t) {
  if (g_failEncoders) {
    g_failEncoders--;
    return 0u;
  }
  g_log += "c";
  return 1u;
}
extern "C" void MTL4ComputeCommandEncoder_copyFromBufferToBuffer(obj_handle_t, obj_handle_t s, uint64_t, obj_handle_t d, uint64_t, uint64_t) {
  g_log += "[" + std::to_string(s) + ">" + std::to_string(d) + "]";
}
extern "C" void MTL4ComputeCommandEncoder_fillBuffer(obj_handle_t, obj_handle_t, uint64_t, uint64_t, uint32_t) { g_log += "z"; }
extern "C" void MTL4RenderCommandEncoder_encodeCommands(obj_handle_t, const wmtcmd_base*) { g_log += "D"; }
extern "C" void MTL4CommandEncoder_barrier(obj_handle_t, uint64_t, uint64_t, uint64_t) { }
extern "C" void MTLCommandEncoder_endEncoding(obj_handle_t) { g_log += "e"; }
extern "C" void NSObject_release(obj_handle_t) { }

namespace dxvk {
  namespace str { template<typename... T> std::string format(const T&...) { return { }; } }
  struct Logger { static void info(const std::string&) { } static void err(const std::string&) { g_errors++; } };
  static bool d9mtTrace() { return false; }
}

namespace dxvk::backend {

  namespace prof {
    enum Zone { PrepareDraw, EncodeDraw, FlushCmdChunk, FlushResources };
    enum Counter { CntPassCloseBlit, CntPassCloseBarrier, CntPassCloseRt, CntPassCloseClear, CntPassCloseXfer, CntChunkFlush, CntDraws, CntAbRebuild };
    struct Scope { explicit Scope(Zone) { } };
    static void bump(Counter) { }
    static bool g_profEnabled = true;
    static int abCause(bool, bool, uint32_t, uint32_t, uint32_t) { return 0; }
    static void countAbFlush(uint32_t, int) { }
    static void countTableFlush(uint32_t, uint32_t) { }
  }
  namespace d9mtdbg { enum { NoSameViewSkip = 1 }; static int flags() { return 0; } }

  enum : uint32_t {
    DirtyPso = 1u, DirtyVertexBuffers = 2u, DirtyIndexBuffer = 4u, DirtyResources = 8u, DirtyPush = 16u, DirtyViewport = 32u,
    DirtyDepthStencil = 64u, DirtyBlendColor = 128u, DirtyStencilRef = 256u, DirtyDepthBias = 512u, DirtyRasterizer = 1024u,
    DirtyEverything = ~0u,
  };

  template<typename T> struct Rc : std::shared_ptr<T> {
    using std::shared_ptr<T>::shared_ptr;
    Rc(T* p) : std::shared_ptr<T>(p) { }
    T* ptr() const { return this->get(); }
  };

  struct MtlAllocation {
    struct { obj_handle_t buf = ++s_handles; } handle;
    static inline obj_handle_t s_handles = 0u;
    uint64_t gpuAddress = 0x1000u, size = 4096u;
    uint64_t readPass = 0u, writePass = 0u;
  };
  struct MtlBuffer {
    Rc<MtlAllocation> backing { new MtlAllocation() };
    uint64_t size = 4096u, serial = 0u;
    decltype(MtlAllocation::handle) handle = backing->handle;
    const Rc<MtlAllocation>& storage() const { return backing; }
    void rename() {
      backing = Rc<MtlAllocation>(new MtlAllocation());
      handle  = backing->handle;
    }
    uint64_t gpuAddress(uint64_t o) const { return backing->gpuAddress + o; }
    uint64_t trackingSerial() const { return serial; }
    void setTrackingSerial(uint64_t s) { serial = s; }
  };
  using MtlBufferImpl = MtlBuffer;
  class MtlBufferSlice {
  public:
    MtlBufferSlice() = default;
    MtlBufferSlice(Rc<MtlBuffer> b, uint64_t offset, uint64_t length)
    : m_buffer(b), m_storage(b->backing), m_offset(offset), m_length(length) { }
    const Rc<MtlBuffer>& buffer() const { return m_buffer; }
    const Rc<MtlAllocation>& storage() const { return m_storage; }
    bool defined() const { return m_buffer != nullptr; }
    uint64_t length() const { return m_length; }
    uint64_t gpuAddress(uint64_t o) const { return m_storage->gpuAddress + m_offset + o; }
    uint64_t addressableLength(uint64_t o) const { return m_storage->size - m_offset - o; }
    void refreshStorage() { m_storage = m_buffer->backing; }
  private:
    Rc<MtlBuffer> m_buffer;
    Rc<MtlAllocation> m_storage;
    uint64_t m_offset = 0u, m_length = 0u;
  };

  struct MtlVertexLayout { uint32_t binding = 0u, stride = 16u; bool perInstance = false; uint32_t divisor = 0u; };
  struct MtlVertexAttr { uint32_t location = 0u; };
  struct MtlImageInfo { uint32_t usage = 0u; };
  struct MtlTexture {
    MtlImageInfo info() const { return { }; }
  };
  struct MtlTextureView {
    Rc<MtlTexture> image;
    struct { uint32_t baseMip = 0u, baseLayer = 0u; } key;
    struct { obj_handle_t tex = 0u; } view;
    uint8_t  kind = 0u;
    uint64_t gpuResourceId = 0u;
  };
  using MtlTextureViewImpl = MtlTextureView;
  struct MtlSamplerState { uint64_t gpuResourceId = 0u; };
  using MtlSamplerStateImpl = MtlSamplerState;
  struct MtlShaderFunction {
    enum class AbWordKind : uint8_t { Cbv, Texture, Sampler };
    struct AbWord { AbWordKind kind; uint32_t reg; uint8_t dim; };
    static constexpr uint8_t NoTextureDim = 0xffu;
    std::vector<AbWord> abWords;
    std::vector<int8_t> cbvSlotMap;
    std::vector<uint8_t> textureDim;
    obj_handle_t library = 0u;
    bool writesDepth = false, ffStageTextures = false;
  };
  namespace lifetime {
    enum class Use { Sampled };
    static void noteUse(obj_handle_t, uint64_t, Use) { }
  }
  static void noteTextureKindMismatch(const MtlShaderFunction&, uint32_t, uint8_t, const MtlTextureView&) { }
  struct MtlRenderTargets {
    static constexpr uint32_t MaxColorTargets = 4u;
    std::array<Rc<MtlTextureView>, 4> color;
    Rc<MtlTextureView> depthStencil;
  };
  using MtlFeedbackLoopMask = uint32_t;
  struct MtlSignal { };
  enum class MtlQueryType { Occlusion, Event };
  struct MtlQuery {
    MtlQueryType type = MtlQueryType::Occlusion;
    void* visCpu = nullptr;
    const void* tracker = nullptr;
    uint64_t serial = 0u;
    std::vector<uint64_t> slots;
  };
  using MtlBackendQuery = MtlQuery;
  using MtlEvent = MtlQuery;
  using MtlBackendEvent = MtlQuery;
  static WMTPrimitiveType wmtPrimitive(MtlPrimitiveTopology) { return WMTPrimitiveTypeTriangle; }

  // A command chunk that hands out one command at a time.
  struct FakeChunk {
    size_t bytes = 0u;
    alignas(16) uint8_t cmd[256];
    template<typename T> T* append(uint16_t) { bytes += sizeof(T); return new (cmd) T(); }
    const wmtcmd_base* head() const { return nullptr; }
    bool empty() const { return !bytes; }
    size_t approxBytes() const { return bytes; }
    void reset() { bytes = 0u; }
  };

  struct FakeSubmissions { };
  struct RingSlice { void* cpuPtr = nullptr; uint64_t gpuAddress = 0u; };
  struct FakeRing {
    alignas(16) uint8_t bytes[4096];
    RingSlice allocate(uint64_t, uint64_t) { return { bytes, 0x9000u }; }
  };
  struct FakeDevice {
    FakeSubmissions subs;
    FakeSubmissions& submissions() { return subs; }
    FakeRing ring;
    FakeRing& uploadRing() { return ring; }
    void setCarryOpen(bool) { }
    struct { bool legacy = false; } profile;
    decltype(profile)& memoryProfile() { return profile; }
  };
  struct FakeRetire {
    std::vector<std::pair<Rc<MtlBuffer>, Rc<MtlAllocation>>> recycles;
    std::vector<std::pair<Rc<MtlSignal>, uint64_t>> signals;
  };

  struct Context {
    static constexpr uint32_t kAttDepth = 4u, kAbIndex = 21u, kPushConstantIndex = 20u;
    static constexpr uint32_t kFfTextureStages = 8u, kNullCubeFirstSlot = 8u, kNull3DFirstSlot = 16u;
    static constexpr size_t kCmdChunkFlushBytes = 1u << 16;
    static constexpr uint32_t kFanMaxVerts = 64u;
    struct HeldCopy { Rc<MtlTexture> dst; int dstSub = 0, srcSub = 0, dstOff = 0, srcOff = 0, extent = 0; };
    struct PendingPass {
      MtlRenderTargets targets;
      bool active = false, pending = false;
      std::array<bool, 4> clearColor = { };
      bool clearDepth = false, clearStencil = false;
      obj_handle_t encoder = 0u;
      uint64_t encodedDraws = 0u, epoch = 0u;
      bool dsUsed = false, dsSampled = false, dsClearedInPass = false, discardDs = false, queried = false, synced = false;
      std::array<Rc<MtlTexture>, 4> resolveTo;
      Rc<MtlTexture> resolveDs;
      HeldCopy resolveDsCopy;
      std::array<uint32_t, 2> sampledSlots = { };
      uint8_t writtenMask = 0u, discardMask = 0u;
      uint32_t openCauses = 0u, clearsIn = 0u, clearsOut = 0u;
      rstats::CopySpan openCopies;
      std::vector<int> rectClears;
    } m_pass, m_visit;
    struct VertexStream { MtlBufferSlice slice; uint32_t stride = 0u; };
    struct StageBindings {
      struct CbvBinding { MtlBufferSlice slice; uint64_t rangeOffset = 0u, rangeLength = 0u; };
      std::array<CbvBinding, 8> cbvs;
      std::array<Rc<MtlTextureView>, 16> textures;
      std::array<Rc<MtlSamplerState>, 16> samplers;
      std::array<uint8_t, 64> pushData = { };
      uint32_t dirtyTextures = 0u, dirtySamplers = 0u, dirtyCbvs = 0u, pushDirtyLo = 0u, pushDirtyHi = 0u, pushExtent = 0u;
      uint64_t pushGpuAddress = 0u, abGpuAddress = 0u, abFnId = 0u, tableFnId = 0u;
      std::vector<uint64_t> abShadowWords;
      uint8_t abActive = 0u, ffTex3DSlots = 0u;
    };

    FakeDevice device, *m_device = &device;
    FakeChunk m_cmdChunk;
    FakeRetire retire;
    struct { obj_handle_t handle() const { return 1u; } } m_cmdbuf;
    std::array<VertexStream, 16> m_vertexStreams;
    std::vector<MtlVertexLayout> m_vertexLayouts = std::vector<MtlVertexLayout>(1u);
    std::array<StageBindings, 2> m_bindings;
    MtlBufferSlice m_indexBuffer;
    Rc<MtlBuffer> m_fanIndices { new MtlBuffer() };
    MtlIndexType m_indexType = { };
    MtlPrimitiveTopology m_topology = MtlPrimitiveTopology::TriangleList;
    drawbounds::Limits m_drawLimits;
    struct { bool scissorEmpty = false; } m_viewport;
    struct { bool depthTest = false, depthWrite = false, stencilEnable = false; } m_depthStencil;
    Rc<MtlShaderFunction> m_vs, m_fs;
    struct ArgTableShadow { };
    struct ArgTablePair {
      struct Table { obj_handle_t handle() const { return 1u; } };
      std::array<Table, 2> table;
      std::array<ArgTableShadow, 2> shadow;
    };
    std::vector<ArgTablePair> m_argTables = std::vector<ArgTablePair>(1u);
    uint32_t m_currentArgTable = 0u, m_carries = 0u;
    uint64_t m_nullAddress = 0u, m_null2DId = 0u, m_nullCubeId = 0u, m_null3DId = 0u, m_nullSamplerId = 0u, s_diagCbvStale = 0u;
    bool m_inpassClear = false;
    std::vector<MtlVertexAttr> m_vertexAttrs;
    std::vector<Rc<MtlQuery>> m_activeOcclusion;
    Rc<int> m_lastEncodedPso;
    bool m_attOpt = true, m_keepPassOverVisit = false, m_dropUnusedDs = false, m_countDrawArgs = false;
    bool m_visitPending = false, m_completePending = false, m_argTablesBound = false, m_drawLimitsDirty = true;
    bool m_prefixWork = false, m_vtxCheck = false, m_frameBoundaryFlush = false, m_dynValid = false;
    uint32_t m_visitFeedback = 0u, m_passFeedbackLoop = 0u, m_visitCauses = 0u, m_dirty = DirtyEverything;
    uint32_t m_dirtyVertexStreams = 0u, m_psoGenDirty = 0u;
    std::array<uint32_t, 16> m_perVertexSize = { };
    bool m_dynamicStride = false;
    static uint32_t dynamicStride(uint32_t) { return 0u; }
    uint8_t m_attWriteMask = 0u;
    static constexpr uint32_t PsoGenLayout = 2u, PsoGenStride = 4u;
    uint64_t m_attEpoch = 0u, m_currentSerial = 1u, m_lastStampSerial = 0u, m_visSegment = 0u;
    void* m_visCpu = nullptr;
    rstats::SplitWatch m_split;
    uint64_t m_rs[rstats::Count] = { };
    bool psoReady = true;
    static constexpr uint64_t kLoadBytes = 1000u;

    bool resolveVisit() { return false; }
    void completeCarry() { m_completePending = false; flush(rstats::Cause::SubmitCarried); }
    void copyTexture(const Rc<MtlTexture>&, int, int, const Rc<MtlTexture>&, int, int, int) { std::abort(); }
    FakeRetire& retireBatch() { return retire; }
    // It starts a vertex epoch (m_vtxEpoch), which emitGraphicsBarrier's barrier inside the open encoder must not.
    bool inGraphicsBarrier = false;
    void emitProducerBarrier(obj_handle_t, uint64_t after, uint64_t before = uint64_t(WMTStageAll)) {
      CHECK(!inGraphicsBarrier);
      const bool copy = after == uint64_t(WMTStageBlit | WMTStageDispatch) && before == uint64_t(WMTStageAll);
      g_log += copy ? "b" : after == uint64_t(WMTStageFragment) ? "f" : "?";
    }
    void endEncoder(obj_handle_t e, uint64_t after) {
      emitProducerBarrier(e, after);
      MTLCommandEncoder_endEncoding(e);
      NSObject_release(e);
    }
    void commitPrefix() {
      g_log += "X";
      m_prefixWork = false;
    }
    void appendTableAddress(ArgTableShadow&, obj_handle_t, uint64_t, uint32_t) { }
    void appendTableTexture(ArgTableShadow&, obj_handle_t, uint64_t, uint32_t) { }
    void appendTableSampler(ArgTableShadow&, obj_handle_t, uint64_t, uint32_t) { }
    uint64_t nullTextureId(uint32_t, uint32_t, const MtlShaderFunction* = nullptr) const { return 0u; }
    uint8_t tableTextureKind(uint32_t, uint32_t, const MtlShaderFunction*) const { return 0u; }
    bool resolvePso() { return psoReady; }
    uint8_t attComputeWriteMask() const { return 1u; }
    bool ensureFanIndices() { return true; }
    void noteSampledClears() { }
    void ensureCommandBuffer() { }
    void ensureVisBuffer() { }
    void armVisibility() { }
    void newVisSegment() { }
    void markVertexHazards() { }
    void attApplyAfter() { }
    void resolvePsoPatches() { }
    void closeIfDrawingSamplesDs() { }
    void resolveVertexHazard() { }
    void selectArgumentTablesForPass() { }
    void bindArgumentTables() { }
    void flushVertexBuffers() { m_dirtyVertexStreams = 0u; }
    void flushDynamicState() { }
    void closePass() { closePass(rstats::Cause::None); }
    void copyBuffer(const Rc<MtlBuffer>& d, const Rc<MtlBuffer>& s, uint32_t cls, uint64_t bytes) {
      copyBuffer(d, 0u, s, 0u, bytes, uint8_t(cls));
    }

    // createPassEncoder: every pass loads its attachments.
    struct Encoder {
      Context* c;
      bool operator () (bool) const { c->splitCheck(kLoadBytes); g_log += "P"; c->m_pass.encoder = 7u; return true; }
    } createPassEncoder { this };

    // submit: ends the pass and advances the serial.
    void flush(rstats::Cause origin) {
      realizeVisit();
      if (m_pass.active)
        closePass(origin);
      m_currentSerial++;
      if (prof::g_profEnabled)
        m_split.note(m_rs, origin);
    }

#include "held_work_off.inc"
#include "copy_split.inc"
  };

}

using namespace dxvk;
using namespace dxvk::backend;
using rstats::Cause;
using rstats::CopyVerdict;
using Buffer = Rc<MtlBuffer>;

static constexpr uint32_t kStaged = rstats::CopyImmutable;
static constexpr uint32_t kFirstVb = kStaged | rstats::CopyManaged | rstats::CopyVertex | rstats::CopyFirst | rstats::CopyFull;
static constexpr uint32_t kUnhoisted = kStaged | rstats::CopyFull;   // no order to keep, but neither a vertex nor an index copy
static constexpr uint64_t kBytes = 64u;

struct World {
  Context c;
  uint64_t (&rs)[rstats::Count] = c.m_rs;
  bool profile;
  Buffer staging { new MtlBuffer() };
  MtlRenderTargets scene = target(), other = target();

  static MtlRenderTargets target() {
    MtlRenderTargets t;
    t.color[0] = Rc<MtlTextureView>(new MtlTextureView());
    t.color[0]->image = Rc<MtlTexture>(new MtlTexture());
    return t;
  }
  explicit World(bool profile) : profile(profile) {
    prof::g_profEnabled = profile;
    bind(scene);
    g_log.clear();
    g_errors = 0u;
  }
  ~World() {
    for (uint64_t v : rs)
      CHECK(profile || !v);
    prof::g_profEnabled = true;
  }

  static Buffer buffer() { return Buffer(new MtlBuffer()); }
  static Rc<MtlShaderFunction> shader(obj_handle_t library, uint32_t cbv, bool argumentBuffer) {
    Rc<MtlShaderFunction> fn(new MtlShaderFunction());
    fn->library = library;
    if (argumentBuffer)
      fn->abWords.push_back({ MtlShaderFunction::AbWordKind::Cbv, cbv, 0u });
    fn->cbvSlotMap.assign(8u, -1);
    fn->cbvSlotMap[cbv] = 0;
    return fn;
  }
  void bind(const MtlRenderTargets& t) { c.bindRenderTargets(MtlRenderTargets(t), 0u); }
  void bindVb(const Buffer& b, uint32_t stream = 0u) { c.bindVertexBuffer(stream, MtlBufferSlice(b, 0u, 4096u), 16u); }
  void bindIb(const Buffer& b) { c.bindIndexBuffer(MtlBufferSlice(b, 0u, 4096u), MtlIndexType::Uint16); }
  void layout(std::initializer_list<uint32_t> streams) {
    std::vector<MtlVertexLayout> l;
    for (uint32_t s : streams)
      l.push_back({ s, 16u, false, 0u });
    const MtlVertexAttr attr;
    c.setVertexLayout(1u, &attr, uint32_t(l.size()), l.data());
  }
  void rename(const Buffer& b) {
    Rc<MtlAllocation> old = b->backing;
    b->rename();
    c.invalidateBuffer(b, std::move(old));
  }
  void draw() { MtlDrawArgs a; a.vertexCount = 3u; c.draw(1u, &a); }
  void draw(const Buffer& b) { bindVb(b); draw(); }
  void drawIndexed() { MtlDrawIndexedArgs a; a.indexCount = 3u; c.drawIndexed(1u, &a); }
  void end() { c.flush(Cause::SubmitPresent); }

  static std::string copied(const Buffer& s, const Buffer& d) {
    return "c[" + std::to_string(s->handle.buf) + ">" + std::to_string(d->handle.buf) + "]be";
  }
  // Copies B once and says whether that ran before the open pass, which then goes on.
  bool copy(const Buffer& b, uint32_t cls = kFirstVb, uint64_t offset = 0u, uint64_t bytes = kBytes) {
    const uint64_t closed = rs[rstats::CauseClosed + uint32_t(Cause::XferBuffer)], epoch = c.m_pass.epoch;
    const uint64_t seen = rs[rstats::CauseSeen + uint32_t(Cause::XferBuffer)], hoisted = rs[rstats::CopyHoisted];
    const bool open = c.m_pass.active;
    const std::string before = g_log, encoded = copied(staging, b);
    c.copyBuffer(b, offset, staging, 0u, bytes, uint8_t(cls));
    const std::string log = g_log.substr(before.size());
    const bool stayed = open && c.m_pass.active;
    CHECK(log.size() >= encoded.size() && log.compare(log.size() - encoded.size(), encoded.size(), encoded) == 0);
    CHECK(log.find('[') == log.rfind('['));
    CHECK(b->serial == c.m_currentSerial && staging->serial == c.m_currentSerial && c.m_prefixWork);
    if (stayed)
      CHECK(log == encoded && c.m_pass.epoch == epoch && !c.m_pass.encoder);
    if (profile) {
      CHECK(rs[rstats::CopyHoisted] - hoisted == stayed);
      CHECK(rs[rstats::CauseSeen + uint32_t(Cause::XferBuffer)] - seen == !stayed);
      CHECK(!stayed || rs[rstats::CauseClosed + uint32_t(Cause::XferBuffer)] == closed);
    }
    return stayed;
  }

  const uint64_t* verdict(CopyVerdict v) const { return &rs[rstats::CopyVerdicts + uint32_t(v) * rstats::CopyFields]; }
  const uint64_t* side(uint32_t s, bool independent) const {
    return &rs[rstats::CopySides + (s * 2u + independent) * rstats::CopyFields];
  }
  // These copies and splits; true with the profile off, when nothing is counted (~World).
  bool is(const uint64_t* f, uint64_t copies, uint64_t splits) const {
    return !profile || (f[0] == copies && f[1] == copies * kBytes && f[2] == splits && f[3] == splits * Context::kLoadBytes);
  }
  // Exactly these copies and splits, all with this verdict.
  bool only(CopyVerdict v, uint64_t copies, uint64_t splits) const {
    bool ok = is(verdict(v), copies, splits);
    for (uint32_t i = 0u; i < uint32_t(CopyVerdict::Count); i++)
      ok = ok && (CopyVerdict(i) == v || is(verdict(CopyVerdict(i)), 0u, 0u));
    return ok && reconciles();
  }
  uint64_t mix(bool submit, bool held) const { return rs[rstats::CopyMixed + (submit ? 0u : 4u) + (held ? 2u : 0u)]; }

  // The tables add up to CAUSE's xferBuf and the hoisted copies, each group of sides too, and mixed
  // splits stay inside CAUSE's.
  bool reconciles() const {
    using namespace rstats;
    const uint32_t xfer = uint32_t(Cause::XferBuffer);
    uint64_t all[CopyFields] = { }, ind[CopyFields] = { };
    for (uint32_t f = 0u; f < CopyFields; f++) {
      ind[f] = verdict(CopyVerdict::Independent)[f];
      for (uint32_t v = 0u; v < uint32_t(CopyVerdict::Count); v++)
        all[f] += verdict(CopyVerdict(v))[f];
    }
    bool ok = all[CopyCount] == rs[CauseSeen + xfer] + rs[CopyHoisted] && all[CopySplits] == rs[CauseSplits + xfer]
           && all[CopySplitBytes] == rs[CauseSplitBytes + xfer]
           && rs[CopyHoisted] <= ind[CopyCount] && rs[CopyHoisted + 1u] <= ind[CopyBytes];
    static constexpr uint32_t groups[][2] = { { SideManaged, SideVb }, { SideVb, SideFirst }, { SideFirst, SideFull },
      { SideFull, SideImmutable }, { SideImmutable, SideMaterialized }, { SideMaterialized, CopySideCount } };
    for (const auto& g : groups) {
      for (uint32_t f = 0u; f < CopyFields; f++) {
        uint64_t a = 0u, i = 0u;
        for (uint32_t s = g[0]; s < g[1]; s++) {
          a += side(s, false)[f];
          i += side(s, true)[f];
        }
        ok = ok && a == all[f] && i == ind[f];
      }
    }
    for (bool submit : { true, false }) {
      const uint32_t bucket = submit ? MixedSubmit : MixedXfer, at = CopyMixed + (submit ? 0u : 4u);
      ok = ok && rs[at] + rs[at + 2u] <= rs[CauseSplits + bucket] && rs[at + 1u] + rs[at + 3u] <= rs[CauseSplitBytes + bucket];
    }
    return ok;
  }
};

// Draw A, upload B, draw B, for each kind of upload: the copy goes before the one pass both draws are in.
static void testIndependent(bool profile) {
  using namespace rstats;
  const struct { uint32_t cls; std::initializer_list<uint32_t> sides; } cases[] = {
    { kFirstVb, { SideManaged, SideVb, SideFirst, SideFull, SideImmutable, SideDeferred } },
    { kStaged | CopyManaged | CopyIndex | CopyFirst | CopyFull, { SideManaged, SideIb, SideFirst, SideFull, SideImmutable, SideDeferred } },
    { kStaged | CopyManaged | CopyVertex | CopyFirst, { SideManaged, SideVb, SideFirst, SidePartial, SideImmutable, SideDeferred } },
    { kStaged | CopyManaged | CopyVertex | CopyFull, { SideManaged, SideVb, SideUpdate, SideFull, SideImmutable, SideDeferred } },
    { kStaged | CopyVertex | CopyFirst | CopyFull, { SidePoolOther, SideVb, SideFirst, SideFull, SideImmutable, SideDeferred } },
  };
  for (const auto& test : cases) {
    World w(profile);
    const Buffer a = w.buffer(), b = w.buffer();
    w.draw(a);
    CHECK(w.copy(b, test.cls));
    if (test.cls & CopyIndex) {
      w.bindIb(b);
      w.drawIndexed();
    } else {
      w.draw(b);
    }
    w.end();
    CHECK(g_log == w.copied(w.staging, b) + "PDfe");
    CHECK(w.only(CopyVerdict::Independent, 1u, 0u) && !w.rs[Splits]);
    for (uint32_t s : test.sides)
      CHECK(w.is(w.side(s, false), 1u, 0u) && w.is(w.side(s, true), 1u, 0u));
  }
  {   // First by the front end, but a draw read it before (its zeros): an update.
    World w(profile);
    const Buffer a = w.buffer(), b = w.buffer();
    w.draw(b);
    w.end();
    w.draw(a);
    CHECK(w.copy(b));
    CHECK(w.only(CopyVerdict::Independent, 1u, 0u) && w.is(w.side(SideUpdate, true), 1u, 0u));
  }
  // Nothing orders these with the pass either, but they end it as before: not a vertex or index copy, no
  // bytes, or a range outside the buffer.
  const struct { uint32_t cls; uint64_t offset, bytes; } unhoisted[] = {
    { kUnhoisted, 0u, kBytes }, { kFirstVb, 0u, 0u }, { kFirstVb, 4096u - kBytes + 1u, kBytes }, { kFirstVb, ~0ull, kBytes },
  };
  for (const auto& test : unhoisted) {
    World w(profile);
    const Buffer b = w.buffer();
    w.draw(w.buffer());
    CHECK(!w.copy(b, test.cls, test.offset, test.bytes));
    w.draw(b);
    w.end();
    CHECK(g_log == "PDfe" + w.copied(w.staging, b) + "PDfe");
    if (test.bytes)
      CHECK(w.only(CopyVerdict::Independent, 1u, 1u));
  }
}

// Whatever a draw of the pass fetches from B holds B's copy: the pass ends, once, before it.
static void testReads(bool profile) {
  enum Case { Stream, OtherStream, Unchanged, Index, Strip, IndexAfterPlain, Constants, ConstantsAb, ConstantsShader, ConstantsShaderAb,
    ConstantsUnchanged, Renamed, LayoutChange, AfterHoist, Cases };
  for (uint32_t test = 0u; test < Cases; test++) {
    World w(profile);
    const Buffer a = w.buffer(), b = w.buffer();
    uint32_t hoisted = 0u;
    if (test == Stream)
      w.draw(b);
    if (test == OtherStream) {
      w.layout({ 0u, 3u });
      w.bindVb(b, 3u);
      w.draw(a);
    }
    if (test == Unchanged) {   // bound before the pass and drawn from without another bind
      w.draw(b);
      w.end();
      w.draw();
    }
    if (test == Index || test == Strip || test == IndexAfterPlain) {
      w.bindVb(a);
      w.c.bindIndexBuffer(MtlBufferSlice(b, 128u, 256u), MtlIndexType::Uint16);
      if (test == Strip)
        w.c.m_topology = MtlPrimitiveTopology::TriangleStrip;
      if (test == IndexAfterPlain)
        w.draw();
      w.drawIndexed();
    }
    if (test >= Constants && test <= ConstantsUnchanged) {
      const bool ab = test == ConstantsAb || test == ConstantsShaderAb;
      const bool change = test == ConstantsShader || test == ConstantsShaderAb;
      w.c.m_fs = w.shader(1u, change ? 1u : 2u, ab);
      w.c.bindUniformBuffer(MtlStageFragment, 2u, MtlBufferSlice(b, 0u, 256u));
      w.draw(a);
      if (change) {   // bound but not read, then a shader that does
        w.c.m_fs = w.shader(2u, 2u, ab);
        w.c.m_dirty |= DirtyPso;
        w.draw();
      }
      if (test == ConstantsUnchanged) {
        w.end();
        w.draw();
      }
    }
    if (test == Renamed) {   // the draw reads the new backing, which the copy then writes
      w.draw(b);
      w.rename(b);
      w.draw();
    }
    if (test == LayoutChange) {   // bound but not fetched, then a layout that does
      w.bindVb(b, 5u);
      w.draw(a);
      w.layout({ 5u });
      w.draw();
    }
    if (test == AfterHoist) {   // the pass goes on after B's first copy, and draws from it
      w.draw(a);
      CHECK(w.copy(b));
      w.draw(b);
      hoisted = 1u;
    }
    const size_t start = g_log.size();
    CHECK(!w.copy(b));
    CHECK(g_log.substr(start) == "PDfe" + w.copied(w.staging, b));
    w.draw(b);
    w.end();
    CHECK(w.is(w.verdict(CopyVerdict::Read), 1u, 1u) && w.is(w.verdict(CopyVerdict::Independent), hoisted, 0u));
    CHECK(w.reconciles());
  }

  // Nothing fetched from B: another backing of it, a stream no layout names, a draw that was dropped,
  // the index buffer of plain draws, or constants no shader reads.
  for (uint32_t test = 0u; test < 5u; test++) {
    World w(profile);
    const Buffer a = w.buffer(), b = w.buffer();
    if (test == 0u) {
      w.draw(b);
      w.rename(b);
    }
    if (test == 1u)
      w.bindVb(b, 5u);
    if (test == 2u) {
      w.draw(a);
      w.bindVb(b);
      w.c.m_dirty |= DirtyPso;
      w.c.psoReady = false;
      w.draw();
      w.c.psoReady = true;
      w.bindVb(a);
    }
    if (test == 3u)
      w.bindIb(b);
    if (test == 4u) {
      w.c.m_fs = w.shader(1u, 1u, false);
      w.c.bindUniformBuffer(MtlStageFragment, 2u, MtlBufferSlice(b, 0u, 256u));
    }
    if (test)
      w.draw(a);
    CHECK(w.copy(b));
    CHECK(w.only(CopyVerdict::Independent, 1u, 0u));
  }

  // A fan draws through the context's own index buffer.
  World w(profile);
  w.c.m_topology = MtlPrimitiveTopology::TriangleFan;
  w.draw(w.buffer());
  CHECK(!w.copy(w.c.m_fanIndices));
  CHECK(w.only(CopyVerdict::Read, 1u, 0u));
}

// The other reasons, each with a destination no draw reads.
static void testHeld(bool profile) {
  enum Case { Filled, WrittenTwice, Encoder, NoAttOpt, FullChunk, Unsealed, WrittenSource, SameBacking, Query, EndedQuery, Timestamp,
    Event, Fence, Barrier, Carry, Visit, Clear, FoldedResolve, FoldedDepth, InpassClear, Ended, Cases };
  static constexpr CopyVerdict want[Cases] = {
    CopyVerdict::Closed, CopyVerdict::Written, CopyVerdict::Materialized, CopyVerdict::Materialized, CopyVerdict::Materialized,
    CopyVerdict::Source, CopyVerdict::Source, CopyVerdict::Source, CopyVerdict::Query, CopyVerdict::Query, CopyVerdict::Query,
    CopyVerdict::Sync, CopyVerdict::Sync, CopyVerdict::Materialized, CopyVerdict::Carry, CopyVerdict::Visit, CopyVerdict::Clear,
    CopyVerdict::Sealed, CopyVerdict::Sealed, CopyVerdict::Sealed, CopyVerdict::Closed };
  for (uint32_t test = 0u; test < Cases; test++) {
    World w(profile);
    const Buffer a = w.buffer(), b = w.buffer();
    const Rc<MtlQuery> query(new MtlQuery());
    w.c.m_attOpt = test != NoAttOpt;
    w.c.m_keepPassOverVisit = test == Visit;
    if (test == Clear)
      w.c.m_pass.clearDepth = true;
    else
      w.draw(a);
    uint32_t cls = kFirstVb;
    uint64_t independent = 0u;
    switch (test) {
      case Filled:        w.c.initBuffer(b); break;
      case WrittenTwice:  CHECK(w.copy(b)); independent = 1u; break;
      case Encoder:       w.c.flushCmdChunk(); break;
      case FullChunk:     w.c.m_cmdChunk.bytes = Context::kCmdChunkFlushBytes; break;
      case Unsealed:      cls &= ~uint32_t(rstats::CopyImmutable); break;
      case WrittenSource: w.c.copyBuffer(w.staging, 0u, w.buffer(), 0u, kBytes, uint8_t(kFirstVb)); independent = 1u; break;
      case SameBacking:   w.staging->backing = b->backing; w.staging->handle = b->handle; break;
      case Query:         w.c.beginQuery(query); break;
      case EndedQuery:    w.c.beginQuery(query); w.c.endQuery(query); break;
      case Timestamp:     w.c.writeTimestamp(query); break;
      case Event:         w.c.signalGpuEvent(query); break;
      case Fence:         w.c.signal(Rc<MtlSignal>(), 1u); break;
      case Barrier:       w.c.inGraphicsBarrier = true; w.c.emitGraphicsBarrier(); w.c.inGraphicsBarrier = false; break;
      case Carry:         w.c.carryOpenPass(); break;
      case Visit:         w.bind(w.other); CHECK(w.c.m_visitPending); break;
      case FoldedResolve: w.c.m_pass.resolveTo[0] = w.scene.color[0]->image; break;
      case FoldedDepth:   w.c.m_pass.resolveDs = w.scene.color[0]->image; break;
      case InpassClear:   w.c.m_pass.dsClearedInPass = true; break;
      case Ended:         w.end(); break;
    }
    CHECK(!w.copy(b, cls));
    CHECK(w.is(w.verdict(want[test]), 1u, 0u) && w.is(w.verdict(CopyVerdict::Independent), independent, 0u));
    if (profile) {
      CHECK(w.reconciles());
      const bool encoder = want[test] == CopyVerdict::Materialized;
      CHECK(w.side(rstats::SideMaterialized, false)[0] == encoder && w.side(rstats::SideDeferred, false)[0] == !encoder + independent);
    }
    // The split goes with the copy that was held, or to the mixed ones where the reason was a cause too.
    w.bind(w.scene);
    w.c.m_pass.resolveTo[0] = nullptr;
    w.draw(b);
    w.end();
    if (profile) {
      const bool mixed = test == Filled || test == Carry || test == Ended;
      CHECK(w.verdict(want[test])[2] == (!mixed && test != NoAttOpt) && w.verdict(CopyVerdict::Independent)[2] == 0u);
      CHECK(w.mix(false, true) == (test == Filled) && w.mix(true, true) == (test == Carry || test == Ended));
      CHECK(!w.mix(false, false) && !w.mix(true, false) && w.reconciles());
    }
  }

  // Reads, writes, queries, events and fills of an earlier pass hold nothing.
  World w(profile);
  const Buffer a = w.buffer(), b = w.buffer();
  const Rc<MtlQuery> query(new MtlQuery());
  w.draw(a);
  CHECK(w.copy(b));
  w.draw(b);
  w.c.beginQuery(query);
  w.c.endQuery(query);
  w.c.signalGpuEvent(query);
  w.c.initBuffer(b);
  w.draw(a);
  CHECK(w.copy(b));
  CHECK(w.only(CopyVerdict::Independent, 2u, 0u));
}

// Without an encoder for it the copy ends the pass, once; without one there either it isn't encoded, and
// that is an error.
static void testNoEncoder(bool profile) {
  for (uint32_t fails : { 1u, 2u }) {
    World w(profile);
    const Buffer b = w.buffer();
    w.draw(w.buffer());
    g_failEncoders = fails;
    w.c.copyBuffer(b, 0u, w.staging, 0u, kBytes, uint8_t(kFirstVb));
    CHECK(!g_failEncoders && !w.c.m_pass.active && w.is(&w.rs[rstats::CopyHoisted], 0u, 0u));
    CHECK(g_log == "PDfe" + (fails == 1u ? w.copied(w.staging, b) : std::string()));
    CHECK(g_errors == fails - 1u && (fails == 1u) == (b->backing->writePass != 0u));
    CHECK(w.only(CopyVerdict::Independent, 1u, 0u));
  }
}

// A carried flush after a hoisted copy commits the copy ahead of the pass, under the serial both keep.
static void testCarry(bool profile) {
  World w(profile);
  const Buffer b = w.buffer(), c = w.buffer();
  w.draw(w.buffer());
  w.c.m_prefixWork = false;
  CHECK(w.copy(b));
  const uint64_t serial = w.c.m_currentSerial;
  w.c.carryOpenPass();
  CHECK(g_log == w.copied(w.staging, b) + "X" && w.c.m_pass.active);
  CHECK(w.c.m_currentSerial == serial && b->serial == serial && w.staging->serial == serial);
  w.draw(b);
  CHECK(!w.copy(c));   // it would run ahead of the carried flush's completion
  CHECK(w.c.m_currentSerial == serial + 1u && b->serial == serial && c->serial == serial + 1u);
  CHECK(g_log == w.copied(w.staging, b) + "X" + "PDfe" + w.copied(w.staging, c));
}

// Several copies, and what hoisted ones leave behind them.
static void testSpans(bool profile) {
  {   // both go before the pass, in their order
    World w(profile);
    w.draw(w.buffer());
    const Buffer b = w.buffer(), c = w.buffer();
    CHECK(w.copy(b) && w.copy(c, kStaged | rstats::CopyIndex));
    w.draw(b);
    w.end();
    CHECK(g_log == w.copied(w.staging, b) + w.copied(w.staging, c) + "PDfe");
    CHECK(w.only(CopyVerdict::Independent, 2u, 0u));
    CHECK(w.is(w.side(rstats::SideVb, true), 1u, 0u) && w.is(w.side(rstats::SideIb, true), 1u, 0u));
  }
  {   // one held: its split
    World w(profile);
    const Buffer a = w.buffer(), b = w.buffer();
    w.draw(a);
    CHECK(w.copy(b));
    w.draw(b);
    CHECK(!w.copy(a));
    w.draw(a);
    w.end();
    CHECK(w.is(w.verdict(CopyVerdict::Independent), 1u, 0u) && w.is(w.verdict(CopyVerdict::Read), 1u, 1u));
    CHECK(w.is(w.side(rstats::SideVb, false), 2u, 1u) && w.is(w.side(rstats::SideVb, true), 1u, 0u));
    // A's copy ended that pass: nothing of it is left
    w.draw(w.buffer());
    CHECK(w.copy(a));
    CHECK(w.is(w.verdict(CopyVerdict::Independent), 2u, 0u) && w.reconciles());
  }
  {   // the pass's commands go on adding up
    World w(profile);
    w.draw(w.buffer());
    w.c.m_cmdChunk.bytes = Context::kCmdChunkFlushBytes / 2u;
    CHECK(w.copy(w.buffer()));
    w.draw(w.buffer());
    w.c.m_cmdChunk.bytes += Context::kCmdChunkFlushBytes / 2u;
    CHECK(!w.copy(w.buffer()));
    CHECK(w.is(w.verdict(CopyVerdict::Independent), 1u, 0u) && w.is(w.verdict(CopyVerdict::Materialized), 1u, 0u));
    w.draw(w.buffer());   // in the pass after the one that copy ended
    CHECK(w.copy(w.buffer()));
    CHECK(w.is(w.verdict(CopyVerdict::Independent), 2u, 0u) && w.reconciles());
  }
  {   // nothing of a pass that ended holds the next copy: not its commands, nor its writes
    World w(profile);
    const Buffer b = w.buffer();
    w.draw(w.buffer());
    w.c.m_cmdChunk.bytes = Context::kCmdChunkFlushBytes;
    CHECK(!w.copy(b) && !w.copy(b));
    CHECK(w.is(w.verdict(CopyVerdict::Materialized), 1u, 0u) && w.is(w.verdict(CopyVerdict::Closed), 1u, 0u));
    CHECK(w.is(w.side(rstats::SideMaterialized, false), 1u, 0u) && w.is(w.side(rstats::SideDeferred, false), 1u, 0u));
    CHECK(w.reconciles());
  }
  for (bool hoisted : { true, false }) {   // the targets change and come back: that splits the pass without the copy
    World w(profile);
    const Buffer b = w.buffer();
    w.draw(w.buffer());
    CHECK(w.copy(b, hoisted ? kFirstVb : kUnhoisted) == hoisted);
    w.bind(w.other);
    w.bind(w.scene);
    w.draw(b);
    w.end();
    CHECK(w.is(w.verdict(CopyVerdict::Independent), 1u, 0u) && w.is(w.verdict(CopyVerdict::Targets), 0u, !hoisted));
    CHECK(w.reconciles());
  }
}

// A copy and another interruption between the same two passes: one split, in CAUSE's mixed bucket. A
// hoisted copy has no part in it.
static void testMixed() {
  enum Copy { Held, Unhoisted, Hoisted };
  for (Copy copy : { Held, Unhoisted, Hoisted }) {
    for (Cause also : { Cause::XferTexture, Cause::SubmitRt }) {
      World w(true);
      const Buffer a = w.buffer(), b = w.buffer();
      w.draw(a);
      CHECK(w.copy(copy == Held ? a : b, copy == Unhoisted ? kUnhoisted : kFirstVb) == (copy == Hoisted));
      const bool submit = also == Cause::SubmitRt;
      if (submit)
        w.c.flush(also);
      else
        w.c.prepareDirectEncode(prof::CntPassCloseXfer, also);
      w.draw(b);
      w.end();
      const uint32_t bucket = copy == Hoisted ? uint32_t(also) : submit ? uint32_t(rstats::MixedSubmit) : uint32_t(rstats::MixedXfer);
      CHECK(w.rs[rstats::Splits] == 1u && w.rs[rstats::CauseSplits + bucket] == 1u);
      for (bool s : { false, true })
        for (bool h : { false, true })
          CHECK(w.mix(s, h) == (copy != Hoisted && s == submit && h == (copy == Held)));
      CHECK(w.only(copy == Held ? CopyVerdict::Read : CopyVerdict::Independent, 1u, 0u));
    }
  }
}

// Random draws, copies and pass ends: with the hoisted copies before their pass, each draw must still
// read what it read in the recorded order.
static void testOrder(bool profile) {
  uint64_t hoisted = 0u, held = 0u;
  for (uint32_t seed = 0u; seed < 2000u; seed++) {
    std::mt19937 rng(seed);
    World w(profile);
    w.layout({ 0u, 1u });
    Buffer buffers[4];
    uint32_t version[4] = { }, bound[2] = { 0u, 1u }, index = 2u;   // version: as the GPU has copied so far
    for (Buffer& b : buffers)
      b = w.buffer();
    std::vector<std::pair<uint32_t, uint32_t>> reads;   // of the open pass, with the versions of the recorded order
    const auto endPass = [&] {
      for (const auto& r : reads)
        CHECK(version[r.first] == r.second);
      reads.clear();
    };
    w.bindVb(buffers[0], 0u);
    w.bindVb(buffers[1], 1u);
    w.bindIb(buffers[2]);
    for (uint32_t step = 0u; step < 40u; step++) {
      const uint32_t what = rng() % 16u, b = rng() % 4u;
      if (what < 6u) {
        const bool indexed = rng() & 1u;
        indexed ? w.drawIndexed() : w.draw();
        for (uint32_t s : bound)
          reads.push_back({ s, version[s] });
        if (indexed)
          reads.push_back({ index, version[index] });
      } else if (what < 11u) {
        const bool ran = w.copy(buffers[b]);
        ran ? hoisted++ : held++;
        if (!ran)
          endPass();
        version[b]++;
      } else if (what < 13u) {
        const uint32_t s = rng() & 1u;
        bound[s] = b;
        w.bindVb(buffers[b], s);
      } else if (what == 13u) {
        index = b;
        w.bindIb(buffers[b]);
      } else if (what == 14u) {
        w.bind(rng() & 1u ? w.scene : w.other);
        if (!w.c.m_pass.active)
          endPass();
      } else {
        w.c.flush(Cause::SubmitRt);
        endPass();
      }
    }
    endPass();
    w.end();
    CHECK(w.reconciles());
  }
  CHECK(hoisted > 1000u && held > 1000u);
}

static void testLine() {
  uint64_t d[rstats::Count] = { };
  d[rstats::Frames] = 60u;
  d[rstats::CauseSeen] = 1u;
  CHECK(stats::copyLines(3.0, d).empty());

  World w(true);
  const Buffer a = w.buffer(), b = w.buffer();
  w.draw(a);
  w.copy(b);
  w.draw(b);
  w.copy(b, kStaged);
  w.draw(b);
  w.copy(w.buffer());
  w.c.flush(Cause::SubmitRt);
  w.draw(b);
  w.end();
  w.rs[rstats::Frames] = 60u;
  const auto lines = stats::copyLines(3.0, w.rs);
  CHECK(lines.size() == 1u && lines[0] == "COPY t=3 frames=60 | independent=2/128/0/0 heldRead=1/64/1/1000"
    " managed=2/128/0/0 managedInd=2/128/0/0 poolOther=1/64/1/1000 vb=2/128/0/0 vbInd=2/128/0/0"
    " kindOther=1/64/1/1000 first=2/128/0/0 firstInd=2/128/0/0 update=1/64/1/1000 full=2/128/0/0"
    " fullInd=2/128/0/0 partial=1/64/1/1000 srcStaged=3/192/1/1000 srcStagedInd=2/128/0/0"
    " deferred=3/192/1/1000 deferredInd=2/128/0/0 hoisted=2/128");

  for (uint64_t& v : d)
    v = ~0ull;
  size_t fields = 0u;
  for (const std::string& line : stats::copyLines(1e6, d)) {
    CHECK(line.size() <= stats::kCauseLineMax && line.rfind("COPY t=1000000 frames=18446744073709551615 | ", 0u) == 0u);
    for (size_t at = line.find(" | "); (at = line.find('=', at + 1u)) != std::string::npos; )
      fields++;
  }
  CHECK(fields == uint32_t(rstats::CopyVerdict::Count) + 2u * rstats::CopySideCount + 3u);

  // The window logs it after CAUSE, for its own counters.
  stats::Window window;
  rstats::Snapshot rs;
  window.addFrame(1u);
  rs.v[rstats::Frames] = 60u;
  rs.v[rstats::CopyVerdicts] = 3u;
  const auto first = window.take(1000000001u, rs, { }, { }, { }, { }, { }).causes;
  CHECK(first.size() == 2u && first[1] == "COPY t=1 frames=60 | independent=3/0/0/0");
  CHECK(window.take(2000000001u, rs, { }, { }, { }, { }, { }).causes.size() == 1u);
}

int main() {
  for (bool profile : { false, true }) {
    testIndependent(profile);
    testReads(profile);
    testHeld(profile);
    testNoEncoder(profile);
    testCarry(profile);
    testSpans(profile);
    testOrder(profile);
  }
  testMixed();
  testLine();
  if (g_fail) {
    std::printf("%d check(s) failed\n", g_fail);
    return 1;
  }
  std::printf("copy_split_test: OK\n");
  return 0;
}
