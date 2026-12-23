#include "mtl_context_impl.h"
#include "../util/util_bit.h"
#include "../util/util_time.h"
#include "../util/util_string.h"
#include "../util/util_d9mt_debug.h"

#include <algorithm>
#include <cstring>

#include "../util/log/log.h"

#include "mtl_profiler.h"
#include "mtl_texture_kind.h"
#include "mtl_fill_mode.h"

#include "mtl_blit_metallib.h"

#include "../d3d9/d3d9_caps.h"

#include <mutex>

namespace dxvk::backend {

  namespace {

    /* A shader's sampler had a texture of another kind than it declares (a game's binding, e.g.
     * a 2D texture at a dcl_cube sampler): it is bound as the null texture of the declared kind.
     * The line describes the bound texture from its image's creation info (size, mip levels and
     * Metal pixel format; the D3D9 format isn't kept in the back end), and only describes it: the
     * view is neither read nor bound here. One line per shader, sampler, bound kind and bound
     * texture's description, at most 16 (cold: only reached on a mismatch). */
    __attribute__((noinline, cold)) void noteTextureKindMismatch(
        const MtlShaderFunction& fn, uint32_t reg, uint8_t dim, const MtlTextureViewImpl& tv) {
      struct Seen {
        uint64_t    key;
        MtlImageInfo info;
      };
      static std::mutex s_mutex;
      static std::array<Seen, 16> s_seen = { };
      static uint32_t s_count = 0u;

      const uint8_t bound = tv.kind;
      const MtlImageInfo info = tv.image != nullptr ? tv.image->info() : MtlImageInfo();
      uint64_t sha = 0u;
      std::memcpy(&sha, fn.stateId.sha, sizeof(sha));
      const uint64_t key = sha ^ (uint64_t(fn.stage == MtlShaderStage::Fragment) << 63)
        ^ (uint64_t(reg) << 40) ^ (uint64_t(bound) << 48);

      std::lock_guard lock(s_mutex);
      if (s_count >= s_seen.size())
        return;
      for (uint32_t i = 0u; i < s_count; i++) {
        const MtlImageInfo& s = s_seen[i].info;
        if (s_seen[i].key == key && s.format == info.format && s.mipLevels == info.mipLevels
         && s.extent.width == info.extent.width && s.extent.height == info.extent.height
         && s.extent.depth == info.extent.depth)
          return;
      }
      s_seen[s_count++] = { key, info };

      static const char digits[] = "0123456789abcdef";
      std::string hex;
      for (uint32_t i = 0u; i < 8u; i++) {
        hex += digits[fn.stateId.sha[i] >> 4u];
        hex += digits[fn.stateId.sha[i] & 15u];
      }
      std::string size = str::format(info.extent.width, "x", info.extent.height);
      if (info.type == MtlImageType::e3D)
        size += str::format("x", info.extent.depth);
      Logger::warn(str::format("D9MT: texture kind mismatch: ",
        fn.stage == MtlShaderStage::Fragment ? "ps" : "vs", " ", hex, " sampler s", reg,
        " declares ", texkind::name(dim), ", a ", texkind::name(bound), " texture (", size, ", ",
        info.mipLevels, info.mipLevels == 1u ? " level, " : " levels, ",
        rstore::formatName(uint32_t(info.format)), ") is bound: bound as the null ",
        texkind::name(dim), " texture instead",
        s_count == s_seen.size() ? " (further mismatches not logged)" : ""));
    }

    WMTAttributeFormat attributeFormat(MtlFormat f) {
      switch (f) {
        case MtlFormat::R32Float:     return WMTAttributeFormatFloat;
        case MtlFormat::RG32Float:    return WMTAttributeFormatFloat2;
        case MtlFormat::RGB32Float:   return WMTAttributeFormatFloat3;
        case MtlFormat::RGBA32Float:  return WMTAttributeFormatFloat4;
        case MtlFormat::RGBA8Unorm:   return WMTAttributeFormatUChar4Normalized;
        case MtlFormat::BGRA8Unorm:   return WMTAttributeFormatUChar4Normalized_BGRA;
        case MtlFormat::RGBA8Snorm:   return WMTAttributeFormatChar4Normalized;
        case MtlFormat::RG16Float:    return WMTAttributeFormatHalf2;
        case MtlFormat::RGBA16Float:  return WMTAttributeFormatHalf4;
        case MtlFormat::R16Float:     return WMTAttributeFormatHalf;
        case MtlFormat::RGBA16Snorm:  return WMTAttributeFormatShort4Normalized;
        case MtlFormat::RGBA16Unorm:  return WMTAttributeFormatUShort4Normalized;
        case MtlFormat::RG16Snorm:    return WMTAttributeFormatShort2Normalized;
        case MtlFormat::RG16Unorm:    return WMTAttributeFormatUShort2Normalized;
        case MtlFormat::RGB10A2Unorm: return WMTAttributeFormatUInt1010102Normalized;
        case MtlFormat::RGBA8Uint:    return WMTAttributeFormatUChar4;
        case MtlFormat::RG16Sint:     return WMTAttributeFormatShort2;
        case MtlFormat::RGBA16Sint:   return WMTAttributeFormatShort4;
        case MtlFormat::RGB10A2Uint:  return WMTAttributeFormatUInt1010102Normalized;
        case MtlFormat::RGB10A2Snorm_Vtx: return WMTAttributeFormatInt1010102Normalized;
        default:                      return WMTAttributeFormatFloat4;
      }
    }

  }

  MtlGpuQueryStatus MtlBackendQuery::getData(MtlQueryData& out) {
    if (tracker && serial && !tracker->isComplete(serial))
      return MtlGpuQueryStatus::Pending;

    out = MtlQueryData{};
    if (type == MtlQueryType::Occlusion) {
      uint64_t samples = 0u;
      if (visCpu) {
        for (uint64_t off : slots)
          samples += *reinterpret_cast<const volatile uint64_t*>(
            reinterpret_cast<const char*>(visCpu) + off);
      }
      out.occlusion.samplesPassed = samples;
      if (d9mtTrace())
        Logger::info(str::format("OCC result q=", (void*)this, " segments=", slots.size(),
          " samples=", samples));
    } else
      out.timestamp.time = serial;
    return MtlGpuQueryStatus::Available;
  }

  void MtlBackendQuery::waitData() {
    if (tracker && serial)
      tracker->waitFor(serial);
  }

  MtlGpuEventStatus MtlBackendEvent::test() {
    if (tracker && serial && !tracker->isComplete(serial))
      return MtlGpuEventStatus::Pending;
    return MtlGpuEventStatus::Signaled;
  }

  bool MtlContextImpl::resolvePso() {
    // The state cache's validator (mtl_pso_key.h) checks recorded buffer
    // indices against these: streams at kVertexBufferBaseIndex + 0..15, the
    // null stream (D3D9DeviceEx::NullStreamIdx = caps::MaxStreams) after.
    static_assert(kVertexBufferBaseIndex == kPsoFirstVertexBuffer
               && kPsoLastVertexBuffer == kVertexBufferBaseIndex + caps::MaxStreams,
      "update kPsoFirst/LastVertexBuffer (and kPsoKeyMappingVersion)");

    prof::Scope profScope(prof::ResolvePso);
    if (m_vs == nullptr)
      return false;

    // Shaders compile on the worker pool; the PSO key needs their libraries.
    if (unlikely(!m_vs->ready() || (m_fs != nullptr && !m_fs->ready()))) {
      if (m_asyncSkip) {
        boostPendingShaders();

        if (compile_stats::g_enabled)
          compile_stats::g_skips.add(0u);
        return false;
      }

      // Wait budget: the waits below never run a queued task inline, so
      // queue it ahead first. Out of budget: skip, as with m_asyncSkip.
      if (unlikely(m_waitBudget.enabled())) {
        boostPendingShaders();

        if (!m_waitBudget.wait(m_vs->task.ptr())
         || (m_fs != nullptr && !m_waitBudget.wait(m_fs->task.ptr()))) {
          if (compile_stats::g_enabled)
            compile_stats::g_skips.add(0u);
          return false;
        }
      }

      compile_stats::waitOnRenderThread(m_vs->task.ptr());
      if (m_fs != nullptr)
        compile_stats::waitOnRenderThread(m_fs->task.ptr());
    }

    static const bool mruOff = std::getenv("D9MT_NO_PSOMRU") != nullptr;
    uint32_t passSamples = 0u;
    for (uint32_t i = 0u; i < MtlRenderTargets::MaxColorTargets && !passSamples; i++) {
      const Rc<MtlTextureView>& v = m_pass.targets.color[i];
      if (v != nullptr && v->image != nullptr)
        passSamples = v->image->info().sampleCount;
    }
    if (!passSamples && m_pass.targets.depthStencil != nullptr
     && m_pass.targets.depthStencil->image != nullptr)
      passSamples = m_pass.targets.depthStencil->image->info().sampleCount;
    if (!passSamples)
      passSamples = m_msaa.sampleCount ? m_msaa.sampleCount : 1u;
    if (unlikely(passSamples > 1u)) {
      static bool warned = false;
      if (!warned) {
        warned = true;
        Logger::warn(str::format("MtlContextImpl::resolvePso: MSAA pass, PSO raster sample count ", passSamples));
      }
    }

    if (unlikely(m_psoGenDirty))
      internPsoGens();

    PsoSnapshot snap = {};
    snap.vs = m_vs.ptr();
    snap.fs = m_fs.ptr();
    for (uint32_t i = 0u; i < MtlRenderTargets::MaxColorTargets; i++) {
      const Rc<MtlTextureView>& v = m_pass.targets.color[i];
      snap.colorFmt[i] = v != nullptr ? uint32_t(v->key.format) : 0u;
    }
    snap.layoutGen  = m_layoutGen;
    snap.strideGen  = m_strideGen;
    snap.blendGen   = m_blendGen;
    snap.msaaPacked = (passSamples << 1)
                    | (m_msaa.alphaToCoverage ? 1u : 0u);
    snap.topoClass  = 0u;   // not part of the key (RenderPsoKey::topologyClass)

    if (!mruOff) {
      for (uint32_t i = 0u; i < 4u; i++) {
        if (m_psoMruPso[i] != nullptr
         && std::memcmp(&m_psoMruKey[i], &snap, sizeof(snap)) == 0)
          return emitPso(m_psoMruPso[i].ptr());
      }
    }
    prof::bump(prof::CntPsoKeyBuild);

    obj_handle_t vsLibrary = m_vs->library;
    obj_handle_t fsLibrary = m_fs != nullptr ? obj_handle_t(m_fs->library) : 0u;
    if (!vsLibrary)
      return false;

    RenderPsoKey key = {};
    key.vsCookie = uint64_t(m_vs->library);
    key.fsCookie = m_fs != nullptr ? uint64_t(m_fs->library) : 0u;

    uint32_t nAttr = std::min<uint32_t>(uint32_t(m_vertexAttrs.size()), 20u);
    for (uint32_t i = 0u; i < nAttr; i++) {
      const MtlVertexAttr& src = m_vertexAttrs[i];
      PsoVertexAttr& a = key.attrs[i];
      a.format      = uint32_t(attributeFormat(src.format));
      a.offset      = uint16_t(src.offset);
      a.bufferIndex = uint8_t(kVertexBufferBaseIndex + src.binding);
    }
    key.attrCount = uint8_t(nAttr);

    uint32_t nLayout = std::min<uint32_t>(uint32_t(m_vertexLayouts.size()), 20u);
    for (uint32_t i = 0u; i < nLayout; i++) {
      const MtlVertexLayout& src = m_vertexLayouts[i];
      PsoVertexLayout& l = key.layouts[i];
      /* A 0 stride here makes Metal assert "buffer at index N has no
       * stride"; prefer the live per-stream stride when present. A live
       * stride of 0 (D3D9 stride 0, an unbound stream, the null stream)
       * steps as a constant, so the declaration's stride is never walked. */
      const uint32_t boundStride = src.binding < m_vertexStreams.size()
        ? m_vertexStreams[src.binding].stride : 0u;
      l.stride       = uint16_t(boundStride ? boundStride : src.stride);
      l.stepFunction = psoStepFunction(boundStride, src.perInstance, src.divisor);
      if (unlikely(src.perInstance && src.divisor > kPsoMaxStepRate && boundStride)) {
        static bool warned = false;
        if (!warned) {
          warned = true;
          Logger::warn(str::format("MtlContextImpl: instance divisor ", src.divisor,
            " above ", kPsoMaxStepRate, ", stream ", src.binding, " read as a constant"));
        }
      }
      l.pad          = uint8_t(kVertexBufferBaseIndex + src.binding);
    }
    key.layoutCount = uint8_t(nLayout);

    uint8_t colorCount = 0u;
    for (uint32_t i = 0u; i < MtlRenderTargets::MaxColorTargets; i++) {
      const Rc<MtlTextureView>& view = m_pass.targets.color[i];
      if (view == nullptr)
        continue;
      PsoColorAttachment& c = key.colors[i];
      const MtlBlendMode& b = m_blend[i];
      c.pixelFormat    = uint32_t(view->key.format);
      c.blendEnabled   = b.enable ? 1u : 0u;
      c.writeMask      = uint8_t(b.writeMask & 0xfu);
      c.rgbSrcFactor   = uint8_t(b.colorSrc);
      c.rgbDstFactor   = uint8_t(b.colorDst);
      c.rgbBlendOp     = uint8_t(b.colorOp);
      c.alphaSrcFactor = uint8_t(b.alphaSrc);
      c.alphaDstFactor = uint8_t(b.alphaDst);
      c.alphaBlendOp   = uint8_t(b.alphaOp);
      colorCount = uint8_t(i + 1u);
    }
    key.colorCount = colorCount;

    key.sampleCount     = uint8_t(passSamples);
    key.alphaToCoverage = m_msaa.alphaToCoverage ? 1u : 0u;

    const char* vsEntry = m_vs->entryName ? m_vs->entryName : "main";
    const char* fsEntry = (m_fs != nullptr && m_fs->entryName) ? m_fs->entryName : "main";
    RenderPsoCache::Entry* pso = m_psoCache.get(key, vsLibrary, fsLibrary, vsEntry, fsEntry,
      m_vs.ptr(), m_fs.ptr());

    m_psoMruKey[m_psoMruCursor] = snap;
    m_psoMruPso[m_psoMruCursor] = pso;
    m_psoMruCursor = (m_psoMruCursor + 1u) & 3u;

    return emitPso(pso);
  }

