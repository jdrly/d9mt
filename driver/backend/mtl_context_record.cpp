#include "mtl_context_impl.h"
#include "../mtl/mtl_present_delivery.h"
#include "../mtl/mtl_present_trace.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <tuple>

#include "../util/log/log.h"
#include "../util/util_exit_trace.h"
#include "../util/util_env.h"
#include "../util/util_string.h"
#include "../util/util_d9mt_debug.h"
#include "../util/util_fatal_log.h"

#include "mtl_profiler.h"

namespace dxvk::backend {

  namespace {
    WMTPrimitiveType wmtPrimitive(MtlPrimitiveTopology t) {
      switch (t) {
        case MtlPrimitiveTopology::PointList:     return WMTPrimitiveTypePoint;
        case MtlPrimitiveTopology::LineList:      return WMTPrimitiveTypeLine;
        case MtlPrimitiveTopology::LineStrip:     return WMTPrimitiveTypeLineStrip;
        case MtlPrimitiveTopology::TriangleStrip: return WMTPrimitiveTypeTriangleStrip;
        default:
        case MtlPrimitiveTopology::TriangleList:  return WMTPrimitiveTypeTriangle;
      }
    }
  }

  MtlContextImpl::MtlContextImpl(Rc<MtlDeviceImpl> device)
  : MtlContext(device), m_device(std::move(device)),
    m_psoCache(m_device->wmtCompiler(), m_device.ptr(), &m_device->m_psoRegistry, &m_device->residency()) {
    const auto lines = m_device->overlayConfig().lines;
    m_countDrawArgs = prof::g_profEnabled || (lines & overlay::Draws);
    if (lines & overlay::Gpu)
      m_overlayTiming.frame = 1;
    // D9MT_ASYNC_SKIP=1 wins and is the same as a wait budget of 0.
    const int32_t budgetMs = m_device->memoryProfile().pipelineWaitBudgetMs;
    const bool workers = m_device->m_compileWorkers->maxThreads() != 0u;

    if (const char* v = std::getenv("D9MT_ASYNC_SKIP"); v && v[0] == '1') {
      m_asyncSkip = workers;
      Logger::warn(str::format("D9MT: async skip ", m_asyncSkip ? "on" : "ignored (no compile workers)"));
    } else if (budgetMs == 0) {
      m_asyncSkip = workers;
      Logger::warn(str::format("D9MT: pipeline wait budget 0 ms = async skip ",
        m_asyncSkip ? "on" : "ignored (no compile workers)"));
    } else if (budgetMs > 0) {
      if (workers)
        m_waitBudget.setBudgetMs(budgetMs);
      Logger::warn(str::format("D9MT: pipeline wait budget ", budgetMs, " ms per frame",
        workers ? "" : " ignored (no compile workers)"));
    }

    m_attOpt = m_device->memoryProfile().attachmentOpt && !deferredPassesEnabled();
    if (m_attOpt)
      Logger::info("D9MT: attachment load/store optimization on");
    else
      Logger::warn(str::format("D9MT: attachment load/store optimization off (",
        deferredPassesEnabled() ? "D9MT_DEFERRED" : "D9MT_NO_ATTACHMENT_OPT / d9mt.attachmentOpt", ")"));

    m_abUsedMask = m_device->appProfile().abUsedMask;
    m_abSkipEqual = m_device->appProfile().abSkipEqual;
    m_inpassClear = m_device->appProfile().inpassClear && !deferredPassesEnabled();
    m_reorderShadowVisits = m_device->appProfile().reorderShadowVisits && m_attOpt
                         && m_device->memoryProfile().shadowCapBytes;
    m_clearVisitCarry = m_device->appProfile().clearVisitCarry && m_attOpt;
    m_keepPassOverVisit = (m_device->appProfile().keepPassOverClearVisit && m_attOpt)
                       || m_reorderShadowVisits || m_clearVisitCarry;
    m_dropUnusedDs = m_device->appProfile().dropUnusedDepthAttachment && m_attOpt;
    m_foldDepthResolve = m_device->appProfile().foldDepthResolve && m_attOpt;
    if (const char* poolEnv = std::getenv("D9MT_SHADOW_POOL_SIZE"); poolEnv && *poolEnv) {
      char* end = nullptr;
      const unsigned long v = std::strtoul(poolEnv, &end, 10);
      if (end != poolEnv && *end == '\0')
        m_shadowPoolSize = uint32_t(std::min<unsigned long>(v, 64ul));
      else
        Logger::warn(str::format("D9MT: D9MT_SHADOW_POOL_SIZE=", poolEnv, " not understood, using ", m_shadowPoolSize));
    }
    if (m_reorderShadowVisits)
      Logger::info(str::format("D9MT: reorderShadowVisits on (shadow pool size=", m_shadowPoolSize, ")"));

    const char* clearDiscard = std::getenv("D9MT_CLEAR_DISCARD");
    m_clearDiscard = m_attOpt && !(clearDiscard && std::strcmp(clearDiscard, "0") == 0);
    Logger::info(m_clearDiscard
      ? "D9MT: a clear that ends a pass skips the pass's store of what it clears"
      : "D9MT: a clear that ends a pass keeps the pass's stores (D9MT_CLEAR_DISCARD=0 or no attachment optimization)");

    const char* earlyCommit = std::getenv("D9MT_EARLY_COMMIT");
    m_earlyCommit       = m_attOpt && !deferredPassesEnabled() && !(earlyCommit && std::strcmp(earlyCommit, "0") == 0);
    m_earlyCommitAlways = m_earlyCommit && earlyCommit && std::strcmp(earlyCommit, "always") == 0;
    if (const char* mib = std::getenv("D9MT_EARLY_COMMIT_MIN_MIB"); mib && *mib)
      m_earlyCommitMinBytes = uint64_t(std::strtoull(mib, nullptr, 10)) << 20;
    Logger::info(m_earlyCommit
      ? str::format("D9MT: a heuristic flush inside a pass commits the work before it and keeps the pass open",
          m_earlyCommitAlways ? " (always: no backlog gate)" : " while the GPU is on an earlier frame", ", targets >= ", m_earlyCommitMinBytes >> 20, " MiB")
      : std::string("D9MT: heuristic flushes end the open pass (D9MT_EARLY_COMMIT=0 or no attachment optimization)"));

    const char* passBarrier = std::getenv("D9MT_PASS_BARRIER");
    m_narrowBarrier = m_attOpt && !(passBarrier && std::strcmp(passBarrier, "all") == 0);
    Logger::info(m_narrowBarrier
      ? "D9MT: end-of-pass barrier before Fragment|Blit|Dispatch, vertex fences for vertex textures"
      : "D9MT: end-of-pass barrier before all stages (D9MT_PASS_BARRIER=all or no attachment optimization)");

    obj_handle_t dev = m_device->wmtDevice();

    { MtlBufferCreateInfo bi;
      /* The null stream is per instance (16 bytes each, 4096 instances) and the FF
       * constant blocks fit. A stream left unbound under a per-vertex layout reads
       * stride x index past its end, as it read past address 0 before. */
      bi.size      = 64u << 10;
      bi.usage     = MtlUsage::VertexBuffer | MtlUsage::UniformBuffer;
      bi.cpuAccess = MtlCpuAccess::Write;
      m_nullBuffer = m_device->createBuffer(bi);
      if (m_nullBuffer != nullptr) {
        std::memset(m_nullBuffer->mapPtr(0), 0, size_t(bi.size));
        m_nullAddress = MtlBufferSlice(m_nullBuffer, 0u, bi.size).gpuAddress();
      }
      MtlImageCreateInfo ii;
      ii.format = MtlFormat::RGBA8Unorm;
      ii.extent = { 1u, 1u, 1u };
      ii.usage  = MtlUsage::Sampled;
      m_nullImage2D = m_device->createImage(ii);
      ii.arrayLayers = 6u;
      ii.cube        = true;
      m_nullImageCube = m_device->createImage(ii);
      // (an argument buffer's 3D slot left unbound: its null texture)
      ii.arrayLayers = 1u;
      ii.cube        = false;
      ii.type        = MtlImageType::e3D;
      m_nullImage3D = m_device->createImage(ii);
      MtlImageViewKey vk;
      vk.format = MtlFormat::RGBA8Unorm;
      if (m_nullImage2D != nullptr)
        m_nullView2D = m_device->createImageView(m_nullImage2D, vk);
      vk.layerCount = 6u;
      vk.viewType   = MtlTextureViewType::eCube;
      if (m_nullImageCube != nullptr)
        m_nullViewCube = m_device->createImageView(m_nullImageCube, vk);
      vk.layerCount = 1u;
      vk.viewType   = MtlTextureViewType::e3D;
      if (m_nullImage3D != nullptr)
        m_nullView3D = m_device->createImageView(m_nullImage3D, vk);
      if (m_nullView2D != nullptr)
        m_null2DId = static_cast<MtlTextureViewImpl*>(m_nullView2D.ptr())->gpuResourceId;
      if (m_nullViewCube != nullptr)
        m_nullCubeId = static_cast<MtlTextureViewImpl*>(m_nullViewCube.ptr())->gpuResourceId;
      if (m_nullView3D != nullptr)
        m_null3DId = static_cast<MtlTextureViewImpl*>(m_nullView3D.ptr())->gpuResourceId;
      m_nullSampler = m_device->createSampler(MtlSamplerKey());
      if (m_nullSampler != nullptr)
        m_nullSamplerId = static_cast<MtlSamplerStateImpl*>(m_nullSampler.ptr())->gpuResourceId; }

    WMTArgTableInfo ati = {};
    ati.max_buffers                = 31u;
    ati.max_textures               = kTableTextures;
    ati.max_samplers               = 16u;
    ati.initialize_bindings        = 1u;
    ati.support_attribute_strides  = 1u;
    ArgTablePair pair;
    pair.table[0] = WmtArgTable::adopt(MTLDevice_newArgumentTable(dev, &ati));
    pair.table[1] = WmtArgTable::adopt(MTLDevice_newArgumentTable(dev, &ati));
    initNullBindings(pair);
    m_argTables.push_back(std::move(pair));

    m_allocators.push_back(WmtAllocator::adopt(MTLDevice_newCommandAllocator(dev)));
    m_initAllocators.emplace_back();
    m_allocatorSerial.push_back(0u);
    m_allocator     = m_allocators[0].handle();

    /* The null textures are sampled: the FF shader's TEXTURE_TYPE_NULL stage reads
     * its slot. Private storage starts undefined (and may be compressed with garbage
     * metadata): zero them from the null buffer once, as slot 0 read before. */
    if (m_nullBuffer != nullptr) {
      for (uint32_t layer = 0u; layer < 8u; layer++) {
        const Rc<MtlTexture>& img = layer == 0u ? m_nullImage2D : layer == 7u ? m_nullImage3D : m_nullImageCube;
        if (img == nullptr)
          continue;
        MtlSubresourceLayers sub;
        sub.baseLayer = layer == 0u || layer == 7u ? 0u : layer - 1u;
        copyBufferToTexture(img, sub, MtlOrigin { 0, 0, 0 }, MtlSize { 1u, 1u, 1u },
          m_nullBuffer, 0u, 0u, 0u, MtlFormat::RGBA8Unorm);
      }
    }
  }

  MtlContextImpl::~MtlContextImpl() {
    ExitScope trace("context-body enter", "context-body leave");
    // A prefix committed under the open serial may still run: complete the serial, so the
    // tracker's drain (which waits for submitted serials only) waits for it too.
    if (m_serialPrefixCommitted || m_completePending)
      submit(true);
    // A dropped submit (process detach, #63): nothing waited for the GPU above, and a committed
    // G1 prefix may still run, covered by no signal. Its command memory, and that of any other
    // slot's submitted work, belongs to these allocators: leaked, not released with the context.
    if (unlikely(m_device->submissions().abandoned())) {
      for (WmtAllocator& a : m_allocators)
        (void) a.detach();
      for (WmtAllocator& a : m_initAllocators)
        (void) a.detach();
    }
    // after G1's completing submit: what is left is a command buffer that is never submitted
    lifetime::beginTeardown();
    realizeVisit();
    if (m_pass.active)
      closePass();
    // Recorded for a command buffer that is never submitted: the tracker runs it at the
    // latest when the device drains.
    if (m_retire != nullptr && !m_retire->empty())
      m_device->submissions().retireBatch(m_device->submissions().nextSerial(), std::move(m_retire));
    if (m_visBuffer) {
      m_device->residency().allocDestroyed(m_visBuffer.detach(), m_visCpu,
        m_device->submissions().nextSerial(), uint64_t(kVisSlots) * 8u);
    }
    /* Every argument table holds the null resources: keep them until the GPU is
     * past everything this context submitted, whatever the device's teardown order. */
    m_device->submissions().retireAfter(m_device->submissions().nextSerial(),
      [buf = std::move(m_nullBuffer), i2 = std::move(m_nullImage2D), ic = std::move(m_nullImageCube),
       i3 = std::move(m_nullImage3D), v2 = std::move(m_nullView2D), vc = std::move(m_nullViewCube),
       v3 = std::move(m_nullView3D), smp = std::move(m_nullSampler)]() { });
    if (m_canaryLost)
      Logger::err(str::format("D9MT-GPU-LOST: ", m_canaryLost, " command buffers of this session did not run to their end",
        m_canaryState == CanaryState::On ? "" : " (no mark of the canary ever arrived: either it doesn't work on this Mac, or the GPU discarded"
        " everything from the start; check IOGPUMetalError in the unified log)"));
    if (m_canaryBuffer) {
      m_device->residency().allocDestroyed(m_canaryBuffer.detach(), m_canaryCpu,
        m_device->submissions().nextSerial(), std::max<uint64_t>(uint64_t(kCanarySlots) * 8u, 16384u));
    }
  }


  void MtlContextImpl::beginRecording() {
    prof::Scope profScope(prof::BeginRecording);
    m_dirty = DirtyEverything;

    /* A command buffer opened before this call (lazily, by ensureCommandBuffer)
     * is already encoding from m_allocator: switching slots now would stamp
     * the wrong slot's serial at submit and let its allocator be reset early. */
    if (m_cmdbuf)
      return;

    /* Reset requires the slot's prior command buffers to have COMPLETED
     * (MTL4CommandAllocator contract). Prefer any retired slot, grow the
     * pool when none is free, and only block once the pool is capped. */
    const uint32_t n = uint32_t(m_allocators.size());
    uint32_t slot = ~0u;
    auto pickSlot = [&](uint64_t completed) {
      for (uint32_t i = 0u; i < n && slot == ~0u; i++) {
        uint32_t s = (m_allocatorCursor + i) % n;
        if (s != m_allocatorSlot && m_allocatorSerial[s] <= completed)
          slot = s;
      }
    };
    // submit() has just read the event: try that value before reading it again.
    pickSlot(m_device->submissions().completedSerialCached());
    if (slot == ~0u)
      pickSlot(m_device->submissions().completedSerial());
    bool fresh = false;
    if (slot == ~0u && n < std::clamp(m_device->memoryProfile().allocatorCap, 2u, kMaxAllocators)) {
      m_allocators.push_back(WmtAllocator::adopt(
        MTLDevice_newCommandAllocator(m_device->wmtDevice())));
      m_initAllocators.emplace_back();
      m_allocatorSerial.push_back(0u);
      slot = n;
      fresh = true;
    }
    if (slot == ~0u) {
      slot = m_allocatorCursor % n;
      if (slot == m_allocatorSlot)
        slot = (slot + 1u) % n;
      prof::bump(prof::CntAllocWait);
      prof::Scope waitScope(prof::AllocWait);
      m_device->submissions().waitFor(m_allocatorSerial[slot]);
    }
    if (!fresh) {
      MTL4CommandAllocator_reset(m_allocators[slot].handle());
      if (m_initAllocators[slot])
        MTL4CommandAllocator_reset(m_initAllocators[slot].handle());
    }
    m_allocatorCursor = slot + 1u;
    m_allocator = m_allocators[slot].handle();
    m_allocatorSlot = slot;

    ensureCommandBuffer();
  }

  void MtlContextImpl::ensureCommandBuffer() {
    if (m_cmdbuf)
      return;

    m_cmdbuf = WmtCommandBuffer::adopt(
      MTLDevice_newMTL4CommandBuffer(m_device->wmtDevice()));
    MTL4CommandBuffer_beginCommandBuffer(m_cmdbuf.handle(), m_allocator);
    m_currentSerial = m_device->submissions().nextSerial();
    m_prefixWork = false;
  }

  static int  s_gpuCaptureRemaining = -2;
  static bool s_gpuCaptureTrigger   = false;
  static int  s_gpuCaptureCommits   = 3;

  static void gpuCaptureStart(obj_handle_t device, int commits) {
    obj_handle_t mgr = MTLCaptureManager_sharedCaptureManager();
    WMTCaptureInfo ci = {};
    ci.capture_object = device;
    ci.destination = WMTCaptureDestinationGPUTraceDocument;
    ci.output_url.set("/tmp/d9mt.gputrace");
    bool ok = MTLCaptureManager_startCapture(mgr, &ci);
    s_gpuCaptureRemaining = commits;
    Logger::info(str::format("D9MT-GPUCAPTURE start ok=", ok,
      " commits=", commits, " -> /tmp/d9mt.gputrace"));
  }

  static void gpuCaptureBeforeCommit(obj_handle_t device) {
    if (s_gpuCaptureRemaining == -2) {
      const char* v = std::getenv("D9MT_GPUCAPTURE");
      if (v && std::strcmp(v, "trigger") == 0) {
        s_gpuCaptureTrigger = true;
        s_gpuCaptureRemaining = 0;
        const char* n = std::getenv("D9MT_GPUCAPTURE_COMMITS");
        if (n && *n && std::atoi(n) > 0)
          s_gpuCaptureCommits = std::atoi(n);
        Logger::info(str::format("D9MT-GPUCAPTURE armed (touch C:\\d9mt-test\\GPUCAP, ",
          s_gpuCaptureCommits, " commits)"));
      } else {
        s_gpuCaptureRemaining = (v && *v) ? std::atoi(v) : -1;
        if (s_gpuCaptureRemaining > 0)
          gpuCaptureStart(device, s_gpuCaptureRemaining);
      }
      return;
    }
    if (s_gpuCaptureTrigger && s_gpuCaptureRemaining == 0) {
      std::FILE* f = std::fopen("C:\\d9mt-test\\GPUCAP", "rb");
      if (f) {
        std::fclose(f);
        std::remove("C:\\d9mt-test\\GPUCAP");
        Logger::info("D9MT-GPUCAPTURE trigger hit — starting capture");
        gpuCaptureStart(device, s_gpuCaptureCommits);
        Logger::info("D9MT-GPUCAPTURE startCapture returned");
      }
    }
  }

  static void gpuCaptureAfterCommit() {
    if (s_gpuCaptureRemaining > 0 && --s_gpuCaptureRemaining == 0) {
      MTLCaptureManager_stopCapture(MTLCaptureManager_sharedCaptureManager());
      Logger::info("D9MT-GPUCAPTURE stopped");
    }
  }

  bool MtlContextImpl::commitRecorded() {
    MTL4CommandBuffer_endCommandBuffer(m_cmdbuf.handle());

    obj_handle_t cbs[3] = { };
    uint32_t     cbCount = 0u;
    if (m_initCmdbuf) {
      /* Hoisted uploads run first; the producer barrier orders them ahead of
       * every later queue stage, including the main buffer's vertex fetch. */
      emitProducerBarrier(m_initEncoder, uint64_t(WMTStageBlit | WMTStageDispatch));
      MTLCommandEncoder_endEncoding(m_initEncoder);
      NSObject_release(m_initEncoder);
      m_initEncoder = 0u;
      MTL4CommandBuffer_endCommandBuffer(m_initCmdbuf.handle());
      cbs[cbCount++] = m_initCmdbuf.handle();
    }
    if (m_fxPrefix)
      cbs[cbCount++] = std::exchange(m_fxPrefix, 0u);
    cbs[cbCount++] = m_cmdbuf.handle();

    // The GPU stopped (D9MT-GPU-HUNG): the process is ending, nothing more goes to the dead queue
    if (unlikely(m_device->submissions().gpuHung()))
      return true;

    // Process detach, and a thread ExitProcess ended holds the residency tracker's lock: the
    // set couldn't be committed, so nothing whose allocations it may lack goes to the queue, now
    // or later, and nothing that was submitted is waited for or released (#63).
    if (unlikely(m_device->submissions().abandoned()))
      return false;
    if (unlikely(!m_device->residency().beforeSubmit(m_device->submissions().nextSerial()))) {
      m_device->submissions().abandon();
      Logger::warn("D9MT: detach: skipped submit: the residency set couldn't be committed (a thread"
        " the process exit ended holds its lock); nothing more goes to the GPU, and what it used"
        " is left to the OS");
      return false;
    }

    gpuCaptureBeforeCommit(m_device->wmtDevice());
    fatal::breadcrumb("command buffer commit");
    if (unlikely(m_overlayTiming.frame))
      MTL4CommandQueue_commitTimed(m_device->wmtQueue(), cbs, cbCount, &m_overlayTiming);
    else
      MTL4CommandQueue_commit(m_device->wmtQueue(), cbs, cbCount);
    gpuCaptureAfterCommit();
    if (unlikely(prof::g_profEnabled))
      m_rs[rstats::CmdBufs] += cbCount;
    return true;
  }

  void MtlContextImpl::abandonRecording() {
    // Process detach, nothing committed (commitRecorded): the command buffers and what they
    // keep alive are leaked, for the OS to reclaim; releasing them could free what an earlier,
    // committed prefix of the serial still uses on the GPU.
    (void) m_initCmdbuf.detach();
    (void) m_cmdbuf.detach();
    if (!m_keepAlive.empty())
      (void) new decltype(m_keepAlive)(std::move(m_keepAlive));
  }

