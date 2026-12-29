// Native cases of foldDepthResolve, for commit_guard_test.cpp: an MSAA depth-stencil resolve, then
// the colour resolve, both folded into the pass that drew them. The driver's own pass and resolve
// functions (commit_guard_extract.py cuts them out of mtl_context_record.cpp and
// mtl_context_transfer.cpp into fold.inc) record into a fake command buffer. Each case also runs
// with the field off: the depth-stencil resolve then ends the pass, and both resolves load every
// sample again.
#pragma once

#include <atomic>

#include "../../driver/backend/mtl_attachment_opt.h"

static std::string g_foldLog;   // P: a render pass, C: a texture copy, S: a carried flush

extern "C" void MTL4ComputeCommandEncoder_copyFromTextureToTexture(obj_handle_t, obj_handle_t src, uint64_t, uint64_t,
    WMTOrigin, WMTSize, obj_handle_t dst, uint64_t, uint64_t, WMTOrigin) {
  g_foldLog += "C" + std::to_string(src) + ">" + std::to_string(dst) + " ";
}
extern "C" obj_handle_t MTL4CommandBuffer_computeCommandEncoder(obj_handle_t) { return 1u; }
extern "C" void MTL4ComputeCommandEncoder_fillBuffer(obj_handle_t, obj_handle_t, uint64_t, uint64_t, uint32_t) { }

// (mtl_format.cpp needs Windows headers.)
namespace dxvk {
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

namespace foldtest {

  using namespace dxvk;
  namespace attopt = dxvk::backend::attopt;

  namespace str = dxvk::str;
  struct Logger {
    static void info(const std::string&) { }
    static void warn(const std::string&) { }
  };
  namespace d9mtdbg { enum { NoSameViewSkip = 1, NoAttachOpt = 2, AttTrace = 4 }; static uint32_t g_flags = 0u; static uint32_t flags() { return g_flags; } }
  static bool d9mtTrace() { return false; }
  namespace prof {
    enum Zone { PrepareDraw };
    enum Counter { CntPassCloseBlit, CntPassCloseRt, CntPassCloseClear, CntPassCloseXfer, CntStoreDontCare };
    struct Scope { explicit Scope(Zone) { } };
    static void bump(Counter) { }
    static bool g_profEnabled = true;
  }
  namespace rstore { enum class Reason { Copy, CopyDst, Resolve, RtView, Sample }; }
  namespace lifetime { enum class Use { CopySrc, CopyDst }; static void noteUse(obj_handle_t, uint64_t, Use) { } }
  struct AttTimer { explicit AttTimer(uint64_t*) { } void stop() { } };

  template<typename T> struct Rc : std::shared_ptr<T> {
    using std::shared_ptr<T>::shared_ptr;
    T* ptr() const { return this->get(); }
  };

  struct MtlImageInfo {
    MtlImageType type = MtlImageType::e2D;
    MtlFormat    format = MtlFormat::Invalid;
    MtlExtent3D  extent = { };
    uint32_t     mipLevels = 1u, numLayers = 1u, sampleCount = 1u;
    uint32_t     usage = MtlTextureUsageRenderTarget;
  };
  struct Handle { obj_handle_t h = 0u; obj_handle_t handle() const { return h; } };
  struct MtlTexture {
    MtlImageInfo m_info;
    MtlFormat    format = MtlFormat::Invalid;
    struct { obj_handle_t tex = 0u; } texture;
    bool         drawable = false;
    attopt::AspectState attColor, attDepth, attStencil;
    uint64_t     attSampledEpoch = 0u, vtxEpoch = 0u, serial = 0u;
    const MtlImageInfo& info() const { return m_info; }
    MtlExtent3D mipLevelExtent(uint32_t) const { return m_info.extent; }
    void setTrackingSerial(uint64_t s) { serial = s; }
  };
  using MtlTextureImpl = MtlTexture;
  struct MtlTextureView {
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

  struct MtlShaderFunction {
    enum class AbWordKind : uint8_t { Cbv = 0, Texture = 1, Sampler = 2 };
    struct AbWord { AbWordKind kind; uint8_t reg; };
    std::vector<AbWord> abWords;
    static constexpr uint8_t NoTextureDim = 0xFFu;
    std::array<uint8_t, 16> textureDim;
    bool ffStageTextures = false;
    MtlShaderFunction() { textureDim.fill(NoTextureDim); }
  };

  static bool sameAttachment(const Rc<MtlTextureView>& a, const Rc<MtlTextureView>& b) {
    return a == b || (a && b && a->image == b->image);
  }

  using MtlFeedbackLoopMask = uint32_t;
  enum : uint32_t { DirtyPso = 1u, DirtyViewport = 2u, DirtyResources = 4u };

#include "fold_helpers.inc"

