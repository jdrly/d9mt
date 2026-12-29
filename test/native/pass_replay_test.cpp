// Native replay of the driver's own pass code: visits, clears, copies, resolves and the attachment
// optimization, cut out of driver/backend by pass_replay_extract.py. Metal is a memory model here
// (tiles, load and store actions, resolves, copies), so contents can be compared: whatever a draw
// samples, and every image at the end, must equal an immediate-mode reference. That is what
// deferRectClears and skipUnreadCopy may not change, except for a dropped copy that is read after all.
//
//   pass_replay_test [sequences [first seed]]   the fixed cases, then random sequences
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "../../bridge/winemetal.h"
#include "../../driver/backend/mtl_attachment_opt.h"
#include "../../driver/backend/mtl_cmd_chunk.h"
#include "../../driver/mtl/mtl_app_profile.h"
#include "../../driver/mtl/mtl_render_stats.h"
#include "../../driver/mtl/mtl_types.h"
#include "../../driver/util/rc/util_rc.h"
#include "../../driver/util/rc/util_rc_ptr.h"
#include "../../driver/util/util_likely.h"

static int g_fail = 0;
#define CHECK(cond) do { \
  if (!(cond)) { \
    std::printf("FAIL line %d: %s\n", __LINE__, #cond); \
    g_fail++; \
  } \
} while (0)

// ---------------------------------------------------------------- the memory model

// Every image is the same grid of cells; a cell's contents are a hash of what was drawn into it.
static constexpr uint32_t GX = 8u, GY = 4u, CELLS = GX * GY, CELL = 256u;
using Plane = std::array<uint64_t, CELLS>;

static uint64_t mix(uint64_t h, uint64_t v) {
  h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
  h *= 0xff51afd7ed558ccdull;
  return h ^ (h >> 32);
}
static uint64_t fbits(double d) { uint64_t u; std::memcpy(&u, &d, 8); return u; }
static uint64_t tagColor(double r, double g, double b, double a) { return mix(mix(mix(mix(1u, fbits(r)), fbits(g)), fbits(b)), fbits(a)); }
static uint64_t tagDepth(double z)     { return mix(2u, fbits(double(float(z)))); }
static uint64_t tagStencil(uint32_t s) { return mix(3u, s); }
static uint64_t g_poison = 0xdead0000u;
static constexpr uint64_t kUndefined = 0u;           // reference only: D3D9 leaves these contents undefined

struct Cells { uint32_t x0 = 0u, y0 = 0u, x1 = GX, y1 = GY; };
template<typename F> static void each(const Cells& c, F&& f) {
  for (uint32_t y = c.y0; y < c.y1; y++)
    for (uint32_t x = c.x0; x < c.x1; x++)
      f(y * GX + x);
}

struct Memory { Plane p[3]; };                       // colour, depth, stencil
static std::map<obj_handle_t, Memory> g_mem;         // by texture handle

struct DrawDesc {
  uint64_t id = 0u;
  uint8_t  colorMask = 0u;          // colour targets written
  bool     depthTest = false, depthWrite = false, stencil = false;
  Cells    cells;
  obj_handle_t sampled = 0u;        // 0: none
  bool     sampledDepth = false;
  Cells    sampledCells;
};
static std::vector<DrawDesc> g_draws;
struct Sample { uint64_t draw, value; };
static std::vector<Sample> g_gpuSamples, g_truthSamples;

static uint64_t sampleOf(const Memory& m, const DrawDesc& d) {
  uint64_t h = 7u;
  each(d.sampledCells, [&] (uint32_t c) { h = mix(h, m.p[d.sampledDepth ? 1 : 0][c]); });
  return h;
}
// One draw on a set of planes: planes[0..3] colour, [4] depth, [5] stencil (null: not there).
static void applyDraw(const DrawDesc& d, Plane* const planes[6], uint64_t sampledValue) {
  each(d.cells, [&] (uint32_t c) {
    const uint64_t depth = (d.depthTest && planes[4]) ? (*planes[4])[c] : 0u;
    const uint64_t sten  = (d.stencil && planes[5]) ? (*planes[5])[c] : 0u;
    for (uint32_t i = 0u; i < 4u; i++)
      if (planes[i] && (d.colorMask >> i & 1u))
        (*planes[i])[c] = mix(mix(mix(mix((*planes[i])[c], d.id), depth), sten), sampledValue);
    if (planes[4] && d.depthWrite)
      (*planes[4])[c] = mix(mix((*planes[4])[c], d.id), 0xd);
    if (planes[5] && d.stencil)
      (*planes[5])[c] = mix(mix((*planes[5])[c], d.id), 0x5);
  });
}

// ---------------------------------------------------------------- fake Metal

static constexpr obj_handle_t kClearPso = 0xC1EA6u, kDrawPso = 0xD6A3u, kComputeEncoder = 0xC0C0C0u;
static constexpr obj_handle_t kDssoDepth = 0x100u, kDssoStencil = 0x200u;

struct Encoder {
  WMTRenderPassInfo info = {};
  Plane    tile[6];
  bool     has[6] = {};
  uint32_t commands = 0u, draws = 0u, clearDraws = 0u;
  obj_handle_t pso = 0u, dsso = 0u, table = 0u;
  WMTScissorRect sc = {};
  uint32_t ref = 0u;
};
static std::vector<Encoder> g_encoders;              // in submission order
static std::map<obj_handle_t, uint64_t> g_tables;
static uint32_t g_copies = 0u, g_warnings = 0u;

extern "C" obj_handle_t MTL4CommandBuffer_renderCommandEncoder(obj_handle_t, WMTRenderPassInfo* info) {
  Encoder e;
  e.info = *info;
  auto open = [&] (uint32_t s, obj_handle_t tex, uint32_t aspect, WMTLoadAction load, uint64_t clear) {
    if (!tex)
      return;
    e.has[s] = true;
    if (load == WMTLoadActionLoad)
      e.tile[s] = g_mem.at(tex).p[aspect];
    else
      for (auto& v : e.tile[s]) v = load == WMTLoadActionClear ? clear : ++g_poison;
  };
  for (uint32_t i = 0u; i < 4u; i++) {
    const auto& c = info->colors[i];
    open(i, c.texture, 0u, c.load_action, tagColor(c.clear_color.r, c.clear_color.g, c.clear_color.b, c.clear_color.a));
  }
  open(4u, info->depth.texture, 1u, info->depth.load_action, tagDepth(info->depth.clear_depth));
  open(5u, info->stencil.texture, 2u, info->stencil.load_action, tagStencil(info->stencil.clear_stencil));
  g_encoders.push_back(e);
  return obj_handle_t(g_encoders.size());
}

static void drawClear(Encoder& e) {
  if (e.pso != kClearPso) { std::printf("a direct draw that is no clear\n"); std::abort(); }
  e.clearDraws++;
  const float z = reinterpret_cast<const float*>(g_tables.at(e.table))[4];
  const Cells r = { uint32_t(e.sc.x / CELL), uint32_t(e.sc.y / CELL), uint32_t((e.sc.x + e.sc.width) / CELL), uint32_t((e.sc.y + e.sc.height) / CELL) };
  each(r, [&] (uint32_t i) {
    if ((e.dsso & kDssoDepth) && e.has[4])   e.tile[4][i] = tagDepth(z);
    if ((e.dsso & kDssoStencil) && e.has[5]) e.tile[5][i] = tagStencil(e.ref);
  });
}