  void MtlContextImpl::commitSceneScale() {
    if (m_fxPrefix) {
      flushFramePasses();
      commitPrefix();
    }
  }

  void MtlContextImpl::commitPrefix() {
    prof::Scope profScope(prof::Submit);
    if (unlikely(!commitRecorded())) {
      abandonRecording();
    } else {
      /* Metal 4 command buffers don't keep themselves alive while they run: both stay until
       * the open serial completes, which the next submit() signals after the continuation. */
      if (m_initCmdbuf) {
        auto doneInit = std::make_shared<WmtCommandBuffer>(std::move(m_initCmdbuf));
        m_initCmdbuf.reset();
        m_device->submissions().retireAfter(m_currentSerial,
          [doneInit]() mutable { doneInit->reset(); });
      }
      auto doneCmd = std::make_shared<WmtCommandBuffer>(std::move(m_cmdbuf));
      m_device->submissions().retireAfter(m_currentSerial,
        [doneCmd]() mutable { doneCmd->reset(); });
    }

    // Same allocator slot, same serial: the slot is reset only once the serial completed.
    m_cmdbuf = WmtCommandBuffer::adopt(
      MTLDevice_newMTL4CommandBuffer(m_device->wmtDevice()));
    MTL4CommandBuffer_beginCommandBuffer(m_cmdbuf.handle(), m_allocator);
    m_prefixWork = false;
    m_serialPrefixCommitted = true;
    if (unlikely(m_abUsedMask || m_abSkipEqual)) {
      for (auto& b : m_bindings)
        b.abGpuAddress = 0u;
      m_dirty |= DirtyResources;
    }
  }

  void MtlContextImpl::submit(bool waitCompleted) {
    prof::Scope profScope(prof::Submit);
    // This submit completes a carried flush, if any (closePass below mustn't do it again).
    m_completePending = false;
    realizeVisit();   // the open pass ended at the visit's targets, as before
    if (m_pass.active) {
      prof::bump(prof::CntPassCloseSubmit);
      closePass();
    }

    flushFramePasses();

    if (!m_cmdbuf)
      return;

    // (the serial's last command buffer; a G1 prefix commit under it has no canary of its own:
    // its fault discards this one too)
    armCanary();
    if (unlikely(!commitRecorded())) {
      abandonRecording();  // no serial, retirement, wait or canary check (#63)
      return;
    }

    uint64_t serial = m_device->submissions().onSubmit(m_device->wmtQueue());
    m_allocatorSerial[m_allocatorSlot] = serial;
    // (a prefix commit, G1, ran under this same open serial: its stamps are this serial's)
    lifetime::checkSubmitSerial(m_currentSerial, serial);
    m_carries = 0u;
    m_serialPrefixCommitted = false;
    m_device->setCarryOpen(false);
    if (m_frameEnding) {
      // The first submit after endFrame: the Present's flush, with the frame's work (also
      // when the present itself is skipped, e.g. an occluded window).
      m_frameLastSerial = serial;
      m_frameEnding = false;
    }

    RetireBatch& retire = retireBatch();
    if (m_initCmdbuf)
      retire.initCmdbuf = std::move(m_initCmdbuf);

    m_device->uploadRing().onSubmit(serial);

    if (!m_keepAlive.empty()) {
      for (auto& res : m_keepAlive)
        res->setTrackingSerial(serial);
      // The batch's vector is empty with the capacity of an earlier command buffer's.
      std::swap(retire.keepAlive, m_keepAlive);
    }

    retire.cmdbuf = std::move(m_cmdbuf);
    m_retire = m_device->submissions().retireBatch(serial, std::move(m_retire));

    if (waitCompleted)
      m_device->submissions().waitFor(serial);

    m_cmdbuf.reset();
    m_dirty = DirtyEverything;

    // Ring slices are only valid in the command buffer that allocated them
    // (UploadRing retires a chunk once its last allocating submission has
    // completed). Push constants that didn't change would otherwise keep
    // binding the old slice in later command buffers: upload them again.
    for (auto& b : m_bindings) {
      if (b.pushExtent)
        b.pushDirtyHi = b.pushExtent;  // the whole extent is uploaded anyway
      b.abGpuAddress = 0u;
    }

    const uint64_t completed = m_device->submissions().completedSerial();
    m_device->submissions().processRetirements(completed);
    m_device->residency().serialRetired(completed);
    m_device->uploadRing().onComplete(completed);
    checkCanaries(completed);
  }

  static bool canaryEnabled() {
    static const bool s_on = env::getEnvVar("D9MT_GPU_CANARY") != "0";
    return s_on;
  }

  // Test only: D9MT_GPU_CANARY_TEST_FAULT=<n> writes the n-th armed mark far outside the canary
  // buffer, which Metal drops: the mark stays unwritten, as a discarded command buffer's would
  // (no GPU fault: on Apple GPUs that write simply doesn't happen).
  static uint64_t canaryTestFault() {
    static const uint64_t s_n = std::strtoull(env::getEnvVar("D9MT_GPU_CANARY_TEST_FAULT").c_str(), nullptr, 10);
    return s_n;
  }

  static uint64_t canaryNowNs() {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
  }