  struct Context {
    static constexpr uint32_t kAttDepth = 4u, kAttStencil = 5u;
    struct AttSlot { attopt::SlotInput in; attopt::SlotDecision d; bool used = false; };
    struct HeldCopy {
      Rc<MtlTexture>       dst;
      MtlSubresourceLayers dstSub = { }, srcSub = { };
      MtlOrigin            dstOff = { }, srcOff = { };
      MtlSize              extent = { };
    };
    struct PendingPass {
      MtlRenderTargets targets;
      bool active = false, pending = false;
      std::array<bool, 4> clearColor = { };
      std::array<MtlClearValue, 4> clearValues = { };
      bool clearDepth = false, clearStencil = false;
      float depthClear = 1.f; uint32_t stencilClear = 0u;
      obj_handle_t encoder = 0u;
      uint64_t encodedDraws = 0u;
      bool dsUsed = false;
      std::array<AttSlot, 6> att = { };
      std::array<Rc<MtlTexture>, 4> resolveTo;
      Rc<MtlTexture> resolveDs;
      uint8_t  resolveDsFilter = 0u;
      HeldCopy resolveDsCopy;
      uint64_t epoch = 0u;
      std::array<uint32_t, 2> sampledSlots = { };
      uint8_t  writtenMask = 0u, discardMask = 0u;
      bool     discardDs = false;
      uint32_t openCauses = 0u;
      rstats::CopySpan openCopies;
      std::vector<int> rectClears;
    };

    PendingPass m_pass, m_visit;
    struct { std::array<Rc<MtlTextureView>, 16> textures; uint32_t dirtyTextures = 0u; } m_bindings[2];
    bool m_foldDepthResolve = true, m_dropUnusedDs = true, m_keepPassOverVisit = true, m_attOpt = true;
    bool m_visitPending = false, m_completePending = false, m_argTablesBound = false;
    bool m_vtxCheck = false, m_prefixWork = false, m_attTraceOn = false;
    static constexpr uint32_t kFfTextureStages = 8u;
    Rc<MtlShaderFunction> m_vs { new MtlShaderFunction() }, m_fs { new MtlShaderFunction() };
    uint64_t m_attEpoch = 0u, m_currentSerial = 1u, m_vtxEpoch = 1u;
    uint32_t m_visitFeedback = 0u, m_passFeedbackLoop = 0u, m_visitCauses = 0u, m_dirty = 0u, m_attFrame = 100u;
    uint32_t m_attTraceBudget = 0u;
    bool m_frameBoundaryFlush = false;
    rstats::SplitWatch m_split;
    uint64_t m_rs[rstats::Count] = { };
    std::vector<int> m_activeOcclusion, m_psoPatches;
    std::vector<Rc<MtlTexture>> m_keepAlive;
    Handle m_cmdbuf, m_visBuffer, m_canaryBuffer;
    struct { bool scissorEmpty = false; } m_viewport;
    struct { void reset() { } } m_cmdChunk;

    PassRules rules;
    std::vector<WMTRenderPassInfo> passes;
    std::vector<uint64_t>          passDraws;

    bool chunkHasNoWork() const { return true; }
    void ensureCommandBuffer() { }
    bool createPassEncoder(bool early) { return createPassEncoder(early, false); }
    void flushCmdChunk() { }
    void closePass() { closePass(rstats::Cause::None); }
    bool resolveVisit() { std::abort(); }
    void attRestore(MtlTexture*, rstore::Reason, MtlAspectMask) { std::abort(); }
    void attRead(const MtlTexture*, rstore::Reason, MtlAspectMask = 0u) { }
    void attWrite(MtlTexture* t, rstore::Reason) {
      t->attColor.content = t->attDepth.content = t->attStencil.content = attopt::Content::Defined;
    }
    uint64_t canarySlot(const char*) { return ~0ull; }
    void emitProducerBarrier(obj_handle_t, uint64_t, uint64_t = 0u) { }
    void endEncoder(obj_handle_t e, uint64_t after) {
      emitProducerBarrier(e, after);
      MTLCommandEncoder_endEncoding(e);
      NSObject_release(e);
    }
    void completeCarry() { m_completePending = false; m_currentSerial++; g_foldLog += "S "; }
    obj_handle_t newRenderEncoder(obj_handle_t, WMTRenderPassInfo* info) {
      if (!m_pass.active)
        rules.sampled.clear();   // a resolve's own pass draws nothing
      if (const char* error = rules.validateRenderPassInfo(*info)) {
        g_fail++;
        std::printf("FAIL render pass %zu %s, events: %s\n", passes.size(), error, g_foldLog.c_str());
      }
      passes.push_back(*info);
      passDraws.push_back(m_pass.active ? m_pass.encodedDraws : 0u);
      g_foldLog += "P ";
      return 7u;
    }
    template<typename F> void encodeDirect(F&& encode) { encode(m_cmdbuf.handle()); }
    void materializePass() {
      if (m_pass.active)
        return;
      m_pass.active = true;
      m_pass.pending = m_pass.dsUsed = m_pass.discardDs = false;
      m_pass.encodedDraws = 0u;
      m_pass.writtenMask = m_pass.discardMask = 0u;
      m_pass.epoch = ++m_attEpoch;
      m_pass.sampledSlots = { };
      m_pass.openCauses = m_split.causes();
      rules.sampled.clear();
    }

#include "held_work_off.inc"
#include "fold.inc"