extern "C" void MTL4RenderCommandEncoder_encodeCommands(obj_handle_t h, const struct wmtcmd_base* head) {
  Encoder& e = g_encoders.at(h - 1u);
  for (const wmtcmd_base* c = head; c; c = static_cast<const wmtcmd_base*>(c->next.ptr)) {
    e.commands++;
    switch (c->type) {
      case WMTMtl4RenderCommandSetPSO:               e.pso   = reinterpret_cast<const wmtcmd_mtl4_setpso*>(c)->pso; break;
      case WMTMtl4RenderCommandSetDepthStencilState: e.dsso  = reinterpret_cast<const wmtcmd_mtl4_setdsso*>(c)->dsso; break;
      case WMTMtl4RenderCommandSetStencilReferenceValue: e.ref = reinterpret_cast<const wmtcmd_mtl4_setstencilref*>(c)->reference; break;
      case WMTMtl4RenderCommandSetArgumentTable:     e.table = reinterpret_cast<const wmtcmd_mtl4_setargtable*>(c)->table; break;
      case WMTMtl4RenderCommandSetScissorRect:       e.sc    = reinterpret_cast<const wmtcmd_mtl4_setscissorrect*>(c)->rect; break;
      case WMTMtl4RenderCommandDraw: {
        if (e.pso == kClearPso) {
          drawClear(e);
          break;
        }
        e.draws++;
        const DrawDesc& d = g_draws.at(reinterpret_cast<const wmtcmd_mtl4_draw*>(c)->base_instance);
        uint64_t v = 0u;
        if (d.sampled) {
          v = sampleOf(g_mem.at(d.sampled), d);
          g_gpuSamples.push_back({ d.id, v });
        }
        Plane* planes[6];
        for (uint32_t s = 0u; s < 6u; s++) planes[s] = e.has[s] ? &e.tile[s] : nullptr;
        applyDraw(d, planes, v);
        break;
      }
      default: break;
    }
  }
}

// The commands of a clear's own encoder (clearDepthStencilRect).
extern "C" void MTL4RenderCommandEncoder_setRenderPipelineState(obj_handle_t h, obj_handle_t pso) { g_encoders.at(h - 1u).pso = pso; }
extern "C" void MTL4RenderCommandEncoder_setDepthStencilState(obj_handle_t h, obj_handle_t dsso) { g_encoders.at(h - 1u).dsso = dsso; }
extern "C" void MTL4RenderCommandEncoder_setStencilReferenceValue(obj_handle_t h, uint32_t ref) { g_encoders.at(h - 1u).ref = ref; }
extern "C" void MTL4RenderCommandEncoder_setViewport(obj_handle_t, WMTViewport) { }
extern "C" void MTL4RenderCommandEncoder_setScissorRect(obj_handle_t h, WMTScissorRect sc) { g_encoders.at(h - 1u).sc = sc; }
extern "C" void MTL4RenderCommandEncoder_setArgumentTable(obj_handle_t h, obj_handle_t table, uint64_t) { g_encoders.at(h - 1u).table = table; }
extern "C" void MTL4RenderCommandEncoder_drawPrimitives(obj_handle_t h, WMTPrimitiveType, uint64_t, uint64_t, uint64_t, uint64_t) {
  g_encoders.at(h - 1u).commands++;
  drawClear(g_encoders.at(h - 1u));
}
extern "C" obj_handle_t MTL4CommandBuffer_computeCommandEncoder(obj_handle_t) { return kComputeEncoder; }
extern "C" void MTL4ComputeCommandEncoder_copyFromTextureToTexture(obj_handle_t, obj_handle_t src, uint64_t, uint64_t,
    WMTOrigin, WMTSize, obj_handle_t dst, uint64_t, uint64_t, WMTOrigin) {
  g_copies++;
  g_mem.at(dst) = g_mem.at(src);
}
extern "C" void MTL4ComputeCommandEncoder_fillBuffer(obj_handle_t, obj_handle_t, uint64_t, uint64_t, uint32_t) { }

extern "C" void MTLCommandEncoder_endEncoding(obj_handle_t h) {
  if (h == kComputeEncoder)
    return;
  Encoder& e = g_encoders.at(h - 1u);
  auto store = [&] (uint32_t s, obj_handle_t tex, uint32_t aspect, WMTStoreAction a, obj_handle_t resolve) {
    if (!tex)
      return;
    const bool res = a == WMTStoreActionMultisampleResolve || a == WMTStoreActionStoreAndMultisampleResolve;
    if (res && resolve)
      for (uint32_t i = 0u; i < CELLS; i++) g_mem.at(resolve).p[aspect][i] = mix(9u, e.tile[s][i]);
    if (a == WMTStoreActionStore || a == WMTStoreActionStoreAndMultisampleResolve)
      g_mem.at(tex).p[aspect] = e.tile[s];
    else
      for (auto& v : g_mem.at(tex).p[aspect]) v = ++g_poison;
  };
  for (uint32_t i = 0u; i < 4u; i++)
    store(i, e.info.colors[i].texture, 0u, e.info.colors[i].store_action, e.info.colors[i].resolve_texture);
  store(4u, e.info.depth.texture, 1u, e.info.depth.store_action, e.info.ds_resolve.depth_texture);
  store(5u, e.info.stencil.texture, 2u, e.info.stencil.store_action, e.info.ds_resolve.stencil_texture);
}
extern "C" void NSObject_release(obj_handle_t) { }
extern "C" void MTL4ArgumentTable_setAddress(obj_handle_t t, uint64_t a, uint64_t) { g_tables[t] = a; }

// ---------------------------------------------------------------- the driver's surroundings

namespace dxvk {
  namespace str {
    template<typename... T> std::string format(const T&...) { return std::string(); }
  }
  struct Logger { static void info(const std::string&) { } static void warn(const std::string&) { g_warnings++; } };
  const MtlFormatInfo* lookupFormatInfo(MtlFormat format) {
    static const auto make = [] (uint32_t size, uint32_t flags) {
      MtlFormatInfo info = { };
      info.elementSize = size;
      info.flags       = decltype(info.flags)(flags);
      return info;
    };
    static const MtlFormatInfo color = make(4u, 0u), ds = make(8u, MtlFormatFlagDepth | MtlFormatFlagStencil);
    return format == MtlFormat::Depth32Float_Stencil8 ? &ds : &color;
  }
}

namespace dxvk::backend {

  namespace d9mtdbg { enum { NoSameViewSkip = 1, NoAttachOpt = 2, AttTrace = 4 }; static uint32_t flags() { return 0u; } }
  static bool d9mtTrace() { return false; }
  namespace prof {
    enum Zone { PrepareDraw, FlushCmdChunk };
    enum Counter { CntPassCloseBlit, CntPassCloseRt, CntPassCloseClear, CntPassCloseXfer, CntPassCloseBarrier,
                   CntStoreDontCare, CntChunkFlush, CntCount };
    static uint64_t g_count[CntCount];
    struct Scope { explicit Scope(Zone) { } };
    static void bump(Counter c) { g_count[c]++; }
    static bool g_profEnabled = true;
  }
  namespace rstore { enum class Reason { Copy, CopyDst, Resolve, RtView, Sample, PartialClear };
    enum class Api : uint32_t { Count = 1 }; enum { AspectColor = 1, AspectDepth = 2, AspectStencil = 4 };
    struct Key { uint32_t format, width, height; uint8_t aspects; Reason reason; Api api; };
    struct Log { uint64_t n = 0u; void add(const Key&) { n++; } };
    static std::string describe(const Key&) { return {}; } }
  namespace lifetime { enum class Use { CopySrc, CopyDst, Attachment }; static bool enabled() { return false; } static void noteUse(obj_handle_t, uint64_t, Use) { } }
  namespace compile_stats { static void waitOnRenderThread(int*) { } }
  struct AttTimer { explicit AttTimer(uint64_t*) { } void stop() { } };