  void MtlContextImpl::internPsoGens() {
    // Equal generation = equal content, so the MRU snapshot stays exact (mtl_pso_gen.h).
    if (m_psoGenDirty & PsoGenBlend) {
      // Field by field: the frontend builds MtlBlendMode on the stack, its padding (after
      // `enable`) is whatever was there, so equal states can differ in their bytes.
      m_blendGen = m_blendGens.intern(m_blend,
        [] (const std::array<MtlBlendMode, 4>& a, const std::array<MtlBlendMode, 4>& b) {
          for (uint32_t i = 0u; i < 4u; i++) {
            if (a[i].enable   != b[i].enable   || a[i].writeMask != b[i].writeMask
             || a[i].colorSrc != b[i].colorSrc || a[i].colorDst  != b[i].colorDst  || a[i].colorOp != b[i].colorOp
             || a[i].alphaSrc != b[i].alphaSrc || a[i].alphaDst  != b[i].alphaDst  || a[i].alphaOp != b[i].alphaOp)
              return false;
          }
          return true;
        },
        [] (std::array<MtlBlendMode, 4>& a, const std::array<MtlBlendMode, 4>& b) { a = b; });
    }
    if (m_psoGenDirty & PsoGenLayout) {
      m_layoutGen = m_layoutGens.intern(*this,
        [] (const VertexLayoutState& s, const MtlContextImpl& c) {
          return s.attrs.size() == c.m_vertexAttrs.size() && s.layouts.size() == c.m_vertexLayouts.size()
              && !std::memcmp(s.attrs.data(), c.m_vertexAttrs.data(), s.attrs.size() * sizeof(MtlVertexAttr))
              && !std::memcmp(s.layouts.data(), c.m_vertexLayouts.data(), s.layouts.size() * sizeof(MtlVertexLayout));
        },
        [] (VertexLayoutState& s, const MtlContextImpl& c) {
          s.attrs   = c.m_vertexAttrs;
          s.layouts = c.m_vertexLayouts;
        });
    }
    if (m_psoGenDirty & PsoGenStride) {
      std::array<uint32_t, 16> strides;
      for (uint32_t i = 0u; i < 16u; i++)
        strides[i] = m_vertexStreams[i].stride;
      m_strideGen = m_strideGens.intern(strides,
        [] (const std::array<uint32_t, 16>& a, const std::array<uint32_t, 16>& b) {
          return !std::memcmp(a.data(), b.data(), sizeof(a));
        },
        [] (std::array<uint32_t, 16>& a, const std::array<uint32_t, 16>& b) { a = b; });
    }
    m_psoGenDirty = 0u;
  }

  void MtlContextImpl::boostPendingShaders() {
    // Move still-queued prefetch compiles ahead (once per function).
    const MtlShaderFunction* fns[2] = { m_vs.ptr(), m_fs.ptr() };

    for (uint32_t i = 0u; i < 2u; i++) {
      if (fns[i] != nullptr && !fns[i]->ready() && fns[i]->task != m_lastBoosted[i]) {
        m_lastBoosted[i] = fns[i]->task;
        m_device->submitCompile(fns[i]->task, true);
      }
    }
  }

  bool MtlContextImpl::emitPso(RenderPsoCache::Entry* pso) {
    const bool done = pso->isDone();

    if (done && !pso->handle()) {
      // A state cache prewarm build this key adopted, which then failed:
      // build the draw's own instead of skipping its draws all session.
      if (unlikely(pso->prewarmed())) {
        if (RenderPsoCache::Entry* fresh = m_psoCache.replaceFailedPrewarm(pso); fresh && fresh != pso) {
          for (auto& mru : m_psoMruPso) {
            if (mru.ptr() == pso)
              mru = fresh;
          }
          return emitPso(fresh);
        }
      }
      return false;
    }

    if (!done && m_asyncSkip) {
      if (compile_stats::g_enabled)
        compile_stats::g_skips.add(0u);
      return false;
    }

    if (pso == m_lastEncodedPso.ptr())
      return true;
    m_lastEncodedPso = pso;

    auto* cmd = m_cmdChunk.append<wmtcmd_mtl4_setpso>(
      uint16_t(WMTMtl4RenderCommandSetPSO));

    // Still compiling: patched (or dropped) before the chunk is encoded.
    if (done)
      cmd->pso = pso->handle();
    else
      m_psoPatches.push_back({ cmd, pso });
    return true;
  }

  void MtlContextImpl::resolvePsoPatches() {
    if (likely(m_psoPatches.empty()))
      return;

    bool failed = false;

    for (auto& p : m_psoPatches) {
      // Still building and this frame's wait budget is spent: drop the bind
      // and its draws for now, like a failed build but not cached as one.
      // The PSO keeps building; the next draw binds it again.
      if (unlikely(m_waitBudget.enabled()) && !m_waitBudget.wait(p.pso.ptr())) {
        failed = true;
        uint32_t draws = dropPsoBind(p.cmd);

        if (compile_stats::g_enabled && draws)
          compile_stats::g_skips.add(0u, draws);
        continue;
      }

      compile_stats::waitOnRenderThread(p.pso.ptr());
      p.cmd->pso = p.pso->handle();

      if (p.cmd->pso)
        continue;

      // Build failed: drop the bind and the draws that relied on it, as a
      // synchronous failure would have.
      failed = true;
      dropPsoBind(p.cmd);
    }

    m_psoPatches.clear();

    if (failed) {
      m_lastEncodedPso = nullptr;
      m_dirty |= DirtyPso;
    }
  }

  uint32_t MtlContextImpl::dropPsoBind(wmtcmd_mtl4_setpso* cmd) {
    uint32_t draws = 0u;
    cmd->type = WMTMtl4RenderCommandNop;

    for (auto* c = static_cast<wmtcmd_base*>(cmd->next.get()); c != nullptr;
         c = static_cast<wmtcmd_base*>(c->next.get())) {
      if (c->type == WMTMtl4RenderCommandSetPSO)
        break;
      if (c->type == WMTMtl4RenderCommandDraw || c->type == WMTMtl4RenderCommandDrawIndexed) {
        c->type = WMTMtl4RenderCommandNop;
        draws++;
      }
    }

    return draws;
  }

  void MtlContextImpl::appendTableAddress(ArgTableShadow& shadow, obj_handle_t table, uint64_t gpuAddress, uint32_t index) {
    if (shadow.bufferGpuAddress[index] == gpuAddress)
      return;
    shadow.bufferGpuAddress[index] = gpuAddress;
    auto* cmd = m_cmdChunk.append<wmtcmd_mtl4_table_setaddress>(
      uint16_t(WMTMtl4RenderCommandTableSetAddress));
    cmd->table       = table;
    cmd->gpu_address = gpuAddress;
    cmd->index       = index;
  }

  void MtlContextImpl::appendTableTexture(ArgTableShadow& shadow, obj_handle_t table, uint64_t gpuResourceId, uint32_t index) {
    if (shadow.textureId[index] == gpuResourceId)
      return;
    shadow.textureId[index] = gpuResourceId;
    auto* cmd = m_cmdChunk.append<wmtcmd_mtl4_table_setresource>(
      uint16_t(WMTMtl4RenderCommandTableSetTexture));
    cmd->table           = table;
    cmd->gpu_resource_id = gpuResourceId;
    cmd->index           = index;
  }

  void MtlContextImpl::appendTableSampler(ArgTableShadow& shadow, obj_handle_t table, uint64_t gpuResourceId, uint32_t index) {
    if (shadow.samplerId[index] == gpuResourceId)
      return;
    shadow.samplerId[index] = gpuResourceId;
    auto* cmd = m_cmdChunk.append<wmtcmd_mtl4_table_setresource>(
      uint16_t(WMTMtl4RenderCommandTableSetSamplerState));
    cmd->table           = table;
    cmd->gpu_resource_id = gpuResourceId;
    cmd->index           = index;
  }

  void MtlContextImpl::flushVertexBuffers() {
    prof::Scope profScope(prof::FlushVertexBuffers);
    ArgTablePair&   pair   = m_argTables[m_currentArgTable];
    obj_handle_t    table  = pair.table[0].handle();
    ArgTableShadow& shadow = pair.shadow[0];
    const uint32_t streamMask = m_dirtyVertexStreams
      & ((1u << m_vertexStreams.size()) - 1u);
    m_dirtyVertexStreams = 0u;
    for (uint32_t i : bit::BitMask(streamMask)) {
      VertexStream& s = m_vertexStreams[i];
      if (!s.slice.defined() || s.slice.storage() == nullptr) {
        appendTableAddress(shadow, table, m_nullAddress, kVertexBufferBaseIndex + i);
        continue;
      }
      if (unlikely(s.slice.storage() != s.slice.buffer()->storage()))
        s_diagVbStale++;
      s.slice.buffer()->setTrackingSerial(m_currentSerial);
      appendTableAddress(shadow, table, s.slice.gpuAddress(), kVertexBufferBaseIndex + i);
    }
  }

  void MtlContextImpl::flushResources() {
    prof::Scope profScope(prof::FlushResources);
    ArgTablePair& pair = m_argTables[m_currentArgTable];
    const bool psoChanged = (m_dirty & DirtyPso) != 0u;
    const MtlTexture* passDsImg = nullptr;
    if (unlikely(m_inpassClear) && m_pass.active && !m_pass.dsSampled
     && m_pass.targets.depthStencil != nullptr
     && (m_pass.targets.depthStencil->image->info().usage & MtlTextureUsageShaderRead) != 0u)
      passDsImg = m_pass.targets.depthStencil->image.ptr();
    for (uint32_t st = 0u; st < 2u; st++) {
      StageBindings&  b      = m_bindings[st];
      obj_handle_t    table  = pair.table[st].handle();
      ArgTableShadow& shadow = pair.shadow[st];

      const Rc<MtlShaderFunction>& fn = (st == 0u) ? m_vs : m_fs;

      const bool abShader = fn != nullptr && !fn->abWords.empty();
      if (abShader != (b.abActive != 0u)) {
        b.dirtyCbvs = b.dirtyTextures = b.dirtySamplers = ~0u;
        b.abActive = abShader ? 1u : 0u;
      }

      if (abShader) {
        const uint64_t fnId = uint64_t(fn->library);
        bool layoutChanged = b.abFnId != fnId;
        uint32_t dirtyCbvs = b.dirtyCbvs;
        if (unlikely(m_abUsedMask || m_abSkipEqual)) {
          const bool current = !m_abSkipEqual || (m_dirty != DirtyEverything
            && m_device->uploadRing().inCurrentChunk(b.abGpuAddress));
          const auto refresh = ab::refresh(b, fnId, fn->abWords.size(), fn->abCbvMask,
                                           m_cmdbuf ? m_currentSerial : 0u, current);
          layoutChanged = refresh == ab::Refresh::Full;
          if (layoutChanged) {
            b.abGpuAddress = 0u;
            b.abSerial = m_currentSerial;
          } else if (m_abUsedMask && refresh == ab::Refresh::Keep && dirtyCbvs) {
            if (unlikely(prof::g_profEnabled))
              m_rs[st ? rstats::AbAvoidPs : rstats::AbAvoidVs]++;
            dirtyCbvs = 0u;
          }
        }
        if (layoutChanged)
          dirtyCbvs = ~0u;
        const uint32_t dirtyTexs = layoutChanged ? ~0u : b.dirtyTextures;
        const uint32_t dirtySmps = layoutChanged ? ~0u : b.dirtySamplers;
        const bool rebuild = layoutChanged || b.abGpuAddress == 0u
          || (dirtyCbvs | dirtyTexs | dirtySmps) != 0u;
        if (unlikely(prof::g_profEnabled))
          prof::countAbFlush(st, prof::abCause(layoutChanged, b.abGpuAddress == 0u, dirtyCbvs, dirtyTexs, dirtySmps));
        b.dirtyCbvs = b.dirtyTextures = b.dirtySamplers = 0u;

        if (rebuild) {
          const uint32_t words = uint32_t(fn->abWords.size());
          if (b.abShadowWords.size() != words) {
            b.abShadowWords.assign(words, 0u);
            b.abFnId = 0u;
          }
          const bool full = layoutChanged || b.abFnId != fnId;
          b.abFnId = fnId;
          uint64_t* sw = b.abShadowWords.data();
          const texkind::NullIds nulls = { m_null2DId, m_nullCubeId, m_null3DId };
          const auto resolve = [&](uint32_t i, uint64_t& v) __attribute__((always_inline)) {
            const MtlShaderFunction::AbWord& e = fn->abWords[i];
            switch (e.kind) {
              case MtlShaderFunction::AbWordKind::Cbv: {
                if (!full && !(dirtyCbvs & (1u << e.reg)))
                  return false;
                // unbound: #38's null buffer, as in the argument table
                v = m_nullAddress;
                if (e.reg < b.cbvs.size()) {
                  StageBindings::CbvBinding& cbv = b.cbvs[e.reg];
                  if (cbv.slice.defined() && cbv.slice.storage() != nullptr
                   && uintptr_t(cbv.slice.storage().ptr()) >= 0x10000u)
                    v = cbv.slice.gpuAddress(cbv.rangeOffset);
                }
              } break;
              case MtlShaderFunction::AbWordKind::Texture: {
                if (!full && !(dirtyTexs & (1u << e.reg)))
                  return false;
                // unbound, or a view of another kind than the declared one: the null texture
                // of the slot's declared kind (2D, cube, 3D; mtl_texture_kind.h)
                v = texkind::nullOf(e.dim, nulls);
                if (e.reg < b.textures.size() && b.textures[e.reg] != nullptr) {
                  auto* tv = static_cast<MtlTextureViewImpl*>(b.textures[e.reg].ptr());
                  if (likely(texkind::matches(e.dim, tv->kind))) {
                    v = tv->gpuResourceId;
                    lifetime::noteUse(tv->view.tex, m_currentSerial, lifetime::Use::Sampled);
                    noteTextureBackingSampled(tv->image.ptr());
                    if (unlikely(passDsImg != nullptr && tv->image.ptr() == passDsImg))
                      m_pass.dsSampled = true;
                  } else {
                    noteTextureKindMismatch(*fn, e.reg, e.dim, *tv);
                  }
                }
              } break;
              case MtlShaderFunction::AbWordKind::Sampler: {
                if (!full && !(dirtySmps & (1u << e.reg)))
                  return false;
                v = m_nullSamplerId;
                if (e.reg < b.samplers.size() && b.samplers[e.reg] != nullptr)
                  v = static_cast<MtlSamplerStateImpl*>(
                    b.samplers[e.reg].ptr())->gpuResourceId;
              } break;
              default:
                v = 0u;
                break;
            }
            return true;
          };
          const bool upload = unlikely(m_abSkipEqual && !full)
            ? ab::updateWords<true>(sw, words, resolve)
            : ab::updateWords<false>(sw, words, resolve);
          if (unlikely(prof::g_profEnabled)) {
            if (upload)
              prof::bump(prof::CntAbRebuild);
            rstats::countAbBuild(true, m_rs, st, !full && b.abGpuAddress, fn->abWords,
                                 dirtyCbvs, dirtyTexs, dirtySmps, upload);
          }
          if (upload) {
            RingSlice rs = m_device->uploadRing().allocate(uint64_t(words) * 8u, 16u);
            if (rs.cpuPtr) {
              std::memcpy(rs.cpuPtr, sw, uint64_t(words) * 8u);
              b.abGpuAddress = rs.gpuAddress;
            }
          }
        }
        appendTableAddress(shadow, table, b.abGpuAddress, kAbIndex);

        if (b.pushDirtyHi > 0u) {
          uint64_t sz = b.pushExtent;
          RingSlice prs = m_device->uploadRing().allocate(sz, 256u);
          if (prs.cpuPtr) {
            std::memcpy(prs.cpuPtr, b.pushData.data(), sz);
            b.pushGpuAddress = prs.gpuAddress;
          }
          b.pushDirtyLo = b.pushDirtyHi = 0u;
        }
        appendTableAddress(shadow, table, b.pushGpuAddress, kPushConstantIndex);
        continue;
      }

      const uint32_t cbvMask = (psoChanged ? ~0u : b.dirtyCbvs)
        & ((1u << b.cbvs.size()) - 1u);
      // A new shader may declare other kinds at its unbound slots: rewrite those (the shadow
      // skips every ID that stays the same).
      const uint64_t fnId = fn != nullptr ? uint64_t(fn->library) : 0u;
      const bool kindsChanged = b.tableFnId != fnId;
      b.tableFnId = fnId;
      const uint32_t texMask = (kindsChanged ? ~0u : b.dirtyTextures)
        & ((1u << b.textures.size()) - 1u);
      const uint32_t smpMask = b.dirtySamplers
        & ((1u << b.samplers.size()) - 1u);
      b.dirtyCbvs = b.dirtyTextures = b.dirtySamplers = 0u;
      if (unlikely(prof::g_profEnabled))
        prof::countTableFlush(st, bit::popcnt(cbvMask) + bit::popcnt(texMask) + bit::popcnt(smpMask));

      for (uint32_t slot : bit::BitMask(cbvMask)) {
        StageBindings::CbvBinding& cbv = b.cbvs[slot];
        int32_t airSlot = (fn != nullptr && slot < fn->cbvSlotMap.size())
          ? int32_t(fn->cbvSlotMap[slot]) : -1;
        if (airSlot < 0)
          continue;

        if (!cbv.slice.defined() || cbv.slice.storage() == nullptr
         || uintptr_t(cbv.slice.storage().ptr()) < 0x10000u) {
          appendTableAddress(shadow, table, m_nullAddress, uint32_t(airSlot));
          continue;
        }
        if (unlikely(cbv.slice.storage() != cbv.slice.buffer()->storage()))
          s_diagCbvStale++;
        appendTableAddress(shadow, table, cbv.slice.gpuAddress(cbv.rangeOffset),
          uint32_t(airSlot));
      }

      if (st == 1u && fn != nullptr && fn->ffStageTextures) {
        // The fixed-function FS reads stage s's texture as t2d[s], tcube[s] or t3d[s] by the
        // stage's texture type (#152): the view goes to the slot of its kind (s, 8+s, 16+s),
        // the null texture of each other kind to the other two. Not a kind mismatch: no warning.
        b.ffTex3DSlots = 1u;
        for (uint32_t s : bit::BitMask(texMask & ((1u << kFfTextureStages) - 1u))) {
          uint64_t ids[3] = { m_null2DId, m_nullCubeId, m_null3DId };
          const Rc<MtlTextureView>& view = b.textures[s];
          if (view != nullptr) {
            auto* tv = static_cast<MtlTextureViewImpl*>(view.ptr());
            // an array or multisample view is no kind a stage samples: null everywhere
            if (tv->kind <= texkind::k3D) {
              ids[tv->kind] = tv->gpuResourceId;
              lifetime::noteUse(tv->view.tex, m_currentSerial, lifetime::Use::Sampled);
              noteTextureBackingSampled(tv->image.ptr());
              if (unlikely(passDsImg != nullptr && tv->image.ptr() == passDsImg))
                m_pass.dsSampled = true;
            }
          }
          appendTableTexture(shadow, table, ids[texkind::k2D], s);
          appendTableTexture(shadow, table, ids[texkind::kCube], kNullCubeFirstSlot + s);
          appendTableTexture(shadow, table, ids[texkind::k3D], kNull3DFirstSlot + s);
        }
      } else {
        if (unlikely(kindsChanged && b.ffTex3DSlots)) {
          // the FF FS's t3d slots: no other shader reads them, but keep no texture there
          for (uint32_t i = 0u; i < kFfTextureStages; i++)
            appendTableTexture(shadow, table, m_null3DId, kNull3DFirstSlot + i);
          b.ffTex3DSlots = 0u;
        }

        for (uint32_t slot : bit::BitMask(texMask)) {
          const Rc<MtlTextureView>& view = b.textures[slot];
          if (view == nullptr) {
            appendTableTexture(shadow, table, nullTextureId(st, slot, fn.ptr()), slot);
            continue;
          }
          auto* tv = static_cast<MtlTextureViewImpl*>(view.ptr());
          // a view of another kind than the slot's: the null texture of the slot's kind (#150)
          const uint8_t dim = tableTextureKind(st, slot, fn.ptr());
          if (unlikely(!texkind::matches(dim, tv->kind))) {
            if (fn != nullptr)
              noteTextureKindMismatch(*fn, slot, dim, *tv);
            appendTableTexture(shadow, table, nullTextureId(st, slot, fn.ptr()), slot);
            continue;
          }
          lifetime::noteUse(tv->view.tex, m_currentSerial, lifetime::Use::Sampled);
          noteTextureBackingSampled(tv->image.ptr());
          if (unlikely(passDsImg != nullptr && fn != nullptr && tv->image.ptr() == passDsImg
           && (slot >= fn->textureDim.size() || fn->textureDim[slot] != MtlShaderFunction::NoTextureDim)))
            m_pass.dsSampled = true;
          appendTableTexture(shadow, table, tv->gpuResourceId, slot);
        }
      }

      for (uint32_t slot : bit::BitMask(smpMask)) {
        const Rc<MtlSamplerState>& sampler = b.samplers[slot];
        if (sampler == nullptr) {
          appendTableSampler(shadow, table, m_nullSamplerId, slot);
          continue;
        }
        auto* sp = static_cast<MtlSamplerStateImpl*>(sampler.ptr());
        appendTableSampler(shadow, table, sp->gpuResourceId, slot);
      }

      if (b.pushDirtyHi > 0u) {
        uint64_t sz = b.pushExtent;
        RingSlice rs = m_device->uploadRing().allocate(sz, 256u);
        if (rs.cpuPtr) {
          std::memcpy(rs.cpuPtr, b.pushData.data(), sz);
          b.pushGpuAddress = rs.gpuAddress;
        }
        b.pushDirtyLo = b.pushDirtyHi = 0u;
      }
      appendTableAddress(shadow, table, b.pushGpuAddress, kPushConstantIndex);
    }
  }