    bool writesStencil = true;
    void draw(bool usesDs = true) {
      prepareDraw();
      noteShaderSlots(m_pass.targets.color[0]->image->info().sampleCount);
      for (const auto& w : m_fs->abWords) {
        if (w.kind == MtlShaderFunction::AbWordKind::Texture && m_bindings[1].textures[w.reg])
          rules.sampled.insert(m_bindings[1].textures[w.reg]->image->texture.tex);
      }
      m_pass.encodedDraws++;
      m_pass.writtenMask |= uint8_t(1u | (usesDs ? (1u << kAttDepth) | (writesStencil ? 1u << kAttStencil : 0u) : 0u));
      m_pass.dsUsed |= usesDs;
    }
  };

  static int g_checks = 0;
#define FOLD_CHECK(c) do { g_checks++; if (!(c)) { g_fail++; \
  std::printf("FAIL %s:%d %s (%s, events: %s)\n", __FILE__, __LINE__, #c, what, g_foldLog.c_str()); } } while (0)

  // An MSAA scene as the front end records it, and the 1x targets it resolves to. viaImage: the GPUs
  // that resolve through a resolve image and copy from there (MtlPfvImages::resolveViaImage).
  struct Scene {
    enum Tex : obj_handle_t { Color = 1u, Ds, DstColor, DstDs, ImgColor, ImgDs, OtherDs, Other,
               Prepass, Shadow, ShadowDs };
    Context ctx;
    bool viaImage;
    std::array<Rc<MtlTextureView>, 12> views;

    Scene(bool fold, bool viaImage_) : viaImage(viaImage_) {
      ctx.m_foldDepthResolve = fold;
      for (obj_handle_t t = Color; t <= ShadowDs; t++) {
        const bool ds = t == Ds || t == DstDs || t == ImgDs || t == OtherDs || t == ShadowDs;
        auto image = Rc<MtlTexture>(new MtlTexture());
        image->texture.tex   = t;
        image->format        = ds ? MtlFormat::Depth32Float_Stencil8 : MtlFormat::BGRA8Unorm;
        image->m_info.format = image->format;
        image->m_info.extent = { 1920u, 1080u, 1u };
        image->m_info.sampleCount = t <= Ds ? 4u : 1u;
        views[t] = Rc<MtlTextureView>(new MtlTextureView());
        views[t]->image      = image;
        views[t]->key.format = image->format;
        views[t]->owned.h    = t;
      }
      readSlot(3u);
      reset();
    }
    const Rc<MtlTexture>& image(obj_handle_t t) const { return views[t]->image; }
    // The slot the pixel shader of the next draws samples.
    void readSlot(uint8_t slot) {
      ctx.m_fs->abWords = { { MtlShaderFunction::AbWordKind::Sampler, 3u }, { MtlShaderFunction::AbWordKind::Texture, slot } };
    }
    void bind(obj_handle_t t, uint32_t slot = 3u) {
      ctx.bindTexture(MtlStageFragment, slot, t ? Rc<MtlTextureView>(views[t]) : Rc<MtlTextureView>());
    }
    void reset() { ctx.passes.clear(); ctx.passDraws.clear(); g_foldLog.clear(); }

    MtlRenderTargets targets(obj_handle_t color, obj_handle_t ds) const {
      MtlRenderTargets t;
      if (color) t.color[0] = views[color];
      if (ds)    t.depthStencil = views[ds];
      return t;
    }
    void begin(uint32_t draws = 2u) {
      ctx.bindRenderTargets(targets(Color, Ds), 0u);
      ctx.clearRenderTarget(views[Color], MtlAspectColor, MtlClearValue(), 0u);
      ctx.clearRenderTarget(views[Ds], MtlAspectDepth | MtlAspectStencil, MtlClearValue(), 0u);
      for (uint32_t i = 0u; i < draws; i++)
        ctx.draw();
    }
    void resolve(obj_handle_t dst, obj_handle_t img, obj_handle_t src) {
      MtlResolveRegion region;
      region.extent = image(src)->info().extent;
      ctx.resolveTexture(image(viaImage ? img : dst), image(src), region, image(src)->format,
        MtlResolveMode::Average);
      if (viaImage)
        ctx.copyTexture(image(dst), region.dstSubresource, region.dstOffset,
                        image(img), region.srcSubresource, region.srcOffset, region.extent);
    }
    void resolveDs()    { resolve(DstDs, ImgDs, Ds); }
    void resolveColor() { resolve(DstColor, ImgColor, Color); }
    void end() { ctx.bindRenderTargets(targets(Other, 0u), 0u); ctx.draw(false); ctx.closePass(); }
    void frame() { begin(); resolveDs(); resolveColor(); end(); }

    obj_handle_t dsTarget() const    { return viaImage ? ImgDs : DstDs; }
    obj_handle_t colorTarget() const { return viaImage ? ImgColor : DstColor; }
    uint32_t msaaPasses() const {
      uint32_t n = 0u;
      for (const auto& p : ctx.passes)
        n += p.colors[0].texture == Color || p.depth.texture == Ds;
      return n;
    }
    // Attachments with 4 samples a pixel that some pass loads from memory.
    uint32_t msaaLoads() const {
      uint32_t n = 0u;
      for (const auto& p : ctx.passes)
        n += (p.colors[0].texture == Color && p.colors[0].load_action == WMTLoadActionLoad)
           + (p.depth.texture == Ds && p.depth.load_action == WMTLoadActionLoad)
           + (p.stencil.texture == Ds && p.stencil.load_action == WMTLoadActionLoad);
      return n;
    }
    static bool resolvesDs(const WMTRenderPassInfo& p, obj_handle_t to) {
      const auto resolves = [] (WMTStoreAction a) {
        return a == WMTStoreActionMultisampleResolve || a == WMTStoreActionStoreAndMultisampleResolve;
      };
      return p.depth.texture == Ds && p.stencil.texture == Ds
          && p.ds_resolve.depth_texture == to && p.ds_resolve.stencil_texture == to
          && resolves(p.depth.store_action) && resolves(p.stencil.store_action);
    }
  };

  static void testSequence(bool viaImage) {
    const char* what = viaImage ? "via resolve image" : "direct";
    Scene s(true, viaImage);
    s.frame();
    const auto& p = s.ctx.passes;
    FOLD_CHECK(p.size() == 2u && s.msaaPasses() == 1u && s.msaaLoads() == 0u);
    FOLD_CHECK(Scene::resolvesDs(p[0], s.dsTarget()));
    FOLD_CHECK(p[0].colors[0].resolve_texture == s.colorTarget());
    // The scene goes on using its samples after the resolves: they are stored too.
    FOLD_CHECK(p[0].colors[0].store_action == WMTStoreActionStoreAndMultisampleResolve);
    FOLD_CHECK(p[0].depth.store_action == WMTStoreActionStoreAndMultisampleResolve);
    FOLD_CHECK(p[0].stencil.store_action == WMTStoreActionStoreAndMultisampleResolve);
    FOLD_CHECK(s.ctx.m_rs[rstats::ResolveFolded] >= 2u);
    FOLD_CHECK(g_foldLog == (viaImage ? "P C6>4 C5>3 P " : "P P "));
    const auto& kept = s.ctx.m_keepAlive;
    FOLD_CHECK(std::count(kept.begin(), kept.end(), s.image(s.dsTarget())) == 1);
    FOLD_CHECK(s.image(s.dsTarget())->vtxEpoch == s.ctx.m_vtxEpoch);

    // Control, the field off: the depth-stencil resolve ends the pass.
    Scene off(false, viaImage);
    off.frame();
    FOLD_CHECK(off.ctx.passes.size() == 4u && off.msaaPasses() == 3u && off.msaaLoads() == 3u);
    FOLD_CHECK(!Scene::resolvesDs(off.ctx.passes[0], off.dsTarget()));
    FOLD_CHECK(Scene::resolvesDs(off.ctx.passes[1], off.dsTarget()));
    FOLD_CHECK(g_foldLog == (viaImage ? "P P C6>4 P C5>3 P " : "P P P P "));
  }

  // Whatever follows the depth-stencil resolve ends the sealed pass and isn't in what it resolved.
  static void testSealed(bool viaImage) {
    enum After { Draw, OtherTargets, ClearDs, ClearInPass, SecondResolve, Transfer };
    const char* names[] = { "draw", "other targets", "clear", "clear in pass", "second resolve", "transfer" };
    for (After after : { Draw, OtherTargets, ClearDs, ClearInPass, SecondResolve, Transfer }) {
      const char* what = names[after];
      Scene s(true, viaImage);
      auto& c = s.ctx;
      s.begin();
      s.resolveDs();
      FOLD_CHECK(c.m_pass.active && c.m_pass.resolveDs && c.passes.empty() && g_foldLog.empty());
      switch (after) {
        case Draw:          c.draw(); break;
        case OtherTargets:  c.bindRenderTargets(s.targets(Scene::Other, 0u), 0u); break;
        case ClearDs:       c.clearRenderTarget(s.views[Scene::Ds], MtlAspectDepth, MtlClearValue(), 0u); break;
        case ClearInPass:
          FOLD_CHECK(!c.clearDepthStencilInPass(s.views[Scene::Ds], WMTViewport(), WMTScissorRect(), true, false, 0u, 1.f));
          c.closePass();
          break;
        case SecondResolve: s.resolveDs(); break;
        case Transfer:      c.prepareDirectEncode(prof::CntPassCloseXfer, rstats::Cause::XferTexture); break;
      }
      FOLD_CHECK(!c.m_visitPending && !c.m_pass.resolveDs && !c.m_pass.resolveDsCopy.dst);
      FOLD_CHECK(!c.passes.empty());
      if (c.passes.empty())
        continue;
      FOLD_CHECK(Scene::resolvesDs(c.passes[0], s.dsTarget()));
      FOLD_CHECK(c.passDraws[0] == 2u && !c.passes[0].colors[0].resolve_texture);
      // (a cleared depth needn't be stored, but its stencil does)
      FOLD_CHECK(c.passes[0].depth.store_action == WMTStoreActionStoreAndMultisampleResolve);
      FOLD_CHECK(g_foldLog.rfind(viaImage ? "P C6>4 " : "P ", 0u) == 0u);
      if (after == Draw) {
        // The later draw is in the colour result only.
        s.resolveColor();
        FOLD_CHECK(c.passes.size() == 2u && c.passDraws[1] == 1u);
        FOLD_CHECK(c.passes.size() == 2u && c.passes[1].colors[0].resolve_texture == s.colorTarget() && !c.passes[1].ds_resolve.depth_texture);
      }
      if (after == SecondResolve)
        FOLD_CHECK(c.passes.size() == 2u && Scene::resolvesDs(c.passes[1], s.dsTarget()) && s.msaaLoads() == 2u);
    }
  }

  // What the fold must leave to a pass of its own, as before.
  static void testDirect() {
    enum Why { Bound, BoundInPass, UnboundInPass, UnboundInVisit, UnboundBefore, NotThePass, SmallerColor, LargerDst, DebugOff, Encoded };
    const char* names[] = { "bound", "bound in the pass", "unbound in the pass", "unbound in a drawing visit inside the pass", "unbound before the pass",
      "another depth-stencil", "smaller colour target", "larger destination", "attachment optimization off", "encoder open" };
    for (Why why : { Bound, BoundInPass, UnboundInPass, UnboundInVisit, UnboundBefore, NotThePass, SmallerColor, LargerDst, DebugOff, Encoded }) {
      const char* what = names[why];
      Scene s(true, false);
      auto& c = s.ctx;
      const auto bind = [&] (bool on) { s.bind(on ? Scene::DstDs : 0u); };
      if (why == Bound || why == UnboundInPass || why == UnboundInVisit || why == UnboundBefore) {
        c.bindRenderTargets(s.targets(Scene::Other, 0u), 0u);
        c.draw(false);
        bind(true);
        c.closePass();
        s.reset();
      }
      if (why == UnboundBefore) bind(false);
      if (why == SmallerColor)  s.image(Scene::Color)->m_info.extent.width = 1280u;
      if (why == LargerDst)     s.image(Scene::DstDs)->m_info.extent.width = 2048u;
      s.begin();
      if (why == BoundInPass)   { bind(true); c.draw(); bind(false); }
      if (why == UnboundInPass) bind(false);
      if (why == UnboundInVisit) {   // the visit's pass is the current one, and the scene's comes back after it
        const uint64_t scene = c.m_pass.epoch;
        c.m_pass.epoch = ++c.m_attEpoch;
        bind(false);
        c.m_pass.epoch = scene;
      }
      if (why == NotThePass)    s.image(Scene::OtherDs)->m_info.sampleCount = 4u;
      if (why == Encoded)       c.createPassEncoder(true);
      if (why == DebugOff)      d9mtdbg::g_flags = d9mtdbg::NoAttachOpt;
      if (why == NotThePass) s.resolve(Scene::DstDs, 0u, Scene::OtherDs);
      else                   s.resolveDs();
      d9mtdbg::g_flags = 0u;
      if (why == UnboundBefore) {
        FOLD_CHECK(c.m_pass.active && c.m_pass.resolveDs && c.passes.empty());
        continue;
      }
      FOLD_CHECK(!c.m_pass.active && c.passes.size() == 2u);
      if (c.passes.size() != 2u)
        continue;
      FOLD_CHECK(!c.passes[0].ds_resolve.depth_texture && c.passes[1].ds_resolve.depth_texture);
      FOLD_CHECK(c.passes[1].depth.load_action == WMTLoadActionLoad);
    }
  }

  // The scene with both resolves, single-sampled draws into their results, a composite over the MSAA
  // colour that samples the resolved one, a second colour resolve into it, then more draws over the
  // MSAA targets: PassRules holds whatever folds.
  static void testComposite() {
    enum Binding { StaysBound, UnboundInPass, Inherited };
    const char* names[] = { "stays bound", "unbound in the pass", "inherited, unbound in the pass" };
    for (bool viaImage : { false, true })
    for (bool sceneEncoded : { false, true })
    for (bool compositeEncoded : { false, true })
    for (Binding binding : { StaysBound, UnboundInPass, Inherited }) {
      const std::string name = str::format(names[binding], viaImage ? ", via resolve image" : ", direct",
        sceneEncoded ? ", scene encoded early" : "", compositeEncoded ? ", composite encoded early" : "");
      const char* what = name.c_str();
      Scene s(true, viaImage);
      auto& c = s.ctx;
      c.writesStencil = false;
      s.begin();
      if (sceneEncoded) c.createPassEncoder(true);
      s.resolveDs();
      s.resolveColor();
      c.bindRenderTargets(s.targets(Scene::DstColor, Scene::DstDs), 0u);
      c.draw();
      if (binding == Inherited) {
        c.bindRenderTargets(s.targets(Scene::Other, 0u), 0u);
        s.bind(Scene::DstColor);
        c.draw(false);
      }
      c.bindRenderTargets(s.targets(Scene::Color, Scene::Ds), 0u);
      if (binding != Inherited) s.bind(Scene::DstColor);
      c.draw(false);
      if (binding != StaysBound) s.bind(0u);
      if (compositeEncoded) c.createPassEncoder(true);
      const size_t composite = c.passes.size() - (compositeEncoded ? 1u : 0u);
      s.resolveColor();
      c.bindRenderTargets(s.targets(Scene::Color, Scene::Ds), 0u);
      c.draw();
      c.closePass();
      FOLD_CHECK(c.passes[composite].colors[0].texture == Scene::Color);
      FOLD_CHECK(c.passes[composite].colors[0].resolve_texture
        == (viaImage && !compositeEncoded ? Scene::ImgColor : 0u));
    }
  }

  // SWTOR's MSAA frame, its second time round: shadow map, depth prepass resolved to a texture,
  // opaque geometry with both resolves, transparent geometry on their results, the composite that
  // samples the resolved colour and is resolved into it again, then the UI over the MSAA targets,
  // whose depth-stencil is discarded at Present. No draw writes stencil.
  static void testFrame() {
    for (bool viaImage : { false, true }) {
      const char* what = viaImage ? "frame, via resolve image" : "frame, direct";
      Scene s(true, viaImage);
      auto& c = s.ctx;
      c.writesStencil = false;
      const MtlAspectMask depth = MtlAspectDepth, stencil = MtlAspectStencil;
      for (int frame = 0; frame < 2; frame++) {
        s.reset();
        s.readSlot(0u);
        c.bindRenderTargets(s.targets(Scene::Shadow, Scene::ShadowDs), 0u);
        c.clearRenderTarget(s.views[Scene::ShadowDs], depth | stencil, MtlClearValue(), 0u);
        c.draw();
        c.bindRenderTargets(s.targets(Scene::Color, Scene::Ds), 0u);
        c.clearRenderTarget(s.views[Scene::Color], MtlAspectColor, MtlClearValue(), 0u);
        c.clearRenderTarget(s.views[Scene::Ds], depth | stencil, MtlClearValue(), 0u);
        c.draw();
        s.resolve(Scene::Prepass, Scene::ImgColor, Scene::Color);
        c.clearRenderTarget(s.views[Scene::Color], MtlAspectColor, MtlClearValue(), 0u);
        s.bind(0u, 3u);
        c.draw();
        s.bind(Scene::Prepass, 4u);   // and nothing binds slot 4 again until the next frame
        s.readSlot(4u);
        c.draw();
        s.resolveDs();
        s.resolveColor();
        c.bindRenderTargets(s.targets(Scene::DstColor, Scene::DstDs), 0u);
        c.draw();
        c.bindRenderTargets(s.targets(Scene::Color, Scene::Ds), 0u);
        s.bind(Scene::DstColor, 3u);
        s.readSlot(3u);
        c.draw(false);
        s.resolveColor();
        s.readSlot(0u);
        c.draw();
        c.discardImage(s.image(Scene::Ds));
        c.closePass();
      }
      const auto& p = c.passes;
      const size_t ui = viaImage ? 5u : 6u;
      FOLD_CHECK(p.size() == ui + 1u);
      if (p.size() != ui + 1u)
        continue;
      FOLD_CHECK(p[0].depth.texture == Scene::ShadowDs);
      FOLD_CHECK(p[1].colors[0].resolve_texture == (viaImage ? Scene::ImgColor : Scene::Prepass));
      FOLD_CHECK(p[1].depth.load_action == WMTLoadActionClear && p[1].depth.store_action == WMTStoreActionStore);
      FOLD_CHECK(p[2].colors[0].resolve_texture == s.colorTarget() && Scene::resolvesDs(p[2], s.dsTarget()));
      FOLD_CHECK(p[2].depth.load_action == WMTLoadActionLoad && p[2].stencil.load_action == WMTLoadActionClear);
      FOLD_CHECK(p[2].depth.store_action == WMTStoreActionStoreAndMultisampleResolve);
      FOLD_CHECK(p[2].stencil.store_action == WMTStoreActionStoreAndMultisampleResolve);
      FOLD_CHECK(p[3].colors[0].texture == Scene::DstColor && p[3].depth.texture == Scene::DstDs);
      FOLD_CHECK(p[4].colors[0].texture == Scene::Color && !p[4].depth.texture);
      FOLD_CHECK(p[4].colors[0].resolve_texture == (viaImage ? Scene::ImgColor : 0u));
      FOLD_CHECK(p[ui - 1u].colors[0].resolve_texture == s.colorTarget());
      FOLD_CHECK(p[ui - 1u].colors[0].store_action == WMTStoreActionStoreAndMultisampleResolve);
      FOLD_CHECK(p[ui].colors[0].load_action == WMTLoadActionLoad && p[ui].depth.load_action == WMTLoadActionLoad);
      FOLD_CHECK(p[ui].depth.store_action == WMTStoreActionDontCare);
    }
  }

  // A texture an earlier pass left in a slot this pass's shaders don't read doesn't stop the folds.
  static void testStaleBinding() {
    const char* what = "stale binding";
    for (Scene::Tex dst : { Scene::DstColor, Scene::DstDs }) {
      Scene s(true, false);
      s.ctx.bindRenderTargets(s.targets(Scene::Other, 0u), 0u);
      s.bind(dst);
      s.ctx.draw(false);
      s.ctx.closePass();
      s.reset();
      s.readSlot(4u);
      s.frame();
      FOLD_CHECK(s.ctx.passes.size() == 2u && s.msaaLoads() == 0u);
    }
  }

  static void testDetails() {
    const char* what = "carried flush";
    { // The held copy is part of the submission the carried flush completes.
      Scene s(true, true);
      s.begin();
      s.ctx.m_completePending = true;
      s.resolveDs();
      s.resolveColor();
      FOLD_CHECK(g_foldLog == "P C6>4 S C5>3 ");
    }
    what = "stencil only cleared";   // the pass needn't store it, but does as the depth's
    { Scene s(true, false);
      s.ctx.writesStencil = false;
      s.frame();
      const auto& p = s.ctx.passes[0];
      FOLD_CHECK(Scene::resolvesDs(p, Scene::DstDs));
      FOLD_CHECK(p.depth.store_action == WMTStoreActionStoreAndMultisampleResolve);
      FOLD_CHECK(p.stencil.store_action == WMTStoreActionStoreAndMultisampleResolve);
      FOLD_CHECK(s.image(Scene::Ds)->attStencil.content == attopt::Content::Cleared);
    }
    what = "discarded after the resolve";
    { Scene s(true, false);
      s.begin();
      s.resolveDs();
      s.ctx.discardImage(s.image(Scene::Ds));
      s.resolveColor();
      const auto& p = s.ctx.passes;
      FOLD_CHECK(p.size() == 1u && Scene::resolvesDs(p[0], Scene::DstDs));
      FOLD_CHECK(!p.empty() && p[0].depth.store_action == WMTStoreActionMultisampleResolve);
      FOLD_CHECK(!p.empty() && p[0].stencil.store_action == WMTStoreActionMultisampleResolve);
    }
    what = "depth-stencil unused by the draws";
    { Scene s(true, false);
      s.ctx.bindRenderTargets(s.targets(Scene::Color, Scene::Ds), 0u);
      s.ctx.draw(false);
      s.resolveDs();
      s.resolveColor();
      const auto& p = s.ctx.passes;
      FOLD_CHECK(p.size() == 1u && Scene::resolvesDs(p[0], Scene::DstDs));
      FOLD_CHECK(!p.empty() && p[0].depth.load_action == WMTLoadActionLoad);
    }
    what = "neither drawn nor cleared";
    { Scene s(true, false);
      s.image(Scene::Color)->attColor.content = attopt::Content::Lazy;
      for (auto* a : { &s.image(Scene::Ds)->attDepth, &s.image(Scene::Ds)->attStencil })
        a->content = attopt::Content::Lazy;
      s.ctx.bindRenderTargets(s.targets(Scene::Color, Scene::Ds), 0u);
      s.ctx.materializePass();
      s.resolveDs();
      s.ctx.closePass();
      const auto& p = s.ctx.passes;
      FOLD_CHECK(p.size() == 1u && Scene::resolvesDs(p[0], Scene::DstDs));
      FOLD_CHECK(s.image(Scene::DstDs)->attDepth.content == attopt::Content::Defined);
    }
    what = "cleared, not drawn";
    { Scene s(true, false);
      s.begin(0u);
      s.ctx.materializePass();
      s.resolveDs();
      s.resolveColor();
      const auto& p = s.ctx.passes;
      FOLD_CHECK(p.size() == 1u && Scene::resolvesDs(p[0], Scene::DstDs));
      FOLD_CHECK(!p.empty() && p[0].depth.load_action == WMTLoadActionClear);
    }
  }

  // What the clears and the folded resolves count (D9MT_PROFILE's CAUSE line).
  static void testCauses() {
    using rstats::Cause;
    const char* what = "causes";
    Scene s(true, false);
    auto& c = s.ctx;
    auto* rs = c.m_rs;
    const auto closed = [&] (Cause i) { return rs[rstats::CauseClosed + uint32_t(i)]; };
    const auto splits = [&] (uint32_t i) { return rs[rstats::CauseSplits + i]; };
    const auto shape  = [&] (uint32_t i) { return rs[rstats::ClearShapes + i]; };
    s.image(Scene::Ds)->m_info.usage |= MtlTextureUsageShaderRead;
    c.m_dropUnusedDs = false;
    s.begin();
    FOLD_CHECK(shape(0u) == 1u && shape(rstats::ShapeDs | rstats::ShapeSampled) == 1u);

    // One clear, then a draw: the pass loads the other attachment again.
    c.clearRenderTarget(s.views[Scene::Color], MtlAspectColor, MtlClearValue(), 0u);
    FOLD_CHECK(shape(rstats::ShapeOpen) == 1u && closed(Cause::ClearColor) == 1u && !rs[rstats::Splits]);
    c.draw();
    // Colour, then depth without stencil: two causes. (The pass that ends here is the first split.)
    c.clearRenderTarget(s.views[Scene::Ds], MtlAspectDepth, MtlClearValue(), 0u);
    c.clearRenderTarget(s.views[Scene::Color], MtlAspectColor, MtlClearValue(), 0u);
    FOLD_CHECK(shape(rstats::ShapeDs | rstats::ShapeSampled | rstats::ShapeOpen) == 1u && shape(0u) == 2u);
    FOLD_CHECK(closed(Cause::ClearDs) == 1u && splits(uint32_t(Cause::ClearColor)) == 1u);
    c.draw();
    // A clear nothing draws after needs no encoder: it closes no pass and splits none.
    c.clearRenderTarget(s.views[Scene::Color], MtlAspectColor, MtlClearValue(), 0u);
    FOLD_CHECK(splits(rstats::MixedClear) == 1u);
    c.bindRenderTargets(s.targets(Scene::Other, 0u), 0u);
    FOLD_CHECK(rs[rstats::ClearsPending] == 1u && rs[rstats::PassesSkipped] == 1u && closed(Cause::None) == 0u);
    FOLD_CHECK(rs[rstats::Splits] == 2u && rs[rstats::SplitsClear] == 2u);

    // A clear folded into a visit falls after the open pass, not into it.
    c.draw(false);
    c.closePass();
    c.draw(false);
    c.bindRenderTargets(s.targets(Scene::DstColor, 0u), 0u);
    FOLD_CHECK(c.m_visitPending && c.m_pass.active);
    c.clearRenderTarget(s.views[Scene::DstColor], MtlAspectColor, MtlClearValue(), 0u);
    FOLD_CHECK(!c.m_split.causes() && shape(0u) == 3u);
    c.realizeVisit();
    FOLD_CHECK(c.m_split.causes() == rstats::causeBit(Cause::ClearColor));
    c.draw(false);

    s.begin();
    const uint64_t folds = closed(Cause::FoldedResolve);
    s.resolveColor();
    FOLD_CHECK(closed(Cause::FoldedResolve) == folds + 1u && rs[rstats::CauseSeen + uint32_t(Cause::FoldedResolve)] == 1u);
    c.draw();
    c.closePass();
    FOLD_CHECK(splits(uint32_t(Cause::FoldedResolve)) == 1u);

    uint64_t n = 0u, b = 0u;
    for (uint32_t i = 0u; i < rstats::CauseBuckets; i++) {
      n += splits(i);
      b += rs[rstats::CauseSplitBytes + i];
    }
    FOLD_CHECK(n == rs[rstats::Splits] && b == rs[rstats::SplitBytes] && b);
  }

  static void test() {
    for (bool viaImage : { false, true }) {
      testSequence(viaImage);
      testSealed(viaImage);
    }
    testDirect();
    testComposite();
    testFrame();
    testStaleBinding();
    testDetails();
    std::printf("resolve fold: %d checks\n", g_checks);
  }

}
