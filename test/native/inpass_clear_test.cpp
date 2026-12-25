// Native unit test of clearDepthStencilInPass, drawSamplesImage, and closeIfDrawingSamplesDs
// extracted directly from driver/backend/mtl_context_record.cpp (via inpass_clear_extract.py).
// Verifies:
//  - active pass with non-ShaderRead depth-stencil;
//  - active pass with ShaderRead depth-stencil (allowed when writable view & not yet sampled;
//    refused when already sampled earlier in pass, when bound as a distinct read-only hazard
//    view, or when a feedback loop or occlusion query is active);
//  - pending pass materialization on first partial clear (including NULL color targets + D16
//    shadow atlas) and reuse on subsequent partial clears; no materialization on PSO failure;
//  - pending disjoint visit realization when partial clear targets the visit's depth-stencil;
//  - closeIfDrawingSamplesDs: ignores stale ShaderRead DS bindings unused by current VS/PS
//    (including NULL PS and AB shaders not declaring that slot), and closes + re-materializes
//    when VS (VTF), PS (AB / FF / table / unready) actually samples the cleared DS image.
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../../bridge/winemetal.h"
#include "../../driver/mtl/mtl_render_stats.h"

#define unlikely(x) __builtin_expect(bool(x), 0)

static int g_fail = 0;

#define CHECK(cond) do { \
  if (!(cond)) { \
    std::printf("FAIL line %d: %s\n", __LINE__, #cond); \
    g_fail++; \
  } \
} while (0)

static uint32_t g_setAddrCalls = 0u;
extern "C" void MTL4ArgumentTable_setAddress(obj_handle_t, uint64_t, uint64_t) {
  g_setAddrCalls++;
}

namespace dxvk {
  struct Logger {
    static void info(const char*) { }
    static void info(const std::string&) { }
  };
}

namespace dxvk::backend {

  template <typename T>
  class Rc {
  public:
    Rc() = default;
    Rc(std::nullptr_t) : m_p(nullptr) { }
    explicit Rc(std::shared_ptr<T> p) : m_p(std::move(p)) { }
    T* ptr() const { return m_p.get(); }
    T* operator->() const { return m_p.get(); }
    T& operator*() const { return *ptr(); }
    bool operator==(std::nullptr_t) const { return m_p == nullptr; }
    bool operator!=(std::nullptr_t) const { return m_p != nullptr; }
    bool operator==(const Rc& o) const { return m_p == o.m_p; }
    bool operator!=(const Rc& o) const { return m_p != o.m_p; }
  private:
    std::shared_ptr<T> m_p;
  };

  constexpr uint32_t MtlTextureUsageShaderRead = 1u << 1;

  struct MtlImageInfo {
    uint32_t usage = 0u;
    uint32_t sampleCount = 1u;
  };

  struct MtlTexture {
    MtlImageInfo imgInfo = {};
    uint64_t trackedSerial = 0u;
    const MtlImageInfo& info() const { return imgInfo; }
    void setTrackingSerial(uint64_t s) { trackedSerial = s; }
  };

  struct MtlViewKey {
    uint32_t format = 250u; // Depth16Unorm
    uint32_t baseMip = 0u;
    uint32_t baseLayer = 0u;
  };

  struct MtlTextureView {
    Rc<MtlTexture> image;
    MtlViewKey key = {};
  };

  struct MtlRenderTargets {
    static constexpr uint32_t MaxColorTargets = 4u;
    std::array<Rc<MtlTextureView>, MaxColorTargets> color = {};
    Rc<MtlTextureView> depthStencil;
  };

  struct MtlShaderFunction {
    enum class AbWordKind : uint8_t { Cbv, Texture, Sampler };
    struct AbWord { AbWordKind kind; uint8_t reg; uint8_t dim = 0u; };
    static constexpr uint8_t NoTextureDim = 0xFFu;
    uint64_t library = 1u;
    const char* entryName = "depthClearVsMain";
    bool isReady = true;
    bool ffStageTextures = false;
    std::vector<AbWord> abWords;
    std::array<uint8_t, 16> textureDim = {
      0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
      0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF
    };
    bool ready() const { return isReady; }
  };

  struct RenderPsoKey {
    struct ColorAtt { uint32_t pixelFormat = 0u; uint8_t writeMask = 0u; };
    uint64_t vsCookie = 0u, fsCookie = 0u;
    std::array<ColorAtt, 4> colors = {};
    uint8_t colorCount = 0u, sampleCount = 1u;
  };