  void MtlContextImpl::flushDynamicState() {
    prof::Scope profScope(prof::FlushDynamicState);
    const bool first = !m_dynValid;
    m_dynValid = true;

    if (first
     || std::memcmp(&m_lastViewport, &m_viewport, sizeof(MtlViewport)) != 0) {
      m_lastViewport = m_viewport;
      auto* cmd = m_cmdChunk.append<wmtcmd_mtl4_setviewport>(
        uint16_t(WMTMtl4RenderCommandSetViewport));
      cmd->viewport.originX = m_viewport.originX;
      cmd->viewport.originY = m_viewport.originY;
      cmd->viewport.width   = m_viewport.width;
      cmd->viewport.height  = m_viewport.height;
      cmd->viewport.znear   = m_viewport.znear;
      cmd->viewport.zfar    = m_viewport.zfar;
    }

    {
      MtlRect sc = m_viewport.scissor;
      if (sc.width == 0u || sc.height == 0u) {
        uint32_t w = 0u, h = 0u;
        for (uint32_t i = 0u; i < MtlRenderTargets::MaxColorTargets && !w; i++) {
          const Rc<MtlTextureView>& v = m_pass.targets.color[i];
          if (v != nullptr && v->image != nullptr) { w = v->image->extent.width; h = v->image->extent.height; }
        }
        if (!w && m_pass.targets.depthStencil != nullptr && m_pass.targets.depthStencil->image != nullptr) {
          w = m_pass.targets.depthStencil->image->extent.width;
          h = m_pass.targets.depthStencil->image->extent.height;
        }
        if (!w) { w = uint32_t(m_viewport.width); h = uint32_t(m_viewport.height); }
        sc = { 0u, 0u, w, h };
      }
      if (first
       || std::memcmp(&m_lastScissor, &sc, sizeof(MtlRect)) != 0) {
        m_lastScissor = sc;
        auto* cmd = m_cmdChunk.append<wmtcmd_mtl4_setscissorrect>(
          uint16_t(WMTMtl4RenderCommandSetScissorRect));
        cmd->rect.x      = sc.x;
        cmd->rect.y      = sc.y;
        cmd->rect.width  = sc.width;
        cmd->rect.height = sc.height;
      }
    }

    {
      // The DSS lookup hashes the whole state and takes the device mutex;
      // m_depthStencil only changes through setDepthStencilState, which sets
      // DirtyDepthStencil, so a viewport/stencil-ref/bias-only flush keeps
      // the last state object.
      obj_handle_t dsso = m_lastDsso;
      if (first || (m_dirty & DirtyDepthStencil))
        dsso = m_device->getDepthStencilState(m_depthStencil);
      if (first || dsso != m_lastDsso) {
        m_lastDsso = dsso;
        auto* dss = m_cmdChunk.append<wmtcmd_mtl4_setdsso>(
          uint16_t(WMTMtl4RenderCommandSetDepthStencilState));
        dss->dsso = dsso;
      }
      if (first || m_stencilRef != m_lastStencilRef) {
        m_lastStencilRef = m_stencilRef;
        auto* sref = m_cmdChunk.append<wmtcmd_mtl4_setstencilref>(
          uint16_t(WMTMtl4RenderCommandSetStencilReferenceValue));
        sref->reference = m_stencilRef;
      }
    }

    if (first
     || std::memcmp(&m_lastBlendColor, &m_blendColor, sizeof(MtlColor4)) != 0) {
      m_lastBlendColor = m_blendColor;
      auto* cmd = m_cmdChunk.append<wmtcmd_mtl4_setblendcolor>(
        uint16_t(WMTMtl4RenderCommandSetBlendColor));
      cmd->red   = m_blendColor.r;
      cmd->green = m_blendColor.g;
      cmd->blue  = m_blendColor.b;
      cmd->alpha = m_blendColor.a;
    }

    {
      // Cull mode, winding and depth bias used to be re-sent on every
      // dynamic-state flush (any viewport, DSS, stencil-ref or blend-color
      // change): three translated objc_msgSends into AGX each time. Encoder
      // state doesn't carry over, so 'first' (m_dynValid, reset whenever
      // materializePass starts an encoder or a deferred pass) sends them all.
      const uint64_t cullMode = uint64_t(WMTCullMode(m_rasterizer.cullMode));
      if (first || cullMode != m_lastCullMode) {
        m_lastCullMode = cullMode;
        auto* cull = m_cmdChunk.append<wmtcmd_mtl4_setcullmode>(
          uint16_t(WMTMtl4RenderCommandSetCullMode));
        cull->mode = cullMode;
      }
      const uint64_t winding = uint64_t(WMTWinding(m_rasterizer.frontFace));
      if (first || winding != m_lastWinding) {
        m_lastWinding = winding;
        auto* wind = m_cmdChunk.append<wmtcmd_mtl4_setwinding>(
          uint16_t(WMTMtl4RenderCommandSetFrontFacingWinding));
        wind->winding = winding;
      }
      // The constant depth bias in the vertex shader (#163): with a hooked
      // VS and k != 0 the shader adds the constant in clip space and keeps
      // the original frustum in clip distances 6/7, so the hardware
      // constant is 0 and the depth clip mode is clamp: a fragment the
      // bias moves past the near or far plane is kept. Metal's clamp
      // doesn't limit the depth to the viewport's range, and d9mt doesn't
      // either (docs/configuration.md). Any other VS keeps the
      // hardware constant (fail-closed). The resolved PSO's VS is ready
      // here, so its hook bit is valid. What's cached and compared is the
      // state actually sent, so a hooked <-> unhooked switch at the same
      // input re-sends both.
      const bool vsBias = m_depthBias.vsConstant != 0.0f
        && m_vs != nullptr && m_vs->depthBiasHook;

      MtlDepthBias sent = m_depthBias;
      sent.vsConstant = 0.0f;

      if (vsBias)
        sent.constantFactor = 0.0f;

      if (first || std::memcmp(&m_lastDepthBias, &sent, sizeof(MtlDepthBias)) != 0) {
        m_lastDepthBias = sent;
        auto* bias = m_cmdChunk.append<wmtcmd_mtl4_setdepthbias>(
          uint16_t(WMTMtl4RenderCommandSetDepthBias));
        bias->bias        = sent.constantFactor;
        bias->slope_scale = sent.slopeFactor;
        bias->clamp       = sent.clamp;
      }

      // Encoders start in Clip mode; only a change (or a clamp on a fresh
      // encoder) needs a command. Deferred passes may merge encoders, so
      // they always state it on the first flush.
      const bool clamp = !m_rasterizer.depthClip || vsBias;
      if (first ? (clamp || deferredPassesEnabled()) : clamp != m_lastDepthClamp) {
        auto* dc = m_cmdChunk.append<wmtcmd_mtl4_setdepthclipmode>(
          uint16_t(WMTMtl4RenderCommandSetDepthClipMode));
        dc->mode = uint64_t(clamp ? WMTDepthClipModeClamp : WMTDepthClipModeClip);
      }
      m_lastDepthClamp = clamp;

      // D3DRS_FILLMODE (#161): the same rule as the depth clip mode (mtl_fill_mode.h)
      static_assert(uint32_t(MtlTriangleFillMode::Fill)  == uint32_t(WMTTriangleFillModeFill)
                 && uint32_t(MtlTriangleFillMode::Lines) == uint32_t(WMTTriangleFillModeLines),
                    "MtlTriangleFillMode must match WMTTriangleFillMode");
      const bool lines = m_rasterizer.fillMode == MtlTriangleFillMode::Lines;
      if (fillModeNeedsCommand(first, lines, m_lastFillLines, deferredPassesEnabled())) {
        auto* fm = m_cmdChunk.append<wmtcmd_mtl4_settrianglefillmode>(
          uint16_t(WMTMtl4RenderCommandSetTriangleFillMode));
        fm->mode = uint64_t(lines ? WMTTriangleFillModeLines : WMTTriangleFillModeFill);
      }
      m_lastFillLines = lines;
    }
  }

  void MtlContextImpl::emitProducerBarrier(obj_handle_t encoder, uint64_t afterStages, uint64_t beforeStages) {
    if (!encoder)
      return;
    // A barrier waits only on the stages it lists (WWDC25 254). Every barrier after Fragment
    // ends a render encoder or is the vertex fence: it also waits on Vertex, so a later copy that
    // overwrites a buffer or texture an earlier pass's vertex stage read (write-after-read) is
    // ordered by the barrier, not by the GPU running a pass's vertex work before its fragment work.
    const uint64_t waitStages = (afterStages & uint64_t(WMTStageFragment))
      ? afterStages | uint64_t(WMTStageVertex) : afterStages;
    MTL4CommandEncoder_barrier(encoder, waitStages, beforeStages,
                               uint64_t(WMTVisibilityOptionDevice));
    // At the end of an encoder (every caller): everything rendered so far is
    // ordered before the vertex stages of later encoders.
    if ((afterStages & uint64_t(WMTStageFragment)) && (beforeStages & uint64_t(WMTStageVertex)))
      m_vtxEpoch++;
  }

  void MtlContextImpl::emitGraphicsBarrier(MtlStageMask, MtlBarrierScope,
                                           MtlStageMask, MtlBarrierScope) {
    if (unlikely(m_visitDrawing))
      abortDrawingVisit(ShadowFallbackReason::Transfer);
    else
      realizeVisit();
    if (m_pass.active) {
      if (deferredPassesEnabled()) {
        auto* cmd = m_cmdChunk.append<wmtcmd_mtl4_barrier>(
          uint16_t(WMTMtl4RenderCommandBarrier));
        cmd->after_stages  = uint64_t(WMTStageFragment);
        cmd->before_stages = uint64_t(WMTStageAll);
        cmd->visibility    = uint64_t(WMTVisibilityOptionDevice);
        return;
      }
      flushCmdChunk();
      // In the open encoder: Metal orders only later encoders after it, not
      // this pass's later draws, so it must not start a new vertex epoch
      // (emitProducerBarrier would): a later draw here that fetches a vertex
      // texture an earlier pass rendered still needs its fence.
      MTL4CommandEncoder_barrier(m_pass.encoder, uint64_t(WMTStageFragment), uint64_t(WMTStageAll),
                                 uint64_t(WMTVisibilityOptionDevice));
    }
  }