  struct MtlImageInfo {
    MtlImageType type = MtlImageType::e2D;
    MtlFormat    format = MtlFormat::Invalid;
    MtlExtent3D  extent = { };
    uint32_t     mipLevels = 1u, numLayers = 1u, sampleCount = 1u;
    uint32_t     usage = MtlTextureUsageRenderTarget;
  };
  struct Handle { obj_handle_t h = 0u; obj_handle_t handle() const { return h; } };
  static uint32_t g_alive = 0u;   // images
  struct MtlTexture : RcObject {
    MtlTexture() { g_alive++; }
    virtual ~MtlTexture() { g_alive--; }
    MtlImageInfo m_info;
    MtlFormat    format = MtlFormat::Invalid;
    MtlExtent3D  extent = { };
    struct { obj_handle_t tex = 0u; } texture;
    Handle       owned;
    bool         drawable = false;
    attopt::AspectState attColor, attDepth, attStencil;
    uint64_t     attSampledEpoch = 0u, attVisitEpoch = 0u, vtxEpoch = 0u, serial = 0u;
    const MtlImageInfo& info() const { return m_info; }
    MtlExtent3D mipLevelExtent(uint32_t) const { return m_info.extent; }
    void setTrackingSerial(uint64_t s) { serial = s; }
  };
  struct MtlTextureImpl : MtlTexture { struct { bool resolveTarget = false; } info; };
  struct MtlTextureView : RcObject {
    Rc<MtlTexture> image;
    struct { MtlFormat format = MtlFormat::Invalid; uint32_t baseMip = 0u, baseLayer = 0u, layerCount = 1u;
             MtlAspectMask aspects = MtlAspectColor; } key;
    Handle owned;
  };
  using MtlTextureViewImpl = MtlTextureView;
  struct MtlRenderTargets {
    static constexpr uint32_t MaxColorTargets = 4u;
    std::array<Rc<MtlTextureView>, 4> color;
    Rc<MtlTextureView> depthStencil;
  };
  struct MtlShaderFunction : RcObject {
    struct Task { int* ptr() const { return nullptr; } } task;
    enum class AbWordKind : uint8_t { Cbv = 0, Texture = 1, Sampler = 2 };
    struct AbWord { AbWordKind kind; uint8_t reg; };
    std::vector<AbWord> abWords;
    static constexpr uint8_t NoTextureDim = 0xFFu;
    std::array<uint8_t, 16> textureDim;
    bool ffStageTextures = false;
    obj_handle_t library = 1u;
    const char* entryName = "";
    MtlShaderFunction() { textureDim.fill(NoTextureDim); }
    bool ready() const { return true; }
  };

  static bool sameAttachment(const Rc<MtlTextureView>& a, const Rc<MtlTextureView>& b) {
    return a == b || (a != nullptr && b != nullptr && a->image == b->image);
  }
  using MtlFeedbackLoopMask = uint32_t;
  enum : uint32_t { DirtyPso = 1u, DirtyViewport = 2u, DirtyResources = 4u, DirtyDepthStencil = 8u, DirtyStencilRef = 16u,
                    DirtyDepthBias = 32u, DirtyRasterizer = 64u, DirtyBlendColor = 128u, DirtyEverything = ~0u };
  struct RenderPsoKey {
    uint64_t vsCookie = 0u, fsCookie = 0u;
    struct { uint32_t pixelFormat = 0u; uint8_t writeMask = 0u; } colors[4];
    uint8_t colorCount = 0u, sampleCount = 1u;
  };
  struct RingSlice { void* cpuPtr; uint64_t gpuAddress; };

#include "helpers.inc"

  struct MtlContextImpl {
    static constexpr uint32_t kAttDepth = 4u, kAttStencil = 5u, kFfTextureStages = 8u;
    static constexpr size_t kCmdChunkFlushBytes = 4u << 20;
    struct AttSlot { attopt::SlotInput in; attopt::SlotDecision d; bool used = false; };
    struct HeldCopy {
      Rc<MtlTexture>       dst;
      MtlSubresourceLayers dstSub = { }, srcSub = { };
      MtlOrigin            dstOff = { }, srcOff = { };
      MtlSize              extent = { };
    };
#include "types.inc"
    struct PendingPass {
      MtlRenderTargets targets;
      bool active = false, pending = false;
      std::array<bool, 4> clearColor = { };
      std::array<MtlClearValue, 4> clearValues = { };
      bool clearDepth = false, clearStencil = false;
      float depthClear = 1.f; uint32_t stencilClear = 0u;
      obj_handle_t encoder = 0u;
      uint64_t encodedDraws = 0u;
      bool dsUsed = false, dsSampled = false, dsClearedInPass = false;
      std::array<AttSlot, 6> att = { };
      std::array<Rc<MtlTexture>, 4> resolveTo;
      Rc<MtlTexture> resolveDs;
      uint8_t  resolveDsFilter = 0u;
      HeldCopy resolveDsCopy;
      uint64_t epoch = 0u;
      bool     queried = false, synced = false;
      std::array<uint32_t, 2> sampledSlots = { };
      uint8_t  writtenMask = 0u;
      bool     discardDs = false;
      uint8_t  discardMask = 0u;
      uint32_t openCauses = 0u, clearsIn = 0u, clearsOut = 0u;
      rstats::CopySpan openCopies;
      std::vector<RectClear> rectClears;
    };

    PendingPass m_pass, m_visit;
#include "state.inc"
    bool m_deferRectClears = false, m_skipUnreadCopy = false, m_asyncSkip = false;
    struct { bool on = false; bool enabled() const { return on; } } m_waitBudget;
    struct { std::array<Rc<MtlTextureView>, 24> textures; uint32_t dirtyTextures = 0u; } m_bindings[2];
    using StageBindings = std::remove_reference_t<decltype(m_bindings[0])>;
    bool m_foldDepthResolve = true, m_dropUnusedDs = true, m_keepPassOverVisit = true, m_attOpt = true, m_inpassClear = true;
    bool m_visitPending = false, m_completePending = false, m_argTablesBound = false, m_dynValid = false;
    bool m_vtxCheck = false, m_prefixWork = false, m_attTraceOn = false, m_frameBoundaryFlush = false;
    Rc<MtlShaderFunction> m_vs { new MtlShaderFunction() }, m_fs { new MtlShaderFunction() }, m_depthClearVs { new MtlShaderFunction() };
    uint64_t m_attEpoch = 0u, m_currentSerial = 1u, m_vtxEpoch = 1u;
    uint32_t m_visitFeedback = 0u, m_passFeedbackLoop = 0u, m_visitCauses = 0u, m_dirty = 0u, m_attFrame = 1u;
    uint32_t m_attTraceBudget = 0u, m_apiTag = 0u;
    void*    m_lastEncodedPso = nullptr;
    rstats::SplitWatch m_split;
    uint64_t m_rs[rstats::Count] = { };
    std::vector<int> m_activeOcclusion, m_psoPatches;
    struct { template<typename T> void push_back(const T&) { } } m_keepAlive;
    struct { uint32_t writeMask = 0xFu; } m_blend[4];
    Handle m_cmdbuf, m_visBuffer, m_canaryBuffer;
    struct { bool scissorEmpty = false; } m_viewport;
    CmdChunk m_cmdChunk;

    struct Ring {
      std::vector<std::unique_ptr<std::array<uint8_t, 256>>> mem;
      RingSlice allocate(size_t, size_t) { mem.push_back(std::make_unique<std::array<uint8_t, 256>>()); void* p = mem.back()->data(); return { p, uint64_t(uintptr_t(p)) }; }
    };
    struct Device { Ring ring; rstore::Log log; AppProfile profile; const AppProfile& appProfile() const { return profile; } Ring& uploadRing() { return ring; } rstore::Log& restoreLog() { return log; } } m_dev, *m_device = &m_dev;
    struct { 
      obj_handle_t getSync(const RenderPsoKey& key, obj_handle_t, obj_handle_t, const char*, const char*) {
        return key.colorCount && failColor ? 0u : kClearPso;
      }
      bool failColor = false;   // no pipeline for a pass with colour targets
    } m_psoCache;
    obj_handle_t m_nextTable = 1u;

    obj_handle_t rectClearState(bool d, bool s) { return (d ? kDssoDepth : 0u) | (s ? kDssoStencil : 0u); }
    obj_handle_t selectBlitArgTable() { return m_nextTable++; }
    void bindArgumentTables() { }
    void resolvePsoPatches() { }
    void ensureCommandBuffer() { }
    void ensureVisBuffer() { }
    void armVisibility() { }
    bool chunkHasNoWork() const { return m_cmdChunk.empty(); }
    bool ensureBlitPipeline() { return true; }
    uint64_t canarySlot(const char*) { return ~0ull; }
    void completeCarry() { std::abort(); }
    void emitProducerBarrier(obj_handle_t, uint64_t, uint64_t = uint64_t(WMTStageAll)) { }
    void endEncoder(obj_handle_t e, uint64_t after) { emitProducerBarrier(e, after); MTLCommandEncoder_endEncoding(e); NSObject_release(e); }
    obj_handle_t newRenderEncoder(obj_handle_t c, WMTRenderPassInfo* info) { m_rs[rstats::RenderPasses]++; return MTL4CommandBuffer_renderCommandEncoder(c, info); }
    // The declarations' default arguments.
    void closePass() { closePass(rstats::Cause::None); }
    bool createPassEncoder(bool early) { return createPassEncoder(early, false); }
    void attRead(const MtlTexture* t, rstore::Reason why) { attRead(t, why, MtlAspectColor | MtlAspectDepth | MtlAspectStencil); }

#include "methods.inc"
  };

}