  struct RingSlice {
    void* cpuPtr = nullptr;
    uint64_t gpuAddress = 0u;
  };

  namespace prof {
    enum Counter { CntPassCloseBarrier };
    static inline void bump(Counter) { }
    static bool g_profEnabled = true;
  }

  enum : uint32_t {
    DirtyPso          = 1u << 0,
    DirtyViewport     = 1u << 1,
    DirtyDepthStencil = 1u << 2,
    DirtyStencilRef   = 1u << 3,
    DirtyDepthBias    = 1u << 4,
    DirtyRasterizer   = 1u << 5,
    DirtyBlendColor   = 1u << 6,
  };

  static bool sameAttachment(const Rc<MtlTextureView>& a, const Rc<MtlTextureView>& b) {
    if (a == b) return true;
    if (a == nullptr || b == nullptr) return false;
    return a->image.ptr() == b->image.ptr()
        && a->key.baseMip == b->key.baseMip
        && a->key.baseLayer == b->key.baseLayer;
  }

  struct FakeUploadRing {
    alignas(16) uint8_t buf[64] = {};
    uint64_t allocCount = 0u;
    RingSlice allocate(size_t, size_t) {
      allocCount++;
      return { buf, 0x10000u + allocCount * 256u };
    }
  };

  struct FakeDevice {
    FakeUploadRing ring;
    FakeUploadRing& uploadRing() { return ring; }
  };

  struct FakePsoCache {
    obj_handle_t nextPso = 0x5000u;
    RenderPsoKey lastKey = {};
    uint32_t calls = 0u;
    obj_handle_t getSync(const RenderPsoKey& key, uint64_t, uint64_t, const char*, const char*) {
      calls++;
      lastKey = key;
      return nextPso;
    }
  };

  struct FakeCmdChunk {
    std::vector<uint16_t> types;
    size_t fakeBytes = 0u;
    template <typename T>
    T* append(uint16_t type) {
      types.push_back(type);
      static T scratch;
      scratch = T{};
      return &scratch;
    }
    size_t approxBytes() const { return fakeBytes; }
  };

  struct MtlContextImpl {
    static constexpr uint32_t kAttDepth = 4u, kAttStencil = 5u;
    static constexpr uint32_t kFfTextureStages = 8u;
    static constexpr size_t kCmdChunkFlushBytes = 4096u;

    struct PendingPass {
      MtlRenderTargets targets;
      Rc<MtlTexture> resolveDs;
      bool active = false;
      bool pending = false;
      bool dsUsed = false;
      bool dsSampled = false;
      bool dsClearedInPass = false;
      uint8_t writtenMask = 0u;
      uint32_t clearsIn = 0u, clearsOut = 0u;
    };

    struct StageBindings {
      std::array<Rc<MtlTextureView>, 16> textures = {};
    };

    PendingPass m_pass;
    PendingPass m_visit;
    bool m_visitPending = false;
    bool m_attOpt = true;
    bool m_argTablesBound = false;
    bool m_dynValid = true;
    uint32_t m_visitFeedback = 0u;
    uint32_t m_passFeedbackLoop = 0u;
    uint32_t m_dirty = 0u;
    uint64_t m_currentSerial = 7u;
    std::vector<int> m_activeOcclusion;
    std::array<StageBindings, 2> m_bindings = {};
    Rc<MtlShaderFunction> m_vs, m_fs, m_depthClearVs;
    void* m_lastEncodedPso = (void*)1;
    FakeDevice m_fakeDevice;
    FakeDevice* m_device = &m_fakeDevice;
    FakePsoCache m_psoCache;
    FakeCmdChunk m_cmdChunk;
    uint64_t m_rs[rstats::Count] = {};

    uint32_t realizeCalls = 0u;
    uint32_t materializeCalls = 0u;
    uint32_t closeCalls = 0u;
    uint32_t bindArgTableCalls = 0u;
    uint32_t flushChunkCalls = 0u;

    MtlContextImpl() {
      m_depthClearVs = Rc<MtlShaderFunction>(std::make_shared<MtlShaderFunction>());
      m_depthClearVs->library = 0xDEADu;
    }