  void MtlContextImpl::copyBuffer(const Rc<MtlBuffer>& dst, MtlDeviceSize dstOff,
                                  const Rc<MtlBuffer>& src, MtlDeviceSize srcOff, MtlDeviceSize bytes) {
    auto* d = static_cast<MtlBufferImpl*>(dst.ptr());
    auto* s = static_cast<MtlBufferImpl*>(src.ptr());
    if (!d || !s)
      return;
    if (tryHoistBufferCopy(d, s, dst, src, dstOff, srcOff, bytes))
      return;
    prepareDirectEncode(uint32_t(prof::CntPassCloseXfer));
    d->setTrackingSerial(m_currentSerial);
    s->setTrackingSerial(m_currentSerial);
    const obj_handle_t sbuf = s->handle.buf;
    const obj_handle_t dbuf = d->handle.buf;
    encodeDirect([this, keepD = dst, keepS = src, sbuf, srcOff, dbuf, dstOff, bytes]
                 (obj_handle_t cmdbuf) {
      obj_handle_t enc = MTL4CommandBuffer_computeCommandEncoder(cmdbuf);
      MTL4ComputeCommandEncoder_copyFromBufferToBuffer(
        enc, sbuf, srcOff, dbuf, dstOff, bytes);
      emitProducerBarrier(enc, uint64_t(WMTStageBlit | WMTStageDispatch));
      MTLCommandEncoder_endEncoding(enc);
      NSObject_release(enc);
    });
  }

  bool MtlContextImpl::tryHoistBufferCopy(MtlBufferImpl* d, MtlBufferImpl* s,
                                          const Rc<MtlBuffer>& dst, const Rc<MtlBuffer>& src,
                                          MtlDeviceSize dstOff, MtlDeviceSize srcOff, MtlDeviceSize bytes) {
    /* DXVK's prepareOutOfOrderTransfer equivalent: a staging->VB/IB upload
     * whose destination this command buffer has not touched yet can run
     * before the whole command buffer, so it doesn't end the render pass.
     *  - dst: VB/IB only. Their GPU use is stamped per command buffer
     *    (flushVertexBuffers / prepareDraw / drawIndexed / copies); uniform
     *    buffers and textures are not stamped on use and stay in order.
     *  - src: CPU-write-only staging (the D3D9 staging pool). Such a buffer
     *    is never a GPU write target, so reading it early can't miss a GPU
     *    product; its own serial can't tell reads from writes.
     *  - one hoisted copy per dst per command buffer (the stamp below makes
     *    later ones go in order), so copies in the init encoder never alias.
     * Off by default (D9MT_XFER_HOIST=1 enables): the two-command-buffer
     * commit path has not been validated in-game yet. */
    static const bool on = [] {
      const char* v = std::getenv("D9MT_XFER_HOIST");
      return v != nullptr && v[0] == '1';
    }();
    if (!on || (m_clearVisitCarry && m_visitPending && m_completePending))
      return false;
    const uint32_t vbib = uint32_t(MtlUsage::VertexBuffer) | uint32_t(MtlUsage::IndexBuffer);
    if (!(uint32_t(d->info.usage) & vbib)
     || (uint32_t(d->info.usage) & uint32_t(MtlUsage::UniformBuffer)))
      return false;
    if (s->info.usage != MtlUsage::Staging || s->info.cpuAccess != MtlCpuAccess::Write)
      return false;
    ensureCommandBuffer();
    if (d->trackingSerial() == m_currentSerial)
      return false;

    if (!m_initCmdbuf) {
      if (!m_initAllocators[m_allocatorSlot])
        m_initAllocators[m_allocatorSlot] = WmtAllocator::adopt(
          MTLDevice_newCommandAllocator(m_device->wmtDevice()));
      m_initCmdbuf = WmtCommandBuffer::adopt(
        MTLDevice_newMTL4CommandBuffer(m_device->wmtDevice()));
      MTL4CommandBuffer_beginCommandBuffer(m_initCmdbuf.handle(),
        m_initAllocators[m_allocatorSlot].handle());
      m_initEncoder = MTL4CommandBuffer_computeCommandEncoder(m_initCmdbuf.handle());
    }

    d->setTrackingSerial(m_currentSerial);
    s->setTrackingSerial(m_currentSerial);
    MTL4ComputeCommandEncoder_copyFromBufferToBuffer(
      m_initEncoder, s->handle.buf, srcOff, d->handle.buf, dstOff, bytes);
    m_keepAlive.push_back(dst);
    m_keepAlive.push_back(src);
    return true;
  }

  void MtlContextImpl::uploadBuffer(const Rc<MtlBuffer>& dst, MtlDeviceSize dstOff,
                                    const Rc<MtlBuffer>& staging, MtlDeviceSize srcOff, MtlDeviceSize size) {
    copyBuffer(dst, dstOff, staging, srcOff, size);
  }

  void MtlContextImpl::copyTexture(const Rc<MtlTexture>& dst, MtlSubresourceLayers dstSub, MtlOrigin dstOff,
                                   const Rc<MtlTexture>& src, MtlSubresourceLayers srcSub, MtlOrigin srcOff, MtlSize extent) {
    auto* d = static_cast<MtlTextureImpl*>(dst.ptr());
    auto* s = static_cast<MtlTextureImpl*>(src.ptr());
    if (!d || !s)
      return;
    // The source is written when the open pass ends: the copy follows it (closePass), so the
    // colour resolve still finds the pass open.
    if (unlikely(m_pass.resolveDs != nullptr) && m_pass.active && src == m_pass.resolveDs
     && m_pass.resolveDsCopy.dst == nullptr) {
      d->setTrackingSerial(m_currentSerial);
      s->setTrackingSerial(m_currentSerial);
      m_pass.resolveDsCopy = { dst, dstSub, srcSub, dstOff, srcOff, extent };
      return;
    }
    prepareDirectEncode(uint32_t(prof::CntPassCloseXfer));
    if (m_attOpt) {
      attRead(s, rstore::Reason::Copy);
      attWrite(d, rstore::Reason::CopyDst);
    }
    d->setTrackingSerial(m_currentSerial);
    s->setTrackingSerial(m_currentSerial);
    noteTextureBackingUsed(d);
    noteTextureBackingUsed(s);
    noteTransferRead(s);
    WMTOrigin srcOrigin = { uint64_t(srcOff.x), uint64_t(srcOff.y), uint64_t(srcOff.z) };
    WMTSize   srcSize   = { extent.width, extent.height, extent.depth };
    WMTOrigin dstOrigin = { uint64_t(dstOff.x), uint64_t(dstOff.y), uint64_t(dstOff.z) };
    const obj_handle_t stex = s->texture.tex;
    const obj_handle_t dtex = d->texture.tex;
    lifetime::noteUse(stex, m_currentSerial, lifetime::Use::CopySrc);
    lifetime::noteUse(dtex, m_currentSerial, lifetime::Use::CopyDst);
    // The present copy's destination is a drawable, whose texture only its wrapper's
    // reference keeps for d9mt: kept until the command buffer retires (Metal 4 doesn't retain
    // it). Other textures' lifetime is the residency tracker's (released after retire).
    if (d->drawable || s->drawable) {
      m_keepAlive.push_back(dst);
      m_keepAlive.push_back(src);
    }
    // The present copy into the drawable: the command buffer's canary goes into its encoder
    // (no encoder of its own at submit; armCanary)
    const uint64_t canary = d->drawable ? canarySlot("present") : ~0ull;
    const obj_handle_t canaryBuf = m_canaryBuffer.handle();
    encodeDirect([this, keepD = dst, keepS = src, stex, dtex,
                  srcSub, dstSub, srcOrigin, srcSize, dstOrigin, canary, canaryBuf]
                 (obj_handle_t cmdbuf) {
      obj_handle_t enc = MTL4CommandBuffer_computeCommandEncoder(cmdbuf);
      MTL4ComputeCommandEncoder_copyFromTextureToTexture(
        enc, stex, srcSub.baseLayer, srcSub.mipLevel, srcOrigin, srcSize,
        dtex, dstSub.baseLayer, dstSub.mipLevel, dstOrigin);
      if (canary != ~0ull)
        MTL4ComputeCommandEncoder_fillBuffer(enc, canaryBuf, canary, 8u, 0xa5u);
      emitProducerBarrier(enc, uint64_t(WMTStageBlit | WMTStageDispatch));
      MTLCommandEncoder_endEncoding(enc);
      NSObject_release(enc);
    });
  }

  void MtlContextImpl::logFx(WMTFXStatus status) {
    const char* reasons[] = { "", "unsupported device or selector", "invalid configuration",
      "scaler creation failed", "output pool busy or out of memory", "encoding failed" };
    if (uint32_t(status) >= std::size(reasons))
      status = WMTFXInvalid;
    const uint32_t bit = 1u << status;
    if (m_fxLogged & bit)
      return;
    m_fxLogged |= bit;
    if (status == WMTFXSuccess) {
      Logger::info("MetalFX spatial scaling enabled");
      return;
    }
    Logger::warn(str::format("MetalFX: ", reasons[status], ", using linear blit"));
  }

  Rc<MtlContextImpl::FxSlot> MtlContextImpl::createFxSlot(
      fx::Pool<Rc<FxSlot>>& pool, const Rc<FxSlot>& first, obj_handle_t directOutput) {
    const auto& key = pool.key;
    WMTFXSlot data = {};
    data.info = { WMTPixelFormatBGRA8Unorm, WMTPixelFormatBGRA8Unorm, key[0], key[1], key[2], key[3] };
    data.heap = directOutput ? 0u : m_device->m_fxHeap.handle();
    data.scaler = first ? first->scaler.handle() : 0;
    data.output = directOutput;
    WMTFXStatus status = MTLDevice_newMTL4SpatialScaler(
      m_device->wmtDevice(), m_device->wmtCompiler(), &data);
    if (status != WMTFXSuccess) {
      logFx(status);
      return pool.fail(status);
    }
    if (!directOutput && !m_device->m_fxHeap)
      m_device->m_fxHeap = decltype(m_device->m_fxHeap)::adopt(data.heap);

    Rc<FxSlot> slot = new FxSlot();
    slot->scaler = decltype(slot->scaler)::adopt(data.scaler);
    if (data.output) {
      Rc<MtlTextureImpl> tex = new MtlTextureImpl();
      tex->owned = WmtTexture::adopt(data.output);
      tex->texture.tex = data.output;
      tex->gpuResourceId = data.resource_id;
      tex->format = MtlFormat::BGRA8Unorm;
      tex->extent = { key[2], key[3], 1 };
      tex->m_info.format = tex->format;
      tex->m_info.extent = tex->extent;
      tex->m_info.usage = data.usage;
      tex->bytes = data.bytes;
      tex->residencyDevice = m_device.ptr();
      m_device->memAdd(tex->info.category, data.bytes);
      m_device->residency().allocCreated(data.output, data.bytes);

      Rc<MtlTextureViewImpl> view = new MtlTextureViewImpl();
      view->view.tex = data.output;
      view->gpuResourceId = data.resource_id;
      view->key.format = tex->format;
      view->image = tex;
      slot->output = view;
    }
    slot->allocator = WmtAllocator::adopt(MTLDevice_newCommandAllocator(m_device->wmtDevice()));
    if (!slot->allocator) {
      logFx(WMTFXPressure);
      return pool.fail(WMTFXPressure);
    }
    return slot;
  }

  WMTFXStatus MtlContextImpl::presentUpscale(const MtlAcquiredDrawable& drawable,
                                              const Rc<MtlTexture>& src, MtlRect fit) {
    static const bool enabled = fx::enabled(std::getenv("D9MT_METALFX"));
    if (!enabled || m_fx.unsupported)
      return WMTFXUnsupported;
    if (!src || !drawable.texture || !drawable.view ||
        !fx::eligible(src->extent.width, src->extent.height, fit.width, fit.height))
      return WMTFXInvalid;
    return encodeUpscale(m_fx, src, drawable.view, fit, drawable.framebufferOnly, false);
  }

  void MtlContextImpl::upscaleTexture(const Rc<MtlTextureView>& src, const Rc<MtlTextureView>& dst,
                                     float scale, const char* trigger) {
    const auto se = src->image->extent, de = dst->image->extent;
    const MtlRect fit = {0, 0, de.width, de.height};
    const bool success = encodeUpscale(m_fxScene, src->image, dst, fit, false, true) == WMTFXSuccess;
    if (!success) {
      MtlOffset3D dstBox[2], srcBox[2];
      fx::blitBoxes(fit, se.width, se.height, dstBox, srcBox);
      blitTextureViewImpl(dst, dstBox, src, srcBox, MtlSamplerFilter::Linear, false, true);
    }
    commitSceneScale();

    static const bool trace = fx::enabled(std::getenv("D9MT_METALFX_TRACE"));
    if (trace) {
      static thread_local std::string last;
      auto line = str::format("D9MT-FX-SCENE: scale=", scale, " scaled=", se.width, "x", se.height,
        " native=", de.width, "x", de.height, " trigger=", trigger, " route=", success ? "fx" : "linear");
      if (last != line) {
        Logger::info(line);
        last = std::move(line);
      }
    }
  }