using namespace dxvk;
using namespace dxvk::backend;

// ---------------------------------------------------------------- the front end: D3D9 calls in order

struct Image {
  Rc<MtlTextureView> view;
  Memory   truth;
  uint32_t samples = 1u;
  bool     ds = false, internal = false;   // internal: a resolve image, which the game never sees
  obj_handle_t id() const { return view->owned.h; }
};

struct Front {
  MtlContextImpl ctx;
  std::vector<std::unique_ptr<Image>> images;
  struct Targets { Image* c[4] = {}; Image* ds = nullptr; } cur;
  bool     fbDirty = true;
  Image*   tex = nullptr;     // slot 4
  bool     texDirty = false;
  uint64_t nextDraw = 1u;
  Rc<MtlShaderFunction> fsPlain { new MtlShaderFunction() }, fsSample { new MtlShaderFunction() };

  explicit Front(AppProfileId id) {
    g_mem.clear(); g_draws.clear(); g_gpuSamples.clear(); g_truthSamples.clear();
    g_encoders.clear(); g_tables.clear(); g_copies = 0u; g_warnings = 0u;
    using K = MtlShaderFunction::AbWordKind;
    fsPlain->abWords  = { { K::Cbv, 0u } };
    fsSample->abWords = { { K::Cbv, 0u }, { K::Texture, 4u }, { K::Sampler, 4u } };
    const AppProfile p = ctx.m_dev.profile = appProfileFor(id);
    ctx.m_inpassClear       = p.inpassClear;
    ctx.m_keepPassOverVisit = p.keepPassOverClearVisit;
    ctx.m_dropUnusedDs      = p.dropUnusedDepthAttachment;
    ctx.m_foldDepthResolve  = p.foldDepthResolve;
    ctx.configure();
  }
  uint64_t rs(uint32_t counter) const { return ctx.m_rs[counter]; }

  Image* image(uint32_t w, uint32_t h, uint32_t samples, bool ds, bool sampledUse) {
    auto i = std::make_unique<Image>();
    const obj_handle_t id = obj_handle_t(images.size() + 1u);
    Rc<MtlTexture> t = new MtlTextureImpl();
    t->texture.tex = id; t->owned.h = id;
    t->format = t->m_info.format = ds ? MtlFormat::Depth32Float_Stencil8 : MtlFormat::BGRA8Unorm;
    t->extent = t->m_info.extent = { w, h, 1u };
    t->m_info.sampleCount = samples;
    if (sampledUse) t->m_info.usage |= MtlTextureUsageShaderRead;
    i->view = new MtlTextureView();
    i->view->image = t; i->view->key.format = t->format; i->view->owned.h = id;
    i->view->key.aspects = ds ? MtlAspectDepth : MtlAspectColor;
    i->samples = samples; i->ds = ds;
    for (auto& p : i->truth.p) for (auto& v : p) v = ++g_poison;
    g_mem[id] = i->truth;
    images.push_back(std::move(i));
    return images.back().get();
  }
  Image* resolveImage(uint32_t w, uint32_t h) {
    Image* i = image(w, h, 1, false, true);
    i->internal = static_cast<MtlTextureImpl*>(i->view->image.ptr())->info.resolveTarget = true;
    return i;
  }
  void target(Image* c0, Image* ds, Image* c1 = nullptr) { cur = { { c0, c1 }, ds }; fbDirty = true; }
  void bindFb() {
    if (!fbDirty) return;
    fbDirty = false;
    MtlRenderTargets t;
    for (uint32_t i = 0u; i < 4u; i++) if (cur.c[i]) t.color[i] = cur.c[i]->view;
    if (cur.ds) t.depthStencil = cur.ds->view;
    driver([&] { ctx.bindRenderTargets(std::move(t), 0u); });
  }

  static Plane resolved(const Plane& p, uint32_t samples) {
    Plane r = p;
    if (samples > 1u) for (auto& v : r) v = mix(9u, v);
    return r;
  }
  // Runs a call into the driver. skipUnreadCopy's one visible difference: a dropped copy that is read
  // after all holds what its source holds then, so the reference takes that over.
  template<typename F> void driver(F&& call) {
    const auto id = [] (const Rc<MtlTexture>& t) { return t != nullptr ? t->owned.h : 0u; };
    const obj_handle_t dst = id(ctx.m_unread.copy.dst), from = ctx.m_unread.waiting ? id(ctx.m_unread.copy.src) : 0u;
    const uint64_t late = rs(rstats::CopiesLate);
    call();
    if (rs(rstats::CopiesLate) == late)
      return;
    if (!from) {
      std::printf("FAIL a late read of a copy that wasn't dropped\n"); g_fail++; return;
    }
    const Image& src = *images.at(from - 1u);
    images.at(dst - 1u)->truth.p[0] = resolved(src.truth.p[0], src.samples);
  }