  // The canary slot of the command buffer being recorded: its offset in the canary buffer,
  // the slot cleared and armed (with reason); ~0 if this command buffer gets no canary (off,
  // no buffer, the slot's previous serial still on the GPU). Armed already: its offset again.
  uint64_t MtlContextImpl::canarySlot(const char* reason) {
    if (!canaryEnabled() || m_canaryState == CanaryState::Failed)
      return ~0ull;
    if (!m_canaryBuffer) {
      // in our address space, as the visibility buffer (32-bit processes); one GPU page of
      // Apple silicon (16 KiB; the slots use 4 KiB of it): Metal maps no-copy memory by page
      const uint64_t length = std::max<uint64_t>(uint64_t(kCanarySlots) * 8u, 16384u);
      void* host = VirtualAlloc(nullptr, SIZE_T(length), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
      WMTBufferInfo info = {};
      info.length  = length;
      info.options = WMTResourceOptions(WMTResourceStorageModeShared | WMTResourceHazardTrackingModeUntracked);
      info.memory.set(host);
      obj_handle_t h = host ? MTLDevice_newBuffer(m_device->wmtDevice(), &info) : 0u;
      if (!h) {
        if (host)
          VirtualFree(host, 0, MEM_RELEASE);
        // once: no canary for this context, said so (not silently off)
        m_canaryState = CanaryState::Failed;
        Logger::warn("D9MT-GPU-CANARY: off: its buffer could not be created (lost command buffers won't be reported)");
        return ~0ull;
      }
      m_canaryBuffer = WmtBuffer::adopt(h);
      m_canaryCpu    = static_cast<uint64_t*>(host);
      m_device->residency().allocCreated(h, length);
    }
    const uint32_t slot = uint32_t(m_currentSerial % kCanarySlots);
    CanarySlot& s = m_canarySlots[slot];
    if (s.serial == m_currentSerial)
      return s.offset;
    // the slot's previous serial still on the GPU (more than kCanarySlots in flight): none
    if (s.serial > m_canaryChecked)
      return ~0ull;
    m_canaryCpu[slot] = 0u;
    if (m_canaryState == CanaryState::Unused)
      m_canaryState = CanaryState::Armed;
    uint64_t offset = uint64_t(slot) * 8u;
    if (unlikely(canaryTestFault()) && ++m_canaryArmed == canaryTestFault()) {
      Logger::warn(str::format("D9MT-GPU-LOST test: command buffer ", m_currentSerial, " faults on purpose"));
      offset = 1ull << 40;
    }
    s = { m_currentSerial, m_attFrame, reason, offset };
    m_canaryGate.armed(canaryNowNs());
    return offset;
  }

  // At submit: the command buffer's canary fill, unless the present copy into the drawable
  // (the usual last work of a frame's command buffer) already has it in its own encoder.
  // Otherwise an encoder of its own, the last one, without a barrier: a queue barrier holds
  // every later encoder too, so the next command buffer could only start once this one is
  // done (+12 % in a GPU-bound 4K bench). The fill can therefore run before this command
  // buffer's other work ends. Such an encoder costs GPU time of its own (bindbench without
  // presents, two submits a frame: +2 %; bench_draws present, occluded: +1.5 % with one on
  // every 4th). A command buffer that presents without the copy's canary (a scaled blit,
  // MetalFX) gets one every time: every presented frame carries a canary, as a copy present's
  // does (at most one tiny encoder a frame, in games whose window isn't the back buffer's size).
  // One that doesn't present (a mid-frame flush, or every one while the presents are skipped)
  // gets one only on every kCanaryEvery-th, and only once no canary of any kind was armed for
  // 250 ms (CanaryGate): none in a game that presents, and otherwise the next eligible submit
  // after those 250 ms, as long as submissions continue.
  // The trade-off (mtl_canary_gate.h): without presents, a fault whose discarded command
  // buffers all fall between two of these samples isn't reported; a burst longer than the
  // spacing is, once a sampled command buffer of it completes (a queue that never completes
  // again shows no LOST line; #53's D9MT-GPU-HUNG covers that on main). And without present
  // marks, "no mark of 64" (Failed) takes 16 s or more.
  void MtlContextImpl::armCanary() {
    const char* reason = m_submitReason ? m_submitReason : "flush";
    m_submitReason = nullptr;
    const bool presents = m_cmdbufPresents;
    m_cmdbufPresents = false;
    if (!canaryEnabled() || m_canaryState == CanaryState::Failed
     || (m_canaryBuffer && m_canarySlots[m_currentSerial % kCanarySlots].serial == m_currentSerial))
      return;
    // A scaled or MetalFX present: every presented frame carries a canary, as a copy's does.
    if (!presents) {
      if (m_canaryOwn++ % kCanaryEvery != 0u)
        return;
      if (!m_canaryGate.ownDue(canaryNowNs()))
        return;
    }
    const uint64_t offset = canarySlot(reason);
    if (offset == ~0ull)
      return;
    obj_handle_t enc = MTL4CommandBuffer_computeCommandEncoder(m_cmdbuf.handle());
    MTL4ComputeCommandEncoder_fillBuffer(enc, m_canaryBuffer.handle(), offset, 8u, 0xa5u);
    MTLCommandEncoder_endEncoding(enc);
    NSObject_release(enc);
  }

  void MtlContextImpl::checkCanaries(uint64_t completed) {
    if (!m_canaryCpu || completed <= m_canaryChecked)
      return;
    const uint64_t first = std::max(m_canaryChecked + 1u,
      completed >= kCanarySlots ? completed - kCanarySlots + 1u : 1u);
    for (uint64_t serial = first; serial <= completed; serial++) {
      CanarySlot& s = m_canarySlots[serial % kCanarySlots];
      if (s.serial != serial)
        continue;
      if (m_canaryCpu[serial % kCanarySlots] == kCanaryFilled) {
        // the first mark that arrived: the canary works in this build and on this Mac
        if (m_canaryState == CanaryState::Armed) {
          m_canaryState = CanaryState::On;
          Logger::warn(str::format("D9MT-GPU-CANARY: on (command buffer ", serial, "'s mark arrived)"));
        }
        continue;
      }
      // The first 20 one by one; after that (a freeze discards every command buffer) a summary
      // at most every 10 s
      m_canaryLost++;
      if (m_canaryLost <= 20u) {
        Logger::err(str::format("D9MT-GPU-LOST: command buffer ", serial, " (frame ", s.frame, ", ", s.reason,
          ") did not run to its end: the GPU discarded it, after a GPU fault in it or in one before it",
          " (macOS logs IOGPUMetalError then); ", m_canaryLost, " this session"));
        m_canaryLostAt = std::chrono::steady_clock::now();
      } else {
        m_canaryLostUnlogged++;
      }
    }
    if (m_canaryLostUnlogged) {
      const auto now = std::chrono::steady_clock::now();
      if (now - m_canaryLostAt >= std::chrono::seconds(10)) {
        Logger::err(str::format("D9MT-GPU-LOST: ", m_canaryLostUnlogged, " more command buffers did not run to their end in the last ",
          std::chrono::duration_cast<std::chrono::seconds>(now - m_canaryLostAt).count(), " s; ", m_canaryLost, " this session"));
        m_canaryLostUnlogged = 0u;
        m_canaryLostAt = now;
      }
    }
    // armed for a while and not one mark arrived: off, said so
    if (m_canaryState == CanaryState::Armed && m_canaryLost >= 64u) {
      m_canaryState = CanaryState::Failed;
      Logger::warn("D9MT-GPU-CANARY: off: no mark of 64 command buffers arrived: either the canary doesn't work on this Mac,"
        " or the GPU discarded everything from the start (check IOGPUMetalError in the unified log)");
    }
    m_canaryChecked = completed;
  }

  void MtlContextImpl::flushCommandList(const char* reason, MtlSubmitStatus* status, bool deferrable) {
    const bool isRtFlush = unlikely(m_reorderShadowVisits || m_clearVisitCarry)
      && reason != nullptr && reason[0] == 'r' && reason[1] == 't' && reason[2] == '\0';
    if (deferrable && carryOpenPass(isRtFlush)) {
      if (status) {
        status->submissionId = m_currentSerial;
        status->completed    = false;
      }
      return;
    }
    m_submitReason = reason;
    if (unlikely(m_clearVisitCarry && m_completePending && !m_visitDrawing)) {
      prof::bump(m_visitPending ? prof::CntPassCloseRt : prof::CntPassCloseSubmit);
      closePass();
    } else {
      submit(false);
      beginRecording();
    }
    if (status) {
      status->submissionId = m_currentSerial;
      status->completed    = false;
    }
  }

  void MtlContextImpl::endFrame() {
    m_frameBoundaryFlush = true;
    m_frameEnding = true;
    m_attFrame++;

    uint64_t completed = m_device->submissions().completedSerial();
    {
      prof::Scope profScope(prof::EndFrame);
      m_device->submissions().processRetirements(completed);
      m_device->residency().serialRetired(completed);
      m_device->uploadRing().onComplete(completed);
      m_device->uploadRing().onFrame();
      if (unlikely(m_reorderShadowVisits))
        m_reorderFallback = !admitShadowFrame(completed);
      checkCanaries(completed);
    }
    prof::onFrameEnd();
    if (unlikely(prof::g_profEnabled)) {
      m_rs[rstats::Frames]++;
      m_rs[rstats::NewPairs] = m_argTables.size();
      m_device->renderStats().publish(m_rs);
    }
    compile_stats::onFrameEnd(compile_stats::g_enabled ? m_device->pendingCompiles() : 0u);
    m_waitBudget.onFrameEnd();

    static uint64_t s_diagFrame = 0u;
    if (const uint32_t memEvery = m_device->memStatsInterval(); unlikely(memEvery)
     && (s_diagFrame + 1u) % memEvery == 0u)
      Logger::warn(m_device->memStatsLine(s_diagFrame + 1u));
    if ((++s_diagFrame & 0xFFu) == 0u) {
      Logger::info(str::format("DIAG frame=", s_diagFrame,
        " residencyNet=", m_device->residency().netResident(),
        " adds=", m_device->residency().totalAdds(),
        " removes=", m_device->residency().totalRemoves(),
        " pending=", m_device->residency().pendingRemovals(),
        " residentPsos=", m_device->residency().residentPsos(),
        " argTables=", m_argTables.size(),
        " retirements=", m_device->submissions().retirementCount(),
        " serial=", m_device->submissions().lastSubmittedSerial(),
        " completed=", completed,
        " bufNew=", m_device->diagBuffersCreated(),
        " bufRename=", m_device->diagBuffersRenamed(),
        " bufRecycle=", m_device->diagBuffersRecycled(),
        " imgNew=", m_device->diagImagesCreated(),
        " vbStale=", s_diagVbStale,
        " cbvStale=", s_diagCbvStale));
    }
  }

  uint64_t MtlContextImpl::synchronizeWsi(MtlPresenterSync sync) {
    prof::Scope profScope(prof::SynchronizeWsi);
    if (sync.drawable == MtlNullHandle) {
      Logger::warn("MtlContextImpl: synchronizeWsi without drawable");
      return 0;
    }

    realizeVisit();
    if (m_pass.active) {
      prof::bump(prof::CntPassCloseSubmit);
      closePass();
    }
    ensureCommandBuffer();
    m_cmdbufPresents = true;

    MTL4CommandQueue_waitForDrawable(m_device->wmtQueue(), sync.drawable);
    m_submitReason = "present";
    submit(false);
    if (unlikely(m_reorderShadowVisits) && !shadowFrameFits())
      m_reorderFallback = true;

    if (unlikely(m_overlayTiming.frame)) {
      ++m_overlayTiming.frame;
      if (std::exchange(m_overlayTiming.discontinuity, false)) {
        m_overlayTiming.frame += 8;
        m_overlayTiming.ms = 0;
      }
    }
    MTL4CommandQueue_signalDrawable(m_device->wmtQueue(), sync.drawable);
    // D9MT_PROFILE: the same present with a presented handler (the SCREEN line, d3d9_screen.h)
    if (unlikely(sync.screenStream || sync.deadlineS > 0.0)) {
      if (sync.trace) {
        auto& tracker = m_device->submissions();
        sync.trace->submitted(sync.screenBreak, screen::PresentTrace::now(),
          tracker.lastSubmittedSerial(), tracker.completedSerialCached());
      }
      if (sync.delivery)
        sync.delivery->presented(sync.screenBreak, sync.frameId, m_device->submissions().lastSubmittedSerial());
      const bool deadline = sync.deadlineS > 0.0 && sync.minDuration == 0.0;
      MetalDrawable_presentTracked(sync.drawable, sync.screenStream, deadline ? sync.deadlineS : sync.minDuration,
        (sync.screenBreak ? WMT_PRESENT_TRACKED_BREAK : 0u) | (deadline ? WMT_PRESENT_AT_TIME : 0u));
    } else if (sync.minDuration > 0.0)
      MetalDrawable_presentAfterMinimumDuration(sync.drawable, sync.minDuration);
    else
      MetalDrawable_present(sync.drawable);
    // d9mt's reference until the command buffer that wrote it has retired (Core Animation
    // holds its own until the drawable is on screen)
    const obj_handle_t drawable = sync.drawable;
    const uint64_t submitted = m_device->submissions().lastSubmittedSerial();
    m_device->submissions().retireAfter(submitted,
      [drawable] () { NSObject_release(drawable); });
    return submitted == m_currentSerial ? submitted : 0;
  }


  static bool sameAttachment(const Rc<MtlTextureView>& a,
                             const Rc<MtlTextureView>& b);

  void MtlContextImpl::bindRenderTargets(MtlRenderTargets&& targets, MtlFeedbackLoopMask feedbackLoop) {
    static const bool rtSkipOn = std::getenv("D9MT_RTSKIP") != nullptr;
    static const bool noSameViewSkipEnv = std::getenv("D9MT_NO_SAMEVIEW_SKIP") != nullptr;
    const bool noSameViewSkip = noSameViewSkipEnv
      || (d9mtdbg::flags() & d9mtdbg::NoSameViewSkip);
    auto sameViews = [] (const MtlRenderTargets& a, const MtlRenderTargets& b) {
      if (a.depthStencil != b.depthStencil)
        return false;
      for (uint32_t i = 0u; i < MtlRenderTargets::MaxColorTargets; i++) {
        if (a.color[i] != b.color[i])
          return false;
      }
      return true;
    };

    /* reorderShadowVisits: a drawing shadow visit returns to the parked open scene pass,
     * stays on its own targets, or aborts to D3D9 order on a third target set. */
    if (unlikely(m_visitDrawing)) {
      if (!noSameViewSkip && sameViews(targets, m_pass.targets)
       && uint32_t(feedbackLoop) == m_passFeedbackLoop)
        return;
      if (!noSameViewSkip && sameViews(targets, m_savedScene.pass.targets)
       && uint32_t(feedbackLoop) == m_savedScene.feedbackLoop) {
        finishDrawingVisit();
        return;
      }
      abortDrawingVisit(ShadowFallbackReason::Other);
    }

    /* keepPassOverClearVisit: the open pass's targets come back after a visit that drew
     * nothing. If the visit would be a skipped pass, the open pass goes on (resolveVisit).
     * Anything else ends the open pass, which turns the visit into its pending pass, and goes
     * on as before. */
    if (unlikely(m_visitPending)) {
      if (!noSameViewSkip && sameViews(targets, m_visit.targets) && uint32_t(feedbackLoop) == m_visitFeedback)
        return;
      if (!noSameViewSkip && sameViews(targets, m_pass.targets)
       && uint32_t(feedbackLoop) == m_passFeedbackLoop && resolveVisit())
        return;
      realizeVisit();
    }

    /* DXVK semantics (DxvkContext::bindRenderTargets): re-binding the exact
     * same view objects is not a framebuffer change and must not end the
     * pass. The D3D9 frontend re-emits identical targets on every
     * Framebuffer-dirty event (Clear(), COLORWRITEENABLE / ZWRITEENABLE /
     * shader changes, redundant SetRenderTarget, ...). Everything that needs
     * a split still gets one:
     *  - read-only vs writable depth (GetDepthStencilView(bool)) and sRGB vs
     *    linear color are distinct view objects -> not "same";
     *  - the feedback-loop mask is compared;
     *  - clears, copies, blits, MSAA resolves (resolveTexture /
     *    resolveDepthStencil) and partial clears end the pass themselves
     *    (clearRenderTarget / prepareDirectEncode);
     *  - occlusion queries need no split: the visibility buffer is attached
     *    to every encoder and Begin/End re-arm the mode inside the pass.
     * Pending (not yet materialized) clears stay pending and fold into the
     * load action; every consumer of those targets flushes them first. */
    if (!noSameViewSkip && (m_pass.active || m_pass.pending)
     && uint32_t(feedbackLoop) == m_passFeedbackLoop
     && m_pass.targets.depthStencil == targets.depthStencil) {
      bool same = true;
      for (uint32_t i = 0u; same && i < MtlRenderTargets::MaxColorTargets; i++)
        same = m_pass.targets.color[i] == targets.color[i];
      if (same)
        return;
    }
    const uint32_t openFeedbackLoop = m_passFeedbackLoop;
    m_passFeedbackLoop = uint32_t(feedbackLoop);

    if (m_pass.active) {
      const bool reorderActive = m_reorderShadowVisits && !m_reorderFallback;
      if (m_keepPassOverVisit && !m_pass.resolveDs && !rtSkipOn && !noSameViewSkip
       && (!m_completePending || reorderActive
        || (m_clearVisitCarry && !openFeedbackLoop && !uint32_t(feedbackLoop) && m_activeOcclusion.empty()))) {
        bool disjoint = true;
        auto img = [] (const Rc<MtlTextureView>& v) { return v != nullptr ? v->image.ptr() : nullptr; };
        const Rc<MtlTextureView>* mine[5] = { &m_pass.targets.color[0], &m_pass.targets.color[1],
          &m_pass.targets.color[2], &m_pass.targets.color[3], &m_pass.targets.depthStencil };
        const Rc<MtlTextureView>* theirs[5] = { &targets.color[0], &targets.color[1],
          &targets.color[2], &targets.color[3], &targets.depthStencil };
        for (uint32_t i = 0u; disjoint && i < 5u; i++) {
          for (uint32_t j = 0u; disjoint && j < 5u; j++) {
            if (img(*theirs[i]) != nullptr && img(*theirs[i]) == img(*mine[j]))
              disjoint = false;
          }
        }
        if (disjoint) {
          m_visit = PendingPass();
          m_visit.targets = std::move(targets);
          m_visit.pending = true;
          m_visitFeedback = uint32_t(feedbackLoop);
          m_visitPending  = true;
          m_visitClears   = 0u;
          m_passFeedbackLoop = openFeedbackLoop;
          return;
        }
      }
      if (rtSkipOn) {
        auto sameRt = [](const Rc<MtlTextureView>& a, const Rc<MtlTextureView>& b) {
          if (!sameAttachment(a, b))
            return false;
          return a == nullptr || b == nullptr || a->key.format == b->key.format;
        };
        bool same = sameRt(m_pass.targets.depthStencil, targets.depthStencil);
        for (uint32_t i = 0u; same && i < MtlRenderTargets::MaxColorTargets; i++)
          same = sameRt(m_pass.targets.color[i], targets.color[i]);
        if (same)
          return;
      }
      prof::bump(prof::CntPassCloseRt);
      closePass();
    }
    else
      flushPendingClears();

    m_pass = PendingPass();
    m_pass.targets = std::move(targets);
    m_pass.pending = true;
    m_dirty |= DirtyPso | DirtyViewport;
  }

  static bool sameAttachment(const Rc<MtlTextureView>& a,
                             const Rc<MtlTextureView>& b) {
    if (a == b)                     return true;
    if (a == nullptr || b == nullptr) return false;
    return a->image.ptr()  == b->image.ptr()
        && a->key.baseMip  == b->key.baseMip
        && a->key.baseLayer == b->key.baseLayer;
  }

  bool MtlContextImpl::resolveVisit() {
    /* The visit drew nothing and the open pass's targets are back. The visit's clears get the
     * load and store actions of the pass it would be (createPassEncoder's dry run). When that
     * pass would be skipped (nothing to store: no reader wants the clear in memory, nothing
     * samples the images now), its attachments take the state the skipped pass leaves (a clear
     * not yet in memory, which every reader outside a pass restores first), and the open pass
     * goes on. Otherwise the caller ends the open pass and the visit gets its pass, as before. */
    bool anyClear = m_visit.clearDepth || m_visit.clearStencil;
    for (bool c : m_visit.clearColor)
      anyClear = anyClear || c;
    if (anyClear) {
      PendingPass open = std::move(m_pass);
      m_pass = std::move(m_visit);
      m_pass.epoch = m_attEpoch + 1u;   // the epoch materializePass would give it
      const bool needsPass = createPassEncoder(false, true);
      if (needsPass) {
        m_visit = std::move(m_pass);
        m_pass  = std::move(open);
        return false;
      }
      ++m_attEpoch;
      attApplyAfter();
      // A restore of these images while the open pass is still open must end it first: the
      // pass's earlier draws read what memory held before the clear (attRestore).
      for (uint32_t i = 0u; i < 5u; i++) {
        const Rc<MtlTextureView>& v = i < kAttDepth ? m_pass.targets.color[i] : m_pass.targets.depthStencil;
        if (v != nullptr && v->image != nullptr)
          static_cast<MtlTextureImpl*>(v->image.ptr())->attVisitEpoch = open.epoch;
      }
      m_pass = std::move(open);
      if (unlikely(prof::g_profEnabled)) {
        m_rs[rstats::ClearPasses]++;     // counted as flushPendingClears counts the skipped pass
        m_rs[rstats::ClearsPending]++;
      }
    }
    if (unlikely(prof::g_profEnabled))
      m_rs[rstats::VisitsKept]++;
    m_visit = PendingPass();
    m_visitPending = false;
    m_visitClears  = 0u;
    return true;
  }

  void MtlContextImpl::realizeVisit() {
    if (unlikely(m_visitDrawing)) {
      abortDrawingVisit(ShadowFallbackReason::Other);
      return;
    }
    if (unlikely(m_visitPending)) {
      prof::bump(prof::CntPassCloseRt);
      closePass();
    }
  }

  void MtlContextImpl::noteReorderFallback(ShadowFallbackReason reason) {
    if (!m_reorderShadowVisits || m_reorderFallback)
      return;
    m_reorderFallback = true;
    if (reason == ShadowFallbackReason::Pool && !m_shadowPoolWarned) {
      m_shadowPoolWarned = true;
      Logger::warn(str::format("D9MT: reorderShadowVisits: shadow-map backing pool exhausted (size=",
        m_shadowPoolSize, "), falling back to D3D9 order for the rest of the frame"));
    }
    if (unlikely(prof::g_profEnabled)) {
      switch (reason) {
        case ShadowFallbackReason::Allocation:    m_rs[rstats::ShadowFbAllocation]++;    break;
        case ShadowFallbackReason::Pool:          m_rs[rstats::ShadowFbPool]++;          break;
        case ShadowFallbackReason::NotFresh:      m_rs[rstats::ShadowFbNotFresh]++;      break;
        case ShadowFallbackReason::TargetSampled: m_rs[rstats::ShadowFbTargetSampled]++; break;
        case ShadowFallbackReason::VisitSamples:  m_rs[rstats::ShadowFbVisitSamples]++;  break;
        case ShadowFallbackReason::VisitColor:    m_rs[rstats::ShadowFbVisitColor]++;    break;
        case ShadowFallbackReason::Query:         m_rs[rstats::ShadowFbQuery]++;         break;
        case ShadowFallbackReason::Transfer:      m_rs[rstats::ShadowFbTransfer]++;      break;
        case ShadowFallbackReason::Restore:       m_rs[rstats::ShadowFbRestore]++;       break;
        case ShadowFallbackReason::EarlyEnc:      m_rs[rstats::ShadowFbEarlyEnc]++;      break;
        case ShadowFallbackReason::Other:         m_rs[rstats::ShadowFbOther]++;         break;
      }
    }
  }

  bool MtlContextImpl::drawWritesAnyColor(const PendingPass& p) const {
    for (uint32_t i = 0u; i < MtlRenderTargets::MaxColorTargets; i++) {
      if (p.targets.color[i] != nullptr && (m_blend[i].writeMask & 0xFu) != 0u)
        return true;
    }
    return false;
  }

  uint32_t MtlContextImpl::shaderTextureSlots(const MtlShaderFunction& fn, uint32_t stage) const {
    uint32_t slots = 0u;
    if (!fn.abWords.empty()) {
      for (const auto& e : fn.abWords) {
        if (e.kind == MtlShaderFunction::AbWordKind::Texture && e.reg < 32u)
          slots |= 1u << e.reg;
      }
    } else if (stage == 1u && fn.ffStageTextures) {
      slots = (1u << kFfTextureStages) - 1u;
    } else {
      slots = ~0u;
      for (uint32_t s = 0u; s < fn.textureDim.size(); s++) {
        if (fn.textureDim[s] == MtlShaderFunction::NoTextureDim)
          slots &= ~(1u << s);
      }
    }
    return slots;
  }

  bool MtlContextImpl::drawSamplesMatching(const PendingPass* scene, const MtlTexture* extraForbidden) const {
    auto forbidden = [&] (const MtlTexture* img) {
      if (img == nullptr)
        return false;
      if (img == extraForbidden)
        return true;
      if (scene != nullptr) {
        for (const auto& c : scene->targets.color) {
          if (c != nullptr && c->image.ptr() == img)
            return true;
        }
        if (scene->targets.depthStencil != nullptr && scene->targets.depthStencil->image.ptr() == img)
          return true;
      }
      return false;
    };

    const Rc<MtlShaderFunction>* fns[2] = { &m_vs, &m_fs };
    for (uint32_t st = 0u; st < 2u; st++) {
      const Rc<MtlShaderFunction>& fn = *fns[st];
      if (fn == nullptr)
        continue;
      const StageBindings& b = m_bindings[st];
      // Conservative while shader reflection is still compiling.
      const uint32_t slots = fn->ready() ? shaderTextureSlots(*fn, st) : ~0u;
      for (uint32_t s = 0u; s < b.textures.size(); s++) {
        if (((slots >> s) & 1u) && b.textures[s] != nullptr && forbidden(b.textures[s]->image.ptr()))
          return true;
      }
    }
    return false;
  }

  bool MtlContextImpl::drawSamplesTarget(const PendingPass& scene, const MtlTexture* extraForbidden) const {
    return drawSamplesMatching(&scene, extraForbidden);
  }

  bool MtlContextImpl::drawSamplesImage(const MtlTexture* img) const {
    return img != nullptr && drawSamplesMatching(nullptr, img);
  }

  void MtlContextImpl::closeIfDrawingSamplesDs() {
    const MtlTexture* dsImg = m_pass.targets.depthStencil != nullptr
      ? m_pass.targets.depthStencil->image.ptr() : nullptr;
    if (!drawSamplesImage(dsImg))
      return;
    prof::bump(prof::CntPassCloseBarrier);
    closePass();
    materializePass();
  }

  void MtlContextImpl::noteTextureBackingSampledSlow(MtlTexture* img) {
    auto* t = static_cast<MtlTextureImpl*>(img);
    if (likely(!t->renameable))
      return;
    t->stampActiveBacking(m_currentSerial);
    t->sampledSinceWrite = true;
    if (m_pass.active && !m_visitDrawing)
      t->sampledInPassEpoch = m_pass.epoch;
  }

  void MtlContextImpl::noteTextureBackingUsedSlow(MtlTexture* img) {
    auto* t = static_cast<MtlTextureImpl*>(img);
    if (likely(!t->renameable))
      return;
    t->stampActiveBacking(m_currentSerial);
  }

  bool MtlContextImpl::shadowFrameFits() {
    auto& budget = m_device->shadowBudget;
    auto& tracker = m_device->residency();
    const uint64_t cap = m_device->memoryProfile().shadowCapBytes;
    for (auto& slot : m_fx.slots) {
      if (!slot || slot->output == nullptr)
        continue;
      auto* output = static_cast<MtlTextureImpl*>(slot->output->image.ptr());
      if (!output->fxBytes) {
        output->fxBytes = output->bytes;
        if (!output->fxBytes) {
          output->fxBytes = uint64_t(output->extent.width) * output->extent.height * 4;
          tracker.accountUnreportedBytes(output->fxBytes);
        }
        budget.fx += output->fxBytes;
      }
    }

    const uint64_t used = budget.used(tracker);
    if (used > cap || budget.growth > cap - used)
      budget.cooldown = ShadowBudget::CooldownFrames;
    return !budget.cooldown;
  }

  bool MtlContextImpl::admitShadowFrame(uint64_t completed) {
    auto& budget = m_device->shadowBudget;
    auto& tracker = m_device->residency();
    const bool pressure = budget.cooldown || budget.used(tracker) > m_device->memoryProfile().shadowCapBytes;
    bool trimmed = false;
    budget.growth = 0;
    for (size_t i = 0; i < budget.pools.size();) {
      auto pool = budget.pools[i].lock();
      if (!pool) {
        budget.pools[i] = std::move(budget.pools.back());
        budget.pools.pop_back();
        continue;
      }
      ++i;
      std::lock_guard<std::mutex> lock(pool->viewMutex);
      if (pool->demand) {
        pool->recent = pool->demand;
        pool->demand = pool->idleFrames = 0;
      } else if (++pool->idleFrames >= 60) {
        pool->recent = 0;
      }

      auto& entries = pool->backings;
      uint32_t available = 0;
      for (size_t j = entries.size(); j-- > 0;) {
        auto& b = entries[j];
        if (j == pool->activeIdx || b.lastUseSerial > completed)
          continue;
        if (++b.idleFrames < 120 && !pressure) {
          ++available;
          continue;
        }
        pool->retire(b, b.lastUseSerial);
        entries.erase(entries.begin() + j);
        if (j < pool->activeIdx)
          --pool->activeIdx;
        trimmed = true;
      }
      if (pool->recent > available) {
        const uint32_t extra = pool->recent - available;
        if (entries.size() + extra > m_shadowPoolSize)
          budget.cooldown = ShadowBudget::CooldownFrames;
        budget.growth += extra * pool->bytes;
      }
    }
    if (trimmed) {
      tracker.serialRetired(completed);
      if (tracker.beforeSubmit(0u))
        tracker.releaseCommitted(completed);
    }
    if (shadowFrameFits())
      return true;
    --budget.cooldown;
    return false;
  }

  bool MtlContextImpl::renameShadowTexture(MtlTextureImpl* img) {
    if (img == nullptr || !img->renameable)
      return false;
    auto& budget = m_device->shadowBudget;
    if (m_shadowPoolSize <= 1u) {
      budget.cooldown = ShadowBudget::CooldownFrames;
      noteReorderFallback(ShadowFallbackReason::Pool);
      return false;
    }

    ensureCommandBuffer();

    uint32_t newIdx = ~0u;
    ShadowBacking freshBacking;
    try {
      ShadowBackingPool& pool = *img->shadowPool;
      std::unique_lock<std::mutex> lock(pool.viewMutex);
      const bool initial = pool.backings.empty();
      ShadowBacking b0;
      if (initial) {
        pool.backings.reserve(m_shadowPoolSize);
        b0.owned         = WmtTexture::retain(img->owned.handle());
        b0.gpuResourceId = img->gpuResourceId;
        b0.lastUseSerial = std::max(img->trackingSerial(), m_currentSerial);
        for (MtlTextureViewImpl* v : img->liveViews) {
          bool cached = false;
          for (const auto& cv : b0.views) {
            if (cv.key == v->key) {
              cached = true;
              break;
            }
          }
          if (!cached) {
            b0.views.push_back({
              v->key,
              WmtTexture::retain(v->owned.handle()),
              v->gpuResourceId,
              v->kind
            });
          }
        }
      }
      ShadowBacking& cur = initial ? b0 : pool.backings[pool.activeIdx];
      pool.demand = initial ? 1u : pool.demand + 1u;

      // Pick a retired backing from the pool (ADR-0001: lastUseSerial <= completedSerial across
      // all users, including any carried scene pass whose command buffer commits later).
      for (int fresh = 0; fresh < 2 && newIdx == ~0u; fresh++) {
        const uint64_t completed = fresh
          ? m_device->submissions().completedSerial()
          : m_device->submissions().completedSerialCached();
        for (uint32_t i = 0u; i < uint32_t(pool.backings.size()); i++) {
          if (i != pool.activeIdx && pool.backings[i].lastUseSerial <= completed) {
            newIdx = i;
            break;
          }
        }
      }

      // Grow the pool on demand up to m_shadowPoolSize. Allocate the Metal texture outside
      // viewMutex (createRawTexture touches residency/memory accounting), then re-acquire
      // viewMutex before appending to pool.backings.
      if (newIdx == ~0u) {
        const uint64_t cap = m_device->memoryProfile().shadowCapBytes;
        const uint64_t used = budget.used(m_device->residency());
        if (pool.backings.size() >= m_shadowPoolSize || !img->bytes || used >= cap
         || img->bytes > (cap - used) / (initial ? 2 : 1)) {
          budget.cooldown = ShadowBudget::CooldownFrames;
          lock.unlock();
          noteReorderFallback(ShadowFallbackReason::Pool);
          return false;
        }
        lock.unlock();
        freshBacking.owned = m_device->createRawTexture(img->info, img->bytes, &freshBacking.gpuResourceId);
        if (!freshBacking.owned)
          throw std::bad_alloc();
        lock.lock();
        newIdx = initial ? 1u : uint32_t(pool.backings.size());
        if (initial && budget.pools.size() == budget.pools.capacity())
          budget.pools.reserve(std::max<size_t>(1, budget.pools.size() * 2));
      }

      ShadowBacking& nb = freshBacking.owned ? freshBacking : pool.backings[newIdx];
      using CachedView = ShadowBacking::CachedView;
      const size_t count = img->liveViews.size();
      std::vector<CachedView> missing;
      struct Replacement {
        WmtTexture owned;
        uint64_t gpuResourceId;
        uint8_t kind;
      };
      std::vector<Replacement> replacements;
      std::vector<obj_handle_t> retiredViews;
      replacements.reserve(count);
      retiredViews.reserve(count);
      if (m_keepAlive.size() == m_keepAlive.capacity())
        m_keepAlive.reserve(std::max<size_t>(1u, m_keepAlive.size() * 2u));

      for (MtlTextureViewImpl* v : img->liveViews) {
        const auto matches = [v](const CachedView& cv) { return cv.key == v->key; };
        auto cached = std::find_if(nb.views.begin(), nb.views.end(), matches);
        if (cached == nb.views.end()) {
          cached = std::find_if(missing.begin(), missing.end(), matches);
          if (cached == missing.end()) {
            auto& cv = missing.emplace_back();
            cv.key = v->key;
            cv.owned = m_device->createRawTextureView(
              nb.owned.handle(), img->info, cv.key, &cv.gpuResourceId, &cv.kind);
            if (!cv.owned)
              throw std::bad_alloc();
            cached = missing.end() - 1;
          }
        }
        replacements.push_back({ WmtTexture::retain(cached->owned.handle()), cached->gpuResourceId, cached->kind });
        if (v->owned)
          retiredViews.push_back(v->owned.handle());
      }

      nb.views.reserve(nb.views.size() + missing.size());
      WmtTexture active = WmtTexture::retain(nb.owned.handle());
      if (!retiredViews.empty()) {
        m_device->submissions().retireAfter(m_currentSerial, [views = std::move(retiredViews)] {
          for (obj_handle_t vh : views) {
            lifetime::checkRelease(vh, "shadow view");
            NSObject_release(vh);
          }
        });
      }

      cur.lastUseSerial = std::max(cur.lastUseSerial, m_currentSerial);
      nb.lastUseSerial = m_currentSerial;
      nb.idleFrames = cur.idleFrames = 0;
      img->owned = std::move(active);
      img->texture.tex = MtlObjectHandle(nb.owned.handle());
      img->texture.generation++;
      img->gpuResourceId = nb.gpuResourceId;
      for (size_t i = 0u; i < count; i++) {
        MtlTextureViewImpl* v = img->liveViews[i];
        auto& cv = replacements[i];
        v->owned.detach();
        v->owned = std::move(cv.owned);
        v->view.tex = MtlObjectHandle(v->owned.handle());
        v->gpuResourceId = cv.gpuResourceId;
        v->kind = cv.kind;
      }
      for (auto& cv : missing)
        nb.views.push_back(std::move(cv));
      if (freshBacking.owned) {
        if (initial) {
          budget.pools.emplace_back(img->shadowPool);
          pool.device = img->residencyDevice;
          pool.category = img->info.category;
          pool.bytes = img->bytes;
          pool.backings.push_back(std::move(b0));
        }
        pool.backings.push_back(std::move(freshBacking));
        budget.live += img->bytes * (initial ? 2 : 1);
        budget.used(m_device->residency());
      }
      pool.activeIdx = newIdx;
    } catch (const std::bad_alloc&) {
      if (freshBacking.owned) {
        m_device->memSub(img->info.category, img->bytes);
        m_device->residency().allocDestroyed(freshBacking.owned.detach(), nullptr, 0u, img->bytes);
      }
      noteReorderFallback(ShadowFallbackReason::Allocation);
      return false;
    }

    // Refresh any stage texture slot currently holding a view of this texture so subsequent
    // draws bind the new backing's resource ID even without a redundant SetTexture call.
    for (uint32_t st = 0u; st < 2u; st++) {
      StageBindings& b = m_bindings[st];
      for (uint32_t slot = 0u; slot < b.textures.size(); slot++) {
        if (b.textures[slot] != nullptr && b.textures[slot]->image.ptr() == img) {
          b.dirtyTextures |= 1u << slot;
          m_dirty |= DirtyResources;
        }
      }
    }

    return true;
  }

  bool MtlContextImpl::tryBeginDrawingVisit() {
    if (!m_visitPending || !m_reorderShadowVisits || m_reorderFallback
     || !m_attOpt || deferredPassesEnabled() || (d9mtdbg::flags() & d9mtdbg::NoAttachOpt)
     || !m_pass.active || m_pass.encoder != 0)
      return false;

    const Rc<MtlTextureView>& dsv = m_visit.targets.depthStencil;
    if (dsv == nullptr || dsv->image == nullptr)
      return false;
    auto* dsImg = static_cast<MtlTextureImpl*>(dsv->image.ptr());
    if (!dsImg->renameable || dsv->key.format != dsImg->info.format
     || dsv->key.baseMip != 0u || dsv->key.baseLayer != 0u)
      return false;

    // A colour-writing pass (post-process, ordinary RTT) is not a depth-only shadow visit.
    if (drawWritesAnyColor(m_visit)) {
      if (m_pass.hasReorderedVisits)
        noteReorderFallback(ShadowFallbackReason::VisitColor);
      return false;
    }

    if (!m_activeOcclusion.empty()) {
      noteReorderFallback(ShadowFallbackReason::Query);
      return false;
    }

    // A cleared colour target on the visit must not conflict with a scene-pass sample of it.
    for (uint32_t i = 0u; i < MtlRenderTargets::MaxColorTargets; i++) {
      const Rc<MtlTextureView>& cv = m_visit.targets.color[i];
      if (cv != nullptr && cv->image != nullptr && m_visit.clearColor[i]) {
        auto* cImg = static_cast<MtlTextureImpl*>(cv->image.ptr());
        if (cImg->sampledInPassEpoch == m_pass.epoch || cImg->attSampledEpoch == m_pass.epoch) {
          noteReorderFallback(ShadowFallbackReason::VisitColor);
          return false;
        }
      }
    }

    // Guard: the visit samples neither any of the scene pass's attachments nor its own target.
    if (drawSamplesTarget(m_pass, dsImg)) {
      noteReorderFallback(ShadowFallbackReason::VisitSamples);
      return false;
    }

    // Guard: the visit's depth-stencil target holds a known full clear (folded into this visit
    // or carried from an earlier full clear such as frame start or a clear-only visit).
    const MtlFormatInfo* fi = lookupFormatInfo(dsImg->format);
    const bool hasDepth   = (fi->flags & MtlFormatFlagDepth) != 0u;
    const bool hasStencil = (fi->flags & MtlFormatFlagStencil) != 0u;
    const bool depthFresh = !hasDepth || m_visit.clearDepth
      || dsImg->attDepth.content == attopt::Content::Cleared
      || dsImg->attDepth.content == attopt::Content::Lazy;
    const bool stencilFresh = !hasStencil || m_visit.clearStencil
      || dsImg->attStencil.content == attopt::Content::Cleared
      || dsImg->attStencil.content == attopt::Content::Lazy;

    if (!depthFresh || !stencilFresh) {
      noteReorderFallback(dsImg->sampledInPassEpoch == m_pass.epoch
        ? ShadowFallbackReason::TargetSampled
        : ShadowFallbackReason::NotFresh);
      return false;
    }

    const float    clearDepthVal   = m_visit.clearDepth   ? m_visit.depthClear   : dsImg->attDepth.value.c[0];
    const uint32_t clearStencilVal = m_visit.clearStencil ? m_visit.stencilClear : dsImg->attStencil.value.stencil;

    // Lazy rename at first draw when the shadow texture was sampled since its last write (or
    // sampled by the open scene pass). Clear-only visits never reach here.
    const bool needsRename = dsImg->sampledSinceWrite || dsImg->sampledInPassEpoch == m_pass.epoch;
    if (needsRename) {
      if (!renameShadowTexture(dsImg))
        return false;
      if (unlikely(prof::g_profEnabled))
        m_rs[rstats::ShadowRenames]++;
      dsImg->attDepth = attopt::AspectState();
      dsImg->attDepth.content = attopt::Content::Cleared;
      dsImg->attDepth.value.c[0] = clearDepthVal;
      dsImg->attStencil = attopt::AspectState();
      dsImg->attStencil.content = attopt::Content::Cleared;
      dsImg->attStencil.value.stencil = clearStencilVal;
      if (hasDepth)   { m_visit.clearDepth   = true; m_visit.depthClear   = clearDepthVal; }
      if (hasStencil) { m_visit.clearStencil = true; m_visit.stencilClear = clearStencilVal; }
      dsImg->sampledSinceWrite  = false;
      dsImg->sampledInPassEpoch = 0u;
      dsImg->attVisitEpoch      = 0u;
    } else {
      if (hasDepth)   { m_visit.clearDepth   = true; m_visit.depthClear   = clearDepthVal; }
      if (hasStencil) { m_visit.clearStencil = true; m_visit.stencilClear = clearStencilVal; }
      dsImg->attVisitEpoch = 0u;
    }

    // Park the open scene pass and its recording state while the visit draws into its own chunk.
    m_savedScene.pass           = std::move(m_pass);
    m_savedScene.feedbackLoop   = m_passFeedbackLoop;
    m_savedScene.cmdChunk       = std::move(m_cmdChunk);
    m_savedScene.psoPatches     = std::move(m_psoPatches);
    m_savedScene.argTableIndex  = m_currentArgTable;
    m_savedScene.argTablesBound = m_argTablesBound;
    m_savedScene.lastEncodedPso = std::move(m_lastEncodedPso);
    m_savedScene.dynValid       = m_dynValid;
    m_savedScene.lastViewport   = m_lastViewport;
    m_savedScene.lastScissor    = m_lastScissor;
    m_savedScene.lastDsso       = m_lastDsso;
    m_savedScene.lastStencilRef = m_lastStencilRef;
    m_savedScene.lastBlendColor = m_lastBlendColor;
    m_savedScene.lastCullMode   = m_lastCullMode;
    m_savedScene.lastWinding    = m_lastWinding;
    m_savedScene.lastDepthBias  = m_lastDepthBias;
    m_savedScene.lastDepthClamp = m_lastDepthClamp;
    m_savedScene.lastFillLines  = m_lastFillLines;
    m_savedScene.attWriteMask   = m_attWriteMask;
    for (uint32_t st = 0u; st < 2u; st++) {
      m_savedScene.ffTex3DSlots[st] = m_bindings[st].ffTex3DSlots;
      m_bindings[st].ffTex3DSlots   = 0u;
      ab::invalidateLayout(m_bindings[st]);
      m_bindings[st].tableFnId      = 0u;
    }

    m_cmdChunk = takeChunk();
    m_psoPatches.clear();

    m_pass             = std::move(m_visit);
    m_visit            = PendingPass();
    m_passFeedbackLoop = m_visitFeedback;
    m_visitPending     = false;
    m_visitClears      = 0u;
    m_visitDrawing     = true;
    m_dirty            = DirtyEverything;

    ensureCommandBuffer();
    dsImg->stampActiveBacking(m_currentSerial);
    m_keepAlive.push_back(Rc<MtlTexture>(dsImg));
    return true;
  }

  void MtlContextImpl::finishDrawingVisitPass() {
    // Encode the drawing shadow visit into m_cmdbuf ahead of the parked open scene pass.
    // closePass() sees m_visitDrawing == true and skips split tracking and completeCarry().
    if (m_pass.active)
      closePass();
    m_cmdChunk.reset();
    m_chunkPool.push_back(std::move(m_cmdChunk));
    m_cmdChunk = CmdChunk();
    m_psoPatches.clear();
  }

  void MtlContextImpl::restoreSavedScene() {
    m_visitDrawing     = false;
    m_pass             = std::move(m_savedScene.pass);
    m_passFeedbackLoop = m_savedScene.feedbackLoop;
    m_cmdChunk         = std::move(m_savedScene.cmdChunk);
    m_psoPatches       = std::move(m_savedScene.psoPatches);
    m_currentArgTable  = m_savedScene.argTableIndex;
    m_argTablesBound   = m_savedScene.argTablesBound;
    m_lastEncodedPso   = std::move(m_savedScene.lastEncodedPso);
    m_dynValid         = m_savedScene.dynValid;
    m_lastViewport     = m_savedScene.lastViewport;
    m_lastScissor      = m_savedScene.lastScissor;
    m_lastDsso         = m_savedScene.lastDsso;
    m_lastStencilRef   = m_savedScene.lastStencilRef;
    m_lastBlendColor   = m_savedScene.lastBlendColor;
    m_lastCullMode     = m_savedScene.lastCullMode;
    m_lastWinding      = m_savedScene.lastWinding;
    m_lastDepthBias    = m_savedScene.lastDepthBias;
    m_lastDepthClamp   = m_savedScene.lastDepthClamp;
    m_lastFillLines    = m_savedScene.lastFillLines;
    m_attWriteMask     = m_savedScene.attWriteMask;
    const std::array<uint8_t, 2> savedFf3D = m_savedScene.ffTex3DSlots;
    m_savedScene       = SavedSceneState();

    // Mark D3D9 state dirty so the next scene draw diffs its current bindings/state against the
    // restored scene argument-table shadows and encoder dynamic state.
    m_dirty = DirtyEverything;
    m_dirtyVertexStreams = ~0u;
    for (uint32_t st = 0u; st < 2u; st++) {
      m_bindings[st].ffTex3DSlots  = savedFf3D[st];
      m_bindings[st].dirtyTextures = ~0u;
      m_bindings[st].dirtySamplers = ~0u;
      m_bindings[st].dirtyCbvs     = ~0u;
      ab::invalidateLayout(m_bindings[st]);
      m_bindings[st].tableFnId     = 0u;
    }
  }

  void MtlContextImpl::finishDrawingVisit() {
    finishDrawingVisitPass();
    restoreSavedScene();
    m_pass.hasReorderedVisits = true;
    if (unlikely(prof::g_profEnabled))
      m_rs[rstats::ShadowReordered]++;
  }

  void MtlContextImpl::abortDrawingVisit(ShadowFallbackReason reason) {
    if (!m_visitDrawing)
      return;
    noteReorderFallback(reason);
    MtlRenderTargets visitTargets = m_pass.targets;
    uint32_t visitFeedback = m_passFeedbackLoop;
    // The draws recorded in the visit so far touched only the freshly renamed backing and
    // sampled no scene attachment, so encoding [visit so far] then [scene] is identical to
    // D3D9 order in memory. Subsequent work runs in normal D3D9 order after the closed scene.
    finishDrawingVisitPass();
    restoreSavedScene();
    prof::bump(prof::CntPassCloseRt);
    closePass();
    m_pass = PendingPass();
    m_pass.targets = std::move(visitTargets);
    m_pass.pending = true;
    m_passFeedbackLoop = visitFeedback;
    m_dirty = DirtyEverything;
  }

  // A clear of one of a pending pass's targets folds into its load action: the first colour
  // target it is, else the depth-stencil. False: none of its targets.
  bool MtlContextImpl::foldClear(PendingPass& p, const Rc<MtlTextureView>& view,
                                 MtlAspectMask clear, const MtlClearValue& value) {
    for (uint32_t i = 0; i < MtlRenderTargets::MaxColorTargets; i++) {
      if (sameAttachment(p.targets.color[i], view) && (clear & MtlAspectColor)) {
        p.clearColor[i] = true;
        p.clearValues[i] = value;
        return true;
      }
    }
    if (sameAttachment(p.targets.depthStencil, view)) {
      if (clear & MtlAspectDepth)   { p.clearDepth = true;   p.depthClear = value.depth; }
      if (clear & MtlAspectStencil) { p.clearStencil = true; p.stencilClear = value.stencil; }
      return true;
    }
    return false;
  }

  void MtlContextImpl::clearRenderTarget(
    const Rc<MtlTextureView>& view, MtlAspectMask clear,
    MtlClearValue value, MtlAspectMask discard) {
    if (d9mtTrace() && (clear & MtlAspectColor))
      Logger::info(str::format("CLR color img=",
        (void*)(view ? view->image.ptr() : nullptr),
        " rgba=", value.color.r, ",", value.color.g, ",", value.color.b));
    static const bool noColorClear = std::getenv("D9MT_NOCOLORCLEAR") != nullptr;
    if (noColorClear && (clear & MtlAspectColor)) {
      clear = MtlAspectMask(clear & ~MtlAspectColor);
      if (!clear) return;
    }
    if (unlikely(m_visitDrawing))
      abortDrawingVisit(ShadowFallbackReason::Transfer);
    // A clear of a visit's targets folds into the visit, as into any pending pass; a clear of
    // anything else realizes it first.
    if (unlikely(m_visitPending)) {
      if (view != nullptr && foldClear(m_visit, view, clear, value)) {
        if (unlikely(prof::g_profEnabled)) {
          m_visitClears++;
          m_rs[rstats::ClearsFolded]++;
        }
        return;
      }
      realizeVisit();
    }
    /* A same-view rebind (e.g. the one D3D9 Clear() emits) no longer ends
     * the pass, so an active pass must end here: the clear has to land after
     * the draws already recorded, either folded into the next load action or
     * as its own pass (never a second encoder while this one is open). */
    if (m_pass.active) {
      // The clear is the next command on the image: the pass needn't store
      // the aspects it overwrites. Per aspect: clearing depth alone keeps the
      // stencil store. Only images the attachment optimization tracks (one
      // subresource) take it (attopt::decide).
      if (m_clearDiscard && view != nullptr) {
        uint8_t mask = 0u;
        for (uint32_t i = 0; i < MtlRenderTargets::MaxColorTargets; i++) {
          if ((clear & MtlAspectColor) && sameAttachment(m_pass.targets.color[i], view))
            mask |= uint8_t(1u << i);
        }
        if (sameAttachment(m_pass.targets.depthStencil, view)) {
          if (clear & MtlAspectDepth)   mask |= uint8_t(1u << kAttDepth);
          if (clear & MtlAspectStencil) mask |= uint8_t(1u << kAttStencil);
        }
        m_pass.discardMask |= mask;
      }
      prof::bump(prof::CntPassCloseClear);
      if (unlikely(prof::g_profEnabled))
        m_rs[rstats::ClearsOpen]++;
      closePass();
    }
    if (unlikely(prof::g_profEnabled))
      m_splitClears++;
    if (m_pass.pending && foldClear(m_pass, view, clear, value)) {
      if (unlikely(prof::g_profEnabled))
        m_rs[rstats::ClearsFolded]++;
      return;
    }

    PendingPass saved = std::move(m_pass);
    m_pass = PendingPass();
    if (clear & MtlAspectColor) {
      m_pass.targets.color[0] = view;
      m_pass.clearColor[0] = true;
      m_pass.clearValues[0] = value;
    } else {
      m_pass.targets.depthStencil = view;
      if (clear & MtlAspectDepth)   { m_pass.clearDepth = true;   m_pass.depthClear = value.depth; }
      if (clear & MtlAspectStencil) { m_pass.clearStencil = true; m_pass.stencilClear = value.stencil; }
    }
    m_pass.pending = true;
    prof::bump(prof::CntPassCloseClear);
    if (unlikely(prof::g_profEnabled))
      m_rs[rstats::ClearPasses]++;
    materializePass();
    closePass();
    m_pass = std::move(saved);
  }

  bool MtlContextImpl::clearDepthStencilInPass(const Rc<MtlTextureView>& view, const WMTViewport& vp,
                                               const WMTScissorRect& sc, bool clearDepth, bool clearStencil,
                                               obj_handle_t dsso, uint32_t stencilRef, float depth) {
    /* A depth/stencil clear clipped to a small viewport, before or between draws of one pass
     * (e.g. a stencil mask cleared mid-pass, or sequential sub-rect clears of a shadow atlas).
     * Ending or skipping the pass for it stores and reloads every attachment and adds a pass of
     * the clear's own. Inside the pass the clear is a draw: the pass's colour formats with
     * nothing written, the clear's depth-stencil state, viewport and scissor, then the pass's
     * own state again before its next draw.
     * Only for the pass's own depth-stencil (active, pending, or a pending visit about to be
     * realized), and only where nothing reads the image outside the pass's attachments while it
     * is open: not while an occlusion query counts samples (the clear's would count), not in a
     * pass with a feedback loop, and for a ShaderRead depth-stencil texture not when it is bound
     * as a read-only hazard view or already sampled earlier in the open pass. If a later draw in
     * the same pass tries to sample a ShaderRead depth-stencil cleared in-pass, prepareDraw ends
     * the pass first so memory holds the clear. Not in a pass sealed by its depth-stencil
     * resolve (resolveDs) either. Anything else takes a pass of its own. */
    if (m_pass.resolveDs != nullptr || m_visitDrawing || deferredPassesEnabled() || !m_activeOcclusion.empty())
      return false;

    const bool realize = m_visitPending;
    const PendingPass& target = realize ? m_visit : m_pass;
    const uint32_t feedbackLoop = realize ? m_visitFeedback : m_passFeedbackLoop;

    if ((!target.active && !target.pending) || feedbackLoop != 0u
     || target.targets.depthStencil == nullptr
     || !sameAttachment(target.targets.depthStencil, view)
     || target.targets.depthStencil->key.format != view->key.format)
      return false;

    const bool shaderRead = (view->image->info().usage & MtlTextureUsageShaderRead) != 0u;
    if (shaderRead) {
      if (target.targets.depthStencil != view)
        return false;
      if (target.active && target.dsSampled)
        return false;
    }

    RenderPsoKey key = {};
    key.vsCookie = uint64_t(m_depthClearVs->library);
    key.fsCookie = 0u;
    uint8_t colorCount = 0u;
    for (uint32_t i = 0u; i < MtlRenderTargets::MaxColorTargets; i++) {
      const Rc<MtlTextureView>& c = target.targets.color[i];
      if (c == nullptr)
        continue;
      key.colors[i].pixelFormat = uint32_t(c->key.format);
      key.colors[i].writeMask   = 0u;
      colorCount = uint8_t(i + 1u);
    }
    key.colorCount  = colorCount;
    key.sampleCount = uint8_t(std::max(view->image->info().sampleCount, 1u));
    obj_handle_t pso = m_psoCache.getSync(
      key, m_depthClearVs->library, 0u, m_depthClearVs->entryName, nullptr);
    if (!pso)
      return false;

    if (realize)
      realizeVisit();
    if (!m_pass.active)
      materializePass();

    if (m_cmdChunk.approxBytes() >= kCmdChunkFlushBytes) {
      if (unlikely(m_pass.hasReorderedVisits))
        noteReorderFallback(ShadowFallbackReason::EarlyEnc);
      flushCmdChunk();
    }

    m_pass.dsUsed = true;   // the clear's draw writes the depth-stencil
    if (shaderRead)
      m_pass.dsClearedInPass = true;
    if (unlikely(prof::g_profEnabled))
      m_rs[rstats::ClearsRectDsIn]++;
    static std::atomic<bool> s_logged = { false };   // devices record on threads of their own
    if (unlikely(!s_logged.load(std::memory_order_relaxed)) && !s_logged.exchange(true))
      Logger::info("D9MT: inpassClear: a depth/stencil clear drawn inside its pass");
    view->image->setTrackingSerial(m_currentSerial);
    noteTextureBackingUsed(view->image.ptr());

    const float params[8] = { 0.f, 0.f, 0.f, 0.f, depth, 0.f, 0.f, 0.f };
    RingSlice rs = m_device->uploadRing().allocate(sizeof(params), 256u);
    if (rs.cpuPtr)
      std::memcpy(rs.cpuPtr, params, sizeof(params));
    obj_handle_t table = selectBlitArgTable();
    MTL4ArgumentTable_setAddress(table, rs.gpuAddress, 0u);

    auto* p = m_cmdChunk.append<wmtcmd_mtl4_setpso>(uint16_t(WMTMtl4RenderCommandSetPSO));
    p->pso = pso;
    auto* d = m_cmdChunk.append<wmtcmd_mtl4_setdsso>(uint16_t(WMTMtl4RenderCommandSetDepthStencilState));
    d->dsso = dsso;
    if (clearStencil) {
      auto* r = m_cmdChunk.append<wmtcmd_mtl4_setstencilref>(uint16_t(WMTMtl4RenderCommandSetStencilReferenceValue));
      r->reference = stencilRef;
    }
    auto* v = m_cmdChunk.append<wmtcmd_mtl4_setviewport>(uint16_t(WMTMtl4RenderCommandSetViewport));
    v->viewport = vp;
    auto* s = m_cmdChunk.append<wmtcmd_mtl4_setscissorrect>(uint16_t(WMTMtl4RenderCommandSetScissorRect));
    s->rect = sc;
    // The rest of the state a separate pass starts with: no culling, no depth bias, clip, filled.
    auto* cu = m_cmdChunk.append<wmtcmd_mtl4_setcullmode>(uint16_t(WMTMtl4RenderCommandSetCullMode));
    cu->mode = uint64_t(WMTCullModeNone);
    auto* b = m_cmdChunk.append<wmtcmd_mtl4_setdepthbias>(uint16_t(WMTMtl4RenderCommandSetDepthBias));
    b->bias = 0.f;
    b->slope_scale = 0.f;
    b->clamp = 0.f;
    auto* dc = m_cmdChunk.append<wmtcmd_mtl4_setdepthclipmode>(uint16_t(WMTMtl4RenderCommandSetDepthClipMode));
    dc->mode = uint64_t(WMTDepthClipModeClip);
    auto* fm = m_cmdChunk.append<wmtcmd_mtl4_settrianglefillmode>(uint16_t(WMTMtl4RenderCommandSetTriangleFillMode));
    fm->mode = uint64_t(WMTTriangleFillModeFill);
    auto* t = m_cmdChunk.append<wmtcmd_mtl4_setargtable>(uint16_t(WMTMtl4RenderCommandSetArgumentTable));
    t->table  = table;
    t->stages = uint64_t(WMTRenderStageVertex | WMTRenderStageFragment);
    auto* dr = m_cmdChunk.append<wmtcmd_mtl4_draw>(uint16_t(WMTMtl4RenderCommandDraw));
    dr->primitive      = uint64_t(WMTPrimitiveTypeTriangle);
    dr->vertex_start   = 0u;
    dr->vertex_count   = 3u;
    dr->instance_count = 1u;
    dr->base_instance  = 0u;

    /* The pass's own state again before its next draw. The encoder's clip and fill modes are now
     * a new encoder's (clip, filled), so the next flushDynamicState can treat it as one: it sends
     * the viewport, scissor, depth-stencil state, stencil reference, blend colour, culling,
     * winding and depth bias, and the clip and fill modes where they differ. The pass's argument
     * tables still hold its bindings: bind them again. */
    if (m_argTablesBound)
      bindArgumentTables();
    m_lastEncodedPso = nullptr;
    m_dynValid       = false;
    m_dirty |= DirtyPso | DirtyViewport | DirtyDepthStencil | DirtyStencilRef
             | DirtyDepthBias | DirtyRasterizer | DirtyBlendColor;
    if (m_attOpt)
      m_pass.writtenMask |= uint8_t((clearDepth ? 1u << kAttDepth : 0u) | (clearStencil ? 1u << kAttStencil : 0u));
    return true;
  }

  void MtlContextImpl::flushPendingClears() {
    if (m_pass.active || !m_pass.pending)
      return;
    bool any = m_pass.clearDepth || m_pass.clearStencil;
    for (bool c : m_pass.clearColor)
      any = any || c;
    if (!any)
      return;
    prof::bump(prof::CntPassCloseClear);
    if (unlikely(prof::g_profEnabled)) {
      m_rs[rstats::ClearPasses]++;
      m_rs[rstats::ClearsPending]++;
    }
    materializePass();
    closePass();
  }

  void MtlContextImpl::materializePass() {
    if (m_pass.active)
      return;

    m_pass.dsSampled       = false;
    m_pass.dsClearedInPass = false;

    ensureCommandBuffer();
    ensureVisBuffer();

    if (deferredPassesEnabled()) {
      m_pass.encoder = 0;
      m_pass.active  = true;
      m_pass.pending = false;
      m_pass.encodedDraws = 0u;
      m_dirty = DirtyEverything;
      m_argTablesBound = false;
      m_lastEncodedPso = nullptr;
      m_dynValid       = false;
      armVisibility();
      return;
    }

    if (m_attOpt) {
      // Load and store actions are chosen when the pass ends (createPassEncoder).
      m_pass.encoder      = 0;
      m_pass.active       = true;
      m_pass.pending      = false;
      m_pass.encodedDraws = 0u;
      m_pass.writtenMask  = 0u;
      m_pass.dsUsed       = false;
      m_pass.discardDs    = false;
      m_pass.discardMask  = 0u;
      m_pass.hasReorderedVisits = false;
      m_pass.epoch        = ++m_attEpoch;
      m_pass.sampledSlots = { };
      if (unlikely(prof::g_profEnabled)) {
        m_pass.openSerial = m_currentSerial;
        m_pass.openXfers  = m_splitXfers;
        m_pass.openClears = m_splitClears;
      }
      m_dirty = DirtyEverything;
      m_argTablesBound = false;
      m_lastEncodedPso = nullptr;
      m_dynValid       = false;
      armVisibility();
      return;
    }

    const bool count = prof::g_profEnabled;
    WMTRenderPassInfo info = {};
    info.visibility_buffer = m_visBuffer.handle();
    for (uint32_t i = 0; i < MtlRenderTargets::MaxColorTargets; i++) {
      const auto& view = m_pass.targets.color[i];
      if (view == nullptr)
        continue;
      auto* impl = static_cast<MtlTextureViewImpl*>(view.ptr());
      info.colors[i].texture = impl->owned.handle();
      info.colors[i].load_action = m_pass.clearColor[i]
        ? WMTLoadActionClear : WMTLoadActionLoad;
      info.colors[i].store_action = WMTStoreActionStore;
      if (unlikely(count)) {
        m_rs[m_pass.clearColor[i] ? rstats::LoadClear : rstats::LoadLoad]++;
        m_rs[rstats::StoreStore]++;
      }
      if (d9mtTrace() && i == 0)
        Logger::info(str::format("MAT color img=", (void*)impl->image.ptr(),
          " load=", m_pass.clearColor[i] ? "CLEAR" : "LOAD"));
      if (m_pass.clearColor[i]) {
        const auto& v = m_pass.clearValues[i];
        info.colors[i].clear_color = { v.color.r, v.color.g, v.color.b, v.color.a };
      }
    }

    if (m_pass.targets.depthStencil != nullptr) {
      auto* impl = static_cast<MtlTextureViewImpl*>(m_pass.targets.depthStencil.ptr());
      info.depth.texture = impl->owned.handle();
      info.depth.load_action = m_pass.clearDepth ? WMTLoadActionClear : WMTLoadActionLoad;
      info.depth.store_action = WMTStoreActionStore;
      info.depth.clear_depth = m_pass.depthClear;
      if (unlikely(count)) {
        m_rs[m_pass.clearDepth ? rstats::LoadClear : rstats::LoadLoad]++;
        m_rs[rstats::StoreStore]++;
      }
      const auto* fmtInfo = lookupFormatInfo(impl->key.format);
      if (fmtInfo->flags & MtlFormatFlagStencil) {
        info.stencil.texture = impl->owned.handle();
        info.stencil.load_action = m_pass.clearStencil ? WMTLoadActionClear : WMTLoadActionLoad;
        info.stencil.store_action = WMTStoreActionStore;
        info.stencil.clear_stencil = m_pass.stencilClear;
        if (unlikely(count)) {
          m_rs[m_pass.clearStencil ? rstats::LoadClear : rstats::LoadLoad]++;
          m_rs[rstats::StoreStore]++;
        }
      }
    }

    m_pass.encoder = newRenderEncoder(m_cmdbuf.handle(), &info);
    m_pass.active = true;
    m_pass.pending = false;
    m_dirty = DirtyEverything;
    m_argTablesBound = false;
    m_lastEncodedPso = nullptr;
    m_dynValid       = false;
    armVisibility();
  }

  MtlContextImpl::ArgTablePair MtlContextImpl::createArgumentTablePair() const {
    WMTArgTableInfo ati = {};
    ati.max_buffers                = 31u;
    ati.max_textures               = kTableTextures;
    ati.max_samplers               = 16u;
    ati.initialize_bindings        = 1u;
    ati.support_attribute_strides  = 1u;

    ArgTablePair pair;
    pair.table[0] = WmtArgTable::adopt(MTLDevice_newArgumentTable(m_device->wmtDevice(), &ati));
    pair.table[1] = WmtArgTable::adopt(MTLDevice_newArgumentTable(m_device->wmtDevice(), &ati));
    initNullBindings(pair);
    return pair;
  }

  /* Once per argument table, before it is first used: every slot holds a null
   * resource, and the shadow knows it (an unbound slot then costs nothing). */
  void MtlContextImpl::initNullBindings(ArgTablePair& pair) const {
    for (uint32_t st = 0u; st < 2u; st++) {
      obj_handle_t    table  = pair.table[st].handle();
      ArgTableShadow& shadow = pair.shadow[st];
      if (!table)
        continue;
      if (m_device->appProfile().bulkNullTable) {
        std::array<uint64_t, kTableTextures> textures;
        for (uint32_t i = 0; i < textures.size(); i++)
          textures[i] = nullTextureId(st, i);
        if (MTL4ArgumentTable_initNullBindings(table, m_nullAddress, shadow.bufferGpuAddress.size(),
              textures.data(), textures.size(), m_nullSamplerId, shadow.samplerId.size())) {
          if (m_nullAddress)
            shadow.bufferGpuAddress.fill(m_nullAddress);
          for (uint32_t i = 0; i < textures.size(); i++)
            if (textures[i])
              shadow.textureId[i] = textures[i];
          if (m_nullSamplerId)
            shadow.samplerId.fill(m_nullSamplerId);
          continue;
        }
      }
      if (m_nullAddress) {
        for (uint32_t i = 0u; i < shadow.bufferGpuAddress.size(); i++) {
          MTL4ArgumentTable_setAddress(table, m_nullAddress, i);
          shadow.bufferGpuAddress[i] = m_nullAddress;
        }
      }
      for (uint32_t i = 0u; i < shadow.textureId.size(); i++) {
        const uint64_t id = nullTextureId(st, i);
        if (!id)
          continue;
        MTL4ArgumentTable_setTexture(table, id, i);
        shadow.textureId[i] = id;
      }
      if (m_nullSamplerId) {
        for (uint32_t i = 0u; i < shadow.samplerId.size(); i++) {
          MTL4ArgumentTable_setSamplerState(table, m_nullSamplerId, i);
          shadow.samplerId[i] = m_nullSamplerId;
        }
      }
    }
  }

  void MtlContextImpl::selectArgumentTablesForPass() {
    /* Metal snapshots an argument table's contents at each encoded draw, so
     * one pair can be mutated and reused for every draw in a pass; rotation
     * only needs to happen at the pass boundary. Growth is always by
     * push_back at the end, never insert-at-cursor — inserting scrambles the
     * per-slot serials so the round-robin never lands on a retired slot and
     * the pool grows unbounded. */
    prof::bump(prof::CntArgRotate);
    const size_t n = m_argTables.size();

    /* The cached completed serial first (the pump and every submit refresh
     * it); read the event only when no pair is free by that value. */
    for (int fresh = 0; fresh < 2; fresh++) {
      const uint64_t completed = fresh
        ? m_device->submissions().completedSerial()
        : m_device->submissions().completedSerialCached();
      for (size_t scan = 0u; scan < n; ++scan) {
        const size_t idx = (m_argTableCursor + scan) % n;
        if (m_argTables[idx].serial <= completed) {
          m_currentArgTable       = idx;
          m_argTableCursor        = idx + 1u;
          m_argTables[idx].serial = m_currentSerial;
          return;
        }
      }
    }

    m_argTables.push_back(createArgumentTablePair());
    m_currentArgTable       = m_argTables.size() - 1u;
    m_argTableCursor        = m_currentArgTable + 1u;
    m_argTables[m_currentArgTable].serial = m_currentSerial;
  }

  void MtlContextImpl::bindArgumentTables() {
    ArgTablePair& pair = m_argTables[m_currentArgTable];
    auto* vs = m_cmdChunk.append<wmtcmd_mtl4_setargtable>(
      uint16_t(WMTMtl4RenderCommandSetArgumentTable));
    vs->table  = pair.table[0].handle();
    vs->stages = uint64_t(WMTRenderStageVertex);
    auto* fs = m_cmdChunk.append<wmtcmd_mtl4_setargtable>(
      uint16_t(WMTMtl4RenderCommandSetArgumentTable));
    fs->table  = pair.table[1].handle();
    fs->stages = uint64_t(WMTRenderStageFragment);
  }

  void MtlContextImpl::flushCmdChunk() {
    if (m_cmdChunk.empty())
      return;
    if (!m_pass.encoder) {
      // Commands must be encoded before the pass ends (a full chunk or a
      // barrier): decide now, without skipping stores.
      if (!m_attOpt || !m_pass.active)
        return;
      createPassEncoder(true);
    }
    prof::Scope profScope(prof::FlushCmdChunk);
    prof::bump(prof::CntChunkFlush);
    resolvePsoPatches();
    MTL4RenderCommandEncoder_encodeCommands(m_pass.encoder, m_cmdChunk.head());
    m_cmdChunk.reset();
  }

  void MtlContextImpl::closePass() {
    if (!m_pass.active)
      return;

    if (deferredPassesEnabled()) {
      recordPassEntry();
      return;
    }

    if (m_attOpt) {
      const bool encoded = m_pass.encoder != 0 || createPassEncoder(false);
      if (encoded) {
        m_prefixWork = true;
        flushCmdChunk();
        if (unlikely(prof::g_profEnabled) && !m_visitDrawing)
          splitNoteClosed();
        if (m_narrowBarrier) {
          emitProducerBarrier(m_pass.encoder, uint64_t(WMTStageFragment),
            uint64_t(WMTStageFragment | WMTStageBlit | WMTStageDispatch));
          markVertexHazards();
        } else {
          emitProducerBarrier(m_pass.encoder, uint64_t(WMTStageFragment));
        }
        MTLCommandEncoder_endEncoding(m_pass.encoder);
        NSObject_release(m_pass.encoder);
      } else {
        // No draws and nothing to store: only visibility-mode commands.
        m_cmdChunk.reset();
      }
      attApplyAfter();
      m_pass.encoder = 0;
      m_pass.active = false;
      m_pass.pending = true;
      m_argTablesBound = false;
      for (auto& c : m_pass.clearColor) c = false;
      m_pass.clearDepth = m_pass.clearStencil = false;
      for (auto& r : m_pass.resolveTo) r = nullptr;
      const Rc<MtlTexture> resolvedDs = std::exchange(m_pass.resolveDs, nullptr);
      const HeldCopy       heldCopy   = std::exchange(m_pass.resolveDsCopy, HeldCopy());
      m_pass.presentResolve = false;
      m_pass.discardDs = false;
      m_pass.discardMask = 0u;
      m_pass.hasReorderedVisits = false;
      if (unlikely(m_visitPending)) {
        // The visit doesn't end on this pass's targets: it is the pending pass it would have been.
        m_visitPending = false;
        m_pass = std::move(m_visit);
        m_visit = PendingPass();
        m_passFeedbackLoop = m_visitFeedback;
        m_dirty |= DirtyPso | DirtyViewport;
        if (unlikely(prof::g_profEnabled))
          m_splitClears += m_visitClears;
        m_visitClears = 0u;
      }
      // Before the carried flush completes: the copy belongs to the same submission.
      if (unlikely(heldCopy.dst != nullptr))
        copyTexture(heldCopy.dst, heldCopy.dstSub, heldCopy.dstOff,
                    resolvedDs, heldCopy.srcSub, heldCopy.srcOff, heldCopy.extent);
      if (unlikely(m_completePending) && !m_visitDrawing)
        completeCarry();
      return;
    }

    flushCmdChunk();

    /* Metal 4 does no implicit render-pass transition: a later encoder that
     * samples or copies this attachment must be ordered after these writes. */
    emitProducerBarrier(m_pass.encoder, uint64_t(WMTStageFragment));
    MTLCommandEncoder_endEncoding(m_pass.encoder);
    NSObject_release(m_pass.encoder);
    m_pass.encoder = 0;
    m_pass.active = false;
    m_pass.pending = true;
    m_argTablesBound = false;
    for (auto& c : m_pass.clearColor) c = false;
    m_pass.clearDepth = m_pass.clearStencil = false;
  }


  void MtlContextImpl::splitNoteClosed() {
    // Present ends the frame's last pass: not a split a flush rule could avoid.
    m_split.valid = !m_frameBoundaryFlush;
    for (uint32_t i = 0u; i < 5u; i++) {
      const Rc<MtlTextureView>& v = i < kAttDepth ? m_pass.targets.color[i] : m_pass.targets.depthStencil;
      m_split.img[i] = v != nullptr ? v->image.ptr() : nullptr;
      m_split.sub[i] = v != nullptr ? (v->key.baseMip << 16u) | v->key.baseLayer : 0u;
    }
    m_split.serial = m_currentSerial;
    m_split.xfers  = m_splitXfers;
    m_split.clears = m_splitClears;
  }


  void MtlContextImpl::splitCheck(uint64_t loadBytes) {
    if (!m_split.valid)
      return;
    m_split.valid = false;
    if (!loadBytes)
      return;
    for (uint32_t i = 0u; i < 5u; i++) {
      const Rc<MtlTextureView>& v = i < kAttDepth ? m_pass.targets.color[i] : m_pass.targets.depthStencil;
      if (m_split.img[i] != (v != nullptr ? v->image.ptr() : nullptr)
       || m_split.sub[i] != (v != nullptr ? (v->key.baseMip << 16u) | v->key.baseLayer : 0u))
        return;
    }
    rstats::countSplit(m_rs, m_split.serial != m_pass.openSerial, m_split.xfers != m_pass.openXfers,
      m_split.clears != m_pass.openClears, loadBytes);
  }


  void MtlContextImpl::markVertexHazards() {
    auto mark = [this] (MtlTexture* img) {
      if (img != nullptr)
        static_cast<MtlTextureImpl*>(img)->vtxEpoch = m_vtxEpoch;
    };
    for (const auto& v : m_pass.targets.color)
      mark(v != nullptr ? v->image.ptr() : nullptr);
    if (m_pass.targets.depthStencil != nullptr)
      mark(m_pass.targets.depthStencil->image.ptr());
    for (const auto& r : m_pass.resolveTo)
      mark(r.ptr());
    mark(m_pass.resolveDs.ptr());
    m_vtxCheck = true;
  }


  void MtlContextImpl::vertexFence(uint64_t beforeStages) {
    // Its own (empty) encoder: no render encoder may be open. The barrier
    // waits for the fragment stage of every earlier encoder on the queue.
    ensureCommandBuffer();
    m_prefixWork = true;
    obj_handle_t enc = MTL4CommandBuffer_computeCommandEncoder(m_cmdbuf.handle());
    emitProducerBarrier(enc, uint64_t(WMTStageFragment), beforeStages);
    MTLCommandEncoder_endEncoding(enc);
    NSObject_release(enc);
    prof::bump(prof::CntVtxFence);
  }


  void MtlContextImpl::resolveVertexHazard() {
    m_vtxCheck = false;
    bool hazard = false;
    for (const auto& t : m_bindings[0].textures) {
      if (t != nullptr && t->image != nullptr
       && static_cast<const MtlTextureImpl*>(t->image.ptr())->vtxEpoch == m_vtxEpoch) {
        hazard = true;
        break;
      }
    }
    if (likely(!hazard))
      return;
    if (m_pass.encoder) {
      // The pass already has its encoder (a chunk was encoded early): end
      // it, fence, and go on in a new one on the same targets. The draws
      // before this one didn't read the image in their vertex stage.
      static bool logged = false;
      if (!logged) {
        logged = true;
        Logger::info("D9MT: vertex texture rendered in an earlier pass, encoder already open: pass split for a vertex fence");
      }
      prof::bump(prof::CntPassCloseBarrier);
      closePass();
      vertexFence(uint64_t(WMTStageVertex));
      materializePass();
    } else {
      // The pass's encoder is created when it ends, after the fence.
      vertexFence(uint64_t(WMTStageVertex));
    }
  }


  namespace {

    // D9MT_PROFILE: render-thread CPU time in the attachment optimization
    // (rstats::AttNs), outermost scope only (a restore can close a pass);
    // nothing without D9MT_PROFILE.
    class AttTimer {
    public:
      explicit AttTimer(uint64_t* acc) : m_acc(acc && !s_depth++ ? acc : nullptr), m_on(acc != nullptr) {
        if (m_acc)
          m_t0 = now();
      }
      ~AttTimer() { stop(); }
      // Ends the scope early (before work the pass needs either way).
      void stop() {
        if (m_acc)
          *m_acc += now() - m_t0;
        if (m_on)
          s_depth--;
        m_acc = nullptr;
        m_on  = false;
      }
    private:
      static uint64_t now() {
        return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count());
      }
      static inline thread_local uint32_t s_depth = 0u;
      uint64_t* m_acc;
      bool      m_on;
      uint64_t  m_t0 = 0u;
    };

    // Images the attachment optimization tracks: one subresource, so a
    // load/store action covers all of it. Everything else stays Defined.
    bool attImageEligible(const MtlTexture* img) {
      const MtlImageInfo& i = img->info();
      return i.type == MtlImageType::e2D && i.mipLevels == 1u && i.numLayers == 1u;
    }

    // Attachment views in the image's own format: clear values recorded
    // through them are what a re-clear of the image writes.
    bool attViewEligible(const MtlTextureView* v) {
      return v->image != nullptr && attImageEligible(v->image.ptr())
          && v->key.format == v->image->info().format
          && v->key.baseMip == 0u && v->key.baseLayer == 0u;
    }

    // Bytes one load or store of an aspect moves (estimate for STATS).
    uint64_t attBytes(const MtlTexture* img, uint32_t slot) {
      if (img == nullptr)
        return 0u;
      const MtlImageInfo& i = img->info();
      const MtlFormatInfo* fi = lookupFormatInfo(i.format);
      uint64_t bpp = fi->elementSize ? fi->elementSize : 4u;
      if (slot == 5u)                                    // stencil
        bpp = 1u;
      else if (slot == 4u && (fi->flags & MtlFormatFlagStencil))
        bpp = bpp > 4u ? 4u : bpp;                       // depth of a depth+stencil format
      return uint64_t(i.extent.width) * i.extent.height * std::max(i.sampleCount, 1u) * bpp;
    }

    WMTLoadAction wmtLoad(attopt::Load l) {
      switch (l) {
        case attopt::Load::Clear:    return WMTLoadActionClear;
        case attopt::Load::DontCare: return WMTLoadActionDontCare;
        default:                     return WMTLoadActionLoad;
      }
    }

    const char* attLoadName(attopt::Load l, bool fromState) {
      switch (l) {
        case attopt::Load::Clear:    return fromState ? "clear(state)" : "clear";
        case attopt::Load::DontCare: return "dontcare";
        default:                     return "load";
      }
    }

    const char* attContentName(attopt::Content c) {
      switch (c) {
        case attopt::Content::Cleared:   return "cleared";
        case attopt::Content::Lazy:      return "lazy";
        case attopt::Content::Undefined: return "undefined";
        default:                         return "defined";
      }
    }

  }