  WMTFXStatus MtlContextImpl::encodeUpscale(fx::Pool<Rc<FxSlot>>& pool, const Rc<MtlTexture>& src,
                                            const Rc<MtlTextureView>& dstView, MtlRect fit,
                                            bool framebufferOnly, bool direct) {
    const auto& dst = dstView->image;
    if (pool.unsupported)
      return WMTFXUnsupported;
    if (!src || !dst || m_fxPrefix) {
      logFx(WMTFXInvalid);
      return WMTFXInvalid;
    }
    const MtlSize se = src->extent, de = dst->extent;
    if (src->format != MtlFormat::BGRA8Unorm || dst->format != src->format ||
        src->info().type != MtlImageType::e2D || src->info().sampleCount != 1 ||
        src->info().numLayers != 1 || dst->info().sampleCount != 1 ||
        !fx::sceneEligible(se.width, se.height, fit.width, fit.height) ||
        (direct && (framebufferOnly || fit.x || fit.y || fit.width != de.width || fit.height != de.height ||
          src.ptr() == dst.ptr() || !(dst->info().usage & MtlTextureUsageShaderWrite)))) {
      if (!std::exchange(m_fxRejected[direct], true))
        Logger::warn(str::format("MetalFX: rejected the ", direct ? "scene" : "present", " upscale from ",
          se.width, "x", se.height, " to ", fit.width, "x", fit.height,
          " (formats ", uint32_t(src->format), "/", uint32_t(dst->format),
          ", samples ", src->info().sampleCount, "/", dst->info().sampleCount,
          ", output usage ", dst->info().usage, "), using linear blit"));
      return WMTFXInvalid;
    }

    const fx::Key key = { se.width, se.height, fit.width, fit.height };
    if (unlikely(m_clearVisitCarry && m_completePending && !m_visitDrawing)) {
      prof::bump(prof::CntPassCloseXfer);
      closePass();
    }
    auto& submissions = m_device->submissions();
    uint64_t completed = submissions.completedSerialCached();
    if (pool.key == key && pool.slots.front() &&
        std::none_of(pool.slots.begin(), pool.slots.end(),
          [completed](const auto& entry) { return entry && entry->serial <= completed; }))
      completed = submissions.completedSerial();
    const obj_handle_t directOut = direct ? dst->texture.tex : 0u;
    auto slot = pool.acquire(key, completed,
      [this, &pool, directOut](const Rc<FxSlot>& first) { return createFxSlot(pool, first, directOut); });
    if (!slot) {
      if (pool.slots.back())
        logFx(WMTFXPressure);
      return pool.failure;
    }
    if (!direct && slot->output == nullptr)
      return WMTFXInvalid;

    auto tail = WmtCommandBuffer::adopt(MTLDevice_newMTL4CommandBuffer(m_device->wmtDevice()));
    const auto& output = direct ? dst : slot->output->image;
    if (tail && slot->serial)
      MTL4CommandAllocator_reset(slot->allocator.handle());
    if (!tail || !MTL4CommandBuffer_encodeSpatialScale(tail.handle(), slot->allocator.handle(),
          slot->scaler.handle(), src->texture.tex, output->texture.tex)) {
      pool.slots = {};
      pool.fail(WMTFXEncodeFailed);
      logFx(WMTFXEncodeFailed);
      return WMTFXEncodeFailed;
    }

    prepareDirectEncode(uint32_t(prof::CntPassCloseXfer));
    if (m_attOpt) {
      attRead(src.ptr(), rstore::Reason::Present);
      if (direct)
        attOverwrite(dst.ptr());
      else
        attWrite(output.ptr(), rstore::Reason::Present);
    }
    noteTransferRead(src.ptr());
    noteTextureBackingUsed(src.ptr());
    if (direct)
      noteTextureBackingUsed(dst.ptr());
    flushFramePasses();
    MTL4CommandBuffer_endCommandBuffer(m_cmdbuf.handle());
    m_fxPrefix = m_cmdbuf.detach();
    retireBatch().objects.push_back(m_fxPrefix);
    m_cmdbuf = std::move(tail);

    fx::record(m_keepAlive, src, dst, slot, m_currentSerial);
    src->setTrackingSerial(m_currentSerial);
    output->setTrackingSerial(m_currentSerial);
    lifetime::noteUse(src->texture.tex, m_currentSerial, lifetime::Use::Sampled);
    lifetime::noteUse(output->texture.tex, m_currentSerial, lifetime::Use::CopyDst);

    if (!direct) {
      const bool bars = fit.width != de.width || fit.height != de.height;
      if (!bars && fx::copyAllowed(framebufferOnly, output->format, dst->format)) {
        copyTexture(dst, {}, {}, output, {}, {}, de);
      } else {
        MtlOffset3D dstBox[2], srcBox[2];
        fx::blitBoxes(fit, fit.width, fit.height, dstBox, srcBox);
        if (!blitTextureView(dstView, dstBox, slot->output, srcBox, MtlSamplerFilter::Nearest, bars)) {
          logFx(WMTFXInvalid);
          return WMTFXInvalid;
        }
      }
    }
    logFx(WMTFXSuccess);
    return WMTFXSuccess;
  }

  namespace {
    void computeBufferImagePitch(
        MtlFormat format, MtlSize extent,
        MtlDeviceSize rowAlign, MtlDeviceSize sliceAlign,
        MtlDeviceSize& bytesPerRow, MtlDeviceSize& bytesPerImage) {
      const MtlFormatInfo* fi = lookupFormatInfo(format);
      const uint32_t elementSize = fi->elementSize ? fi->elementSize : 4u;
      const uint32_t bw = fi->blockWidth  ? fi->blockWidth  : 1u;
      const uint32_t bh = fi->blockHeight ? fi->blockHeight : 1u;
      auto alignUp = [](MtlDeviceSize v, MtlDeviceSize a) {
        return a > 1u ? (v + a - 1u) / a * a : v;
      };
      bytesPerRow   = alignUp(MtlDeviceSize((extent.width + bw - 1u) / bw) * elementSize, rowAlign);
      bytesPerImage = extent.depth > 1u
        ? alignUp(bytesPerRow * ((extent.height + bh - 1u) / bh), sliceAlign)
        : 0u;
    }
  }

  void MtlContextImpl::copyBufferToTexture(const Rc<MtlTexture>& dst, MtlSubresourceLayers dstSub, MtlOrigin dstOff, MtlSize extent,
                                           const Rc<MtlBuffer>& src, MtlDeviceSize off, MtlDeviceSize rowAlign,
                                           MtlDeviceSize sliceAlign, MtlFormat format) {
    auto* d = static_cast<MtlTextureImpl*>(dst.ptr());
    auto* s = static_cast<MtlBufferImpl*>(src.ptr());
    if (!d || !s)
      return;
    prepareDirectEncode(uint32_t(prof::CntPassCloseXfer));
    if (m_attOpt)
      attWrite(d, rstore::Reason::Upload);
    d->setTrackingSerial(m_currentSerial);
    s->setTrackingSerial(m_currentSerial);
    noteTextureBackingUsed(d);
    WMTSize   size   = { extent.width, extent.height, extent.depth };
    WMTOrigin origin = { uint64_t(dstOff.x), uint64_t(dstOff.y), uint64_t(dstOff.z) };
    MtlDeviceSize bytesPerRow = 0u, bytesPerImage = 0u;
    computeBufferImagePitch(format != MtlFormat::Invalid ? format : d->format,
      extent, rowAlign, sliceAlign, bytesPerRow, bytesPerImage);
    const obj_handle_t sbuf = s->handle.buf;
    const obj_handle_t dtex = d->texture.tex;
    lifetime::noteUse(dtex, m_currentSerial, lifetime::Use::CopyDst);
    encodeDirect([this, keepD = dst, keepS = src, sbuf, dtex, off,
                  bytesPerRow, bytesPerImage, size, dstSub, origin]
                 (obj_handle_t cmdbuf) {
      obj_handle_t enc = MTL4CommandBuffer_computeCommandEncoder(cmdbuf);
      MTL4ComputeCommandEncoder_copyFromBufferToTexture(
        enc, sbuf, off, bytesPerRow, bytesPerImage, size,
        dtex, dstSub.baseLayer, dstSub.mipLevel, origin);
      emitProducerBarrier(enc, uint64_t(WMTStageBlit | WMTStageDispatch));
      MTLCommandEncoder_endEncoding(enc);
      NSObject_release(enc);
    });
  }

  void MtlContextImpl::copyTextureToBuffer(const Rc<MtlBuffer>& dst, MtlDeviceSize off, MtlDeviceSize rowAlign,
                                           MtlDeviceSize sliceAlign, MtlFormat format, const Rc<MtlTexture>& src,
                                           MtlSubresourceLayers srcSub, MtlOrigin srcOff, MtlSize extent) {
    auto* d = static_cast<MtlBufferImpl*>(dst.ptr());
    auto* s = static_cast<MtlTextureImpl*>(src.ptr());
    if (!d || !s)
      return;
    prepareDirectEncode(uint32_t(prof::CntPassCloseXfer));
    if (m_attOpt)
      attRead(s, rstore::Reason::Readback);
    d->setTrackingSerial(m_currentSerial);
    s->setTrackingSerial(m_currentSerial);
    noteTextureBackingUsed(s);
    noteTransferRead(s);
    WMTOrigin origin = { uint64_t(srcOff.x), uint64_t(srcOff.y), uint64_t(srcOff.z) };
    WMTSize   size   = { extent.width, extent.height, extent.depth };
    MtlDeviceSize bytesPerRow = 0u, bytesPerImage = 0u;
    computeBufferImagePitch(format != MtlFormat::Invalid ? format : s->format,
      extent, rowAlign, sliceAlign, bytesPerRow, bytesPerImage);
    const obj_handle_t stex = s->texture.tex;
    const obj_handle_t dbuf = d->handle.buf;
    lifetime::noteUse(stex, m_currentSerial, lifetime::Use::CopySrc);
    encodeDirect([this, keepD = dst, keepS = src, stex, dbuf, off,
                  bytesPerRow, bytesPerImage, size, srcSub, origin]
                 (obj_handle_t cmdbuf) {
      obj_handle_t enc = MTL4CommandBuffer_computeCommandEncoder(cmdbuf);
      MTL4ComputeCommandEncoder_copyFromTextureToBuffer(
        enc, stex, srcSub.baseLayer, srcSub.mipLevel, origin, size,
        dbuf, off, bytesPerRow, bytesPerImage);
      emitProducerBarrier(enc, uint64_t(WMTStageBlit | WMTStageDispatch));
      MTLCommandEncoder_endEncoding(enc);
      NSObject_release(enc);
    });
  }

  bool MtlContextImpl::passTargetsMatch(const MtlExtent3D& extent) const {
    auto matches = [&] (const Rc<MtlTextureView>& view) {
      return !view || (view->image && view->image->mipLevelExtent(view->key.baseMip) == extent);
    };
    for (const auto& view : m_pass.targets.color)
      if (!matches(view))
        return false;
    return matches(m_pass.targets.depthStencil);
  }

  bool MtlContextImpl::tryFoldPresentResolve(const Rc<MtlTexture>& dst, const Rc<MtlTexture>& src) {
    if (!m_attOpt || !m_pass.active || m_pass.encoder || m_visitPending || m_visitDrawing
     || (d9mtdbg::flags() & d9mtdbg::NoAttachOpt))
      return false;
    return passTargetsMatch(src->info().extent) && attachResolve(dst, src, true);
  }

  bool MtlContextImpl::attachResolve(const Rc<MtlTexture>& dst, const Rc<MtlTexture>& src, bool present) {
    auto* d = static_cast<MtlTextureImpl*>(dst.ptr());
    auto* s = static_cast<MtlTextureImpl*>(src.ptr());
    for (uint32_t i = 0u; i < MtlRenderTargets::MaxColorTargets; i++) {
      const Rc<MtlTextureView>& v = m_pass.targets.color[i];
      if (v == nullptr || v->image.ptr() != src.ptr() || m_pass.resolveTo[i] != nullptr
       || v->key.format != s->format || v->key.baseMip || v->key.baseLayer)
        continue;
      if (present && (v->key.layerCount != 1u || (m_pass.discardMask & (1u << i))))
        continue;
      m_pass.presentResolve = present;
      d->setTrackingSerial(m_currentSerial);
      s->setTrackingSerial(m_currentSerial);
      d->attColor.content = d->attDepth.content = d->attStencil.content = attopt::Content::Defined;
      m_pass.resolveTo[i] = dst;
      if (unlikely(prof::g_profEnabled)) {
        const MtlImageInfo& si = src->info();
        const MtlFormatInfo* sfi = lookupFormatInfo(si.format);
        m_rs[rstats::ResolveFolded]++;
        m_rs[rstats::BytesSaved] += uint64_t(si.extent.width) * si.extent.height *
          std::max(si.sampleCount, 1u) * (sfi->elementSize ? sfi->elementSize : 4u);
      }
      return true;
    }
    return false;
  }

  bool MtlContextImpl::attachDepthResolve(const Rc<MtlTexture>& dst, const Rc<MtlTexture>& src,
                                          const MtlResolveRegion& region, uint8_t depthFilter) {
    if (!m_foldDepthResolve || !m_pass.active || m_pass.encoder || m_pass.resolveDs != nullptr
     || (d9mtdbg::flags() & d9mtdbg::NoAttachOpt))
      return false;
    auto* d = static_cast<MtlTextureImpl*>(dst.ptr());
    auto* s = static_cast<MtlTextureImpl*>(src.ptr());

    // The pass writes `dst` tile by tile while its draws run, so none of them may sample it. The
    // bindings show that only for a pass that began after `dst` was first seen here. A drawing
    // visit inside the pass has a later epoch than the pass.
    if (m_dsResolveDst != d) {
      m_dsResolveDst      = d;
      m_dsResolveDstEpoch = m_attEpoch;
    }
    if (m_pass.epoch <= m_dsResolveDstEpoch || m_dsResolveUnboundEpoch >= m_pass.epoch || attSampled(d))
      return false;

    const Rc<MtlTextureView>& v = m_pass.targets.depthStencil;
    const MtlExtent3D extent = src->info().extent;
    if (v == nullptr || v->image != src || v->key.format != s->format || v->key.baseMip || v->key.baseLayer
     || region.srcSubresource.mipLevel || region.srcSubresource.baseLayer
     || region.dstSubresource.mipLevel || region.dstSubresource.baseLayer
     || region.srcOffset.x || region.srcOffset.y || region.dstOffset.x || region.dstOffset.y
     || region.extent.width != extent.width || region.extent.height != extent.height
     || dst->info().extent != extent || !passTargetsMatch(extent))
      return false;

    static std::atomic<bool> s_logged = { false };   // devices record on threads of their own
    if (unlikely(!s_logged.load(std::memory_order_relaxed)) && !s_logged.exchange(true))
      Logger::info("D9MT: foldDepthResolve: an MSAA depth-stencil resolve folded into the pass that drew it");

    d->setTrackingSerial(m_currentSerial);
    s->setTrackingSerial(m_currentSerial);
    noteTextureBackingUsed(d);
    d->attColor.content = d->attDepth.content = d->attStencil.content = attopt::Content::Defined;
    m_pass.resolveDs       = dst;
    m_pass.resolveDsFilter = depthFilter;
    if (unlikely(prof::g_profEnabled)) {
      m_rs[rstats::ResolveFolded]++;
      m_rs[rstats::BytesSaved] += uint64_t(extent.width) * extent.height *
        src->info().sampleCount * lookupFormatInfo(s->format)->elementSize;
    }
    return true;
  }