  // Clear(): the depth-stencil first, then the colours, as D3D9DeviceEx::Clear.
  void clear(bool color, bool depth, bool stencil, float z = 1.f, uint32_t s = 0u, const Cells* rect = nullptr, float r = 0.f) {
    bindFb();
    const Cells c = rect ? *rect : Cells();
    if (cur.ds && (depth || stencil)) {
      MtlClearValue v; v.depth = z; v.stencil = s;
      const MtlAspectMask aspects = (depth ? MtlAspectDepth : 0u) | (stencil ? MtlAspectStencil : 0u);
      driver([&] {
        if (!rect)
          ctx.clearRenderTarget(cur.ds->view, aspects, v, 0u);
        else
          ctx.clearImageView(cur.ds->view, { int32_t(c.x0 * CELL), int32_t(c.y0 * CELL), 0 },
            { (c.x1 - c.x0) * CELL, (c.y1 - c.y0) * CELL, 1u }, aspects, v);
      });
      each(c, [&] (uint32_t i) {
        if (depth)   cur.ds->truth.p[1][i] = tagDepth(z);
        if (stencil) cur.ds->truth.p[2][i] = tagStencil(s);
      });
    }
    for (uint32_t i = 0u; color && i < 4u; i++) {
      if (!cur.c[i]) continue;
      MtlClearValue v; v.color.r = r; v.color.g = v.color.b = v.color.a = 0.f;
      driver([&] { ctx.clearRenderTarget(cur.c[i]->view, MtlAspectColor, v, 0u); });
      cur.c[i]->truth.p[0].fill(tagColor(r, 0, 0, 0));
    }
  }
  // ColorFill of a whole surface.
  void fill(Image* i, float r) {
    MtlClearValue v; v.color.r = r; v.color.g = v.color.b = v.color.a = 0.f;
    const MtlExtent3D e = i->view->image->info().extent;
    driver([&] { ctx.clearImageView(i->view, { }, { e.width, e.height, 1u }, MtlAspectColor, v); });
    i->truth.p[0].fill(tagColor(r, 0, 0, 0));
  }
  void bind(Image* t) { if (t != tex) { tex = t; texDirty = true; } }
  // `reads`: the pixel shader samples slot 4 (a bound texture the shader doesn't read isn't sampled).
  void draw(uint8_t colorMask, bool depthTest, bool depthWrite, bool reads = false, bool stencil = false,
            const Cells& cells = Cells(), const Cells& sampled = Cells()) {
    bindFb();
    if (texDirty) {
      texDirty = false;
      driver([&] { ctx.bindTexture(MtlStageFragment, 4u, tex ? tex->view : Rc<MtlTextureView>()); });
    }
    ctx.m_fs = reads && tex ? fsSample : fsPlain;
    for (uint32_t i = 0u; i < 4u; i++) ctx.m_blend[i].writeMask = (colorMask >> i & 1u) ? 0xFu : 0u;
    DrawDesc d;
    d.id = nextDraw++; d.colorMask = colorMask; d.depthTest = depthTest; d.depthWrite = depthWrite; d.stencil = stencil; d.cells = cells;
    if (reads && tex) { d.sampled = tex->id(); d.sampledDepth = tex->ds; d.sampledCells = sampled; }
    driver([&] { if (!ctx.prepareDraw()) { std::printf("prepareDraw refused\n"); std::abort(); } });
    // the reference
    uint64_t v = 0u;
    if (d.sampled) { v = sampleOf(tex->truth, d); g_truthSamples.push_back({ d.id, v }); }
    Plane* planes[6] = {};
    for (uint32_t i = 0u; i < 4u; i++) if (cur.c[i]) planes[i] = &cur.c[i]->truth.p[0];
    if (cur.ds) { planes[4] = &cur.ds->truth.p[1]; planes[5] = &cur.ds->truth.p[2]; }
    applyDraw(d, planes, v);
    // the rest of prepareDraw, and the draw
    ctx.noteShaderSlots(cur.c[0] ? cur.c[0]->samples : cur.ds ? cur.ds->samples : 1u);
    ctx.m_pass.encodedDraws++;
    if (depthTest || depthWrite || stencil) ctx.m_pass.dsUsed = true;
    uint8_t written = 0u;
    for (uint32_t i = 0u; i < 4u; i++) if (cur.c[i] && (colorMask >> i & 1u)) written |= uint8_t(1u << i);
    if (cur.ds && depthWrite) written |= 1u << 4u;
    if (cur.ds && stencil)    written |= 1u << 5u;
    ctx.m_pass.writtenMask |= written;
    ctx.m_rs[rstats::Draws]++;
    g_draws.push_back(d);
    ctx.m_cmdChunk.append<wmtcmd_mtl4_setpso>(uint16_t(WMTMtl4RenderCommandSetPSO))->pso = kDrawPso;
    ctx.m_cmdChunk.append<wmtcmd_mtl4_draw>(uint16_t(WMTMtl4RenderCommandDraw))->base_instance = uint32_t(g_draws.size() - 1u);
  }
  // StretchRect of a whole surface to one of its size: a copy, or a resolve, straight or through the
  // source's resolve image (MtlPfvImages::resolveViaImage).
  void stretch(Image* dst, Image* src, Image* via = nullptr) {
    const MtlExtent3D e = src->view->image->info().extent;
    MtlResolveRegion region = {};
    region.extent = e;
    driver([&] {
      if (src->samples > 1u)
        ctx.resolveTexture((via ? via : dst)->view->image, src->view->image, region, src->view->image->info().format, MtlResolveMode::Average);
      if (src->samples == 1u || via)
        ctx.copyTexture(dst->view->image, { }, { }, (via ? via : src)->view->image, { }, { }, e);
    });
    for (uint32_t a = 0u; a < 3u; a++)
      if (src->ds == (a != 0u))
        dst->truth.p[a] = resolved(src->truth.p[a], src->samples);
  }
  // A blit that replaces everything, with contents of its own.
  void blitOver(Image* dst) {
    driver([&] {
      ctx.prepareDirectEncode(prof::CntPassCloseXfer, rstats::Cause::XferCopy);
      ctx.attOverwrite(dst->view->image.ptr());
    });
    for (uint32_t a = 0u; a < 3u; a++) { g_mem.at(dst->id()).p[a].fill(++g_poison); dst->truth.p[a] = g_mem.at(dst->id()).p[a]; }
  }
  // LockRect: whatever reads an image outside a draw.
  uint32_t lock(Image* i, bool print = true) {
    driver([&] {
      ctx.prepareDirectEncode(prof::CntPassCloseXfer, rstats::Cause::XferCopy);
      ctx.attRead(i->view->image.ptr(), rstore::Reason::Copy);
    });
    uint32_t bad = 0u;
    for (uint32_t a = 0u; a < 3u; a++) {
      for (uint32_t c = 0u; i->ds == (a != 0u) && c < CELLS; c++) {
        if (i->truth.p[a][c] != kUndefined && i->truth.p[a][c] != g_mem.at(i->id()).p[a][c]) {
          if (print && !bad) std::printf("  image %u aspect %u cell %u differs\n", unsigned(i->id()), a, c);
          bad++;
        }
      }
    }
    return bad;
  }
  // SetDepthStencilSurface/Present with a discardable depth-stencil.
  void discard(Image* i) {
    driver([&] { ctx.discardImage(i->view->image); });
    for (auto& p : i->truth.p) p.fill(kUndefined);
  }
  void endFrame() {
    driver([&] {
      ctx.realizeVisit();
      ctx.m_frameBoundaryFlush = true;
      if (ctx.m_pass.active) ctx.closePass(rstats::Cause::SubmitPresent);
      else ctx.flushPendingClears();
      ctx.m_frameBoundaryFlush = false;
      ctx.m_split.endFrame(false);
      ctx.m_attFrame++;
      ctx.dropReleased();
    });
  }
  bool balanced() const {
    size_t held = ctx.m_heldClears.size();
    for (const auto* p : { &ctx.m_pass, &ctx.m_visit }) held += p->rectClears.size();
    return rs(rstats::ClearsHeld) == rs(rstats::ClearsHeldRun) + rs(rstats::ClearsHeldDropped) + held;
  }
  // What the draws sampled, then every image.
  uint32_t differences(bool print = true) {
    uint32_t bad = 0u;
    for (auto& i : images)
      if (!i->internal) bad += lock(i.get(), print);
    bad += g_gpuSamples.size() != g_truthSamples.size();
    for (size_t i = 0u; i < std::min(g_gpuSamples.size(), g_truthSamples.size()); i++) {
      if (g_gpuSamples[i].draw != g_truthSamples[i].draw || g_gpuSamples[i].value != g_truthSamples[i].value) {
        if (print && !bad) std::printf("  draw %llu sampled something else\n", (unsigned long long)g_truthSamples[i].draw);
        bad++;
      }
    }
    if (!balanced()) {
      if (print) std::printf("  held clears: %llu held, %llu run, %llu dropped\n", (unsigned long long)rs(rstats::ClearsHeld),
        (unsigned long long)rs(rstats::ClearsHeldRun), (unsigned long long)rs(rstats::ClearsHeldDropped));
      bad++;
    }
    return bad;
  }
};

// ---------------------------------------------------------------- fixed cases

struct Scene : Front {
  Image *color, *depth, *atlasColor, *atlas, *grab, *via, *other;
  explicit Scene(AppProfileId id = AppProfileId::Swtor) : Front(id) {
    color = image(1280, 720, 4, false, true); depth = image(1280, 720, 4, true, false);
    atlasColor = image(2048, 1024, 1, false, true); atlas = image(2048, 1024, 1, true, true);
    grab = image(1280, 720, 1, false, true); via = resolveImage(1280, 720);
    other = image(1280, 720, 1, false, true);
    target(atlasColor, atlas); clear(true, true, true);
    target(color, depth); clear(true, true, true);
    draw(1u, true, true);
    fill(grab, 1.f); fill(other, 2.f);
    target(color, depth); draw(1u, true, true);
  }
  void visit(const Cells& r, float z = 0.5f) { target(atlasColor, atlas); clear(false, true, true, z, 0u, &r); bindFb(); }
  void scene() { target(color, depth); draw(1u, true, true); }
  uint32_t clearOnly() const {
    uint32_t n = 0u;
    for (const auto& e : g_encoders) n += e.clearDraws && !e.draws;
    return n;
  }
};
static const Cells kLeft { 0u, 0u, 4u, 4u }, kRight { 4u, 0u, 8u, 4u }, kSmall { 0u, 0u, 2u, 2u };