  bool MtlContextImpl::carryOpenPass(bool isRtFlush) {
    /* G1, docs/g1-early-commit.md: a deferrable flush in the middle of a pass commits what is
     * recorded before the pass and leaves the pass open under the same serial, instead of
     * ending it (a store now and a load of every attachment when it resumes). The flush
     * itself completes when the pass closes (closePass -> completeCarry). */
    if (!m_earlyCommit || !m_attOpt || deferredPassesEnabled() || !m_cmdbuf)
      return false;

    const bool reorderActive = m_reorderShadowVisits && !m_reorderFallback;
    if (m_visitDrawing) {
      if (!reorderActive || m_pass.encoder || m_savedScene.pass.encoder)
        return false;
    } else {
      if (!m_pass.active || m_pass.encoder)
        return false;
      if (m_visitPending && !m_clearVisitCarry && !reorderActive)
        return false;
      if (m_clearVisitCarry && !reorderActive && (m_visitPending || isRtFlush)
       && (m_passFeedbackLoop || (m_visitPending && m_visitFeedback) || !m_activeOcclusion.empty()))
        return false;
    }

    const PendingPass& scene = m_visitDrawing ? m_savedScene.pass : m_pass;
    const bool rtCarry = isRtFlush && reorderActive;
    if (!rtCarry) {
      uint64_t bytes = 0u;
      for (uint32_t i = 0u; i < MtlRenderTargets::MaxColorTargets; i++) {
        if (scene.targets.color[i] != nullptr)
          bytes += attBytes(scene.targets.color[i]->image.ptr(), i);
      }
      if (scene.targets.depthStencil != nullptr)
        bytes += attBytes(scene.targets.depthStencil->image.ptr(), 4u);
      if (bytes < m_earlyCommitMinBytes)
        return false;
    }

    const uint32_t maxCarries = reorderActive ? kMaxCarriesPerSerialReorder : kMaxCarriesPerSerial;
    if (m_carries >= maxCarries) {
      if (unlikely(prof::g_profEnabled))
        m_rs[rstats::CarryCapped]++;
      return false;
    }

    /* Backlog gate: only while the GPU is still on an earlier frame. Under reorderShadowVisits,
     * a render-target flush commits the already-encoded shadow pass prefix immediately and ends
     * the scene pass on the very next bindRenderTargets if it was a non-visit switch. */
    if (!rtCarry) {
      SubmissionTracker& st = m_device->submissions();
      if (!m_earlyCommitAlways && (st.completedSerialCached() >= m_frameLastSerial
                                || st.completedSerial() >= m_frameLastSerial)) {
        if (unlikely(prof::g_profEnabled))
          m_rs[rstats::CarryRefused]++;
        return false;
      }
    }

    if (m_prefixWork || m_initCmdbuf)
      commitPrefix();
    m_carries++;
    m_completePending = true;
    m_device->setCarryOpen(true);
    if (unlikely(prof::g_profEnabled))
      m_rs[rstats::FlushesCarried]++;
    return true;
  }