  void MtlContextImpl::resolveTexture(const Rc<MtlTexture>& dst, const Rc<MtlTexture>& src,
                                      MtlResolveRegion region, MtlFormat format,
                                      MtlResolveMode color, MtlResolveMode stencil) {
    (void)stencil;
    if (unlikely(m_visitDrawing))
      abortDrawingVisit(ShadowFallbackReason::Transfer);
    else
      realizeVisit();   // never fold into an open pass a visit has left: its later draws would be resolved too
    if (m_pass.active && m_pass.hasReorderedVisits)
      noteReorderFallback(ShadowFallbackReason::Transfer);
    auto* d = static_cast<MtlTextureImpl*>(dst.ptr());
    auto* s = static_cast<MtlTextureImpl*>(src.ptr());
    if (!d || !s)
      return;

    const MtlFormatInfo* fi = lookupFormatInfo(
      format != MtlFormat::Invalid ? format : s->format);
    const bool isDs = (fi->flags & (MtlFormatFlagDepth | MtlFormatFlagStencil)) != 0u;

    if (src->info().sampleCount <= 1u) {
      static bool warned = false;
      if (!warned) {
        warned = true;
        Logger::warn(str::format("MtlContextImpl::resolveTexture: single-sampled source, plain copy (",
          isDs ? "depth-stencil" : "color", ", fmt=", uint32_t(s->format), ")"));
      }
      if (unlikely(s->format != d->format))
        return;
      MtlSize extent = region.extent;
      extent.depth = std::max(extent.depth, 1u);
      copyTexture(dst, region.dstSubresource, region.dstOffset,
                  src, region.srcSubresource, region.srcOffset, extent);
      return;
    }

    if (isDs) {
      resolveDepthStencil(dst, src, region, fi, color);
      return;
    }

    const MtlExtent3D srcExtent = src->mipLevelExtent(region.srcSubresource.mipLevel);
    // The render area is the whole source: a smaller resolve texture is undefined in Metal
    // (whatever the GPU then writes, or not). StretchRect resolves a sub-rect through the
    // source's resolve image, so this is a caller's bug: nothing is resolved.
    const MtlExtent3D dstExtent = dst->mipLevelExtent(region.dstSubresource.mipLevel);
    if (unlikely(dstExtent.width < srcExtent.width || dstExtent.height < srcExtent.height)) {
      static bool warned = false;
      if (!warned) {
        warned = true;
        Logger::warn(str::format("MtlContextImpl::resolveTexture: destination ", dstExtent.width, "x",
          dstExtent.height, " smaller than the source ", srcExtent.width, "x", srcExtent.height, ", skipped"));
      }
      return;
    }
    if (unlikely(region.srcOffset.x || region.srcOffset.y
              || region.dstOffset.x || region.dstOffset.y
              || region.extent.width  < srcExtent.width
              || region.extent.height < srcExtent.height)) {
      static bool warned = false;
      if (!warned) {
        warned = true;
        Logger::warn("MtlContextImpl::resolveTexture: partial region resolved as full subresource");
      }
    }

    // The pass rendering the source is still open and has no encoder yet:
    // resolve with its store action instead of loading every sample again
    // in a pass of its own.
    if (m_attOpt && m_pass.active && !m_pass.encoder
     && !(d9mtdbg::flags() & d9mtdbg::NoAttachOpt)
     && !region.srcOffset.x && !region.srcOffset.y && !region.dstOffset.x && !region.dstOffset.y
     && region.extent.width >= srcExtent.width && region.extent.height >= srcExtent.height
     && !region.srcSubresource.mipLevel && !region.srcSubresource.baseLayer
     && !region.dstSubresource.mipLevel && !region.dstSubresource.baseLayer
     && d->format == s->format && dst->info().sampleCount <= 1u) {
      if (attachResolve(dst, src, false)) {
        prof::bump(prof::CntPassCloseBlit);
        closePass();
        return;
      }
    }

    prepareDirectEncode(uint32_t(prof::CntPassCloseBlit));
    if (m_attOpt) {
      attRead(s, rstore::Reason::Resolve);
      attWrite(d, rstore::Reason::Resolve);
    }

    d->setTrackingSerial(m_currentSerial);
    s->setTrackingSerial(m_currentSerial);
    noteTransferRead(s);

    WMTRenderPassInfo info = {};
    info.colors[0].texture         = s->texture.tex;
    info.colors[0].load_action     = WMTLoadActionLoad;
    if (unlikely(prof::g_profEnabled) && region.present)
      m_rs[rstats::PresentFallback]++;
    info.colors[0].store_action    = WMTStoreActionMultisampleResolve;
    info.colors[0].level           = region.srcSubresource.mipLevel;
    info.colors[0].slice           = region.srcSubresource.baseLayer;
    info.colors[0].resolve_texture = d->texture.tex;
    info.colors[0].resolve_level   = region.dstSubresource.mipLevel;
    info.colors[0].resolve_slice   = region.dstSubresource.baseLayer;
    info.render_target_width       = srcExtent.width;
    info.render_target_height      = srcExtent.height;
    encodeDirect([this, keepD = dst, keepS = src, info](obj_handle_t cmdbuf) mutable {
      obj_handle_t enc = newRenderEncoder(cmdbuf, &info);
      emitProducerBarrier(enc, uint64_t(WMTStageFragment));
      MTLCommandEncoder_endEncoding(enc);
      NSObject_release(enc);
    });
  }

  void MtlContextImpl::resolveDepthStencil(const Rc<MtlTexture>& dst, const Rc<MtlTexture>& src,
                                           const MtlResolveRegion& region, const MtlFormatInfo* fi,
                                           MtlResolveMode depthMode) {
    auto* d = static_cast<MtlTextureImpl*>(dst.ptr());
    auto* s = static_cast<MtlTextureImpl*>(src.ptr());
    const bool hasDepth   = (fi->flags & MtlFormatFlagDepth) != 0u;
    const bool hasStencil = (fi->flags & MtlFormatFlagStencil) != 0u;

    // (a resolve texture smaller than the render area, the whole source, is undefined in Metal)
    const MtlExtent3D srcSize = src->mipLevelExtent(region.srcSubresource.mipLevel);
    const MtlExtent3D dstSize = dst->mipLevelExtent(region.dstSubresource.mipLevel);
    if (unlikely(s->format != d->format || dst->info().sampleCount > 1u
              || !(dst->info().usage & MtlTextureUsageRenderTarget)
              || dstSize.width < srcSize.width || dstSize.height < srcSize.height)) {
      static bool warned = false;
      if (!warned) {
        warned = true;
        Logger::warn(str::format("MtlContextImpl::resolveDepthStencil: incompatible dst (srcFmt=",
          uint32_t(s->format), " dstFmt=", uint32_t(d->format), " dstSamples=",
          dst->info().sampleCount, " dstUsage=", uint32_t(dst->info().usage),
          " dst ", dstSize.width, "x", dstSize.height, " src ", srcSize.width, "x", srcSize.height, "), skipped"));
      }
      return;
    }

    static bool logged = false;
    if (!logged) {
      logged = true;
      Logger::warn(str::format("MtlContextImpl::resolveDepthStencil: MSAA depth resolve via render pass (samples=",
        src->info().sampleCount, " fmt=", uint32_t(s->format), " stencil=", hasStencil ? 1 : 0, ")"));
    }

    const MtlExtent3D srcExtent = src->mipLevelExtent(region.srcSubresource.mipLevel);
    const uint8_t depthFilter = uint8_t(
        depthMode == MtlResolveMode::Min ? WMTMultisampleDepthResolveFilterMin
      : depthMode == MtlResolveMode::Max ? WMTMultisampleDepthResolveFilterMax
      : WMTMultisampleDepthResolveFilterSample0);

    if (attachDepthResolve(dst, src, region, depthFilter))
      return;

    prepareDirectEncode(uint32_t(prof::CntPassCloseBlit));
    if (m_attOpt) {
      attRead(s, rstore::Reason::Resolve);
      attWrite(d, rstore::Reason::Resolve);
    }

    d->setTrackingSerial(m_currentSerial);
    s->setTrackingSerial(m_currentSerial);
    noteTextureBackingUsed(d);
    noteTextureBackingUsed(s);
    noteTransferRead(s);

    WMTRenderPassInfo info = {};
    if (hasDepth) {
      info.depth.texture          = s->texture.tex;
      info.depth.load_action      = WMTLoadActionLoad;
      info.depth.store_action     = WMTStoreActionMultisampleResolve;
      info.depth.level            = region.srcSubresource.mipLevel;
      info.depth.slice            = region.srcSubresource.baseLayer;
      info.ds_resolve.depth_texture = d->texture.tex;
    }
    if (hasStencil) {
      info.stencil.texture        = s->texture.tex;
      info.stencil.load_action    = WMTLoadActionLoad;
      info.stencil.store_action   = WMTStoreActionMultisampleResolve;
      info.stencil.level          = region.srcSubresource.mipLevel;
      info.stencil.slice          = region.srcSubresource.baseLayer;
      info.ds_resolve.stencil_texture = d->texture.tex;
    }
    info.ds_resolve.level          = region.dstSubresource.mipLevel;
    info.ds_resolve.slice          = region.dstSubresource.baseLayer;
    info.ds_resolve.depth_filter   = depthFilter;
    info.ds_resolve.stencil_filter = uint8_t(WMTMultisampleStencilResolveFilterSample0);
    info.render_target_width       = srcExtent.width;
    info.render_target_height      = srcExtent.height;
    encodeDirect([this, keepD = dst, keepS = src, info](obj_handle_t cmdbuf) mutable {
      obj_handle_t enc = newRenderEncoder(cmdbuf, &info);
      emitProducerBarrier(enc, uint64_t(WMTStageFragment));
      MTLCommandEncoder_endEncoding(enc);
      NSObject_release(enc);
    });
  }

  bool MtlContextImpl::ensureBlitPipeline() {
    if (m_blitVs != nullptr && m_blitFs != nullptr)
      return true;
    if (m_blitInitFailed)
      return false;

    m_blitVs = m_device->createShaderFunction(
      MtlShaderStage::Vertex, g_blitMetallib, size_t(g_blitMetallibSize),
      g_blitMetallibCompat, size_t(g_blitMetallibCompatSize));
    if (m_blitVs != nullptr)
      m_blitVs->entryName = "blitVsMain";
    m_blitFs = m_device->createShaderFunction(
      MtlShaderStage::Fragment, g_blitMetallib, size_t(g_blitMetallibSize),
      g_blitMetallibCompat, size_t(g_blitMetallibCompatSize));
    if (m_blitFs != nullptr)
      m_blitFs->entryName = "blitFsMain";
    m_fillFs = m_device->createShaderFunction(
      MtlShaderStage::Fragment, g_blitMetallib, size_t(g_blitMetallibSize),
      g_blitMetallibCompat, size_t(g_blitMetallibCompatSize));
    if (m_fillFs != nullptr)
      m_fillFs->entryName = "fillFsMain";
    m_depthClearVs = m_device->createShaderFunction(
      MtlShaderStage::Vertex, g_blitMetallib, size_t(g_blitMetallibSize),
      g_blitMetallibCompat, size_t(g_blitMetallibCompatSize));
    if (m_depthClearVs != nullptr)
      m_depthClearVs->entryName = "depthClearVsMain";

    MtlSamplerKey key = {};
    key.addressU = key.addressV = key.addressW = MtlSamplerAddressMode::ClampToEdge;
    key.mipMode  = MtlSamplerMipMode::None;
    key.minFilter = key.magFilter = MtlSamplerFilter::Nearest;
    m_blitSamplers[0] = m_device->createSampler(key);
    key.minFilter = key.magFilter = MtlSamplerFilter::Linear;
    m_blitSamplers[1] = m_device->createSampler(key);

    if (m_blitVs == nullptr || m_blitFs == nullptr || m_fillFs == nullptr
     || m_depthClearVs == nullptr
     || m_blitSamplers[0] == nullptr || m_blitSamplers[1] == nullptr) {
      Logger::err("MtlContextImpl: meta-blit pipeline init failed");
      m_blitVs = nullptr;
      m_blitFs = nullptr;
      m_fillFs = nullptr;
      m_depthClearVs = nullptr;
      m_blitInitFailed = true;
      return false;
    }
    return true;
  }

  void MtlContextImpl::clearImageView(const Rc<MtlTextureView>& view, MtlOrigin offset,
                                      MtlSize extent, MtlAspectMask aspects,
                                      MtlClearValue value) {
    if (view == nullptr || view->image == nullptr)
      return;
    if (!(aspects & MtlAspectColor)) {
      clearDepthStencilRect(view, offset, extent, aspects, value);
      return;
    }

    const MtlExtent3D mipExtent = view->image->mipLevelExtent(view->key.baseMip);
    const bool fullRect = offset.x == 0u && offset.y == 0u
                       && extent.width  >= mipExtent.width
                       && extent.height >= mipExtent.height;

    if (fullRect) {
      /* End an active pass in either mode (a second encoder can't be opened
       * while it is live) and execute pending clears first, so an older
       * folded clear on this image can't land after this one. */
      if (unlikely(m_visitDrawing))
        abortDrawingVisit(ShadowFallbackReason::Transfer);
      else
        realizeVisit();
      if (m_pass.active) {
        if (unlikely(m_pass.hasReorderedVisits))
          noteReorderFallback(ShadowFallbackReason::Transfer);
        prof::bump(prof::CntPassCloseClear);
        if (unlikely(prof::g_profEnabled))
          m_rs[rstats::ClearsOpen]++;
        closePass();
      }
      flushPendingClears();
      if (unlikely(prof::g_profEnabled))
        m_rs[rstats::ClearsViewFull]++;
      PendingPass saved = std::move(m_pass);
      m_pass = PendingPass();
      m_pass.targets.color[0] = view;
      m_pass.clearColor[0]    = true;
      m_pass.clearValues[0]   = value;
      m_pass.pending          = true;
      prof::bump(prof::CntPassCloseClear);
      materializePass();
      closePass();
      m_pass = std::move(saved);
      return;
    }

    /* Metal load-action clears are scissor-blind, so a sub-rect fill needs
     * a scissored solid-color draw instead. */
    if (!ensureBlitPipeline())
      return;

    uint32_t x1 = std::min(offset.x + extent.width,  mipExtent.width);
    uint32_t y1 = std::min(offset.y + extent.height, mipExtent.height);
    if (offset.x >= x1 || offset.y >= y1)
      return;

    RenderPsoKey key = {};
    key.vsCookie              = uint64_t(m_blitVs->library);
    key.fsCookie              = uint64_t(m_fillFs->library);
    key.colors[0].pixelFormat = uint32_t(view->key.format);
    key.colorCount            = 1u;
    key.sampleCount           = uint8_t(std::max(view->image->info().sampleCount, 1u));
    obj_handle_t pso = m_psoCache.getSync(
      key, m_blitVs->library, m_fillFs->library,
      m_blitVs->entryName, m_fillFs->entryName);
    if (!pso)
      return;
    if (unlikely(prof::g_profEnabled))
      m_rs[rstats::ClearsRect]++;

    prepareDirectEncode(uint32_t(prof::CntPassCloseClear));
    if (m_attOpt)
      attWrite(view->image.ptr(), rstore::Reason::PartialClear);

    auto* tv = static_cast<MtlTextureViewImpl*>(view.ptr());
    view->image->setTrackingSerial(m_currentSerial);
    m_keepAlive.push_back(view);

    WMTRenderPassInfo info = {};
    info.colors[0].texture      = tv->owned.handle();
    info.colors[0].load_action  = WMTLoadActionLoad;
    info.colors[0].store_action = WMTStoreActionStore;
    info.render_target_width    = mipExtent.width;
    info.render_target_height   = mipExtent.height;

    WMTViewport vp = {};
    vp.originX = double(offset.x);
    vp.originY = double(offset.y);
    vp.width   = double(x1 - offset.x);
    vp.height  = double(y1 - offset.y);
    vp.znear   = 0.0;
    vp.zfar    = 1.0;
    WMTScissorRect sc = {};
    sc.x      = offset.x;
    sc.y      = offset.y;
    sc.width  = x1 - offset.x;
    sc.height = y1 - offset.y;

    float params[8] = {
      0.f, 0.f, 0.f, 0.f,
      value.color.r, value.color.g, value.color.b, value.color.a,
    };
    RingSlice rs = m_device->uploadRing().allocate(sizeof(params), 256u);
    if (rs.cpuPtr)
      std::memcpy(rs.cpuPtr, params, sizeof(params));

    obj_handle_t table = selectBlitArgTable();
    MTL4ArgumentTable_setAddress(table, rs.gpuAddress, 0u);

    encodeDirect([this, keepView = view, info, pso, vp, sc, table]
                 (obj_handle_t cmdbuf) mutable {
      obj_handle_t enc = newRenderEncoder(cmdbuf, &info);
      MTL4RenderCommandEncoder_setRenderPipelineState(enc, pso);
      MTL4RenderCommandEncoder_setViewport(enc, vp);
      MTL4RenderCommandEncoder_setScissorRect(enc, sc);
      MTL4RenderCommandEncoder_setArgumentTable(
        enc, table, uint64_t(WMTRenderStageVertex | WMTRenderStageFragment));
      MTL4RenderCommandEncoder_drawPrimitives(
        enc, WMTPrimitiveTypeTriangle, 0u, 3u, 1u, 0u);
      emitProducerBarrier(enc, uint64_t(WMTStageFragment));
      MTLCommandEncoder_endEncoding(enc);
      NSObject_release(enc);
    });
    m_dirty = DirtyEverything;
  }