    void realizeVisit() {
      realizeCalls++;
      m_visitPending = false;
      m_pass = std::move(m_visit);
      m_visit = PendingPass();
      m_passFeedbackLoop = m_visitFeedback;
    }
    void materializePass() {
      materializeCalls++;
      m_pass.active = true;
      m_pass.pending = false;
      m_pass.dsSampled = false;
      m_pass.dsClearedInPass = false;
      m_pass.dsUsed = false;
      m_pass.writtenMask = 0u;
      m_argTablesBound = false;
    }
    void closePass() {
      closeCalls++;
      m_pass.active = false;
      m_pass.pending = true;
      m_argTablesBound = false;
    }
    void flushCmdChunk() { flushChunkCalls++; m_cmdChunk.fakeBytes = 0u; }
    void bindArgumentTables() { bindArgTableCalls++; }
    obj_handle_t selectBlitArgTable() { return 0x7000u; }

#include "inpass_clear.inc"
  };

} // namespace dxvk::backend

using namespace dxvk::backend;
namespace rstats = dxvk::rstats;

static Rc<MtlTexture> makeTex(uint32_t usage, uint32_t samples = 1u) {
  auto t = std::make_shared<MtlTexture>();
  t->imgInfo.usage = usage;
  t->imgInfo.sampleCount = samples;
  return Rc<MtlTexture>(t);
}

static Rc<MtlTextureView> makeView(const Rc<MtlTexture>& tex, uint32_t fmt = 250u) {
  auto v = std::make_shared<MtlTextureView>();
  v->image = tex;
  v->key.format = fmt;
  return Rc<MtlTextureView>(v);
}

static WMTViewport makeVp() { return { 0.0, 0.0, 128.0, 128.0, 0.0, 1.0 }; }
static WMTScissorRect makeSc() { return { 0u, 0u, 128u, 128u }; }