  void MtlContextImpl::completeCarry() {
    /* The carried pass has just ended: the flush it postponed happens now, before the
     * command that ended the pass records, stamps or allocates anything of its own (every
     * such command closes the open pass first), so all of that belongs to the next serial. */
    m_completePending = false;
    submit(false);
    beginRecording();
  }


  obj_handle_t MtlContextImpl::newRenderEncoder(obj_handle_t cmdbuf, WMTRenderPassInfo* info) {
    if (unlikely(prof::g_profEnabled))
      m_rs[rstats::RenderPasses]++;
    if (unlikely(lifetime::enabled())) {
      for (const WMTColorAttachmentInfo& c : info->colors) {
        lifetime::noteUse(c.texture, m_currentSerial, lifetime::Use::Attachment);
        lifetime::noteUse(c.resolve_texture, m_currentSerial, lifetime::Use::Attachment);
      }
      lifetime::noteUse(info->depth.texture, m_currentSerial, lifetime::Use::Attachment);
      lifetime::noteUse(info->stencil.texture, m_currentSerial, lifetime::Use::Attachment);
      lifetime::noteUse(info->ds_resolve.depth_texture, m_currentSerial, lifetime::Use::Attachment);
      lifetime::noteUse(info->ds_resolve.stencil_texture, m_currentSerial, lifetime::Use::Attachment);
    }
    return MTL4CommandBuffer_renderCommandEncoder(cmdbuf, info);
  }