  void MtlContextImpl::clearDepthStencilRect(const Rc<MtlTextureView>& view, MtlOrigin offset,
                                             MtlSize extent, MtlAspectMask aspects,
                                             MtlClearValue value) {
    const MtlFormatInfo* fi = lookupFormatInfo(view->key.format);
    const bool hasDepth   = (fi->flags & MtlFormatFlagDepth) != 0u;
    const bool hasStencil = (fi->flags & MtlFormatFlagStencil) != 0u;
    const bool clearDepth   = hasDepth   && (aspects & MtlAspectDepth) != 0u;
    const bool clearStencil = hasStencil && (aspects & MtlAspectStencil) != 0u;
    if (!clearDepth && !clearStencil)
      return;

    if (!ensureBlitPipeline())
      return;

    const MtlExtent3D mipExtent = view->image->mipLevelExtent(view->key.baseMip);
    uint32_t x1 = std::min(offset.x + extent.width,  mipExtent.width);
    uint32_t y1 = std::min(offset.y + extent.height, mipExtent.height);
    if (offset.x >= x1 || offset.y >= y1)
      return;

    RenderPsoKey key = {};
    key.vsCookie      = uint64_t(m_depthClearVs->library);
    key.fsCookie      = 0u;
    key.colorCount    = 0u;
    key.sampleCount   = uint8_t(std::max(view->image->info().sampleCount, 1u));
    obj_handle_t pso = m_psoCache.getSync(
      key, m_depthClearVs->library, 0u, m_depthClearVs->entryName, nullptr);
    if (!pso)
      return;
    if (unlikely(prof::g_profEnabled))
      m_rs[rstats::ClearsRectDs]++;

    MtlDepthStencilState ds = {};
    ds.depthTest      = true;
    ds.depthCompareOp = MtlCompareFunction::Always;
    ds.depthWrite     = clearDepth;
    ds.stencilEnable  = clearStencil;
    if (clearStencil) {
      MtlStencilState s = {};
      s.compareOp = MtlCompareFunction::Always;
      s.failOp = s.depthFailOp = s.passOp = MtlStencilOperation::Replace;
      ds.front = ds.back = s;
    }
    obj_handle_t dsso = m_device->getDepthStencilState(ds);

    WMTViewport vp = {};
    vp.originX = double(offset.x);
    vp.originY = double(offset.y);
    vp.width   = double(x1 - offset.x);
    vp.height  = double(y1 - offset.y);
    vp.znear   = 0.0;
    vp.zfar    = 1.0;
    WMTScissorRect sc = {};
    sc.x      = offset.x;
    sc.y      = offset.y;
    sc.width  = x1 - offset.x;
    sc.height = y1 - offset.y;

    if (m_inpassClear && clearDepthStencilInPass(view, vp, sc, clearDepth, clearStencil, dsso,
                                                 value.stencil, value.depth))
      return;

    prepareDirectEncode(uint32_t(prof::CntPassCloseClear));
    if (m_attOpt)
      attWrite(view->image.ptr(), rstore::Reason::PartialClear);

    auto* tv = static_cast<MtlTextureViewImpl*>(view.ptr());
    view->image->setTrackingSerial(m_currentSerial);
    noteTextureBackingUsed(view->image.ptr());
    m_keepAlive.push_back(view);

    WMTRenderPassInfo info = {};
    if (hasDepth) {
      info.depth.texture      = tv->owned.handle();
      info.depth.load_action  = WMTLoadActionLoad;
      info.depth.store_action = WMTStoreActionStore;
      info.depth.level        = view->key.baseMip;
      info.depth.slice        = view->key.baseLayer;
    }
    if (hasStencil) {
      info.stencil.texture      = tv->owned.handle();
      info.stencil.load_action  = WMTLoadActionLoad;
      info.stencil.store_action = WMTStoreActionStore;
      info.stencil.level        = view->key.baseMip;
      info.stencil.slice        = view->key.baseLayer;
    }
    info.render_target_width  = mipExtent.width;
    info.render_target_height = mipExtent.height;

    float params[8] = {
      0.f, 0.f, 0.f, 0.f,
      value.depth, 0.f, 0.f, 0.f,
    };
    RingSlice rs = m_device->uploadRing().allocate(sizeof(params), 256u);
    if (rs.cpuPtr)
      std::memcpy(rs.cpuPtr, params, sizeof(params));

    obj_handle_t table = selectBlitArgTable();
    MTL4ArgumentTable_setAddress(table, rs.gpuAddress, 0u);

    const uint32_t stencilRef = value.stencil;
    encodeDirect([this, keepView = view, info, pso, dsso, clearStencil,
                  stencilRef, vp, sc, table]
                 (obj_handle_t cmdbuf) mutable {
      obj_handle_t enc = newRenderEncoder(cmdbuf, &info);
      MTL4RenderCommandEncoder_setRenderPipelineState(enc, pso);
      MTL4RenderCommandEncoder_setDepthStencilState(enc, dsso);
      if (clearStencil)
        MTL4RenderCommandEncoder_setStencilReferenceValue(enc, stencilRef);
      MTL4RenderCommandEncoder_setViewport(enc, vp);
      MTL4RenderCommandEncoder_setScissorRect(enc, sc);
      MTL4RenderCommandEncoder_setArgumentTable(
        enc, table, uint64_t(WMTRenderStageVertex | WMTRenderStageFragment));
      MTL4RenderCommandEncoder_drawPrimitives(
        enc, WMTPrimitiveTypeTriangle, 0u, 3u, 1u, 0u);
      emitProducerBarrier(enc, uint64_t(WMTStageFragment));
      MTLCommandEncoder_endEncoding(enc);
      NSObject_release(enc);
    });
    m_dirty = DirtyEverything;
  }

  obj_handle_t MtlContextImpl::selectBlitArgTable() {
    const size_t n = m_blitArgTables.size();

    for (int fresh = 0; fresh < 2; fresh++) {
      const uint64_t completed = fresh
        ? m_device->submissions().completedSerial()
        : m_device->submissions().completedSerialCached();
      for (size_t scan = 0u; scan < n; ++scan) {
        const size_t idx = (m_blitArgCursor + scan) % n;
        if (m_blitArgTables[idx].serial <= completed) {
          m_blitArgCursor              = uint32_t(idx + 1u);
          m_blitArgTables[idx].serial  = m_currentSerial;
          return m_blitArgTables[idx].table.handle();
        }
      }
    }

    WMTArgTableInfo ati = {};
    ati.max_buffers         = 1u;
    ati.max_textures        = 1u;
    ati.max_samplers        = 1u;
    ati.initialize_bindings = 1u;
    BlitArgTable entry;
    entry.table  = WmtArgTable::adopt(
      MTLDevice_newArgumentTable(m_device->wmtDevice(), &ati));
    entry.serial = m_currentSerial;
    m_blitArgTables.push_back(std::move(entry));
    m_blitArgCursor = uint32_t(m_blitArgTables.size());
    return m_blitArgTables.back().table.handle();
  }

  void MtlContextImpl::drawOverlay(const MtlAcquiredDrawable& dst, overlay::Display& display, uint64_t start) {
    auto* target = static_cast<MtlTextureImpl*>(dst.texture.ptr());
    const auto extent = target->extent;
    if (!extent.width || !extent.height)
      return;

    const auto now = uint64_t(high_resolution_clock::now().time_since_epoch().count());
    auto& resources = m_overlayPipelines[uint32_t(target->format)];
    if (!resources.attempted) {
      resources.attempted = true;
      WMTOverlayPipeline data = {};
      data.format = uint32_t(target->format);
      MTLDevice_newOverlayPipeline(m_device->wmtDevice(), m_device->wmtCompiler(), &data);
      resources.pipeline = WmtRenderPso::adopt(data.pipeline);
      resources.build = data.build;
      if (data.pipeline)
        m_device->residency().pipelineCreated(data.pipeline);
      if (data.atlas) {
        Rc<MtlTextureImpl> atlas = new MtlTextureImpl();
        atlas->owned = WmtTexture::adopt(data.atlas);
        atlas->gpuResourceId = data.texture_id;
        atlas->residencyDevice = m_device.ptr();
        atlas->bytes = 91 * 5 * 7;
        m_device->memAdd(atlas->info.category, atlas->bytes);
        m_device->residency().allocCreated(data.atlas, atlas->bytes);
        resources.atlas = atlas;
      }
    }
    const auto& atlas = resources.atlas;
    if (!resources.pipeline || !atlas || !atlas->gpuResourceId)
      return;

    display.update(now, m_rs[rstats::DrawArgs], double(now - start) / 1e6,
      m_overlayTiming.ms, resources.build);
    if (!display.intervals.count && m_overlayTiming.frame)
      m_overlayTiming.discontinuity = true;
    auto rect = overlay::layout(display.config, display.cols, display.rows, float(extent.width),
      float(extent.height), MetalDrawable_overlayScale(dst.drawable));

    const unsigned count = display.count;
    const auto bytes = count * sizeof(display.quads[0]);
    RingSlice slice = m_device->uploadRing().allocate(bytes, 256u);
    if (!slice.cpuPtr || !slice.gpuAddress)
      return;
    std::memcpy(slice.cpuPtr, display.quads, bytes);

    obj_handle_t table = selectBlitArgTable();
    if (!table)
      return;
    NSObject_retain(table);
    retireBatch().objects.push_back(table);
    MTL4ArgumentTable_setAddress(table, slice.gpuAddress, 0);
    MTL4ArgumentTable_setTexture(table, atlas->gpuResourceId, 0);
    lifetime::noteUse(atlas->owned.handle(), m_currentSerial, lifetime::Use::Sampled);
    NSObject_retain(resources.pipeline.handle());
    retireBatch().objects.push_back(resources.pipeline.handle());
    m_keepAlive.push_back(atlas);
    m_keepAlive.push_back(dst.texture);

    WMTRenderPassInfo info = {};
    info.colors[0].texture = target->texture.tex;
    info.colors[0].load_action = WMTLoadActionLoad;
    info.colors[0].store_action = WMTStoreActionStore;
    info.render_target_width = extent.width;
    info.render_target_height = extent.height;
    encodeDirect([this, table, info, rect, count, pso = resources.pipeline.handle()](obj_handle_t cb) mutable {
      obj_handle_t enc = newRenderEncoder(cb, &info);
      if (!enc)
        return;
      MTL4RenderCommandEncoder_setRenderPipelineState(enc, pso);
      MTL4RenderCommandEncoder_setViewport(enc, {rect.x, rect.y, rect.width, rect.height, 0, 1});
      MTL4RenderCommandEncoder_setArgumentTable(enc, table, uint64_t(WMTRenderStageVertex | WMTRenderStageFragment));
      MTL4RenderCommandEncoder_drawPrimitives(enc, WMTPrimitiveTypeTriangleStrip, 0, 4, count, 0);
      emitProducerBarrier(enc, uint64_t(WMTStageFragment));
      MTLCommandEncoder_endEncoding(enc);
      NSObject_release(enc);
    });
    m_dirty = DirtyEverything;
  }

  bool MtlContextImpl::blitTextureView(const Rc<MtlTextureView>& dstView, const MtlOffset3D dstOffsets[2],
                                       const Rc<MtlTextureView>& srcView, const MtlOffset3D srcOffsets[2],
                                       MtlSamplerFilter filter, bool clearBars) {
    return blitTextureViewImpl(dstView, dstOffsets, srcView, srcOffsets, filter, clearBars, false);
  }

  bool MtlContextImpl::blitTextureViewImpl(const Rc<MtlTextureView>& dstView, const MtlOffset3D dstOffsets[2],
                                           const Rc<MtlTextureView>& srcView, const MtlOffset3D srcOffsets[2],
                                           MtlSamplerFilter filter, bool clearBars, bool overwriteDst) {
    if (dstView == nullptr || srcView == nullptr
     || dstView->image == nullptr || srcView->image == nullptr)
      return false;

    const MtlFormatInfo* dstFi = lookupFormatInfo(dstView->key.format);
    if (unlikely(dstFi->flags & (MtlFormatFlagDepth | MtlFormatFlagStencil))) {
      Logger::err("MtlContextImpl::blitTextureView: depth-stencil destination unsupported");
      return false;
    }

    if (unlikely(srcView->key.viewType != MtlTextureViewType::e2D)) {
      static bool warned = false;
      if (!warned) { warned = true; Logger::warn("MtlContextImpl::blitTextureView: non-2D source view, sampling as 2D"); }
    }

    if (!ensureBlitPipeline())
      return false;

    int32_t dx0 = dstOffsets[0].x, dy0 = dstOffsets[0].y;
    int32_t dx1 = dstOffsets[1].x, dy1 = dstOffsets[1].y;
    float   sx0 = float(srcOffsets[0].x), sy0 = float(srcOffsets[0].y);
    float   sx1 = float(srcOffsets[1].x), sy1 = float(srcOffsets[1].y);
    if (dx0 > dx1) { std::swap(dx0, dx1); std::swap(sx0, sx1); }
    if (dy0 > dy1) { std::swap(dy0, dy1); std::swap(sy0, sy1); }
    if (dx0 == dx1 || dy0 == dy1)
      return false;

    const MtlExtent3D srcExtent = srcView->image->mipLevelExtent(srcView->key.baseMip);
    const MtlExtent3D dstExtent = dstView->image->mipLevelExtent(dstView->key.baseMip);
    if (!srcExtent.width || !srcExtent.height)
      return false;

    dx0 = std::max(dx0, 0);
    dy0 = std::max(dy0, 0);
    dx1 = std::min(dx1, int32_t(dstExtent.width));
    dy1 = std::min(dy1, int32_t(dstExtent.height));
    if (dx0 >= dx1 || dy0 >= dy1)
      return false;

    RenderPsoKey key = {};
    key.vsCookie             = uint64_t(m_blitVs->library);
    key.fsCookie             = uint64_t(m_blitFs->library);
    key.colors[0].pixelFormat = uint32_t(dstView->key.format);
    key.colorCount           = 1u;
    key.sampleCount          = uint8_t(std::max(dstView->image->info().sampleCount, 1u));
    obj_handle_t pso = m_psoCache.getSync(
      key, m_blitVs->library, m_blitFs->library,
      m_blitVs->entryName, m_blitFs->entryName);
    if (!pso)
      return false;

    const bool fullDst = overwriteDst && !clearBars && dx0 == 0 && dy0 == 0
      && dx1 == int32_t(dstExtent.width) && dy1 == int32_t(dstExtent.height);
    prepareDirectEncode(uint32_t(prof::CntPassCloseBlit));
    if (m_attOpt) {
      attRead(srcView->image.ptr(), rstore::Reason::Blit);
      if (fullDst)
        attOverwrite(dstView->image.ptr());
      else
        attWrite(dstView->image.ptr(), rstore::Reason::Blit);
    }

    auto* dstTv = static_cast<MtlTextureViewImpl*>(dstView.ptr());
    auto* srcTv = static_cast<MtlTextureViewImpl*>(srcView.ptr());
    dstView->image->setTrackingSerial(m_currentSerial);
    srcView->image->setTrackingSerial(m_currentSerial);
    noteTextureBackingUsed(dstView->image.ptr());
    noteTextureBackingUsed(srcView->image.ptr());
    noteTransferRead(srcView->image.ptr());
    m_keepAlive.push_back(dstView);
    m_keepAlive.push_back(srcView);

    WMTRenderPassInfo info = {};
    info.colors[0].texture      = dstTv->view.tex;
    info.colors[0].load_action  = clearBars ? WMTLoadActionClear
                                : (fullDst && m_attOpt) ? WMTLoadActionDontCare
                                                        : WMTLoadActionLoad;
    if (clearBars)
      info.colors[0].clear_color = { 0.0, 0.0, 0.0, 1.0 };
    info.colors[0].store_action = WMTStoreActionStore;
    info.render_target_width    = dstExtent.width;
    info.render_target_height   = dstExtent.height;

    WMTViewport vp = {};
    vp.originX = double(dx0);
    vp.originY = double(dy0);
    vp.width   = double(dx1 - dx0);
    vp.height  = double(dy1 - dy0);
    vp.znear   = 0.0;
    vp.zfar    = 1.0;
    WMTScissorRect sc = {};
    sc.x      = uint32_t(dx0);
    sc.y      = uint32_t(dy0);
    sc.width  = uint32_t(dx1 - dx0);
    sc.height = uint32_t(dy1 - dy0);

    float params[4] = {
      sx0 / float(srcExtent.width), sy0 / float(srcExtent.height),
      sx1 / float(srcExtent.width), sy1 / float(srcExtent.height),
    };
    RingSlice rs = m_device->uploadRing().allocate(sizeof(params), 256u);
    if (!rs.cpuPtr || !rs.gpuAddress)
      return false;
    std::memcpy(rs.cpuPtr, params, sizeof(params));

    obj_handle_t table = selectBlitArgTable();
    if (!table)
      return false;
    if (static_cast<MtlTextureImpl*>(dstView->image.ptr())->drawable) {
      lifetime::noteUse(dstTv->view.tex, m_currentSerial, lifetime::Use::Attachment);
      NSObject_retain(table);
      retireBatch().objects.push_back(table);
      m_keepAlive.push_back(m_blitSamplers[filter == MtlSamplerFilter::Linear ? 1u : 0u]);
    }
    MTL4ArgumentTable_setAddress(table, rs.gpuAddress, 0u);
    lifetime::noteUse(srcTv->view.tex, m_currentSerial, lifetime::Use::Sampled);
    MTL4ArgumentTable_setTexture(table, srcTv->gpuResourceId, 0u);
    auto* smp = static_cast<MtlSamplerStateImpl*>(
      m_blitSamplers[filter == MtlSamplerFilter::Linear ? 1u : 0u].ptr());
    MTL4ArgumentTable_setSamplerState(table, smp->gpuResourceId, 0u);

    encodeDirect([this, keepDst = dstView, keepSrc = srcView, info, pso, vp, sc, table]
                 (obj_handle_t cmdbuf) mutable {
      obj_handle_t enc = newRenderEncoder(cmdbuf, &info);
      MTL4RenderCommandEncoder_setRenderPipelineState(enc, pso);
      MTL4RenderCommandEncoder_setViewport(enc, vp);
      MTL4RenderCommandEncoder_setScissorRect(enc, sc);
      MTL4RenderCommandEncoder_setArgumentTable(
        enc, table, uint64_t(WMTRenderStageVertex | WMTRenderStageFragment));
      MTL4RenderCommandEncoder_drawPrimitives(
        enc, WMTPrimitiveTypeTriangle, 0u, 3u, 1u, 0u);
      emitProducerBarrier(enc, uint64_t(WMTStageFragment));
      MTLCommandEncoder_endEncoding(enc);
      NSObject_release(enc);
    });

    m_dirty = DirtyEverything;
    return true;
  }