static void testHeldClears() {
  { // nothing reads or draws on the clears of three visits: one pass for the scene, no clear drawn yet
    Scene s;
    const uint64_t passes = s.rs(rstats::RenderPasses);
    s.visit(kLeft); s.scene(); s.visit(kLeft, 0.25f); s.scene(); s.visit(kRight); s.scene();
    CHECK(s.rs(rstats::RenderPasses) == passes);
    CHECK(s.rs(rstats::ClearsHeld) == 3u && s.rs(rstats::ClearsHeldDropped) == 1u && s.rs(rstats::ClearsHeldRun) == 0u);
    CHECK(s.clearOnly() == 0u);
    CHECK(!s.lock(s.atlas));                           // LockRect draws them
    CHECK(s.rs(rstats::ClearsHeldRun) == 2u && s.clearOnly() == 1u);
    CHECK(!s.differences());
  }
  { // drawn on: the clears are the first draws of that pass, not a pass of their own
    Scene s;
    s.visit(kLeft); s.scene(); s.visit(kLeft, 0.25f);
    s.draw(0u, true, true, false, false, kSmall);
    s.scene();
    CHECK(s.rs(rstats::ClearsHeldRun) == 1u && s.rs(rstats::ClearsHeldDropped) == 1u);
    CHECK(!s.differences() && s.clearOnly() == 0u);
  }
  { // bound but not sampled: they wait; sampled: that draw sees them
    Scene s;
    s.visit(kLeft); s.scene();
    s.bind(s.atlas); s.scene();
    CHECK(s.rs(rstats::ClearsHeldRun) == 0u);
    s.draw(1u, true, false, true);
    CHECK(s.rs(rstats::ClearsHeldRun) == 1u);
    CHECK(!s.differences());
  }
  { // copied out, and copied or blitted over
    Scene s;
    Image* second = s.image(2048, 1024, 1, true, true);
    s.visit(kLeft); s.scene();
    s.stretch(second, s.atlas);
    CHECK(s.rs(rstats::ClearsHeldRun) == 1u);
    s.scene(); s.visit(kLeft); s.scene();
    s.blitOver(s.atlas);
    CHECK(s.rs(rstats::ClearsHeldRun) == 1u && s.rs(rstats::ClearsHeldDropped) == 1u);
    CHECK(!s.differences());
  }
  { // a full clear and a discard drop them
    Scene s;
    s.visit(kLeft); s.scene();
    s.target(s.atlasColor, s.atlas); s.clear(false, true, true, 0.75f); s.scene();
    CHECK(s.rs(rstats::ClearsHeldDropped) == 1u);
    s.visit(kLeft); s.scene();
    s.discard(s.atlas);
    CHECK(s.rs(rstats::ClearsHeldDropped) == 2u && s.rs(rstats::ClearsHeldRun) == 0u);
    CHECK(!s.differences());
  }
  { // an aspect that already holds the value takes no clear, until something else is in it
    Scene s;
    s.visit(kLeft, 1.f);
    CHECK(s.rs(rstats::ClearsHeld) == 0u && s.rs(rstats::ClearsRectDsIn) == 1u);
    s.clear(false, false, true, 1.f, 3u, &kSmall);
    s.clear(false, false, true, 1.f, 0u, &kSmall);
    CHECK(s.rs(rstats::ClearsHeld) == 2u);
    s.scene();
    CHECK(!s.differences());
  }
  { // more of them than are kept, none covering another
    Scene s;
    for (uint32_t i = 0u; i < 52u; i++) {
      const uint32_t j = i - 28u;
      s.visit(i < 28u ? Cells { i % 7u, i / 7u, i % 7u + 2u, i / 7u + 1u } : Cells { j % 8u, j / 8u, j % 8u + 1u, j / 8u + 2u },
              0.25f + float(i) / 128.f);
      if (i % 3u) s.scene();
      CHECK(s.ctx.m_heldClears.size() <= s.ctx.kMaxRectClears);
    }
    CHECK(s.rs(rstats::ClearsHeldRun) > 0u);
    CHECK(!s.differences());
  }
  { // resolved over
    Scene s;
    Image* depth1 = s.image(1280, 720, 1, true, false);
    s.target(nullptr, depth1); s.clear(false, true, true); s.draw(0u, true, true);
    s.scene();
    s.target(nullptr, depth1); s.clear(false, true, true, 0.5f, 1u, &kSmall);
    s.scene();
    CHECK(s.ctx.m_heldView != nullptr);
    s.stretch(depth1, s.depth);
    CHECK(!s.differences() && s.rs(rstats::ClearsHeldDropped) == 1u);
  }
  { // released by the game: the image goes with the next frame, its clears are never drawn
    Scene s;
    s.visit(kLeft); s.scene();
    const uint32_t alive = g_alive;
    s.images[s.atlas->id() - 1u]->view = nullptr;
    CHECK(g_alive == alive);
    s.endFrame();
    CHECK(g_alive == alive - 1u);
    CHECK(s.rs(rstats::ClearsHeldDropped) == 1u && s.rs(rstats::ClearsHeldRun) == 0u && s.balanced());
  }
  { // still the game's: the end of a frame keeps them
    Scene s;
    s.visit(kLeft); s.scene();
    s.endFrame(); s.endFrame();
    CHECK(s.rs(rstats::ClearsHeldDropped) == 0u);
    CHECK(!s.differences() && s.rs(rstats::ClearsHeldRun) == 1u);
  }
  { // no pipeline for them beside the colour targets: a pass on the depth-stencil alone draws them
    Scene s;
    s.ctx.m_psoCache.failColor = true;
    s.visit(kLeft); s.draw(0u, true, true, false, false, kSmall); s.scene();
    CHECK(s.rs(rstats::ClearsHeldRun) == 1u && s.clearOnly() == 1u);
    s.target(s.atlasColor, s.atlas); s.clear(true, true, true, 0.75f, 1u);
    s.clear(false, true, true, 0.5f, 2u, &kLeft); s.draw(1u, true, true, false, true, kSmall); s.scene();
    CHECK(s.rs(rstats::ClearsHeldRun) == 2u && s.clearOnly() == 2u);
    CHECK(!s.differences());
  }
}

// A frame that copies the scene and then draws over it, unread.
static void grabFrame(Scene& s, bool via, bool read = false) {
  s.scene();
  s.stretch(s.grab, s.color, via ? s.via : nullptr);
  if (read) s.bind(s.grab);
  s.draw(1u, true, false, read);
  s.draw(1u, true, false);
  s.endFrame();
}