  bool MtlContextImpl::chunkHasNoWork() const {
    for (auto* c = const_cast<wmtcmd_base*>(m_cmdChunk.head()); c != nullptr;
         c = static_cast<wmtcmd_base*>(c->next.get())) {
      if (c->type != WMTMtl4RenderCommandNop
       && c->type != WMTMtl4RenderCommandSetVisibilityResultMode)
        return false;
    }
    return true;
  }


  bool MtlContextImpl::createPassEncoder(bool early, bool dryRun) {
    AttTimer attTimer(unlikely(prof::g_profEnabled) ? &m_rs[rstats::AttNs] : nullptr);
    const uint32_t dbg   = d9mtdbg::flags();
    const bool     optOn = !(dbg & d9mtdbg::NoAttachOpt);
    const bool     full  = !early;

    // dropUnusedDepthAttachment: a pass that never touched its depth-stencil leaves it out, decided with
    // full knowledge only (an early encoder doesn't know the pass's later draws). No load, no store and
    // no state change: memory keeps what the last pass stored, and the next pass that attaches it loads
    // that. Only beside a colour attachment (a pass needs one to have a size), and not with a clear of
    // depth or stencil folded into it.
    bool anyColor = false;
    for (uint32_t i = 0u; i < MtlRenderTargets::MaxColorTargets; i++)
      anyColor = anyColor || m_pass.targets.color[i] != nullptr;
    const bool dropDs = m_dropUnusedDs && full && optOn && !dryRun && anyColor
      && m_pass.targets.depthStencil != nullptr && !m_pass.dsUsed && !m_pass.resolveDs
      && !m_pass.clearDepth && !m_pass.clearStencil;
    static const Rc<MtlTextureView> s_noDs;
    const Rc<MtlTextureView>& dsv = dropDs ? s_noDs : m_pass.targets.depthStencil;
    const MtlTexture* imgs[5] = { };
    for (uint32_t i = 0u; i < MtlRenderTargets::MaxColorTargets; i++)
      imgs[i] = m_pass.targets.color[i] != nullptr ? m_pass.targets.color[i]->image.ptr() : nullptr;
    imgs[4] = dsv != nullptr ? dsv->image.ptr() : nullptr;
    // An image bound to two slots (not expected) is left to Load/Store.
    auto unique = [&imgs] (uint32_t i) {
      for (uint32_t j = 0u; j < 5u; j++) {
        if (j != i && imgs[j] == imgs[i])
          return false;
      }
      return true;
    };

    // A dry run is a visit's: no draws, and the command chunk and pipeline patches are the open
    // pass's, not its own.
    bool needed = !dryRun && (early || m_pass.encodedDraws != 0u || !m_psoPatches.empty() || !chunkHasNoWork());
    bool restoreNeeded = false;
    attopt::AspectState dummy;

    auto decideSlot = [&] (uint32_t s, MtlTextureImpl* img, attopt::AspectState& st,
                           bool eligible, bool clear) -> AttSlot& {
      AttSlot& a = m_pass.att[s];
      a = AttSlot();
      a.used             = true;
      a.in.content       = st.content;
      a.in.explicitClear = clear;
      a.in.eligible      = eligible;
      a.in.optOn         = optOn;
      a.in.fullKnowledge = full;
      a.in.written       = ((m_pass.writtenMask >> s) & 1u) != 0u;
      a.in.discardAfter  = ((m_pass.discardMask >> s) & 1u) != 0u || (s >= kAttDepth && m_pass.discardDs);
      // The bindings scan only matters when a store could be skipped.
      a.in.sampled = eligible && full && optOn && !a.in.written && attSampled(img);
      a.in.readHint = attopt::readRecently(st, m_attFrame);
      a.d = attopt::decide(a.in);
      if (a.d.restoreFirst && dryRun) {
        restoreNeeded = true;
      } else if (a.d.restoreFirst) {
        attRestore(img, rstore::Reason::RtView,
          s < kAttDepth ? MtlAspectColor : s == kAttDepth ? MtlAspectDepth : MtlAspectStencil);
        a.in.content = st.content;
        a.d = attopt::decide(a.in);
      }
      return a;
    };

    WMTRenderPassInfo info = {};
    info.visibility_buffer = m_visBuffer.handle();

    for (uint32_t i = 0u; i < MtlRenderTargets::MaxColorTargets; i++) {
      m_pass.att[i] = AttSlot();
      const auto& view = m_pass.targets.color[i];
      if (view == nullptr)
        continue;
      auto* vimpl = static_cast<MtlTextureViewImpl*>(view.ptr());
      auto* img   = static_cast<MtlTextureImpl*>(view->image.ptr());
      attopt::AspectState& st = img ? img->attColor : dummy;
      const bool eligible = img && attViewEligible(view.ptr()) && unique(i);
      AttSlot& a = decideSlot(i, img, st, eligible, m_pass.clearColor[i]);

      info.colors[i].texture     = vimpl->owned.handle();
      info.colors[i].load_action = wmtLoad(a.d.load);
      if (m_pass.presentResolve && m_pass.resolveTo[i]) {
        a.d.store = attopt::Store::Store;
        if (unlikely(prof::g_profEnabled))
          m_rs[rstats::PresentFolded]++;
      }
      const bool store = a.d.store == attopt::Store::Store;
      if (m_pass.resolveTo[i] != nullptr) {
        info.colors[i].store_action = store
          ? WMTStoreActionStoreAndMultisampleResolve : WMTStoreActionMultisampleResolve;
        info.colors[i].resolve_texture = static_cast<MtlTextureImpl*>(m_pass.resolveTo[i].ptr())->texture.tex;
        needed = true;
      } else {
        info.colors[i].store_action = store ? WMTStoreActionStore : WMTStoreActionDontCare;
      }
      if (a.d.load == attopt::Load::Clear) {
        if (a.d.loadFromState) {
          const float* c = st.value.c;
          info.colors[i].clear_color = { c[0], c[1], c[2], c[3] };
        } else {
          const auto& v = m_pass.clearValues[i];
          info.colors[i].clear_color = { v.color.r, v.color.g, v.color.b, v.color.a };
        }
      }
      needed = needed || attopt::slotNeedsPass(a.in, a.d);
    }

    for (uint32_t s = kAttDepth; s <= kAttStencil; s++)
      m_pass.att[s] = AttSlot();

    if (dsv != nullptr) {
      auto* vimpl = static_cast<MtlTextureViewImpl*>(dsv.ptr());
      auto* img   = static_cast<MtlTextureImpl*>(dsv->image.ptr());
      const bool eligible = img && attViewEligible(dsv.ptr()) && unique(4u);
      const bool resolve  = m_pass.resolveDs != nullptr;
      const obj_handle_t resolveTex = resolve
        ? static_cast<MtlTextureImpl*>(m_pass.resolveDs.ptr())->texture.tex : 0u;
      auto dsStore = [resolve] (const AttSlot& slot) {
        if (slot.d.store == attopt::Store::Store)
          return resolve ? WMTStoreActionStoreAndMultisampleResolve : WMTStoreActionStore;
        return resolve ? WMTStoreActionMultisampleResolve : WMTStoreActionDontCare;
      };

      attopt::AspectState& sd = img ? img->attDepth : dummy;
      AttSlot& a = decideSlot(kAttDepth, img, sd, eligible, m_pass.clearDepth);
      info.depth.texture      = vimpl->owned.handle();
      info.depth.load_action  = wmtLoad(a.d.load);
      info.depth.store_action = dsStore(a);
      info.depth.clear_depth  = a.d.loadFromState ? sd.value.c[0] : m_pass.depthClear;
      info.ds_resolve.depth_texture  = resolveTex;
      info.ds_resolve.depth_filter   = m_pass.resolveDsFilter;
      info.ds_resolve.stencil_filter = uint8_t(WMTMultisampleStencilResolveFilterSample0);
      needed = needed || resolve || attopt::slotNeedsPass(a.in, a.d);

      if (lookupFormatInfo(vimpl->key.format)->flags & MtlFormatFlagStencil) {
        attopt::AspectState& ss = img ? img->attStencil : dummy;
        AttSlot& b = decideSlot(kAttStencil, img, ss, eligible, m_pass.clearStencil);
        info.stencil.texture       = vimpl->owned.handle();
        info.stencil.load_action   = wmtLoad(b.d.load);
        // Metal allows no mix of StoreAndMultisampleResolve and MultisampleResolve on depth and
        // stencil: Apple GPUs then corrupt whole blocks of both the samples and the resolved depth.
        if (resolve && a.d.store != b.d.store) {
          a.d.store = b.d.store = attopt::Store::Store;
          info.depth.store_action = dsStore(a);
        }
        info.stencil.store_action  = dsStore(b);
        info.ds_resolve.stencil_texture = resolveTex;
        info.stencil.clear_stencil = b.d.loadFromState ? ss.value.stencil : m_pass.stencilClear;
        needed = needed || attopt::slotNeedsPass(b.in, b.d);
      }
    }

    // No draws, no resolve and nothing to store: the pass is a no-op.
    const bool skip = full && optOn && !needed && !restoreNeeded;
    if (dryRun && !skip)
      return true;

    if (unlikely(prof::g_profEnabled)) {
      int64_t saved = 0;
      if (dropDs) {
        // What the left-out depth-stencil would have cost at Load/Store (no clear was folded in).
        const MtlTexture* ds = m_pass.targets.depthStencil->image.ptr();
        const bool hasStencil = (lookupFormatInfo(m_pass.targets.depthStencil->key.format)->flags
          & MtlFormatFlagStencil) != 0u;
        saved += attopt::bytesSaved(attopt::SlotInput(), attopt::SlotDecision(), attBytes(ds, kAttDepth), true);
        if (hasStencil)
          saved += attopt::bytesSaved(attopt::SlotInput(), attopt::SlotDecision(), attBytes(ds, kAttStencil), true);
        if (!skip)
          m_rs[rstats::DsDropped]++;
      }
      for (uint32_t s = 0u; s < m_pass.att.size(); s++) {
        const AttSlot& a = m_pass.att[s];
        if (!a.used)
          continue;
        saved += attopt::bytesSaved(a.in, a.d, attBytes(imgs[s < kAttDepth ? s : 4u], s), skip);
        if (skip)
          continue;
        m_rs[a.d.load == attopt::Load::Load  ? rstats::LoadLoad
           : a.d.load == attopt::Load::Clear ? rstats::LoadClear : rstats::LoadDontCare]++;
        m_rs[a.d.store == attopt::Store::Store ? rstats::StoreStore : rstats::StoreDontCare]++;
        if (a.d.store == attopt::Store::DontCare)
          prof::bump(prof::CntStoreDontCare);
      }
      m_rs[rstats::BytesSaved] += uint64_t(saved);
      if (skip) {
        m_rs[rstats::PassesSkipped]++;
      } else {
        uint64_t loadBytes = 0u;
        for (uint32_t s = 0u; s < m_pass.att.size(); s++) {
          if (m_pass.att[s].used && m_pass.att[s].d.load == attopt::Load::Load)
            loadBytes += attBytes(imgs[s < kAttDepth ? s : 4u], s);
        }
        if (!m_visitDrawing)
          splitCheck(loadBytes);
      }
    }

    if (unlikely(dbg & d9mtdbg::AttTrace)) {
      if (!m_attTraceOn) {
        m_attTraceOn = true;
        m_attTraceBudget = 400u;
      }
      if (m_attTraceBudget) {
        m_attTraceBudget--;
        std::string line = str::format("D9MT-ATT pass=", m_pass.epoch,
          skip ? " skipped" : early ? " early" : "", " draws=", m_pass.encodedDraws,
          dropDs ? " ds-left-out" : "",
          optOn ? "" : " (no_attach_opt)");
        static const char* kSlot[6] = { "c0", "c1", "c2", "c3", "d", "s" };
        for (uint32_t s = 0u; s < m_pass.att.size(); s++) {
          const AttSlot& a = m_pass.att[s];
          if (!a.used)
            continue;
          const MtlTexture* img = imgs[s < kAttDepth ? s : 4u];
          line += str::format(" ", kSlot[s], "=", img ? img->info().extent.width : 0u, "x",
            img ? img->info().extent.height : 0u, "/", img ? uint32_t(img->info().format) : 0u,
            a.in.eligible ? "" : "(untracked)", " ", attContentName(a.in.content),
            a.in.written ? " w" : "", a.in.sampled ? " sampled" : "", a.in.readHint ? " hint" : "",
            " ", attLoadName(a.d.load, a.d.loadFromState), "/",
            a.d.store == attopt::Store::Store ? "store" : "dontcare",
            (s < kAttDepth ? m_pass.resolveTo[s] : m_pass.resolveDs) != nullptr ? "+resolve" : "");
        }
        Logger::warn(line);
      }
    } else {
      m_attTraceOn = false;
    }

    // The encoder itself is created with or without the optimization.
    attTimer.stop();
    if (skip)
      return false;

    for (uint32_t i = 0u; i < 5u; i++) {
      if (imgs[i] != nullptr)
        noteTextureBackingUsed(const_cast<MtlTexture*>(imgs[i]));
    }
    m_pass.encoder = newRenderEncoder(m_cmdbuf.handle(), &info);
    for (const auto& r : m_pass.resolveTo) {
      if (r != nullptr)
        m_keepAlive.push_back(r);
    }
    if (m_pass.resolveDs != nullptr)
      m_keepAlive.push_back(m_pass.resolveDs);
    return true;
  }


  void MtlContextImpl::attApplyAfter() {
    AttTimer attTimer(unlikely(prof::g_profEnabled) ? &m_rs[rstats::AttNs] : nullptr);
    for (uint32_t s = 0u; s < m_pass.att.size(); s++) {
      AttSlot& a = m_pass.att[s];
      if (!a.used)
        continue;
      a.used = false;
      const Rc<MtlTextureView>& view = s < kAttDepth ? m_pass.targets.color[s] : m_pass.targets.depthStencil;
      auto* img = view != nullptr ? static_cast<MtlTextureImpl*>(view->image.ptr()) : nullptr;
      if (img == nullptr || !attImageEligible(img))
        continue;
      a.in.written      = ((m_pass.writtenMask >> s) & 1u) != 0u;
      a.in.discardAfter = ((m_pass.discardMask >> s) & 1u) != 0u || (s >= kAttDepth && m_pass.discardDs);
      const attopt::After after = attopt::stateAfter(a.in, a.d);
      attopt::AspectState& st = s < kAttDepth ? img->attColor
                              : s == kAttDepth ? img->attDepth : img->attStencil;
      st.content = after.content;
      if (after.passValue) {
        if (s < kAttDepth) {
          const auto& v = m_pass.clearValues[s];
          st.value.c[0] = v.color.r; st.value.c[1] = v.color.g;
          st.value.c[2] = v.color.b; st.value.c[3] = v.color.a;
        } else if (s == kAttDepth) {
          st.value.c[0] = m_pass.depthClear;
        } else {
          st.value.stencil = m_pass.stencilClear;
        }
      }
    }
  }


  uint8_t MtlContextImpl::attComputeWriteMask() const {
    uint8_t mask = 0u;
    for (uint32_t i = 0u; i < MtlRenderTargets::MaxColorTargets; i++) {
      if (m_pass.targets.color[i] != nullptr && (m_blend[i].writeMask & 0xFu))
        mask |= uint8_t(1u << i);
    }
    if (m_pass.targets.depthStencil != nullptr) {
      if (m_depthStencil.depthWrite)
        mask |= uint8_t(1u << kAttDepth);
      if (m_depthStencil.stencilEnable)
        mask |= uint8_t(1u << kAttStencil);
    }
    return mask;
  }


  bool MtlContextImpl::attSampled(const MtlTexture* img) const {
    if (img == nullptr)
      return false;
    if (static_cast<const MtlTextureImpl*>(img)->attSampledEpoch == m_pass.epoch)
      return true;
    for (const auto& b : m_bindings) {
      for (const auto& t : b.textures) {
        if (t != nullptr && t->image.ptr() == img)
          return true;
      }
    }
    return false;
  }


  // Whether a draw of the open pass may have sampled `img`: such a pass can't resolve into it, since
  // tiles are resolved while other tiles still draw. Unlike attSampled, a binding left over from an
  // earlier pass counts only in a slot this pass's shaders read. A drawing visit inside the pass has
  // a later epoch than the pass.
  bool MtlContextImpl::passSampled(const MtlTexture* img) const {
    if (static_cast<const MtlTextureImpl*>(img)->attSampledEpoch >= m_pass.epoch)
      return true;
    for (uint32_t st = 0u; st < 2u; st++) {
      const auto& textures = m_bindings[st].textures;
      for (uint32_t s = 0u; s < textures.size(); s++) {
        if (((m_pass.sampledSlots[st] >> s) & 1u) && textures[s] != nullptr && textures[s]->image.ptr() == img)
          return true;
      }
    }
    return false;
  }


  void MtlContextImpl::attBindSampled(const MtlTextureView* view) {
    auto* t = static_cast<MtlTextureImpl*>(view->image.ptr());
    // A bind while no pass is open counts for the pass that opens next.
    t->attSampledEpoch = m_pass.active ? m_pass.epoch : m_attEpoch + 1u;
    // Sampling reads the view's aspects only: D3D9 samples the depth of a
    // depth-stencil texture (shadow maps, INTZ), never its stencil, so a
    // stencil cleared but never stored stays Lazy instead of being re-cleared.
    attRead(t, rstore::Reason::Sample, view->key.aspects ? view->key.aspects : MtlAspectColor);
  }