  void MtlContextImpl::generateMipmaps(const Rc<MtlTextureView>& view, MtlSamplerFilter) {
    if (view == nullptr)
      return;
    auto* tv = static_cast<MtlTextureViewImpl*>(view.ptr());
    obj_handle_t tex = view->image != nullptr
      ? static_cast<MtlTextureImpl*>(view->image.ptr())->owned.handle()
      : tv->owned.handle();
    if (!tex)
      return;
    prepareDirectEncode(uint32_t(prof::CntPassCloseXfer));
    if (m_attOpt)
      attWrite(view->image.ptr(), rstore::Reason::MipGen);
    if (view->image != nullptr) {
      view->image->setTrackingSerial(m_currentSerial);
      noteTransferRead(view->image.ptr());
    }
    lifetime::noteUse(tex, m_currentSerial, lifetime::Use::CopyDst);
    encodeDirect([this, keepView = view, tex](obj_handle_t cmdbuf) {
      obj_handle_t enc = MTL4CommandBuffer_computeCommandEncoder(cmdbuf);
      MTL4ComputeCommandEncoder_generateMipmaps(enc, tex);
      emitProducerBarrier(enc, uint64_t(WMTStageBlit | WMTStageDispatch));
      MTLCommandEncoder_endEncoding(enc);
      NSObject_release(enc);
    });
  }

  void MtlContextImpl::initBuffer(const Rc<MtlBuffer>& buffer) {
    auto* b = static_cast<MtlBufferImpl*>(buffer.ptr());
    if (!b)
      return;
    prepareDirectEncode(uint32_t(prof::CntPassCloseXfer));
    b->setTrackingSerial(m_currentSerial);
    const obj_handle_t buf  = b->handle.buf;
    const uint64_t     size = b->size;
    encodeDirect([this, keep = buffer, buf, size](obj_handle_t cmdbuf) {
      obj_handle_t enc = MTL4CommandBuffer_computeCommandEncoder(cmdbuf);
      MTL4ComputeCommandEncoder_fillBuffer(enc, buf, 0u, size, 0u);
      emitProducerBarrier(enc, uint64_t(WMTStageBlit | WMTStageDispatch));
      MTLCommandEncoder_endEncoding(enc);
      NSObject_release(enc);
    });
  }

  void MtlContextImpl::initImage(const Rc<MtlTexture>& image) {
    auto* t = static_cast<MtlTextureImpl*>(image.ptr());
    if (!t)
      return;

    /* A render pass built on a non-attachment texture (sampled-only usage,
     * or a compressed format) is an invalid descriptor that faults the GPU
     * and poisons the queue — skip the clear for those; they get their
     * defined content from uploads instead. */
    const bool renderable = (uint32_t(t->info.usage)
      & (uint32_t(MtlUsage::RenderTarget) | uint32_t(MtlUsage::DepthStencil))) != 0u;
    if (!renderable)
      return;

    if (unlikely(m_visitDrawing))
      abortDrawingVisit(ShadowFallbackReason::Transfer);
    if (m_pass.active) {
      if (unlikely(m_pass.hasReorderedVisits))
        noteReorderFallback(ShadowFallbackReason::Transfer);
      prof::bump(prof::CntPassCloseBlit);
      closePass();
    }
    ensureCommandBuffer();
    t->setTrackingSerial(m_currentSerial);
    noteTextureBackingUsed(t);

    const MtlFormatInfo* fi = lookupFormatInfo(t->format);
    const bool depthStencil = (fi->flags & (MtlFormatFlagDepth | MtlFormatFlagStencil)) != 0u;

    WMTRenderPassInfo info = {};
    info.render_target_width  = t->extent.width;
    info.render_target_height = t->extent.height;

    if (depthStencil) {
      info.depth.texture      = t->owned.handle();
      info.depth.load_action  = WMTLoadActionClear;
      info.depth.store_action = WMTStoreActionStore;
      info.depth.clear_depth  = 1.0f;
      if (fi->flags & MtlFormatFlagStencil) {
        info.stencil.texture      = t->owned.handle();
        info.stencil.load_action  = WMTLoadActionClear;
        info.stencil.store_action = WMTStoreActionStore;
        info.stencil.clear_stencil = 0u;
      }
    } else {
      info.colors[0].texture      = t->owned.handle();
      info.colors[0].load_action  = WMTLoadActionClear;
      info.colors[0].store_action = WMTStoreActionStore;
      info.colors[0].clear_color  = { 0.0, 0.0, 0.0, 0.0 };
    }

    encodeDirect([this, keep = image, info](obj_handle_t cmdbuf) mutable {
      obj_handle_t enc = newRenderEncoder(cmdbuf, &info);
      emitProducerBarrier(enc, uint64_t(WMTStageFragment));
      MTLCommandEncoder_endEncoding(enc);
      NSObject_release(enc);
    });

    // Memory now holds a known clear: passes can Clear-load it, and skip
    // storing it while nothing writes it.
    if (m_attOpt) {
      if (t->info.mipLevels <= 1u && t->info.arrayLayers <= 1u && !t->info.cube
       && t->info.type == MtlImageType::e2D) {
        t->attColor = t->attDepth = t->attStencil = attopt::AspectState();
        t->attColor.content = t->attDepth.content = t->attStencil.content = attopt::Content::Cleared;
        t->attDepth.value.c[0] = 1.0f;
      }
    }
  }

  void MtlContextImpl::invalidateBuffer(const Rc<MtlBuffer>& buffer, Rc<MtlAllocation>&& slice) {
    if (slice == nullptr)
      return;
    if (unlikely(m_clearVisitCarry && m_visitPending && m_completePending))
      realizeVisit();
    ensureCommandBuffer();

    /* The tracking serial answers "is the GPU still using what the CPU maps":
     * after a rename that is the new backing, which nothing recorded so far
     * uses (the old one is kept alive by the retire batch below). Every later use
     * re-stamps it: refreshed vertex streams are flagged dirty, the index
     * buffer is stamped per draw. So a non-DISCARD lock after a DISCARD no
     * longer waits for the old backing. */
    if (!m_device->memoryProfile().legacy)
      buffer->setTrackingSerial(0u);

    for (uint32_t i = 0u; i < m_vertexStreams.size(); i++) {
      auto& stream = m_vertexStreams[i];
      if (stream.slice.buffer() == buffer) {
        stream.slice.refreshStorage();
        m_dirtyVertexStreams |= 1u << i;
        m_dirty |= DirtyVertexBuffers;
      }
    }
    if (m_indexBuffer.buffer() == buffer)
      m_indexBuffer.refreshStorage();
    for (uint32_t st = 0u; st < 2u; st++) {
      for (uint32_t slot = 0u; slot < m_bindings[st].cbvs.size(); slot++) {
        auto& cbv = m_bindings[st].cbvs[slot];
        if (cbv.slice.buffer() == buffer) {
          cbv.slice.refreshStorage();
          m_bindings[st].dirtyCbvs |= 1u << slot;
          m_dirty |= DirtyResources;
        }
      }
    }

    retireBatch().recycles.emplace_back(buffer, std::move(slice));
  }

  bool MtlContextImpl::ensureTextureUsage(const Rc<MtlTexture>&, MtlTextureUsage) {
    return true;
  }

  void MtlContextImpl::ensureVisBuffer() {
    if (m_visBuffer)
      return;
    // CPU-visible memory must live in our address space (32-bit process): Metal's own
    // contents pointer is unreachable from i386 code. 512 KiB is a whole number of pages.
    const uint64_t length = uint64_t(kVisSlots) * 8u;
    void* host = VirtualAlloc(nullptr, SIZE_T(length), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    WMTBufferInfo info = {};
    info.length  = length;
    info.options = WMTResourceOptions(WMTResourceStorageModeShared | WMTResourceHazardTrackingModeUntracked);
    info.memory.set(host);
    obj_handle_t h = MTLDevice_newBuffer(m_device->wmtDevice(), &info);
    m_visBuffer = WmtBuffer::adopt(h);
    m_visCpu    = host;
    m_device->residency().allocCreated(h, info.length);
  }

  void MtlContextImpl::beginQuery(const Rc<MtlQuery>& query) {
    auto* q = static_cast<MtlBackendQuery*>(query.ptr());
    if (!q || q->type != MtlQueryType::Occlusion)
      return;
    if (unlikely(m_visitDrawing)) {
      abortDrawingVisit(ShadowFallbackReason::Query);
    } else {
      realizeVisit();
      if (m_pass.active && m_pass.hasReorderedVisits) {
        noteReorderFallback(ShadowFallbackReason::Query);
        prof::bump(prof::CntPassCloseSubmit);
        closePass();
      }
    }
    ensureVisBuffer();
    q->visCpu  = m_visCpu;
    q->tracker = &m_device->submissions();
    q->slots.clear();

    removeActiveOcclusion(q);
    m_activeOcclusion.push_back(query);
    newVisSegment();
    if (d9mtTrace())
      Logger::info(str::format("OCC begin q=", (void*)q, " slot=", m_visSegment,
        " passActive=", m_pass.active ? 1 : 0, " nested=", m_activeOcclusion.size() - 1u));
  }

  bool MtlContextImpl::removeActiveOcclusion(const MtlQuery* query) {
    for (auto it = m_activeOcclusion.begin(); it != m_activeOcclusion.end(); ++it) {
      if (it->ptr() == query) {
        m_activeOcclusion.erase(it);
        return true;
      }
    }
    return false;
  }

  void MtlContextImpl::newVisSegment() {
    /* Called whenever the active query set changes. Metal counts into a
     * single offset, so the set gets a fresh zeroed slot that every active
     * query adds to its own slot list (the GPU only accumulates into it;
     * passes use MTLVisibilityResultTypeAccumulate). */
    const bool emit = m_pass.active || deferredPassesEnabled();
    if (m_activeOcclusion.empty()) {
      if (emit) {
        auto* cmd = m_cmdChunk.append<wmtcmd_mtl4_setvisibilitymode>(
          uint16_t(WMTMtl4RenderCommandSetVisibilityResultMode));
        cmd->mode   = uint64_t(WMTVisibilityResultModeDisabled);
        cmd->offset = 0u;
      }
      return;
    }

    m_visSegment = (m_visSlot % kVisSlots) * 8u;
    m_visSlot++;
    if (m_visCpu)
      *reinterpret_cast<uint64_t*>(reinterpret_cast<char*>(m_visCpu) + m_visSegment) = 0u;
    for (const auto& a : m_activeOcclusion)
      static_cast<MtlBackendQuery*>(a.ptr())->slots.push_back(m_visSegment);

    if (emit)
      armVisibility();
  }

  void MtlContextImpl::armVisibility() {
    if (m_activeOcclusion.empty())
      return;
    auto* cmd = m_cmdChunk.append<wmtcmd_mtl4_setvisibilitymode>(
      uint16_t(WMTMtl4RenderCommandSetVisibilityResultMode));
    cmd->mode   = uint64_t(WMTVisibilityResultModeCounting);
    cmd->offset = m_visSegment;
  }

  void MtlContextImpl::endQuery(const Rc<MtlQuery>& query) {
    auto* q = static_cast<MtlBackendQuery*>(query.ptr());
    if (!q)
      return;
    ensureCommandBuffer();
    q->serial  = m_currentSerial;
    q->tracker = &m_device->submissions();

    if (q->type != MtlQueryType::Occlusion)
      return;

    if (unlikely(m_visitDrawing))
      abortDrawingVisit(ShadowFallbackReason::Query);
    else
      realizeVisit();
    if (removeActiveOcclusion(q))
      newVisSegment();
  }

  void MtlContextImpl::writeTimestamp(const Rc<MtlQuery>& query) {
    auto* q = static_cast<MtlBackendQuery*>(query.ptr());
    if (!q)
      return;
    ensureCommandBuffer();
    q->serial  = m_currentSerial;
    q->tracker = &m_device->submissions();
  }

  void MtlContextImpl::signal(const Rc<MtlSignal>& signal, uint64_t value) {
    ensureCommandBuffer();
    retireBatch().signals.emplace_back(signal, value);
  }

  void MtlContextImpl::signalGpuEvent(const Rc<MtlEvent>& event) {
    auto* e = static_cast<MtlBackendEvent*>(event.ptr());
    if (!e)
      return;
    ensureCommandBuffer();
    e->serial  = m_currentSerial;
    e->tracker = &m_device->submissions();
  }

  void MtlContextImpl::track(Rc<MtlResource>&& resource) {
    if (resource != nullptr)
      m_keepAlive.push_back(std::move(resource));
  }

  void MtlContextImpl::beginDebugLabel(const char*)  { }
  void MtlContextImpl::endDebugLabel()               { }
  void MtlContextImpl::insertDebugLabel(const char*) { }

}