static void testUnreadCopies() {
  for (bool via : { false, true }) {
    { // the draw after the copy reads it: never dropped
      Scene s;
      for (uint32_t i = 0u; i < 12u; i++) grabFrame(s, via, true);
      CHECK(s.rs(rstats::CopiesUnread) == 0u && s.rs(rstats::CopiesLate) == 0u);
      CHECK(!s.differences());
    }
    { // unread: dropped once eight in a row were, and the scene stays one pass
      Scene s;
      for (uint32_t i = 0u; i < 8u; i++) grabFrame(s, via);
      CHECK(s.rs(rstats::CopiesUnread) == 0u);
      const uint64_t passes = s.rs(rstats::RenderPasses);
      const uint32_t copies = g_copies;
      for (uint32_t i = 0u; i < 5u; i++) grabFrame(s, via);
      CHECK(s.rs(rstats::CopiesUnread) == 5u && s.rs(rstats::CopiesLate) == 0u);
      CHECK(s.rs(rstats::RenderPasses) == passes + 5u && g_copies == copies);
      // the draw right after the copy reads it again: it gets that copy, and the count starts again
      grabFrame(s, via, true);
      CHECK(s.rs(rstats::CopiesLate) == 0u && s.ctx.m_skipUnreadCopy);
      s.bind(s.other);
      grabFrame(s, via);
      CHECK(s.rs(rstats::CopiesUnread) == 5u);
      CHECK(!g_warnings && !s.differences());
    }
    { // read every other frame: never eight in a row
      Scene s;
      for (uint32_t i = 0u; i < 40u; i++) { s.bind(s.other); grabFrame(s, via, i & 1u); }
      CHECK(s.rs(rstats::CopiesUnread) == 0u);
      CHECK(!s.differences());
    }
    for (uint32_t reader = 0u; reader < 4u; reader++) { // read later after all: the current picture, and no copy is dropped again
      Scene s;
      for (uint32_t i = 0u; i < 9u; i++) grabFrame(s, via);
      CHECK(s.rs(rstats::CopiesUnread) == 1u);
      s.scene();
      switch (reader) {
        case 0: s.bind(s.grab); s.draw(1u, true, false, true); break;
        case 1: CHECK(!s.lock(s.grab)); break;
        case 2: s.stretch(s.other, s.grab); break;
        case 3: s.target(s.grab, nullptr); s.draw(1u, false, false, false, false, kSmall); break;
      }
      CHECK(s.rs(rstats::CopiesLate) == 1u && g_warnings == 1u && !s.ctx.m_skipUnreadCopy);
      for (uint32_t i = 0u; i < 12u; i++) grabFrame(s, via);
      CHECK(s.rs(rstats::CopiesUnread) == 1u && s.rs(rstats::CopiesLate) == 1u);
      CHECK(!s.differences());
    }
    { // overwritten by a clear or a fill counts as unread; released, it is forgotten
      Scene s;
      for (uint32_t i = 0u; i < 10u; i++) {
        grabFrame(s, via);
        if (i & 1u) s.fill(s.grab, float(i));
        else        { s.target(s.grab, nullptr); s.clear(true, false, false, 1.f, 0u, nullptr, float(i)); }
      }
      CHECK(s.rs(rstats::CopiesUnread) > 0u && s.rs(rstats::CopiesLate) == 0u);
      grabFrame(s, via);
      const uint32_t alive = g_alive;
      s.target(s.color, s.depth); s.bindFb();
      s.images[s.grab->id() - 1u]->view = nullptr;
      s.endFrame();
      CHECK(g_alive == alive - 1u);
    }
  }
  { // a draw that doesn't write the source leaves the copy to a later one
    Scene s;
    for (uint32_t i = 0u; i < 10u; i++) grabFrame(s, false);
    s.scene();
    s.stretch(s.grab, s.color);
    s.draw(0u, true, true);
    s.bind(s.grab); s.draw(1u, true, false, true);
    CHECK(s.rs(rstats::CopiesLate) == 0u);
    CHECK(!s.differences());
  }
  { // two copies in a row, and one of the first: each gets its own contents
    Scene s;
    for (uint32_t i = 0u; i < 10u; i++) grabFrame(s, true);
    s.scene();
    s.stretch(s.grab, s.color, s.via); s.stretch(s.other, s.grab);
    s.draw(1u, true, false);
    CHECK(!s.differences() && s.rs(rstats::CopiesLate) <= 1u);
  }
  { // a resolve into a game's texture that is copied on: both are the game's to read
    Scene s;
    for (uint32_t i = 0u; i < 12u; i++) {
      s.scene();
      s.stretch(s.other, s.color); s.stretch(s.grab, s.other);
      s.bind(nullptr); s.draw(1u, true, false);
      s.bind(s.other); s.draw(1u, true, false, true);
      s.endFrame();
    }
    CHECK(!s.differences());
  }
  { // copied onto itself: that reads a dropped copy
    Scene s;
    for (uint32_t i = 0u; i < 9u; i++) grabFrame(s, false);
    s.stretch(s.grab, s.grab);
    CHECK(s.rs(rstats::CopiesLate) == 1u);
    CHECK(!s.differences());
  }
  { // one image dropped, then a copy to another: the first is still watched
    Scene s;
    for (uint32_t i = 0u; i < 9u; i++) grabFrame(s, false);
    CHECK(s.rs(rstats::CopiesUnread) == 1u);
    s.scene();
    s.stretch(s.other, s.color); s.draw(1u, true, false);
    s.bind(s.grab); s.draw(1u, true, false, true);
    CHECK(s.rs(rstats::CopiesLate) == 1u);
    CHECK(!s.differences());
  }
  { // two targets of one pass resolved into one image: the last one stays
    Scene s;
    Image* second = s.image(1280, 720, 4, false, true);
    s.target(s.color, s.depth, second); s.clear(true, false, false); s.draw(3u, true, false);
    s.stretch(s.grab, s.color); s.stretch(s.grab, second);
    CHECK(!s.differences());
  }
}

// The depth-stencil is discarded while a pass that never used it is open.
static void testDiscardUnusedDs() {
  using attopt::Content;
  for (AppProfileId id : { AppProfileId::Swtor, AppProfileId::Generic }) {
    for (bool keep : { false, true }) {
      Scene s(id);
      s.endFrame();
      auto* ds = static_cast<MtlTextureImpl*>(s.depth->view->image.ptr());
      CHECK(ds->attDepth.content == Content::Defined && ds->attStencil.content != Content::Undefined);
      const Content stencil = ds->attStencil.content;
      s.draw(1u, false, false);
      if (keep) {
        s.ctx.discardImage(s.depth->view->image);
        s.ctx.keepDepthStencil(s.depth->view->image);   // taken back before the pass ends
      } else {
        s.discard(s.depth);
      }
      s.endFrame();
      const bool dropped = id == AppProfileId::Swtor;
      CHECK(s.rs(rstats::DsDropped) == (dropped ? 1u : 0u));
      CHECK(!g_encoders.back().info.depth.texture == dropped);
      CHECK(ds->attDepth.content == (keep ? Content::Defined : Content::Undefined));
      CHECK(ds->attStencil.content == (keep ? stencil : Content::Undefined));
      if (!keep) {   // the next pass to use it has nothing to load
        s.draw(1u, true, true);
        s.endFrame();
        CHECK(g_encoders.back().info.depth.load_action == WMTLoadActionDontCare);
        CHECK(g_encoders.back().info.stencil.load_action == WMTLoadActionDontCare);
      } else {
        CHECK(!s.differences());
      }
    }
  }
}

// generic and swg hold and drop nothing; nor does swtor without what the holds need.
static void testGating() {
  for (uint32_t n = 0u; n < 5u; n++) {
    Scene s(n == 0u ? AppProfileId::Generic : n == 1u ? AppProfileId::Swg : AppProfileId::Swtor);
    CHECK(s.ctx.m_deferRectClears == (n >= 2u) && s.ctx.m_skipUnreadCopy == (n >= 2u));
    if (n == 2u) s.ctx.m_attOpt = false;
    if (n == 3u) s.ctx.m_inpassClear = false;
    if (n == 4u) s.ctx.m_asyncSkip = true;
    s.ctx.configure();
    CHECK(s.ctx.m_deferRectClears == (n == 4u) && s.ctx.m_skipUnreadCopy == (n == 3u));
    if (n >= 2u) continue;
    for (uint32_t i = 0u; i < 12u; i++) {
      s.visit(kLeft); s.scene(); grabFrame(s, i & 1u);
      CHECK(s.ctx.m_heldView == nullptr && s.ctx.m_heldCopy.dst == nullptr && !s.ctx.m_unread.waiting);
    }
    CHECK(!s.rs(rstats::ClearsHeld) && !s.rs(rstats::ClearsHeldRun) && !s.rs(rstats::ClearsHeldDropped));
    CHECK(!s.rs(rstats::CopiesUnread) && !s.rs(rstats::CopiesLate));
    CHECK(!s.differences());
  }
}

// ---------------------------------------------------------------- random sequences

struct Totals { uint64_t held = 0u, run = 0u, dropped = 0u, unread = 0u, late = 0u; };