  void MtlContextImpl::attRead(const MtlTexture* img, rstore::Reason why, MtlAspectMask aspects) {
    auto* t = static_cast<MtlTextureImpl*>(const_cast<MtlTexture*>(img));
    if (t == nullptr)
      return;
    using attopt::Content;
    auto known = [] (const attopt::AspectState& st) {
      return st.content == Content::Lazy || st.content == Content::Cleared;
    };
    if (likely(!known(t->attColor) && !known(t->attDepth) && !known(t->attStencil)))
      return;

    // Only the aspects the image has: initImage marks all three Cleared.
    const MtlFormatInfo* fi = lookupFormatInfo(t->format);
    MtlAspectMask has = 0u;
    if (fi->flags & MtlFormatFlagDepth)   has |= MtlAspectDepth;
    if (fi->flags & MtlFormatFlagStencil) has |= MtlAspectStencil;
    if (!has)                             has  = MtlAspectColor;
    aspects &= has;

    MtlAspectMask lazy = 0u;
    if ((aspects & MtlAspectColor)   && attopt::noteRead(t->attColor,   m_attFrame)) lazy |= MtlAspectColor;
    if ((aspects & MtlAspectDepth)   && attopt::noteRead(t->attDepth,   m_attFrame)) lazy |= MtlAspectDepth;
    if ((aspects & MtlAspectStencil) && attopt::noteRead(t->attStencil, m_attFrame)) lazy |= MtlAspectStencil;
    if (lazy)
      attRestore(t, why, lazy);
  }


  void MtlContextImpl::attWrite(const MtlTexture* img, rstore::Reason why) {
    if (img == nullptr)
      return;
    // Partial writes keep the rest of the contents: make memory hold them first.
    attRead(img, why);
    attOverwrite(img);
  }


  void MtlContextImpl::attOverwrite(const MtlTexture* img) {
    if (img == nullptr)
      return;
    auto* t = static_cast<MtlTextureImpl*>(const_cast<MtlTexture*>(img));
    attopt::noteOverwrite(t->attColor);
    attopt::noteOverwrite(t->attDepth);
    attopt::noteOverwrite(t->attStencil);
  }


  void MtlContextImpl::attRestore(MtlTextureImpl* t, rstore::Reason why, MtlAspectMask aspects) {
    AttTimer attTimer(unlikely(prof::g_profEnabled) ? &m_rs[rstats::AttNs] : nullptr);
    // Something reads an image whose clear was never stored: store it now.
    // Its own pass, before whatever reads; an encoder already open ends first.
    // Only `aspects` are re-cleared; another Lazy aspect is loaded and stored
    // unchanged and stays Lazy (memory never holds it).
    // An image a kept visit cleared inside the open pass: the restore must come after the pass's
    // draws so far, which read what memory held before that clear.
    if (unlikely(m_visitDrawing))
      abortDrawingVisit(ShadowFallbackReason::Restore);
    if (m_pass.encoder || (m_pass.active && m_pass.epoch != 0u && t->attVisitEpoch == m_pass.epoch)) {
      if (m_pass.active && m_pass.hasReorderedVisits)
        noteReorderFallback(ShadowFallbackReason::Restore);
      prof::bump(prof::CntPassCloseBlit);
      closePass();
    }
    if (unlikely(prof::g_profEnabled))
      m_splitXfers++;
    ensureCommandBuffer();
    m_prefixWork = true;
    t->setTrackingSerial(m_currentSerial);
    noteTextureBackingUsed(t);

    const MtlFormatInfo* fi = lookupFormatInfo(t->format);
    const bool hasDepth   = (fi->flags & MtlFormatFlagDepth) != 0u;
    const bool hasStencil = (fi->flags & MtlFormatFlagStencil) != 0u;
    auto lazy = [] (const attopt::AspectState& st) { return st.content == attopt::Content::Lazy; };
    const bool clearColor   = (aspects & MtlAspectColor)   && lazy(t->attColor);
    const bool clearDepth   = (aspects & MtlAspectDepth)   && lazy(t->attDepth);
    const bool clearStencil = (aspects & MtlAspectStencil) && lazy(t->attStencil);

    WMTRenderPassInfo info = {};
    info.render_target_width  = t->extent.width;
    info.render_target_height = t->extent.height;
    uint64_t bytes = 0u;
    if (hasDepth || hasStencil) {
      if (hasDepth) {
        info.depth.texture      = t->owned.handle();
        info.depth.load_action  = clearDepth ? WMTLoadActionClear : WMTLoadActionLoad;
        info.depth.store_action = WMTStoreActionStore;
        info.depth.clear_depth  = t->attDepth.value.c[0];
        bytes += attBytes(t, 4u);
      }
      if (hasStencil) {
        info.stencil.texture       = t->owned.handle();
        info.stencil.load_action   = clearStencil ? WMTLoadActionClear : WMTLoadActionLoad;
        info.stencil.store_action  = WMTStoreActionStore;
        info.stencil.clear_stencil = t->attStencil.value.stencil;
        bytes += attBytes(t, 5u);
      }
    } else {
      const float* c = t->attColor.value.c;
      info.colors[0].texture      = t->owned.handle();
      info.colors[0].load_action  = clearColor ? WMTLoadActionClear : WMTLoadActionLoad;
      info.colors[0].store_action = WMTStoreActionStore;
      info.colors[0].clear_color  = { c[0], c[1], c[2], c[3] };
      bytes += attBytes(t, 0u);
    }

    obj_handle_t enc = newRenderEncoder(m_cmdbuf.handle(), &info);
    emitProducerBarrier(enc, uint64_t(WMTStageFragment));
    MTLCommandEncoder_endEncoding(enc);
    NSObject_release(enc);
    m_keepAlive.push_back(Rc<MtlTexture>(t));

    uint8_t restored = 0u;
    if (clearColor)   { t->attColor.content   = attopt::Content::Cleared; restored |= rstore::AspectColor; }
    if (clearDepth)   { t->attDepth.content   = attopt::Content::Cleared; restored |= rstore::AspectDepth; }
    if (clearStencil) { t->attStencil.content = attopt::Content::Cleared; restored |= rstore::AspectStencil; }

    if (unlikely(prof::g_profEnabled)) {
      m_rs[rstats::Restores]++;
      m_rs[rstats::BytesSaved] -= bytes;
      rstore::Key k;
      k.format  = uint32_t(t->format);
      k.width   = t->extent.width;
      k.height  = t->extent.height;
      k.aspects = restored;
      k.reason  = why;
      k.api     = rstore::Api(m_apiTag < uint32_t(rstore::Api::Count) ? m_apiTag : 0u);
      m_device->restoreLog().add(k);
    }

    // att_trace: the restores share the pass decisions' line budget.
    if (unlikely(d9mtdbg::flags() & d9mtdbg::AttTrace) && m_attTraceOn && m_attTraceBudget) {
      m_attTraceBudget--;
      rstore::Key k;
      k.format  = uint32_t(t->format);
      k.width   = t->extent.width;
      k.height  = t->extent.height;
      k.aspects = restored;
      k.reason  = why;
      k.api     = rstore::Api(m_apiTag < uint32_t(rstore::Api::Count) ? m_apiTag : 0u);
      Logger::warn(str::format("D9MT-ATT restore after pass=", m_attEpoch, " ", rstore::describe(k),
        m_apiTag ? "" : " (api tags need D9MT_PROFILE)"));
    }
  }


  void MtlContextImpl::setApiTag(uint32_t api) {
    m_apiTag = api;
  }


  void MtlContextImpl::discardImage(const Rc<MtlTexture>& image) {
    if (!m_attOpt || image == nullptr || !attImageEligible(image.ptr()))
      return;
    realizeVisit();
    auto* t = static_cast<MtlTextureImpl*>(image.ptr());
    const Rc<MtlTextureView>& dsv = m_pass.targets.depthStencil;
    if (m_pass.active && dsv != nullptr && dsv->image.ptr() == t) {
      // The open pass needn't store it.
      m_pass.discardDs = true;
      return;
    }
    t->attColor.content = t->attDepth.content = t->attStencil.content = attopt::Content::Undefined;
  }


  void MtlContextImpl::keepDepthStencil(const Rc<MtlTexture>& image) {
    if (unlikely(m_visitDrawing)) {
      const Rc<MtlTextureView>& sdsv = m_savedScene.pass.targets.depthStencil;
      if (m_savedScene.pass.active && sdsv != nullptr && image != nullptr && sdsv->image.ptr() == image.ptr())
        m_savedScene.pass.discardDs = false;
    }
    const Rc<MtlTextureView>& dsv = m_pass.targets.depthStencil;
    if (m_pass.active && dsv != nullptr && image != nullptr && dsv->image.ptr() == image.ptr())
      m_pass.discardDs = false;
  }


  void MtlContextImpl::bindShader(MtlShaderStage stage, Rc<MtlShaderFunction>&& fn) {
    Rc<MtlShaderFunction>& slot = (stage == MtlShaderStage::Vertex ? m_vs : m_fs);
    if (slot == fn)
      return;
    if (unlikely(m_abUsedMask || m_abSkipEqual))
      m_bindings[uint32_t(stage)].abFnId = 0u;
    slot = std::move(fn);
    m_dirty |= DirtyPso;

    // The VS's depth-bias hook decides the hardware constant and the depth
    // clip mode (flushDynamicState), but only while a VS constant is set
    // (D9MT_DEPTH_BIAS_VS=1 and an eligible biased draw). With none, what
    // is sent doesn't depend on the VS, and setDepthBias marks its own change.
    if (stage == MtlShaderStage::Vertex && m_depthBias.vsConstant != 0.0f)
      m_dirty |= DirtyDepthBias;
  }

  void MtlContextImpl::setVertexLayout(
    uint32_t nAttr, const MtlVertexAttr* attrs,
    uint32_t nLayout, const MtlVertexLayout* layouts) {
    if (m_vertexAttrs.size() == nAttr && m_vertexLayouts.size() == nLayout
     && std::memcmp(m_vertexAttrs.data(), attrs, nAttr * sizeof(MtlVertexAttr)) == 0
     && std::memcmp(m_vertexLayouts.data(), layouts, nLayout * sizeof(MtlVertexLayout)) == 0)
      return;
    m_vertexAttrs.assign(attrs, attrs + nAttr);
    m_vertexLayouts.assign(layouts, layouts + nLayout);
    m_drawLimitsDirty = true;
    m_psoGenDirty |= PsoGenLayout;
    m_dirty |= DirtyPso;
  }

  void MtlContextImpl::setPrimitiveTopology(MtlPrimitiveTopology topology) {
    // Not DirtyPso: the pipeline doesn't depend on the topology (RenderPsoKey::topologyClass is
    // always 0, and build() leaves Metal's input topology unspecified), and each draw encodes
    // m_topology itself. So a draw that only changes topology skips resolvePso and the
    // resource flush that DirtyPso also triggers.
    m_topology = topology;
  }

  void MtlContextImpl::setViewports(uint32_t n, const MtlViewport* viewports) {
    if (!n)
      return;
    if (std::memcmp(&m_viewport, &viewports[0], sizeof(MtlViewport)) == 0)
      return;
    m_viewport = viewports[0];
    m_dirty |= DirtyViewport;
  }

  void MtlContextImpl::setRasterizerState(const MtlRasterizerState& rs) {
    if (std::memcmp(&m_rasterizer, &rs, sizeof(rs)) == 0)
      return;
    m_rasterizer = rs;
    m_dirty |= DirtyRasterizer;
  }

  void MtlContextImpl::setMultisampleState(const MtlMultisampleState& ms) {
    if (std::memcmp(&m_msaa, &ms, sizeof(ms)) == 0)
      return;
    m_msaa = ms;
    m_dirty |= DirtyPso;
  }

  void MtlContextImpl::setDepthStencilState(const MtlDepthStencilState& ds) {
    if (std::memcmp(&m_depthStencil, &ds, sizeof(ds)) == 0)
      return;
    m_depthStencil = ds;
    m_dirty |= DirtyDepthStencil;
  }

  void MtlContextImpl::setBlendMode(uint32_t rt, const MtlBlendMode& blend) {
    if (rt >= 4)
      return;
    if (std::memcmp(&m_blend[rt], &blend, sizeof(blend)) == 0)
      return;
    m_blend[rt] = blend;
    m_psoGenDirty |= PsoGenBlend;
    m_dirty |= DirtyPso;
  }

  void MtlContextImpl::setBlendColor(MtlColor4 color) {
    if (std::memcmp(&m_blendColor, &color, sizeof(color)) == 0)
      return;
    m_blendColor = color;
    m_dirty |= DirtyBlendColor;
  }

  void MtlContextImpl::setStencilReference(uint32_t reference) {
    if (m_stencilRef == reference)
      return;
    m_stencilRef = reference;
    m_dirty |= DirtyStencilRef;
  }

  void MtlContextImpl::setDepthBias(MtlDepthBias bias) {
    if (std::memcmp(&m_depthBias, &bias, sizeof(bias)) == 0)
      return;
    m_depthBias = bias;
    m_dirty |= DirtyDepthBias;
  }

  void MtlContextImpl::setDepthBounds(MtlDepthBounds bounds) {
    /* accepted but intentionally a no-op: Metal has no depth-bounds test */
  }

  void MtlContextImpl::bindVertexBuffer(uint32_t binding, MtlBufferSlice&& slice, uint32_t stride) {
    auto& stream = m_vertexStreams[binding];
    if (stream.stride != stride) {
      m_psoGenDirty |= PsoGenStride;
      m_dirty |= DirtyPso;
    }
    stream.slice = std::move(slice);
    stream.stride = stride;
    m_drawLimitsDirty = true;
    m_dirtyVertexStreams |= 1u << binding;
    m_dirty |= DirtyVertexBuffers;
  }

  void MtlContextImpl::bindVertexBufferRange(uint32_t binding, MtlDeviceSize offset, MtlDeviceSize length, uint32_t stride) {
    auto& stream = m_vertexStreams[binding];
    if (!stream.slice.defined())
      return;
    if (stream.stride != stride) {
      m_psoGenDirty |= PsoGenStride;
      m_dirty |= DirtyPso;
    }
    stream.slice = MtlBufferSlice(stream.slice.buffer(), stream.slice.storage(),
                                  offset, length);
    stream.stride = stride;
    m_drawLimitsDirty = true;
    m_dirtyVertexStreams |= 1u << binding;
    m_dirty |= DirtyVertexBuffers;
  }

  void MtlContextImpl::bindIndexBuffer(MtlBufferSlice&& slice, MtlIndexType type) {
    m_indexBuffer = std::move(slice);
    m_indexType = type;
    m_dirty |= DirtyIndexBuffer;
  }

  void MtlContextImpl::bindUniformBuffer(MtlStageMask stages, uint32_t slot, MtlBufferSlice&& slice) {
    for (uint32_t s = 0; s < 2; s++) {
      if (stages & (1u << s)) {
        auto& cbv = m_bindings[s].cbvs[slot];
        cbv.slice = slice;
        cbv.rangeOffset = 0;
        cbv.rangeLength = slice.length();
        m_bindings[s].dirtyCbvs |= 1u << slot;
      }
    }
    m_dirty |= DirtyResources;
  }

  void MtlContextImpl::bindUniformBufferRange(MtlStageMask stages, uint32_t slot,
                                              MtlDeviceSize offset, MtlDeviceSize length) {
    for (uint32_t s = 0; s < 2; s++) {
      if (stages & (1u << s)) {
        auto& cbv = m_bindings[s].cbvs[slot];
        cbv.rangeOffset = offset;
        cbv.rangeLength = length;
        m_bindings[s].dirtyCbvs |= 1u << slot;
      }
    }
    m_dirty |= DirtyResources;
  }

  void MtlContextImpl::bindTexture(MtlStageMask stages, uint32_t slot, Rc<MtlTextureView>&& view) {
    if (unlikely(slot >= m_bindings[0].textures.size())) {
      static bool warned = false;
      if (!warned) { warned = true; Logger::warn("MtlContextImpl: dropped texture bind beyond stage table (DMAP?)"); }
      return;
    }
    bool changed = false;
    for (uint32_t s = 0; s < 2; s++) {
      if (stages & (1u << s)) {
        const Rc<MtlTextureView>& bound = m_bindings[s].textures[slot];
        if (bound == view)
          continue;
        // Unbound inside the open pass: the bindings no longer tell that its draws sampled it.
        if (m_attOpt && m_pass.active && bound != nullptr && bound->image != nullptr)
          static_cast<MtlTextureImpl*>(bound->image.ptr())->attSampledEpoch = m_pass.epoch;
        m_bindings[s].textures[slot] = view;
        m_bindings[s].dirtyTextures |= 1u << slot;
        changed = true;
      }
    }
    if (changed) {
      m_dirty |= DirtyResources;
      if (m_narrowBarrier && (stages & MtlStageVertex) && view != nullptr)
        m_vtxCheck = true;
      if (deferredPassesEnabled() && view != nullptr && view->image != nullptr)
        m_frameSampled.insert(view->image.ptr());
      if (m_attOpt && view != nullptr && view->image != nullptr)
        attBindSampled(view.ptr());
    }
  }

  void MtlContextImpl::bindSampler(MtlStageMask stages, uint32_t slot, Rc<MtlSamplerState>&& sampler) {
    if (unlikely(slot >= m_bindings[0].samplers.size())) {
      static bool warned = false;
      if (!warned) { warned = true; Logger::warn("MtlContextImpl: dropped sampler bind beyond stage table (DMAP?)"); }
      return;
    }
    bool changed = false;
    for (uint32_t s = 0; s < 2; s++) {
      if (stages & (1u << s)) {
        if (m_bindings[s].samplers[slot] == sampler)
          continue;
        m_bindings[s].samplers[slot] = sampler;
        m_bindings[s].dirtySamplers |= 1u << slot;
        changed = true;
      }
    }
    if (changed)
      m_dirty |= DirtyResources;
  }

  void MtlContextImpl::pushData(MtlStageMask stages, uint32_t offset, uint32_t size, const void* data) {
    const bool  isShared   = (uint32_t(stages) & (uint32_t(stages) - 1u)) != 0u;
    const uint32_t baseOff = isShared ? 0u : kPushSharedBlockSize;
    for (uint32_t s = 0; s < 2; s++) {
      if (stages & (1u << s)) {
        auto& b = m_bindings[s];
        std::memcpy(b.pushData.data() + baseOff + offset, data, size);
        b.pushDirtyLo = b.pushDirtyLo ? std::min(b.pushDirtyLo, baseOff + offset) : baseOff + offset;
        b.pushDirtyHi = std::max(b.pushDirtyHi, baseOff + offset + size);
        b.pushExtent  = std::max(b.pushExtent, baseOff + offset + size);
      }
    }
    m_dirty |= DirtyPush;
  }


  bool MtlContextImpl::ensureFanIndices() {
    if (m_fanIndices != nullptr)
      return true;
    MtlBufferCreateInfo bi = {};
    bi.size      = uint64_t(3u * (kFanMaxVerts - 2u)) * 4u;
    bi.usage     = MtlUsage::IndexBuffer;
    bi.cpuAccess = MtlCpuAccess::Write;
    Rc<MtlBuffer> buf = m_device->createBuffer(bi);
    uint32_t* p = buf != nullptr ? static_cast<uint32_t*>(buf->mapPtr(0u)) : nullptr;
    if (p == nullptr) {
      Logger::err("MtlContextImpl: fan index pattern buffer creation failed");
      return false;
    }
    for (uint32_t t = 0u; t + 2u < kFanMaxVerts; t++) {
      *p++ = 0u;
      *p++ = t + 1u;
      *p++ = t + 2u;
    }
    m_fanIndices = std::move(buf);
    return true;
  }

  void MtlContextImpl::updateDrawLimits() {
    m_drawLimitsDirty = false;
    m_drawLimits = { };
    for (const MtlVertexLayout& l : m_vertexLayouts) {
      if (l.binding >= m_vertexStreams.size())
        continue;   // the null stream: constant
      const VertexStream& s = m_vertexStreams[l.binding];
      drawbounds::Stream d;
      d.length       = s.slice.defined() ? s.slice.length() : 0u;
      d.stride       = s.stride;
      d.vertexSize   = l.stride;
      d.stepFunction = psoStepFunction(s.stride, l.perInstance, l.divisor);
      drawbounds::add(m_drawLimits, d);
    }
  }

  void MtlContextImpl::draw(uint32_t count, const MtlDrawArgs* args) {
    if (!prepareDraw())
      return;
    prof::Scope profScope(prof::EncodeDraw);
    rstats::countDrawArgs(m_countDrawArgs, m_rs, count);
    if (unlikely(m_drawLimitsDirty))
      updateDrawLimits();
    const drawbounds::Limits limits = m_drawLimits;
    if (unlikely(m_topology == MtlPrimitiveTopology::TriangleFan)) {
      if (!ensureFanIndices())
        return;
      if (m_fanIndices->trackingSerial() != m_currentSerial)
        m_fanIndices->setTrackingSerial(m_currentSerial);
      for (uint32_t i = 0; i < count; i++) {
        const uint32_t vertexCount = drawbounds::clamp(args[i].firstVertex, args[i].vertexCount, limits.vertices);
        const uint32_t instances   = drawbounds::clamp(args[i].firstInstance,
          args[i].instanceCount ? args[i].instanceCount : 1u, limits.instances);
        if (vertexCount < 3u || !instances)
          continue;
        const uint32_t verts = std::min(vertexCount, kFanMaxVerts);
        auto* cmd = m_cmdChunk.append<wmtcmd_mtl4_draw_indexed>(
          uint16_t(WMTMtl4RenderCommandDrawIndexed));
        cmd->primitive           = uint64_t(WMTPrimitiveTypeTriangle);
        cmd->index_count         = 3u * (verts - 2u);
        cmd->index_type          = uint64_t(WMTIndexTypeUInt32);
        cmd->index_buffer        = m_fanIndices->gpuAddress(0u);
        cmd->index_buffer_length = m_fanIndices->size;
        cmd->instance_count      = instances;
        cmd->base_vertex         = int64_t(args[i].firstVertex);
        cmd->base_instance       = args[i].firstInstance;
      }
      return;
    }
    for (uint32_t i = 0; i < count; i++) {
      const uint32_t vertexCount = drawbounds::clamp(args[i].firstVertex, args[i].vertexCount, limits.vertices);
      const uint32_t instances   = drawbounds::clamp(args[i].firstInstance,
        args[i].instanceCount ? args[i].instanceCount : 1u, limits.instances);
      if (unlikely(!vertexCount || !instances))
        continue;
      auto* cmd = m_cmdChunk.append<wmtcmd_mtl4_draw>(
        uint16_t(WMTMtl4RenderCommandDraw));
      cmd->primitive      = uint64_t(wmtPrimitive(m_topology));
      cmd->vertex_start   = args[i].firstVertex;
      cmd->vertex_count   = vertexCount;
      cmd->instance_count = instances;
      cmd->base_instance  = args[i].firstInstance;
    }
  }