int main() {
  // 1. Active pass with non-ShaderRead DS: allowed, does not set dsClearedInPass.
  {
    MtlContextImpl ctx;
    auto dsTex = makeTex(0u);
    auto dsView = makeView(dsTex, 255u);
    ctx.m_pass.active = true;
    ctx.m_pass.targets.depthStencil = dsView;
    ctx.m_argTablesBound = true;
    CHECK(ctx.clearDepthStencilInPass(dsView, makeVp(), makeSc(), true, true, 0x10u, 5u, 0.25f));
    CHECK(ctx.materializeCalls == 0u);
    CHECK(ctx.m_pass.dsUsed);
    CHECK(!ctx.m_pass.dsClearedInPass);
    CHECK(ctx.m_pass.writtenMask == ((1u << 4u) | (1u << 5u)));
    CHECK(ctx.bindArgTableCalls == 1u);
    CHECK(dsTex->trackedSerial == ctx.m_currentSerial);
    CHECK(ctx.m_rs[rstats::ClearsRectDsIn] == 1u);
  }

  // 2. Active pass with ShaderRead DS, writable view, not yet sampled: allowed + sets dsClearedInPass.
  {
    MtlContextImpl ctx;
    auto d16 = makeTex(MtlTextureUsageShaderRead);
    auto d16View = makeView(d16, 250u);
    ctx.m_pass.active = true;
    ctx.m_pass.targets.depthStencil = d16View;
    CHECK(ctx.clearDepthStencilInPass(d16View, makeVp(), makeSc(), true, false, 0x10u, 0u, 1.0f));
    CHECK(ctx.m_pass.dsUsed);
    CHECK(ctx.m_pass.dsClearedInPass);
    CHECK(ctx.m_pass.writtenMask == (1u << 4u));
  }

  // 3. Scene E: Active pass with ShaderRead DS already sampled earlier in open pass -> refused.
  {
    MtlContextImpl ctx;
    auto intz = makeTex(MtlTextureUsageShaderRead);
    auto intzRw = makeView(intz, 255u);
    ctx.m_pass.active = true;
    ctx.m_pass.dsSampled = true;
    ctx.m_pass.targets.depthStencil = intzRw;
    CHECK(!ctx.clearDepthStencilInPass(intzRw, makeVp(), makeSc(), true, false, 0x10u, 0u, 0.25f));
    CHECK(ctx.m_cmdChunk.types.empty());
    CHECK(ctx.m_psoCache.calls == 0u);
  }

  // 4. Scene E read-only DS hazard: distinct view object on same image -> refused.
  {
    MtlContextImpl ctx;
    auto intz = makeTex(MtlTextureUsageShaderRead);
    auto intzRo = makeView(intz, 255u);
    auto intzRw = makeView(intz, 255u);
    ctx.m_pass.active = true;
    ctx.m_pass.targets.depthStencil = intzRo;
    CHECK(!ctx.clearDepthStencilInPass(intzRw, makeVp(), makeSc(), true, false, 0x10u, 0u, 0.25f));
    CHECK(ctx.m_cmdChunk.types.empty());
    CHECK(ctx.m_psoCache.calls == 0u);
  }

  // 5. Feedback loop, occlusion query, a pass sealed by its depth-stencil resolve -> all refused.
  {
    MtlContextImpl ctx;
    auto d16 = makeTex(MtlTextureUsageShaderRead);
    auto d16View = makeView(d16, 250u);
    ctx.m_pass.active = true;
    ctx.m_pass.targets.depthStencil = d16View;

    ctx.m_passFeedbackLoop = 1u;
    CHECK(!ctx.clearDepthStencilInPass(d16View, makeVp(), makeSc(), true, false, 0x10u, 0u, 1.0f));
    ctx.m_passFeedbackLoop = 0u;

    ctx.m_activeOcclusion.push_back(1);
    CHECK(!ctx.clearDepthStencilInPass(d16View, makeVp(), makeSc(), true, false, 0x10u, 0u, 1.0f));
    ctx.m_activeOcclusion.clear();

    ctx.m_pass.resolveDs = makeTex(0u);
    CHECK(!ctx.clearDepthStencilInPass(d16View, makeVp(), makeSc(), true, false, 0x10u, 0u, 1.0f));
    ctx.m_pass.resolveDs = nullptr;
    CHECK(ctx.m_psoCache.calls == 0u);
  }

  // 6. Pending pass (D16 shadow atlas + NULL color target): materializes on clear 1, reuses on clear 2.
  {
    MtlContextImpl ctx;
    auto d16 = makeTex(MtlTextureUsageShaderRead);
    auto d16View = makeView(d16, 250u);
    ctx.m_pass.pending = true;
    ctx.m_pass.active = false;
    ctx.m_pass.targets.depthStencil = d16View;

    CHECK(ctx.clearDepthStencilInPass(d16View, makeVp(), makeSc(), true, false, 0x10u, 0u, 0.8f));
    CHECK(ctx.materializeCalls == 1u);
    CHECK(ctx.m_pass.active);
    CHECK(!ctx.m_pass.pending);
    CHECK(ctx.m_pass.dsUsed);
    CHECK(ctx.m_pass.dsClearedInPass);
    CHECK(ctx.m_pass.writtenMask == (1u << 4u));
    CHECK(ctx.m_psoCache.lastKey.colorCount == 0u);
    CHECK(ctx.bindArgTableCalls == 0u); // arg tables not yet bound on newly materialized pass

    CHECK(ctx.clearDepthStencilInPass(d16View, makeVp(), makeSc(), true, false, 0x10u, 0u, 0.9f));
    CHECK(ctx.materializeCalls == 1u); // still the same active pass
    CHECK(ctx.m_rs[rstats::ClearsRectDsIn] == 2u);
  }

  // 7. Pending pass with PSO lookup failure: refuses WITHOUT materializing.
  {
    MtlContextImpl ctx;
    auto d16 = makeTex(MtlTextureUsageShaderRead);
    auto d16View = makeView(d16, 250u);
    ctx.m_pass.pending = true;
    ctx.m_pass.targets.depthStencil = d16View;
    ctx.m_psoCache.nextPso = 0u;
    CHECK(!ctx.clearDepthStencilInPass(d16View, makeVp(), makeSc(), true, false, 0x10u, 0u, 1.0f));
    CHECK(ctx.materializeCalls == 0u);
    CHECK(ctx.m_pass.pending && !ctx.m_pass.active);
  }

  // 8. Pending disjoint visit (keepPassOverClearVisit): realizes visit + materializes pass.
  {
    MtlContextImpl ctx;
    auto sceneDs = makeTex(0u);
    auto d16 = makeTex(MtlTextureUsageShaderRead);
    auto d16View = makeView(d16, 250u);
    ctx.m_pass.active = true;
    ctx.m_pass.targets.depthStencil = makeView(sceneDs, 255u);
    ctx.m_visitPending = true;
    ctx.m_visit.pending = true;
    ctx.m_visit.targets.depthStencil = d16View;
    ctx.m_visitFeedback = 0u;

    CHECK(ctx.clearDepthStencilInPass(d16View, makeVp(), makeSc(), true, false, 0x10u, 0u, 0.8f));
    CHECK(ctx.realizeCalls == 1u);
    CHECK(ctx.materializeCalls == 1u);
    CHECK(!ctx.m_visitPending);
    CHECK(ctx.m_pass.active && ctx.m_pass.targets.depthStencil == d16View);
    CHECK(ctx.m_pass.dsClearedInPass);
  }

  // 9. Pending visit with feedback loop or PSO failure -> refuses WITHOUT realizing visit.
  {
    MtlContextImpl ctx;
    auto d16 = makeTex(MtlTextureUsageShaderRead);
    auto d16View = makeView(d16, 250u);
    ctx.m_pass.active = true;
    ctx.m_visitPending = true;
    ctx.m_visit.pending = true;
    ctx.m_visit.targets.depthStencil = d16View;
    ctx.m_visitFeedback = 1u;
    CHECK(!ctx.clearDepthStencilInPass(d16View, makeVp(), makeSc(), true, false, 0x10u, 0u, 0.8f));
    CHECK(ctx.realizeCalls == 0u);

    ctx.m_visitFeedback = 0u;
    ctx.m_psoCache.nextPso = 0u;
    CHECK(!ctx.clearDepthStencilInPass(d16View, makeVp(), makeSc(), true, false, 0x10u, 0u, 0.8f));
    CHECK(ctx.realizeCalls == 0u);
  }

  // 10. closeIfDrawingSamplesDs: stale bindings do not split; real VS/PS sampling closes & re-materializes.
  {
    MtlContextImpl ctx;
    auto d16 = makeTex(MtlTextureUsageShaderRead);
    auto d16View = makeView(d16, 250u);
    auto d16SampleView = makeView(d16, 250u);
    ctx.m_pass.active = true;
    ctx.m_pass.dsClearedInPass = true;
    ctx.m_pass.targets.depthStencil = d16View;

    // Stale binding left in PS slot 1 from previous frame, NULL PS -> no close.
    ctx.m_bindings[1].textures[1] = d16SampleView;
    ctx.m_fs = nullptr;
    ctx.m_vs = nullptr;
    ctx.closeIfDrawingSamplesDs();
    CHECK(ctx.closeCalls == 0u && ctx.materializeCalls == 0u);

    // AB PS that declares only CBV 0 (no texture on slot 1) -> no close.
    auto psNoTex = Rc<MtlShaderFunction>(std::make_shared<MtlShaderFunction>());
    psNoTex->abWords.push_back({ MtlShaderFunction::AbWordKind::Cbv, 0u, 0u });
    ctx.m_fs = psNoTex;
    ctx.closeIfDrawingSamplesDs();
    CHECK(ctx.closeCalls == 0u && ctx.materializeCalls == 0u);

    // AB PS that declares Texture on slot 1 -> closes and re-materializes!
    auto psSample1 = Rc<MtlShaderFunction>(std::make_shared<MtlShaderFunction>());
    psSample1->abWords.push_back({ MtlShaderFunction::AbWordKind::Texture, 1u, 0u });
    ctx.m_fs = psSample1;
    ctx.closeIfDrawingSamplesDs();
    CHECK(ctx.closeCalls == 1u && ctx.materializeCalls == 1u);
    CHECK(!ctx.m_pass.dsClearedInPass);

    // VTF: VS AB shader declaring Texture on slot 0 -> closes and re-materializes!
    ctx.m_pass.dsClearedInPass = true;
    ctx.m_fs = psNoTex;
    ctx.m_bindings[0].textures[0] = d16SampleView;
    auto vsSample0 = Rc<MtlShaderFunction>(std::make_shared<MtlShaderFunction>());
    vsSample0->abWords.push_back({ MtlShaderFunction::AbWordKind::Texture, 0u, 0u });
    ctx.m_vs = vsSample0;
    ctx.closeIfDrawingSamplesDs();
    CHECK(ctx.closeCalls == 2u && ctx.materializeCalls == 2u);

    // Fixed-function FS with d16 bound on stage 1 -> closes and re-materializes!
    ctx.m_pass.dsClearedInPass = true;
    ctx.m_vs = nullptr;
    auto psFf = Rc<MtlShaderFunction>(std::make_shared<MtlShaderFunction>());
    psFf->ffStageTextures = true;
    ctx.m_fs = psFf;
    ctx.closeIfDrawingSamplesDs();
    CHECK(ctx.closeCalls == 3u && ctx.materializeCalls == 3u);

    // Unready PS with d16 bound -> conservatively closes and re-materializes!
    ctx.m_pass.dsClearedInPass = true;
    auto psCompiling = Rc<MtlShaderFunction>(std::make_shared<MtlShaderFunction>());
    psCompiling->isReady = false;
    ctx.m_fs = psCompiling;
    ctx.closeIfDrawingSamplesDs();
    CHECK(ctx.closeCalls == 4u && ctx.materializeCalls == 4u);
  }

  // 11. Every refusal counts its first reason, once; nothing counts without D9MT_PROFILE.
  {
    using Reject = rstats::InpassReject;
    for (bool on : { true, false }) {
      prof::g_profEnabled = on;
      for (uint32_t why = uint32_t(Reject::SealedResolve); why < uint32_t(Reject::Count); why++) {
        MtlContextImpl ctx;
        auto d16 = makeTex(MtlTextureUsageShaderRead);
        auto view = makeView(d16, 250u);
        ctx.m_pass.active = true;
        ctx.m_pass.targets.depthStencil = view;
        switch (Reject(why)) {
          case Reject::SealedResolve: ctx.m_pass.resolveDs = makeTex(0u); break;
          case Reject::Query:         ctx.m_activeOcclusion.push_back(1); break;
          case Reject::NoPass:        ctx.m_pass.active = false; break;
          case Reject::Feedback:      ctx.m_passFeedbackLoop = 1u; break;
          case Reject::OtherTarget:   ctx.m_pass.targets.depthStencil = makeView(makeTex(0u), 250u); break;
          case Reject::Format:        ctx.m_pass.targets.depthStencil = makeView(d16, 252u); break;
          case Reject::View:          ctx.m_pass.targets.depthStencil = makeView(d16, 250u); break;
          case Reject::Sampled:       ctx.m_pass.dsSampled = true; break;
          default:                    ctx.m_psoCache.nextPso = 0u; break;
        }
        CHECK(!ctx.clearDepthStencilInPass(view, makeVp(), makeSc(), true, false, 0x10u, 0u, 1.0f));
        for (uint32_t i = 0u; i < rstats::Count; i++)
          CHECK(ctx.m_rs[i] == (on && i == rstats::InpassRejects + why ? 1u : 0u));
      }
    }
    prof::g_profEnabled = true;
  }

  // 12. A later draw that samples the cleared image: counted once per clear, by where the clear went.
  {
    MtlContextImpl ctx;
    auto d16 = makeTex(MtlTextureUsageShaderRead);
    auto view = makeView(d16, 250u);
    ctx.m_pass.active = true;
    ctx.m_pass.targets.depthStencil = view;
    for (int i = 0; i < 2; i++)
      CHECK(ctx.clearDepthStencilInPass(view, makeVp(), makeSc(), true, false, 0x10u, 0u, 1.0f));
    ctx.m_pass.clearsOut = 1u;
    ctx.noteSampledClears();   // a draw that doesn't sample it
    CHECK(ctx.m_rs[rstats::ClearsInSampled] == 0u && ctx.m_pass.clearsIn == 2u);
    ctx.m_bindings[1].textures[0] = view;
    ctx.m_fs = Rc<MtlShaderFunction>(std::make_shared<MtlShaderFunction>());
    ctx.m_fs->abWords.push_back({ MtlShaderFunction::AbWordKind::Texture, 0u, 0u });
    ctx.noteSampledClears();
    ctx.noteSampledClears();
    CHECK(ctx.m_rs[rstats::ClearsInSampled] == 2u && ctx.m_rs[rstats::ClearsOutSampled] == 1u);
  }

  // 13. A clear's shape: a visit pending over the open pass is not an open pass of its targets.
  {
    MtlContextImpl ctx;
    auto view = makeView(makeTex(MtlTextureUsageShaderRead), 250u);
    ctx.m_pass.active = true;
    CHECK(ctx.noteClear(view.ptr(), true, true) == (rstats::ShapeDs | rstats::ShapeRect | rstats::ShapeSampled | rstats::ShapeOpen));
    ctx.m_visitPending = true;
    CHECK(ctx.noteClear(view.ptr(), false, false) == rstats::ShapeSampled);
    CHECK(ctx.noteClear(nullptr, true, false) == rstats::ShapeDs);
    CHECK(ctx.m_rs[rstats::ClearShapes + rstats::ShapeSampled] == 1u);
  }

  if (g_fail) {
    std::printf("inpass_clear_test: %d failed\n", g_fail);
    return 1;
  }
  std::printf("inpass_clear_test: ok\n");
  return 0;
}