static uint32_t fuzzOne(uint64_t seed, uint32_t ops, bool print, Totals& totals) {
  std::mt19937_64 rng(seed);
  auto pick = [&] (uint32_t n) { return uint32_t(rng() % n); };
  static const AppProfileId ids[] = { AppProfileId::Swtor, AppProfileId::Swtor, AppProfileId::Swtor, AppProfileId::Swtor,
                                      AppProfileId::Swtor, AppProfileId::Swtor, AppProfileId::Swg, AppProfileId::Generic };
  Front f(ids[seed % 8u]);
  // each alone too
  if (seed % 8u == 4u) f.ctx.m_deferRectClears = false;
  if (seed % 8u == 5u) f.ctx.m_skipUnreadCopy = false;
  f.ctx.m_psoCache.failColor = pick(16u) == 0u;
  Image* c4 = f.image(1280, 720, 4, false, true);  Image* d4 = f.image(1280, 720, 4, true, false);
  Image* c1 = f.image(1280, 720, 1, false, true);  Image* d1 = f.image(1280, 720, 1, true, false);
  Image* m1 = f.image(1280, 720, 1, false, true);  Image* grab = f.image(1280, 720, 1, false, true);
  Image* grab2 = f.image(1280, 720, 1, false, true);
  Image* m4 = f.image(1280, 720, 4, false, true);
  Image* via = f.resolveImage(1280, 720);
  Image* sc = f.image(2048, 1024, 1, false, true); Image* sd = f.image(2048, 1024, 1, true, true);
  Image* s2 = f.image(2048, 1024, 1, true, true);  Image* small = f.image(32, 32, 1, false, true);
  // Contents defined first, as a game that clears what it uses.
  f.target(c4, d4, m4); f.clear(true, true, true);  f.target(c1, d1, m1); f.clear(true, true, true);
  f.target(sc, sd); f.clear(true, true, true);  f.target(sc, s2); f.clear(true, true, true);
  f.target(small, nullptr); f.clear(true, false, false); f.target(grab, nullptr, grab2); f.clear(true, false, false);
  auto rect = [&] () -> Cells {
    static const Cells kinds[8] = { { 0, 0, 4, 4 }, { 0, 0, 2, 2 }, { 4, 0, 8, 4 }, { 2, 1, 6, 3 }, { 0, 0, 4, 4 },
                                    { 0, 0, 4, 2 }, { 0, 2, 4, 4 }, { 0, 0, 2, 4 } };
    return kinds[pick(8u)];
  };
  uint32_t scene = 0u;
  const bool two = pick(3u) == 0u;   // the MSAA scene has a second colour target
  auto toScene = [&] { if (scene == 0u) f.target(c4, d4, two ? m4 : nullptr); else f.target(c1, d1, m1); };
  toScene();
  auto shadow = [&] { return pick(6u) ? sd : s2; };
  const uint32_t grabReads = pick(4u);   // 0: never read, 1: rarely, else: often
  for (uint32_t n = 0u; n < ops; n++) {
    switch (pick(19u)) {
      case 0: case 1: {   // a visit: clears, sometimes draws, then the scene again
        Image* d = shadow();
        const uint32_t k = pick(4u);
        f.target(sc, d);
        for (uint32_t i = 0u; i < k; i++) {
          const Cells r = rect();
          const uint32_t what = pick(8u);
          if (what == 0u) f.clear(false, true, true, 1.f, 0u);
          else if (what == 1u) f.clear(false, true, false, 0.5f, 0u, &r);
          else if (what == 2u) f.clear(false, false, true, 1.f, 1u + pick(2u), &r);
          else f.clear(false, true, true, 1.f, 0u, &r);
          if (pick(4u) == 0u) toScene(), f.target(sc, d);
        }
        if (pick(3u) == 0u) { const Cells r = rect(); for (uint32_t i = 0u; i < 1u + pick(3u); i++) f.draw(0u, true, true, false, pick(5u) == 0u, r); }
        toScene();
        break;
      }
      case 2: case 3: case 4: { // scene draws that read a shadow map, or another image
        f.bind(pick(4u) ? shadow() : pick(2u) ? small : nullptr);
        for (uint32_t i = 0u; i < 1u + pick(2u); i++) f.draw(1u, true, pick(4u) == 0u, true, false, Cells(), rect());
        break;
      }
      case 5: case 6: case 7: // scene draws with whatever is bound, unread
        f.draw(uint8_t(pick(4u)), true, pick(2u), false, pick(6u) == 0u);
        break;
      case 8: // a small target: cleared, sometimes drawn
        f.target(small, nullptr);
        if (pick(4u)) f.clear(true, false, false, 1.f, 0u, nullptr, float(pick(5u)));
        if (pick(2u) && f.tex != small) f.draw(1u, false, false);
        toScene();
        break;
      case 9: // scene clears
        f.clear(pick(2u), pick(2u), pick(2u), 1.f, 0u);
        break;
      case 10: // switch scenes, with or without a resolve
        if (scene == 0u && pick(2u)) { f.stretch(d1, d4); f.stretch(c1, c4, pick(2u) ? via : nullptr); }
        scene ^= 1u; toScene();
        break;
      case 11:
        if (pick(3u) == 0u) { f.endFrame(); f.fbDirty = true; }
        break;
      case 12: { // a copy out of or into a shadow map, a blit over all of one, a lock
        const uint32_t k = pick(4u);
        if (k == 0u) f.stretch(s2, sd);
        else if (k == 1u) f.stretch(sd, s2);
        else if (k == 2u) f.blitOver(sd);
        else if (f.lock(pick(2u) ? sd : c4, print)) return 1u;
        break;
      }
      case 13:   // a visit with a full clear and part clears, no draw; now and then the map is discarded first
        if (pick(4u) == 0u) { f.discard(sd); f.target(sc, sd); f.clear(false, true, true, 0.25f, 3u); }
        f.target(sc, sd);
        if (pick(2u)) f.clear(false, pick(2u), true, pick(2u) ? 1.f : 0.5f, pick(3u));
        if (pick(2u)) { const Cells r = rect(); f.clear(false, true, pick(2u), pick(2u) ? 1.f : 0.75f, pick(3u), &r); }
        if (pick(4u) == 0u) f.clear(false, false, true, 1.f, pick(3u));
        if (pick(3u) == 0u) { const Cells r = rect(); f.clear(false, pick(2u), true, 0.5f, pick(3u), &r); }
        toScene();
        break;
      case 14: case 15: case 16: { // a copy of the scene, then a draw or two
        Image* from = scene ? pick(4u) ? c1 : m1 : two && pick(3u) == 0u ? m4 : c4;
        f.stretch(pick(8u) ? grab : grab2, from, scene == 0u && pick(2u) ? via : nullptr);
        if (pick(6u) == 0u) f.stretch(pick(4u) ? grab2 : grab, grab);
        for (uint32_t i = pick(3u); i--; ) f.draw(uint8_t(pick(4u)), true, false);
        if (grabReads > 1u ? pick(2u) : grabReads && pick(24u) == 0u) { f.bind(pick(4u) ? grab : grab2); f.draw(1u, true, false, true, false, Cells(), rect()); }
        break;
      }
      case 17: // the copy's destination used for something else
        if (grabReads < 2u && pick(8u)) break;
        switch (pick(5u)) {
          case 0: f.fill(grab, float(pick(5u))); break;
          case 1: f.target(grab, nullptr); f.clear(true, false, false, 1.f, 0u, nullptr, float(pick(5u))); toScene(); break;
          case 2: if (f.tex != grab) { f.target(grab, nullptr); f.draw(1u, false, false, false, false, rect()); toScene(); } break;
          case 3: f.stretch(m1, grab); break;
          case 4: if (f.lock(grab, print)) return 1u; break;
        }
        break;
      case 18: // an occlusion query begins or ends: clears inside its pass are refused meanwhile
        if (f.ctx.m_activeOcclusion.empty()) { if (pick(4u) == 0u) f.ctx.m_activeOcclusion.push_back(1); }
        else f.ctx.m_activeOcclusion.clear();
        break;
    }
    if (!f.balanced()) break;
  }
  f.endFrame();
  const uint32_t bad = f.differences(print);
  totals.held += f.rs(rstats::ClearsHeld); totals.run += f.rs(rstats::ClearsHeldRun); totals.dropped += f.rs(rstats::ClearsHeldDropped);
  totals.unread += f.rs(rstats::CopiesUnread); totals.late += f.rs(rstats::CopiesLate);
  return bad;
}

int main(int argc, char** argv) {
  const uint32_t n    = argc > 1 ? uint32_t(std::atoi(argv[1])) : 4000u;
  const uint64_t seed = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 1u;
  testHeldClears();
  testUnreadCopies();
  testDiscardUnusedDs();
  testGating();
  CHECK(g_alive == 0u);
  uint32_t failed = 0u;
  Totals t;
  for (uint32_t i = 0u; i < n; i++) {
    if (const uint32_t bad = fuzzOne(seed + i, 20u + i % 200u, failed < 3u, t)) {
      if (failed++ < 3u) std::printf("FAIL sequence %llu: %u differences\n", (unsigned long long)(seed + i), bad);
    }
  }
  std::printf("%u sequences, %u differ from the reference; clears held %llu, run %llu, dropped %llu; copies dropped %llu, read late %llu\n",
    n, failed, (unsigned long long)t.held, (unsigned long long)t.run, (unsigned long long)t.dropped,
    (unsigned long long)t.unread, (unsigned long long)t.late);
  // The sequences must reach what they are for.
  if (n >= 1000u)
    CHECK(t.run && t.dropped && t.unread && t.late);
  return g_fail || failed ? 1 : 0;
}