  void MtlContextImpl::drawIndexed(uint32_t count, const MtlDrawIndexedArgs* args) {
    if (!prepareDraw())
      return;
    // An indexed fan's indices arrive as its triangle list (d3d9_fan_indices.h, #187), and
    // wmtPrimitive() draws TriangleFan as a list.
    if (m_indexBuffer.storage() == nullptr)
      return;
    prof::Scope profScope(prof::EncodeDraw);
    rstats::countDrawArgs(m_countDrawArgs, m_rs, count);
    if (m_indexBuffer.buffer() != nullptr
     && m_indexBuffer.buffer()->trackingSerial() != m_currentSerial)
      m_indexBuffer.buffer()->setTrackingSerial(m_currentSerial);
    const uint64_t idxSize = (m_indexType == MtlIndexType::Uint16) ? 2u : 4u;
    const WMTIndexType idxType = (m_indexType == MtlIndexType::Uint16)
      ? WMTIndexTypeUInt16 : WMTIndexTypeUInt32;
    // Only the instance count: the vertices come from the indices, which only the GPU reads.
    if (unlikely(m_drawLimitsDirty))
      updateDrawLimits();
    const uint32_t instanceLimit = m_drawLimits.instances;

    for (uint32_t i = 0; i < count; i++) {
      const uint32_t instances = drawbounds::clamp(args[i].firstInstance,
        args[i].instanceCount ? args[i].instanceCount : 1u, instanceLimit);
      if (unlikely(!instances))
        continue;
      uint64_t indexOffset = uint64_t(args[i].firstIndex) * idxSize;
      uint64_t gpuAddr     = m_indexBuffer.gpuAddress(indexOffset);
      uint64_t accessible  = m_indexBuffer.addressableLength(indexOffset);
      auto* cmd = m_cmdChunk.append<wmtcmd_mtl4_draw_indexed>(
        uint16_t(WMTMtl4RenderCommandDrawIndexed));
      cmd->primitive           = uint64_t(wmtPrimitive(m_topology));
      cmd->index_count         = args[i].indexCount;
      cmd->index_type          = uint64_t(idxType);
      cmd->index_buffer        = gpuAddr;
      cmd->index_buffer_length = accessible;
      cmd->instance_count      = instances;
      cmd->base_vertex         = int64_t(args[i].vertexOffset);
      cmd->base_instance       = args[i].firstInstance;
    }
  }

  bool MtlContextImpl::prepareDraw() {
    if (unlikely(m_viewport.scissorEmpty)) {
      if (m_visitDrawing)
        return false;
      if (!m_visitPending || !m_reorderShadowVisits)
        realizeVisit();
      return false;
    }
    if (unlikely(m_visitDrawing)) {
      const MtlTexture* dsImg = m_pass.targets.depthStencil != nullptr
        ? m_pass.targets.depthStencil->image.ptr() : nullptr;
      if (drawWritesAnyColor(m_pass))
        abortDrawingVisit(ShadowFallbackReason::VisitColor);
      else if (drawSamplesTarget(m_savedScene.pass, dsImg))
        abortDrawingVisit(ShadowFallbackReason::VisitSamples);
      else if (!deferredPassesEnabled() && m_cmdChunk.approxBytes() >= kCmdChunkFlushBytes)
        abortDrawingVisit(ShadowFallbackReason::EarlyEnc);
    } else if (unlikely(m_visitPending)) {
      if (!m_reorderShadowVisits || !tryBeginDrawingVisit())
        realizeVisit();
    }
    if (!m_pass.pending && !m_pass.active)
      return false;
    if (unlikely(m_pass.resolveDs != nullptr)) {
      prof::bump(prof::CntPassCloseBlit);
      closePass();
    }
    prof::Scope profScope(prof::PrepareDraw);
    if (unlikely(!m_pass.active))
      materializePass();
    if (unlikely(m_pass.dsClearedInPass))
      closeIfDrawingSamplesDs();
    if (unlikely(m_vtxCheck))
      resolveVertexHazard();
    const uint32_t dirtyIn = m_dirty;

    if (!deferredPassesEnabled()
     && m_cmdChunk.approxBytes() >= kCmdChunkFlushBytes) {
      if (unlikely(m_pass.hasReorderedVisits))
        noteReorderFallback(ShadowFallbackReason::EarlyEnc);
      flushCmdChunk();
    }

    if ((m_dirty & DirtyPso) && !resolvePso())
      return false;

    if (!m_argTablesBound) {
      selectArgumentTablesForPass();
      bindArgumentTables();
      m_argTablesBound = true;
      m_dirty |= DirtyVertexBuffers | DirtyResources | DirtyPush;
      m_dirtyVertexStreams = ~0u;
      for (auto& b : m_bindings) {
        b.dirtyTextures = ~0u;
        b.dirtySamplers = ~0u;
        b.dirtyCbvs     = ~0u;
      }
    }

    if (m_dirty & DirtyVertexBuffers)
      flushVertexBuffers();
    if (m_dirty & (DirtyPso | DirtyResources | DirtyPush))
      flushResources();
    if (m_dirty & (DirtyViewport | DirtyDepthStencil | DirtyBlendColor
                 | DirtyStencilRef | DirtyDepthBias | DirtyRasterizer))
      flushDynamicState();
    m_pass.encodedDraws++;
    // dropUnusedDepthAttachment: what makes the pass keep its depth-stencil (createPassEncoder)
    if (unlikely(m_dropUnusedDs) && !m_pass.dsUsed
     && (m_depthStencil.depthTest || m_depthStencil.depthWrite || m_depthStencil.stencilEnable
      || !m_activeOcclusion.empty() || (m_fs != nullptr && m_fs->writesDepth)))
      m_pass.dsUsed = true;

    if (unlikely(m_currentSerial != m_lastStampSerial)) {
      for (auto& stream : m_vertexStreams) {
        if (stream.slice.defined() && stream.slice.buffer() != nullptr)
          stream.slice.buffer()->setTrackingSerial(m_currentSerial);
      }
      if (m_indexBuffer.defined() && m_indexBuffer.buffer() != nullptr)
        m_indexBuffer.buffer()->setTrackingSerial(m_currentSerial);
      m_lastStampSerial = m_currentSerial;
    }

    // Aspects the pass may write: a store can only be skipped without.
    if (m_attOpt) {
      if (dirtyIn & (DirtyPso | DirtyDepthStencil))
        m_attWriteMask = attComputeWriteMask();
      m_pass.writtenMask |= m_attWriteMask;
    }

    m_dirty = 0u;
    prof::bump(prof::CntDraws);
    if (unlikely(prof::g_profEnabled))
      m_rs[rstats::Draws]++;
    return true;
  }


  CmdChunk MtlContextImpl::takeChunk() {
    if (m_chunkPool.empty())
      return CmdChunk();
    CmdChunk c = std::move(m_chunkPool.back());
    m_chunkPool.pop_back();
    return c;
  }

  void MtlContextImpl::recordPassEntry() {
    FrameEntry e;
    e.kind         = FrameEntry::Kind::Render;
    e.targets      = m_pass.targets;
    e.clearColor   = m_pass.clearColor;
    e.clearValues  = m_pass.clearValues;
    e.clearDepth   = m_pass.clearDepth;
    e.clearStencil = m_pass.clearStencil;
    e.depthClear   = m_pass.depthClear;
    e.stencilClear = m_pass.stencilClear;
    e.draws        = m_pass.encodedDraws;
    resolvePsoPatches();
    e.chunks.push_back(std::move(m_cmdChunk));
    m_cmdChunk = takeChunk();
    m_frameEntries.push_back(std::move(e));

    m_pass.encoder = 0;
    m_pass.active  = false;
    m_pass.pending = true;
    m_pass.encodedDraws = 0u;
    m_argTablesBound = false;
    for (auto& c : m_pass.clearColor) c = false;
    m_pass.clearDepth = m_pass.clearStencil = false;
  }

  void MtlContextImpl::prepareDirectEncode(uint32_t passCloseCounter) {
    if (unlikely(m_visitDrawing))
      abortDrawingVisit(ShadowFallbackReason::Transfer);
    else
      realizeVisit();   // then a visit's clears are flushed below, as a pending pass's are
    if (m_pass.active) {
      if (unlikely(m_pass.hasReorderedVisits))
        noteReorderFallback(ShadowFallbackReason::Transfer);
      prof::bump(prof::Counter(passCloseCounter));
      closePass();
    }
    else
      flushPendingClears();
    if (unlikely(prof::g_profEnabled))
      (passCloseCounter == uint32_t(prof::CntPassCloseClear) ? m_splitClears : m_splitXfers)++;
    ensureCommandBuffer();
    m_prefixWork = true;
  }

  void MtlContextImpl::encodeDirect(std::function<void(obj_handle_t)>&& fn) {
    if (!deferredPassesEnabled()) {
      m_prefixWork = true;
      fn(m_cmdbuf.handle());
      return;
    }
    FrameEntry e;
    e.kind   = FrameEntry::Kind::Direct;
    e.encode = std::move(fn);
    m_frameEntries.push_back(std::move(e));
  }

  void MtlContextImpl::noteTransferRead(const MtlTexture* tex) {
    if (!deferredPassesEnabled() || tex == nullptr)
      return;
    m_frameSampled.insert(tex);
    m_everTransferRead.insert(tex);
  }

  void MtlContextImpl::flushFramePasses() {
    const bool frameBoundary = m_frameBoundaryFlush;
    m_frameBoundaryFlush = false;

    if (m_frameEntries.empty()) {
      m_frameSampled.clear();
      return;
    }

    if (!m_cmdbuf) {
      Logger::err("MtlContextImpl::flushFramePasses: entries without cmdbuf, dropped");
      m_frameEntries.clear();
      m_frameSampled.clear();
      return;
    }

    static const bool ruleB   = std::getenv("D9MT_NO_RULE_B") == nullptr;
    static const bool ruleC   = std::getenv("D9MT_NO_RULE_C") == nullptr;
    static const bool ruleE   = std::getenv("D9MT_NO_RULE_E") == nullptr;
    static const bool ruleF   = std::getenv("D9MT_NO_RULE_F") == nullptr;
    static const bool mergeOn = std::getenv("D9MT_NO_PASSMERGE") == nullptr;

    auto& entries = m_frameEntries;

    using AttKey = std::tuple<const void*, uint32_t, uint32_t>;
    auto attKeyOf = [](const Rc<MtlTextureView>& v) {
      return AttKey((const void*)v->image.ptr(), v->key.baseMip, v->key.baseLayer);
    };
    auto sameRt = [](const Rc<MtlTextureView>& a, const Rc<MtlTextureView>& b) {
      if (!sameAttachment(a, b))
        return false;
      return a == nullptr || b == nullptr || a->key.format == b->key.format;
    };
    auto isSampled = [&](const Rc<MtlTextureView>& v) {
      return v != nullptr && v->image != nullptr
          && m_frameSampled.find(v->image.ptr()) != m_frameSampled.end();
    };
    auto anyClear = [](const FrameEntry& e) {
      bool c = e.clearDepth || e.clearStencil;
      for (bool b : e.clearColor) c = c || b;
      return c;
    };
    auto chunksEmpty = [](const FrameEntry& e) {
      for (const auto& c : e.chunks)
        if (!c.empty()) return false;
      return true;
    };

    if (ruleE) {
      for (size_t i = 0u; i < entries.size(); ) {
        FrameEntry& p = entries[i];
        if (p.kind != FrameEntry::Kind::Render || p.draws != 0u
         || !chunksEmpty(p) || !anyClear(p)) {
          i++;
          continue;
        }
        bool blocked = false;
        for (uint32_t s = 0u; s < MtlRenderTargets::MaxColorTargets && !blocked; s++)
          blocked = p.clearColor[s] && isSampled(p.targets.color[s]);
        if ((p.clearDepth || p.clearStencil) && isSampled(p.targets.depthStencil))
          blocked = true;
        size_t target = SIZE_MAX;
        for (size_t j = i + 1u; j < entries.size() && !blocked && target == SIZE_MAX; j++) {
          const FrameEntry& c = entries[j];
          if (c.kind != FrameEntry::Kind::Render) {
            blocked = true;
            break;
          }
          bool touches = false, matches = true;
          for (uint32_t s = 0u; s < MtlRenderTargets::MaxColorTargets; s++) {
            if (!p.clearColor[s])
              continue;
            bool touchedHere = false;
            for (uint32_t cs = 0u; cs < MtlRenderTargets::MaxColorTargets; cs++)
              touchedHere = touchedHere
                || (c.targets.color[cs] != nullptr
                 && sameAttachment(c.targets.color[cs], p.targets.color[s]));
            touches = touches || touchedHere;
            matches = matches && sameRt(c.targets.color[s], p.targets.color[s])
                   && !c.clearColor[s];
          }
          if (p.clearDepth || p.clearStencil) {
            bool touchedHere = c.targets.depthStencil != nullptr
              && sameAttachment(c.targets.depthStencil, p.targets.depthStencil);
            touches = touches || touchedHere;
            matches = matches && sameRt(c.targets.depthStencil, p.targets.depthStencil)
                   && !(p.clearDepth   && c.clearDepth)
                   && !(p.clearStencil && c.clearStencil)
                   && !c.clearDepth && !c.clearStencil;
          }
          if (!touches)
            continue;
          if (matches)
            target = j;
          else
            blocked = true;
        }
        if (target != SIZE_MAX) {
          FrameEntry& t = entries[target];
          for (uint32_t s = 0u; s < MtlRenderTargets::MaxColorTargets; s++) {
            if (p.clearColor[s]) {
              t.clearColor[s]  = true;
              t.clearValues[s] = p.clearValues[s];
            }
          }
          if (p.clearDepth)   { t.clearDepth = true;   t.depthClear = p.depthClear; }
          if (p.clearStencil) { t.clearStencil = true; t.stencilClear = p.stencilClear; }
          for (auto& ch : entries[i].chunks) {
            ch.reset();
            m_chunkPool.push_back(std::move(ch));
          }
          entries.erase(entries.begin() + i);
        } else {
          i++;
        }
      }
    }

    if (mergeOn) {
      for (size_t i = 0u; i + 1u < entries.size(); ) {
        FrameEntry& a = entries[i];
        FrameEntry& b = entries[i + 1u];
        bool merge = a.kind == FrameEntry::Kind::Render
                  && b.kind == FrameEntry::Kind::Render
                  && !anyClear(b)
                  && sameRt(a.targets.depthStencil, b.targets.depthStencil);
        for (uint32_t s = 0u; merge && s < MtlRenderTargets::MaxColorTargets; s++)
          merge = sameRt(a.targets.color[s], b.targets.color[s]);
        if (merge) {
          for (auto& ch : b.chunks)
            a.chunks.push_back(std::move(ch));
          a.draws += b.draws;
          entries.erase(entries.begin() + i + 1u);
        } else {
          i++;
        }
      }
    }

    for (auto& e : entries) {
      if (e.kind != FrameEntry::Kind::Render)
        continue;
      e.colorStore.fill(uint8_t(WMTStoreActionStore));
      e.depthStore   = uint8_t(WMTStoreActionStore);
      e.stencilStore = uint8_t(WMTStoreActionStore);
    }

    if (ruleB && frameBoundary) {
      std::unordered_set<const void*> handled;
      for (size_t ri = entries.size(); ri-- > 0u; ) {
        FrameEntry& e = entries[ri];
        if (e.kind != FrameEntry::Kind::Render || e.targets.depthStencil == nullptr)
          continue;
        const Rc<MtlTextureView>& dsv = e.targets.depthStencil;
        if (dsv->image == nullptr || !handled.insert(dsv->image.ptr()).second)
          continue;
        const MtlTexture* img = dsv->image.ptr();
        if ((img->info().usage & MtlTextureUsageShaderRead) != 0u)
          continue;
        if (m_frameSampled.find(img) != m_frameSampled.end())
          continue;
        e.depthStore   = uint8_t(WMTStoreActionDontCare);
        e.stencilStore = uint8_t(WMTStoreActionDontCare);
        prof::bump(prof::CntStoreDontCare);
      }
    }

    if (ruleC) {
      std::map<AttKey, std::pair<size_t, uint32_t>> nextUse;
      for (size_t ri = entries.size(); ri-- > 0u; ) {
        FrameEntry& e = entries[ri];
        if (e.kind != FrameEntry::Kind::Render)
          continue;
        for (uint32_t s = 0u; s < MtlRenderTargets::MaxColorTargets; s++) {
          const Rc<MtlTextureView>& v = e.targets.color[s];
          if (v == nullptr || v->image == nullptr)
            continue;
          AttKey key = attKeyOf(v);
          auto it = nextUse.find(key);
          if (it != nextUse.end()) {
            const auto [nj, ns] = it->second;
            if (entries[nj].clearColor[ns]
             && m_frameSampled.find(v->image.ptr()) == m_frameSampled.end()
             && m_everTransferRead.find(v->image.ptr()) == m_everTransferRead.end()) {
              e.colorStore[s] = uint8_t(WMTStoreActionDontCare);
              prof::bump(prof::CntStoreDontCare);
            }
          }
          nextUse[key] = { ri, s };
        }
      }
    }

    if (ruleF) {
      for (size_t i = 0u; i < entries.size(); ) {
        FrameEntry& e = entries[i];
        bool cull = e.kind == FrameEntry::Kind::Render
                 && e.draws == 0u && chunksEmpty(e);
        if (cull) {
          for (uint32_t s = 0u; s < MtlRenderTargets::MaxColorTargets; s++)
            cull = cull && !(e.targets.color[s] != nullptr
                          && e.colorStore[s] == uint8_t(WMTStoreActionStore));
          if (e.targets.depthStencil != nullptr
           && (e.depthStore   == uint8_t(WMTStoreActionStore)
            || e.stencilStore == uint8_t(WMTStoreActionStore)))
            cull = false;
        }
        if (cull) {
          for (auto& ch : e.chunks) {
            ch.reset();
            m_chunkPool.push_back(std::move(ch));
          }
          entries.erase(entries.begin() + i);
        } else {
          i++;
        }
      }
    }

    uint32_t encoders = 0u;
    for (auto& e : entries) {
      if (e.kind == FrameEntry::Kind::Direct) {
        e.encode(m_cmdbuf.handle());
        e.encode = nullptr;
        continue;
      }

      WMTRenderPassInfo info = {};
      info.visibility_buffer = m_visBuffer.handle();
      for (uint32_t s = 0u; s < MtlRenderTargets::MaxColorTargets; s++) {
        const auto& view = e.targets.color[s];
        if (view == nullptr)
          continue;
        auto* impl = static_cast<MtlTextureViewImpl*>(view.ptr());
        info.colors[s].texture      = impl->owned.handle();
        info.colors[s].load_action  = e.clearColor[s]
          ? WMTLoadActionClear : WMTLoadActionLoad;
        info.colors[s].store_action = WMTStoreAction(e.colorStore[s]);
        if (e.clearColor[s]) {
          const auto& v = e.clearValues[s];
          info.colors[s].clear_color = { v.color.r, v.color.g, v.color.b, v.color.a };
        }
        if (d9mtTrace() && s == 0u)
          Logger::info(str::format("MAT(replay) color img=", (void*)impl->image.ptr(),
            " load=", e.clearColor[s] ? "CLEAR" : "LOAD",
            " store=", e.colorStore[s] == uint8_t(WMTStoreActionStore) ? "STORE" : "DONTCARE"));
      }
      if (e.targets.depthStencil != nullptr) {
        auto* impl = static_cast<MtlTextureViewImpl*>(e.targets.depthStencil.ptr());
        info.depth.texture      = impl->owned.handle();
        info.depth.load_action  = e.clearDepth ? WMTLoadActionClear : WMTLoadActionLoad;
        info.depth.store_action = WMTStoreAction(e.depthStore);
        info.depth.clear_depth  = e.depthClear;
        const auto* fmtInfo = lookupFormatInfo(impl->key.format);
        if (fmtInfo->flags & MtlFormatFlagStencil) {
          info.stencil.texture       = impl->owned.handle();
          info.stencil.load_action   = e.clearStencil ? WMTLoadActionClear : WMTLoadActionLoad;
          info.stencil.store_action  = WMTStoreAction(e.stencilStore);
          info.stencil.clear_stencil = e.stencilClear;
        }
      }

      obj_handle_t enc = newRenderEncoder(m_cmdbuf.handle(), &info);
      for (auto& ch : e.chunks) {
        if (!ch.empty())
          MTL4RenderCommandEncoder_encodeCommands(enc, ch.head());
        ch.reset();
        m_chunkPool.push_back(std::move(ch));
      }
      e.chunks.clear();
      emitProducerBarrier(enc, uint64_t(WMTStageFragment));
      MTLCommandEncoder_endEncoding(enc);
      NSObject_release(enc);
      encoders++;

      for (uint32_t s = 0u; s < MtlRenderTargets::MaxColorTargets; s++) {
        if (e.targets.color[s] != nullptr)
          m_keepAlive.push_back(e.targets.color[s]);
      }
      if (e.targets.depthStencil != nullptr)
        m_keepAlive.push_back(e.targets.depthStencil);
    }
    prof::bump(prof::CntFramePasses, encoders);

    entries.clear();
    m_frameSampled.clear();
  }

}
