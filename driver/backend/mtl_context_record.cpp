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
#include <memory>

#include "../util/log/log.h"
#include "../util/util_exit_trace.h"
#include "../util/util_cheap_clock.h"
#include "../util/util_env.h"
#include "../util/util_string.h"
#include "../util/util_d9mt_debug.h"
#include "../util/util_fatal_log.h"

#include "mtl_profiler.h"

namespace dxvk::backend {

  namespace {
    bool attImageEligible(const MtlTexture* img);    // below, with the attachment helpers
    bool attViewEligible(const MtlTextureView* v);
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
  : m_device(std::move(device)),
    m_psoCache(m_device->wmtCompiler(), m_device.ptr(), &m_device->m_psoRegistry, &m_device->residency()) {
    const auto lines = m_device->overlayConfig().lines;
    m_countDrawArgs = prof::g_profEnabled || (lines & overlay::Draws);
    if ((lines & overlay::Gpu) || prof::g_profEnabled)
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

    m_attOpt = m_device->memoryProfile().attachmentOpt;
    if (m_attOpt)
      Logger::info("D9MT: attachment load/store optimization on");
    else
      Logger::warn("D9MT: attachment load/store optimization off (D9MT_NO_ATTACHMENT_OPT / d9mt.attachmentOpt)");

    m_inpassClear = m_device->appProfile().inpassClear;
    m_keepPassOverVisit = m_device->appProfile().keepPassOverClearVisit && m_attOpt;
    m_dropUnusedDs = m_device->appProfile().dropUnusedDepthAttachment && m_attOpt;
    m_foldDepthResolve = m_device->appProfile().foldDepthResolve && m_attOpt;
    m_deferRectClears = m_device->appProfile().deferRectClears && m_inpassClear && m_attOpt;
    // Not where a draw may be dropped while its shaders compile: what a draw samples has to be known.
    m_skipUnreadCopy = m_device->appProfile().skipUnreadCopy && m_attOpt && !m_asyncSkip && !m_waitBudget.enabled();
    m_dynamicStride = m_device->appProfile().dynamicVertexStride;

    const char* earlyCommit = std::getenv("D9MT_EARLY_COMMIT");
    m_earlyCommit       = m_attOpt && !(earlyCommit && std::strcmp(earlyCommit, "0") == 0);
    m_earlyCommitAlways = m_earlyCommit && earlyCommit && std::strcmp(earlyCommit, "always") == 0;
    Logger::info(m_earlyCommit
      ? str::format("D9MT: a heuristic flush inside a pass commits the work before it and keeps the pass open",
          m_earlyCommitAlways ? " (always: no backlog gate)" : " while the GPU is on an earlier frame", ", targets >= ", kEarlyCommitMinBytes >> 20, " MiB")
      : std::string("D9MT: heuristic flushes end the open pass (D9MT_EARLY_COMMIT=0 or no attachment optimization)"));

    obj_handle_t dev = m_device->wmtDevice();

    { MtlBufferCreateInfo bi;
      /* The null stream is per instance (16 bytes each, 4096 instances) and the FF
       * constant blocks fit. A stream left unbound under a per-vertex layout reads
       * stride x index past its end, as it read past address 0 before. */
      bi.size      = 64u << 10;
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

    m_argTables.push_back(createArgumentTablePair());

    m_allocators.push_back(WmtAllocator::adopt(MTLDevice_newCommandAllocator(dev)));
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
      submit(true, rstats::Cause::SubmitOther);
    // A dropped submit (process detach, #63): nothing waited for the GPU above, and a committed
    // G1 prefix may still run, covered by no signal. Its command memory, and that of any other
    // slot's submitted work, belongs to these allocators: leaked, not released with the context.
    if (unlikely(m_device->submissions().abandoned())) {
      for (WmtAllocator& a : m_allocators)
        (void) a.detach();
    }
    // after G1's completing submit: what is left is a command buffer that is never submitted
    lifetime::beginTeardown();
    m_heldCopy = ColorCopy();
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
      m_allocatorSerial.push_back(0u);
      slot = n;
      fresh = true;
    }
    if (slot == ~0u) {
      slot = m_allocatorCursor % n;
      if (slot == m_allocatorSlot)
        slot = (slot + 1u) % n;
      prof::bump(prof::CntAllocWait);
      prof::g_allocatorWaits.fetch_add(1u, std::memory_order_relaxed);
      prof::Scope waitScope(prof::AllocWait);
      m_device->submissions().waitFor(m_allocatorSerial[slot]);
    }
    if (!fresh)
      MTL4CommandAllocator_reset(m_allocators[slot].handle());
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

    obj_handle_t cbs[2] = { };
    uint32_t     cbCount = 0u;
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
    if (unlikely(m_overlayTiming.frame)) {
      m_overlayTiming.number = m_device->gpuTimes().number();
      MTL4CommandQueue_commitTimed(m_device->wmtQueue(), cbs, cbCount, &m_overlayTiming);
      if (prof::g_profEnabled)
        m_device->gpuTimes().add(m_overlayTiming.done, m_overlayTiming.done_count);
    } else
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
    (void) m_cmdbuf.detach();
    if (!m_keepAlive.empty())
      (void) new decltype(m_keepAlive)(std::move(m_keepAlive));
  }

  void MtlContextImpl::commitSceneScale() {
    if (m_fxPrefix) {
      commitPrefix();
    }
  }

  void MtlContextImpl::commitPrefix() {
    prof::Scope profScope(prof::Submit);
    if (unlikely(!commitRecorded())) {
      abandonRecording();
    } else {
      /* A Metal 4 command buffer doesn't keep itself alive while it runs: it stays until
       * the open serial completes, which the next submit() signals after the continuation. */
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
  }

  void MtlContextImpl::submit(bool waitCompleted, rstats::Cause origin) {
    prof::Scope profScope(prof::Submit);
    // This submit completes a carried flush, if any (closePass below mustn't do it again).
    m_completePending = false;
    realizeVisit();   // the open pass ended at the visit's targets, as before
    if (m_pass.active) {
      prof::bump(prof::CntPassCloseSubmit);
      closePass(origin);
    }

    // The frame's last pass may have ended without an encoder (every draw skipped): then nothing
    // told m_split that the frame is over.
    if (unlikely(prof::g_profEnabled && m_frameBoundaryFlush))
      m_split.endFrame(false);
    m_frameBoundaryFlush = false;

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
    if (unlikely(prof::g_profEnabled))
      m_split.note(m_rs, origin);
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
    m_canaryGate.armed(cheap_clock::steadyNs());
    return offset;
  }

  // At submit: the command buffer's canary fill, unless the present copy into the drawable
  // (the usual last work of a frame's command buffer) already has it in its own encoder.
  // Otherwise an encoder of its own, the last one, without a barrier: a queue barrier holds
  // every later encoder too, so the next command buffer could only start once this one is
  // done (+12 % in a GPU-bound 4K bench). The fill can therefore run before this command
  // buffer's other work ends. Such an encoder costs GPU time of its own (bindbench without
  // presents, two submits a frame: +2 %). A command buffer that presents without the copy's
  // canary gets one every time, one that doesn't present only when mtl_canary_gate.h allows it,
  // whose trade-off is described there. Without present marks, "no mark of 64" (Failed) takes
  // 16 s or more.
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
      if (!m_canaryGate.ownDue(cheap_clock::steadyNs()))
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

  void MtlContextImpl::flushCommandList(const char* reason, bool deferrable,
                                        rstats::Cause origin) {
    const rstats::CarryOutcome outcome = deferrable ? judgeCarry() : rstats::CarryOutcome::NotDeferrable;
    if (unlikely(prof::g_profEnabled))
      rstats::countCarry(m_rs, origin, m_cmdbuf ? outcome : rstats::CarryOutcome::NoCmdBuf,
                         m_cmdbuf && m_prefixWork);
    if (outcome == rstats::CarryOutcome::Carried) {
      carryOpenPass();
      return;
    }
    m_submitReason = reason;
    submit(false, origin);
    // a skipped present whose frame committed nothing ends no frame
    if (unlikely(m_overlayTiming.frame) && origin == rstats::Cause::SubmitDrawable
     && m_overlayTiming.number == m_device->gpuTimes().number())
      endTimedFrame(false);
    beginRecording();
  }

  void MtlContextImpl::endTimedFrame(bool whole) {
    static_assert(uint32_t(rstats::GpuTime::Ok) == WMTFrameTimeOk
               && uint32_t(rstats::GpuTime::Missing) == WMTFrameTimeMissing
               && uint32_t(rstats::GpuTime::Overflow) == WMTFrameTimeOverflow
               && uint32_t(rstats::GpuTime::Error) == WMTFrameTimeError);
    m_device->gpuTimes().endFrame(whole);
    ++m_overlayTiming.frame;
    if (std::exchange(m_overlayTiming.discontinuity, false)) {
      m_overlayTiming.frame += 8;
      m_overlayTiming.ms = 0;
    }
  }

  void MtlContextImpl::endFrame() {
    m_frameBoundaryFlush = true;
    m_frameEnding = true;
    m_attFrame++;
    dropReleased();

    uint64_t completed = m_device->submissions().completedSerial();
    {
      prof::Scope profScope(prof::EndFrame);
      m_device->submissions().processRetirements(completed);
      m_device->residency().serialRetired(completed);
      m_device->uploadRing().onComplete(completed);
      m_device->uploadRing().onFrame();
      checkCanaries(completed);
    }
    prof::onFrameEnd();
    if (unlikely(prof::g_profEnabled)) {
      m_rs[rstats::Frames]++;
      m_split.endFrame(m_pass.active);
      m_pass.clearsIn = m_pass.clearsOut = 0u;
      m_rs[rstats::NewPairs] = m_argTables.size();
      m_device->renderStats().publish(m_rs);
    }
    compile_stats::onFrameEnd(compile_stats::g_enabled ? m_device->pendingCompiles() : 0u);
    m_waitBudget.onFrameEnd();

    static uint64_t s_diagFrame = 0u;
    if (const uint32_t memEvery = m_device->memoryProfile().statsInterval; unlikely(memEvery)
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

  void MtlContextImpl::synchronizeWsi(MtlPresenterSync sync) {
    prof::Scope profScope(prof::SynchronizeWsi);
    if (sync.drawable == MtlNullHandle) {
      Logger::warn("MtlContextImpl: synchronizeWsi without drawable");
      return;
    }

    realizeVisit();
    if (m_pass.active) {
      prof::bump(prof::CntPassCloseSubmit);
      closePass(rstats::Cause::SubmitDrawable);
    }
    ensureCommandBuffer();
    m_cmdbufPresents = true;

    MTL4CommandQueue_waitForDrawable(m_device->wmtQueue(), sync.drawable);
    m_submitReason = "present";
    submit(false, rstats::Cause::SubmitDrawable);

    if (unlikely(m_overlayTiming.frame))
      endTimedFrame(!sync.frameBreak);
    MTL4CommandQueue_signalDrawable(m_device->wmtQueue(), sync.drawable);
    // D9MT_PROFILE: the same present with a presented handler (the SCREEN line, d3d9_screen.h)
    if (unlikely(sync.screenStream)) {
      if (sync.trace) {
        auto& tracker = m_device->submissions();
        sync.trace->submitted(sync.screenBreak, screen::PresentTrace::now(),
          tracker.lastSubmittedSerial(), tracker.completedSerialCached());
      }
      if (sync.delivery)
        sync.delivery->presented(sync.screenBreak, sync.frameId, m_device->submissions().lastSubmittedSerial());
      MetalDrawable_presentTracked(sync.drawable, sync.screenStream, sync.minDuration,
        sync.screenBreak ? WMT_PRESENT_TRACKED_BREAK : 0u);
    } else if (sync.minDuration > 0.0)
      MetalDrawable_presentAfterMinimumDuration(sync.drawable, sync.minDuration);
    else
      MetalDrawable_present(sync.drawable);
    // d9mt's reference until the command buffer that wrote it has retired (Core Animation
    // holds its own until the drawable is on screen)
    const obj_handle_t drawable = sync.drawable;
    m_device->submissions().retireAfter(m_device->submissions().lastSubmittedSerial(),
      [drawable] () { NSObject_release(drawable); });
  }


  void MtlContextImpl::bindRenderTargets(MtlRenderTargets&& targets, MtlFeedbackLoopMask feedbackLoop) {
    const bool noSameViewSkip = d9mtdbg::flags() & d9mtdbg::NoSameViewSkip;
    auto sameViews = [] (const MtlRenderTargets& a, const MtlRenderTargets& b) {
      if (a.depthStencil != b.depthStencil)
        return false;
      for (uint32_t i = 0u; i < MtlRenderTargets::MaxColorTargets; i++) {
        if (a.color[i] != b.color[i])
          return false;
      }
      return true;
    };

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
     *    (clearRenderTarget / prepareDirectEncode; not a depth-stencil clear
     *    inpassClear draws inside the pass);
     *  - occlusion queries need no split: the visibility buffer is attached
     *    to every encoder and Begin/End re-arm the mode inside the pass.
     * Pending (not yet materialized) clears stay pending and fold into the
     * load action; every consumer of those targets flushes them first. */
    if (!noSameViewSkip && (m_pass.active || m_pass.pending)
     && uint32_t(feedbackLoop) == m_passFeedbackLoop && sameViews(m_pass.targets, targets))
      return;
    const uint32_t openFeedbackLoop = m_passFeedbackLoop;
    m_passFeedbackLoop = uint32_t(feedbackLoop);

    if (m_pass.active) {
      /* keepPassOverClearVisit: keep the open pass and hold the new targets as a visit, until
       * it draws or anything else needs the pass to end. Only for targets that share no image
       * with the open pass (a clear of one of its attachments must end it), and not while a
       * carried flush waits for this pass's end: ending it here completes that flush, and the
       * work stamped until the visit ends would get the next serial (queries, uploads). */
      if (m_keepPassOverVisit && !m_pass.resolveDs && !noSameViewSkip
       && !m_completePending) {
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
          m_visitCauses   = 0u;
          m_passFeedbackLoop = openFeedbackLoop;
          return;
        }
      }
      prof::bump(prof::CntPassCloseRt);
      closePass();
    }
    else {
      flushPendingClears();
      if (unlikely(prof::g_profEnabled))
        m_split.retargeted();
    }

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
    if (!canHoldRectClears(m_visit))
      return false;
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
      m_visit = std::exchange(m_pass, std::move(open));   // its part clears are held below
      if (unlikely(prof::g_profEnabled)) {
        m_rs[rstats::ClearPasses]++;     // counted as flushPendingClears counts the skipped pass
        m_rs[rstats::ClearsPending]++;
      }
    }
    holdRectClears(m_visit);
    if (unlikely(prof::g_profEnabled))
      m_rs[rstats::VisitsKept]++;
    m_visit = PendingPass();
    m_visitPending = false;
    m_visitCauses  = 0u;
    return true;
  }

  void MtlContextImpl::realizeVisit() {
    if (unlikely(m_visitPending)) {
      prof::bump(prof::CntPassCloseRt);
      closePass();
    }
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

  bool MtlContextImpl::drawSamplesImage(const MtlTexture* img) const {
    if (img == nullptr)
      return false;
    const Rc<MtlShaderFunction>* fns[2] = { &m_vs, &m_fs };
    for (uint32_t st = 0u; st < 2u; st++) {
      const Rc<MtlShaderFunction>& fn = *fns[st];
      if (fn == nullptr)
        continue;
      const StageBindings& b = m_bindings[st];
      // Conservative while shader reflection is still compiling.
      const uint32_t slots = fn->ready() ? shaderTextureSlots(*fn, st) : ~0u;
      for (uint32_t s = 0u; s < b.textures.size(); s++) {
        if (((slots >> s) & 1u) && b.textures[s] != nullptr && b.textures[s]->image.ptr() == img)
          return true;
      }
    }
    return false;
  }

  // drawSamplesImage for an image that may stay bound for many draws. bound: cleared once no slot
  // holds it, for the caller to skip the next draws; attBindSampled sets it again.
  bool MtlContextImpl::drawReads(const MtlTexture* img, bool& bound) const {
    bound = false;
    for (const auto& b : m_bindings) {
      for (const auto& t : b.textures)
        bound = bound || (t != nullptr && t->image.ptr() == img);
    }
    return bound && drawSamplesImage(img);
  }

  // The next draw waits for its shaders anyway (resolvePso); their textures are only known then.
  void MtlContextImpl::waitForShaders() {
    for (const Rc<MtlShaderFunction>* fn : { &m_vs, &m_fs }) {
      if (*fn != nullptr && unlikely(!(*fn)->ready()))
        compile_stats::waitOnRenderThread((*fn)->task.ptr());
    }
  }

  /* Puts off a copy or resolve of the open pass's colour target into another image. All of both, of
   * one size and format, so nothing but the two images describes it. False: not such a copy. */
  bool MtlContextImpl::holdCopy(const Rc<MtlTexture>& dst, const Rc<MtlTexture>& src) {
    if (!m_skipUnreadCopy || m_makingCopy || m_visitPending || !m_pass.active || m_pass.resolveDs != nullptr
     || dst == src || !attImageEligible(dst.ptr()) || !attImageEligible(src.ptr())
     || dst->info().format != src->info().format || dst->info().extent != src->info().extent
     || dst->info().sampleCount > 1u)
      return false;
    // The second half of a resolve by way of a resolve image, which nothing else reads.
    if (m_heldCopy.dst != nullptr) {
      if (src != m_heldCopy.dst || !static_cast<const MtlTextureImpl*>(src.ptr())->info.resolveTarget || m_heldCopy.via != nullptr || m_heldCopy.src->info().sampleCount <= 1u
       || dst == m_heldCopy.src)
        return false;
      m_heldCopy.via = std::exchange(m_heldCopy.dst, dst);
      return true;
    }
    bool target = false;
    for (const auto& c : m_pass.targets.color) {
      if (c == nullptr)
        continue;
      if (c->image == dst)
        return false;
      target = target || c->image == src;
    }
    if (!target)
      return false;
    m_heldCopy = { dst, src, nullptr };
    return true;
  }

  void MtlContextImpl::makeCopy(const ColorCopy& c) {
    m_makingCopy = true;
    const MtlExtent3D extent = c.src->info().extent;
    if (c.src->info().sampleCount > 1u) {
      MtlResolveRegion region;
      region.extent = extent;
      resolveTexture(c.via != nullptr ? c.via : c.dst, c.src, region, c.src->info().format, MtlResolveMode::Average);
      if (c.via != nullptr)
        copyTexture(c.dst, { }, { }, c.via, { }, { }, extent);
    } else {
      copyTexture(c.dst, { }, { }, c.src, { }, { }, extent);
    }
    m_makingCopy = false;
  }

  void MtlContextImpl::flushHeldCopy() {
    makeCopy(std::exchange(m_heldCopy, ColorCopy()));
  }

  void MtlContextImpl::settleHeldCopy() {
    /* The next draw decides. Sampling the copy, it gets the copy first. Not writing the source, it
     * leaves the copy to a later draw. Drawing over the source, it is the last chance to make the
     * copy: the copy is dropped if the last kUnreadCopies to this image went unread, and otherwise
     * made, and watched as a dropped one is. */
    waitForShaders();
    const ColorCopy& held = m_heldCopy;
    if (drawSamplesImage(held.dst.ptr()) || drawSamplesImage(held.via.ptr())) {
      if (m_unread.copy.dst == held.dst)
        m_unread.unread = 0u;
      flushHeldCopy();
      return;
    }
    bool writes = false;
    for (uint32_t i = 0u; i < MtlRenderTargets::MaxColorTargets; i++) {
      const Rc<MtlTextureView>& c = m_pass.targets.color[i];
      writes = writes || (c != nullptr && c->image == held.src && (m_blend[i].writeMask & 0xFu));
    }
    if (!writes)
      return;
    // One dropped copy at a time: a late read of another would go unseen.
    if (m_unread.waiting && m_unread.copy.src != nullptr) {
      flushHeldCopy();
      return;
    }
    if (m_unread.copy.dst != held.dst) {
      m_unread = UnreadCopy();
      m_unread.copy.dst = held.dst;
    }
    if (m_unread.unread >= kUnreadCopies) {
      m_unread.copy = std::exchange(m_heldCopy, ColorCopy());
      if (unlikely(prof::g_profEnabled))
        m_rs[rstats::CopiesUnread]++;
    } else {
      flushHeldCopy();
    }
    m_unread.waiting = true;
    m_unread.bound   = true;
  }

  // All of img gets new contents: if it is the watched copy's destination, nothing read that copy.
  void MtlContextImpl::noteCopyOverwritten(const MtlTexture* img) {
    if (likely(!m_unread.waiting) || m_unread.copy.dst.ptr() != img)
      return;
    m_unread.waiting  = false;
    m_unread.copy.src = m_unread.copy.via = nullptr;
    m_unread.unread++;
  }

  // Something is about to read the watched copy's destination.
  void MtlContextImpl::readUnreadCopy() {
    m_unread.waiting = false;
    m_unread.unread  = 0u;
    if (m_unread.copy.src == nullptr)
      return;
    // The source has been drawn over since: the copy gets what it holds now, this once.
    Logger::warn("D9MT: skipUnreadCopy: a dropped copy was read after all; copies are made at once from now on");
    m_skipUnreadCopy = false;
    if (unlikely(prof::g_profEnabled))
      m_rs[rstats::CopiesLate]++;
    makeCopy(std::exchange(m_unread, UnreadCopy()).copy);
  }

  // What was put off for an image the game has released: nobody can read it, and it mustn't keep
  // the image's memory.
  void MtlContextImpl::dropReleased() {
    if (m_heldView != nullptr && m_heldView->refCount() == 1u && m_heldView->image->refCount() == 1u)
      dropHeldClears();
    if (m_unread.copy.dst != nullptr && m_unread.copy.dst->refCount() == 1u)
      m_unread = UnreadCopy();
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
      dropRectClears(p.rectClears, clear & MtlAspectDepth, clear & MtlAspectStencil);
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
    const rstats::Cause cause = clear & MtlAspectColor ? rstats::Cause::ClearColor : rstats::Cause::ClearDs;
    // Before the pass learns that the clear overwrites the copy's source (discardMask).
    if (unlikely(m_heldCopy.dst != nullptr))
      flushHeldCopy();
    if ((clear & MtlAspectColor) && view != nullptr)
      noteCopyOverwritten(view->image.ptr());
    // A clear of a visit's targets folds into the visit, as into any pending pass; a clear of
    // anything else realizes it first.
    if (unlikely(m_visitPending)) {
      if (view != nullptr && foldClear(m_visit, view, clear, value)) {
        if (unlikely(prof::g_profEnabled)) {
          noteClear(view.ptr(), !(clear & MtlAspectColor), false);
          m_rs[rstats::CauseSeen + uint32_t(cause)]++;
          m_visitCauses |= rstats::causeBit(cause);
          m_rs[rstats::ClearsFolded]++;
        }
        return;
      }
      realizeVisit();
    }
    if (unlikely(prof::g_profEnabled))
      noteClear(view.ptr(), !(clear & MtlAspectColor), false);
    /* A same-view rebind (e.g. the one D3D9 Clear() emits) no longer ends
     * the pass, so an active pass must end here: the clear has to land after
     * the draws already recorded, either folded into the next load action or
     * as its own pass (never a second encoder while this one is open). */
    if (m_pass.active) {
      // The clear is the next command on the image: the pass needn't store
      // the aspects it overwrites. Per aspect: clearing depth alone keeps the
      // stencil store. Only images the attachment optimization tracks (one
      // subresource) take it (attopt::decide).
      if (m_attOpt && view != nullptr) {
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
      closePass(cause);
    }
    if (unlikely(prof::g_profEnabled))
      m_split.note(m_rs, cause);
    if (m_pass.pending && foldClear(m_pass, view, clear, value)) {
      if (unlikely(prof::g_profEnabled))
        m_rs[rstats::ClearsFolded]++;
      return;
    }

    PendingPass saved = std::move(m_pass);
    m_pass = PendingPass();
    (clear & MtlAspectColor ? m_pass.targets.color[0] : m_pass.targets.depthStencil) = view;
    foldClear(m_pass, view, clear, value);
    m_pass.pending = true;
    prof::bump(prof::CntPassCloseClear);
    if (unlikely(prof::g_profEnabled))
      m_rs[rstats::ClearPasses]++;
    materializePass();
    closePass();
    m_pass = std::move(saved);
  }

  bool MtlContextImpl::rejectInpassClear(rstats::InpassReject why) {
    if (unlikely(prof::g_profEnabled))
      m_rs[rstats::InpassRejects + uint32_t(why)]++;
    return false;
  }

  uint32_t MtlContextImpl::noteClear(const MtlTextureView* view, bool ds, bool rect) {
    const bool sampled = view != nullptr && view->image != nullptr
      && (view->image->info().usage & MtlTextureUsageShaderRead) != 0u;
    const uint32_t shape = rstats::clearShape(ds, rect, sampled, m_pass.active && !m_visitPending);
    m_rs[rstats::ClearShapes + shape]++;
    return shape;
  }

  void MtlContextImpl::noteSampledClears() {
    const Rc<MtlTextureView>& ds = m_pass.targets.depthStencil;
    if (ds == nullptr || !drawSamplesImage(ds->image.ptr()))
      return;
    m_rs[rstats::ClearsInSampled]  += std::exchange(m_pass.clearsIn, 0u);
    m_rs[rstats::ClearsOutSampled] += std::exchange(m_pass.clearsOut, 0u);
  }

  bool MtlContextImpl::clearDepthStencilInPass(const Rc<MtlTextureView>& view, const WMTViewport& vp,
                                               const WMTScissorRect& sc, bool clearDepth, bool clearStencil,
                                               uint32_t stencilRef, float depth) {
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
    using Reject = rstats::InpassReject;
    if (m_pass.resolveDs != nullptr)
      return rejectInpassClear(Reject::SealedResolve);
    if (!m_activeOcclusion.empty())
      return rejectInpassClear(Reject::Query);

    const bool realize = m_visitPending;
    const PendingPass& target = realize ? m_visit : m_pass;
    const uint32_t feedbackLoop = realize ? m_visitFeedback : m_passFeedbackLoop;

    if (!target.active && !target.pending)
      return rejectInpassClear(Reject::NoPass);
    if (feedbackLoop != 0u)
      return rejectInpassClear(Reject::Feedback);
    if (target.targets.depthStencil == nullptr || !sameAttachment(target.targets.depthStencil, view))
      return rejectInpassClear(Reject::OtherTarget);
    if (target.targets.depthStencil->key.format != view->key.format)
      return rejectInpassClear(Reject::Format);

    const bool shaderRead = (view->image->info().usage & MtlTextureUsageShaderRead) != 0u;
    if (shaderRead) {
      if (target.targets.depthStencil != view)
        return rejectInpassClear(Reject::View);
      if (target.active && target.dsSampled)
        return rejectInpassClear(Reject::Sampled);
    }

    if (m_deferRectClears) {
      // An aspect that already holds the value everywhere needs no clear: a shadow atlas's stencil,
      // which nothing but clears to 0 ever writes, stays a known clear and is neither loaded nor stored.
      clearDepth   = clearDepth   && !dsHolds(target, kAttDepth, depth, stencilRef);
      clearStencil = clearStencil && !dsHolds(target, kAttStencil, depth, stencilRef);
      if (!clearDepth && !clearStencil) {
        if (unlikely(prof::g_profEnabled))
          m_rs[rstats::ClearsRectDsIn]++;
        return true;
      }

      // No draw on these targets yet: the clear waits for one (materializePass, resolveVisit).
      if (!target.active && attViewEligible(view.ptr()) && target.rectClears.size() < kMaxRectClears) {
        if (unlikely(prof::g_profEnabled)) {
          m_rs[rstats::ClearsRectDsIn]++;
          m_rs[rstats::ClearsHeld]++;
        }
        keepRectClear(realize ? m_visit.rectClears : m_pass.rectClears,
          { vp, sc, stencilRef, depth, clearDepth, clearStencil });
        return true;
      }
    }

    const obj_handle_t pso = rectClearPso(target.targets);
    if (!pso)
      return rejectInpassClear(Reject::Pipeline);

    if (realize)
      realizeVisit();
    if (!m_pass.active)
      materializePass();

    if (m_cmdChunk.approxBytes() >= kCmdChunkFlushBytes) {
      flushCmdChunk();
    }

    if (unlikely(prof::g_profEnabled)) {
      m_rs[rstats::ClearsRectDsIn]++;
      m_pass.clearsIn++;
    }
    static std::atomic<bool> s_logged = { false };   // devices record on threads of their own
    if (unlikely(!s_logged.load(std::memory_order_relaxed)) && !s_logged.exchange(true))
      Logger::info("D9MT: inpassClear: a depth/stencil clear drawn inside its pass");

    drawRectClear({ vp, sc, stencilRef, depth, clearDepth, clearStencil }, pso);
    return true;
  }

  void MtlContextImpl::keepRectClear(std::vector<RectClear>& list, const RectClear& c) {
    // What the new clear covers needn't be drawn any more.
    for (RectClear& o : list) {
      if (c.sc.x <= o.sc.x && c.sc.y <= o.sc.y && c.sc.x + c.sc.width >= o.sc.x + o.sc.width
       && c.sc.y + c.sc.height >= o.sc.y + o.sc.height) {
        o.clearDepth   = o.clearDepth   && !c.clearDepth;
        o.clearStencil = o.clearStencil && !c.clearStencil;
      }
    }
    dropRectClears(list, false, false);
    list.push_back(c);
  }

  void MtlContextImpl::dropRectClears(std::vector<RectClear>& list, bool depth, bool stencil) {
    for (RectClear& o : list) {
      o.clearDepth   = o.clearDepth   && !depth;
      o.clearStencil = o.clearStencil && !stencil;
    }
    const auto end = std::remove_if(list.begin(), list.end(),
      [] (const RectClear& o) { return !o.clearDepth && !o.clearStencil; });
    if (unlikely(prof::g_profEnabled))
      m_rs[rstats::ClearsHeldDropped] += uint64_t(list.end() - end);
    list.erase(end, list.end());
  }

  bool MtlContextImpl::dsHolds(const PendingPass& p, uint32_t slot, float depth, uint32_t stencil) const {
    /* Whether all of p's depth (or stencil) is known to hold the value: from a full clear folded
     * into p or recorded in the image's state, with no draw and no part-surface clear since. */
    const bool isDepth = slot == kAttDepth;
    const Rc<MtlTextureView>& v = p.targets.depthStencil;
    if (!attViewEligible(v.ptr()) || (p.active && ((p.writtenMask >> slot) & 1u)))
      return false;
    auto touches = [isDepth] (const std::vector<RectClear>& list) {
      for (const RectClear& c : list) {
        if (isDepth ? c.clearDepth : c.clearStencil)
          return true;
      }
      return false;
    };
    if (touches(p.rectClears))
      return false;
    if (isDepth ? p.clearDepth : p.clearStencil)
      return isDepth ? p.depthClear == depth : p.stencilClear == stencil;
    if (m_heldView != nullptr && m_heldView->image == v->image && touches(m_heldClears))
      return false;
    const auto* img = static_cast<const MtlTextureImpl*>(v->image.ptr());
    const attopt::AspectState& st = isDepth ? img->attDepth : img->attStencil;
    return (st.content == attopt::Content::Lazy || st.content == attopt::Content::Cleared)
        && (isDepth ? st.value.c[0] == depth : st.value.stencil == stencil);
  }

  // Whether p, which drew nothing, can leave its part-surface clears behind instead of drawing them:
  // not beside another image's, and not more than kMaxRectClears that don't cover one another.
  bool MtlContextImpl::canHoldRectClears(const PendingPass& p) const {
    return p.rectClears.empty() || m_heldView == nullptr
      || (m_heldView->image == p.targets.depthStencil->image
       && m_heldClears.size() + p.rectClears.size() <= kMaxRectClears);
  }

  void MtlContextImpl::holdRectClears(PendingPass& p) {
    const Rc<MtlTextureView>& ds = p.targets.depthStencil;
    if (m_heldView != nullptr && ds != nullptr && m_heldView->image == ds->image)
      dropRectClears(m_heldClears, p.clearDepth, p.clearStencil);   // p's full clears came later
    m_heldBound = m_heldBound || !p.rectClears.empty();
    for (const RectClear& c : p.rectClears) {
      m_heldView = ds;
      keepRectClear(m_heldClears, c);
    }
    p.rectClears.clear();
    if (m_heldClears.empty())
      m_heldView = nullptr;
  }

  void MtlContextImpl::takeHeldClears() {
    // The pass about to start attaches the held image: its clears come first.
    const Rc<MtlTextureView>& ds = m_pass.targets.depthStencil;
    if (ds == nullptr || ds->image != m_heldView->image)
      return;
    dropRectClears(m_heldClears, m_pass.clearDepth, m_pass.clearStencil);   // the pass's full clears came later
    std::vector<RectClear> list = std::exchange(m_heldClears, { });
    m_heldView = nullptr;
    for (const RectClear& c : m_pass.rectClears)
      keepRectClear(list, c);
    m_pass.rectClears = std::move(list);
  }

  void MtlContextImpl::flushHeldClears() {
    // The open pass's draws so far read what memory holds now, before these clears.
    if (m_pass.active) {
      prof::bump(prof::CntPassCloseClear);
      closePass(rstats::Cause::ClearRectDs);
    }
    PendingPass saved = std::move(m_pass);
    m_pass = PendingPass();
    m_pass.targets.depthStencil = std::exchange(m_heldView, nullptr);
    m_pass.rectClears = std::exchange(m_heldClears, { });
    m_pass.pending = true;
    materializePass();
    closePass();
    m_pass = std::move(saved);
  }

  // The held clears' image was overwritten, discarded or released.
  void MtlContextImpl::dropHeldClears() {
    dropRectClears(m_heldClears, true, true);
    m_heldView = nullptr;
  }

  /* There is no pipeline for the clears in a pass on these colour formats: a pass on the depth-stencil
   * alone draws them, after the full clears. Its pipeline was there when the clears were held
   * (clearDepthStencilRect). */
  void MtlContextImpl::splitRectClears() {
    PendingPass saved = std::exchange(m_pass, PendingPass());
    bool anyColor = false;
    for (const auto& c : saved.targets.color)
      anyColor = anyColor || c != nullptr;
    if (anyColor) {
      m_pass.targets.depthStencil = saved.targets.depthStencil;
      m_pass.clearDepth   = std::exchange(saved.clearDepth, false);
      m_pass.clearStencil = std::exchange(saved.clearStencil, false);
      m_pass.depthClear   = saved.depthClear;
      m_pass.stencilClear = saved.stencilClear;
      m_pass.rectClears   = std::exchange(saved.rectClears, { });
      m_pass.pending      = true;
      materializePass();
      closePass();
    }
    m_pass = std::move(saved);
  }

  // The first draws of the pass that has just started.
  void MtlContextImpl::drawPendingRectClears() {
    const std::vector<RectClear> list = std::exchange(m_pass.rectClears, { });
    const obj_handle_t pso = rectClearPso(m_pass.targets);
    if (unlikely(!pso))
      return;
    for (const RectClear& c : list)
      drawRectClear(c, pso);
    if (unlikely(prof::g_profEnabled))
      m_rs[rstats::ClearsHeldRun] += list.size();
  }

  // The clear's pipeline for a pass on these targets: their colour formats with nothing written.
  obj_handle_t MtlContextImpl::rectClearPso(const MtlRenderTargets& targets) {
    RenderPsoKey key = {};
    key.vsCookie = uint64_t(m_depthClearVs->library);
    key.fsCookie = 0u;
    uint8_t colorCount = 0u;
    for (uint32_t i = 0u; i < MtlRenderTargets::MaxColorTargets; i++) {
      const Rc<MtlTextureView>& t = targets.color[i];
      if (t == nullptr)
        continue;
      key.colors[i].pixelFormat = uint32_t(t->key.format);
      key.colors[i].writeMask   = 0u;
      colorCount = uint8_t(i + 1u);
    }
    key.colorCount  = colorCount;
    key.sampleCount = uint8_t(std::max(targets.depthStencil->image->info().sampleCount, 1u));
    return m_psoCache.getSync(
      key, m_depthClearVs->library, 0u, m_depthClearVs->entryName, nullptr);
  }

  void MtlContextImpl::drawRectClear(const RectClear& c, obj_handle_t pso) {
    const Rc<MtlTextureView>& view = m_pass.targets.depthStencil;
    m_pass.dsUsed = true;   // the clear's draw writes the depth-stencil
    if ((view->image->info().usage & MtlTextureUsageShaderRead) != 0u)
      m_pass.dsClearedInPass = true;
    view->image->setTrackingSerial(m_currentSerial);

    const float params[8] = { 0.f, 0.f, 0.f, 0.f, c.depth, 0.f, 0.f, 0.f };
    RingSlice rs = m_device->uploadRing().allocate(sizeof(params), 256u);
    std::memcpy(rs.cpuPtr, params, sizeof(params));
    obj_handle_t table = selectBlitArgTable();
    MTL4ArgumentTable_setAddress(table, rs.gpuAddress, 0u);

    auto* p = m_cmdChunk.append<wmtcmd_mtl4_setpso>(uint16_t(WMTMtl4RenderCommandSetPSO));
    p->pso = pso;
    auto* d = m_cmdChunk.append<wmtcmd_mtl4_setdsso>(uint16_t(WMTMtl4RenderCommandSetDepthStencilState));
    d->dsso = rectClearState(c.clearDepth, c.clearStencil);
    if (c.clearStencil) {
      auto* r = m_cmdChunk.append<wmtcmd_mtl4_setstencilref>(uint16_t(WMTMtl4RenderCommandSetStencilReferenceValue));
      r->reference = c.stencil;
    }
    auto* v = m_cmdChunk.append<wmtcmd_mtl4_setviewport>(uint16_t(WMTMtl4RenderCommandSetViewport));
    v->viewport = c.vp;
    auto* s = m_cmdChunk.append<wmtcmd_mtl4_setscissorrect>(uint16_t(WMTMtl4RenderCommandSetScissorRect));
    s->rect = c.sc;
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
      m_pass.writtenMask |= uint8_t((c.clearDepth ? 1u << kAttDepth : 0u) | (c.clearStencil ? 1u << kAttStencil : 0u));
  }

  void MtlContextImpl::flushPendingClears() {
    if (m_pass.active || !m_pass.pending)
      return;
    bool any = m_pass.clearDepth || m_pass.clearStencil;
    for (bool c : m_pass.clearColor)
      any = any || c;
    if (!any && canHoldRectClears(m_pass)) {
      holdRectClears(m_pass);
      return;
    }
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
    if (unlikely(m_heldView != nullptr))
      takeHeldClears();
    if (unlikely(m_unread.waiting)) {
      // Drawing over a part of the copy's destination keeps the rest of it.
      for (uint32_t i = 0u; i < MtlRenderTargets::MaxColorTargets && m_unread.waiting; i++) {
        const Rc<MtlTextureView>& v = m_pass.targets.color[i];
        if (v != nullptr && v->image == m_unread.copy.dst) {
          PendingPass saved = std::exchange(m_pass, PendingPass());
          readUnreadCopy();
          m_pass = std::move(saved);
        }
      }
    }
    if (unlikely(!m_pass.rectClears.empty()) && !rectClearPso(m_pass.targets))
      splitRectClears();

    m_pass.dsSampled       = false;
    m_pass.dsClearedInPass = false;
    m_pass.epoch           = ++m_attEpoch;
    m_pass.queried         = false;
    m_pass.synced          = false;

    ensureCommandBuffer();
    ensureVisBuffer();
    if (unlikely(prof::g_profEnabled))
      m_pass.openCopies = m_split.copies();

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
      m_pass.sampledSlots = { };
      if (unlikely(prof::g_profEnabled))
        m_pass.openCauses = m_split.causes();
      m_dirty = DirtyEverything;
      m_argTablesBound = false;
      m_lastEncodedPso = nullptr;
      m_dynValid       = false;
      // Before the queries count: a query active across the pass mustn't see the clears.
      if (unlikely(!m_pass.rectClears.empty()))
        drawPendingRectClears();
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
          forgetTextures(m_argTables[idx]);
          return;
        }
      }
    }

    m_argTables.push_back(createArgumentTablePair());
    m_currentArgTable       = m_argTables.size() - 1u;
    m_argTableCursor        = m_currentArgTable + 1u;
    m_argTables[m_currentArgTable].serial = m_currentSerial;
  }

  /* A table looks a texture's ID up when it is set and stays on that texture (measured on an M5
   * Max), while Metal gives a released texture's ID to a new one. What the pair held in its last
   * submission may be released by now, so an equal ID no longer means an equal texture: the first
   * draw of the pass has to set its textures again. The null textures live as long as the context
   * and the samplers as long as the device (m_samplerCache), so those IDs stay valid. */
  void MtlContextImpl::forgetTextures(ArgTablePair& pair) const {
    for (ArgTableShadow& shadow : pair.shadow)
      for (uint64_t& id : shadow.textureId)
        if (id != m_null2DId && id != m_nullCubeId && id != m_null3DId)
          id = ~0ull;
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

  void MtlContextImpl::closePass(rstats::Cause cause) {
    if (!m_pass.active)
      return;
    if (unlikely(m_heldCopy.dst != nullptr)) {
      flushHeldCopy();   // ends the pass, as any copy does
      if (!m_pass.active)
        return;
    }

    if (m_attOpt) {
      const bool encoded = m_pass.encoder != 0 || createPassEncoder(false);
      if (encoded) {
        m_prefixWork = true;
        flushCmdChunk();
        if (unlikely(prof::g_profEnabled))
          splitNoteClosed(cause);
        emitProducerBarrier(m_pass.encoder, uint64_t(WMTStageFragment),
          uint64_t(WMTStageFragment | WMTStageBlit | WMTStageDispatch));
        markVertexHazards();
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
      m_pass.discardDs = false;
      m_pass.discardMask = 0u;
      if (unlikely(m_visitPending)) {
        // The visit doesn't end on this pass's targets: it is the pending pass it would have been.
        m_visitPending = false;
        m_pass = std::move(m_visit);
        m_visit = PendingPass();
        m_passFeedbackLoop = m_visitFeedback;
        m_dirty |= DirtyPso | DirtyViewport;
        if (unlikely(prof::g_profEnabled))
          m_split.add(m_visitCauses);
        m_visitCauses = 0u;
      }
      // Before the carried flush completes: the copy belongs to the same submission.
      if (unlikely(heldCopy.dst != nullptr))
        copyTexture(heldCopy.dst, heldCopy.dstSub, heldCopy.dstOff,
                    resolvedDs, heldCopy.srcSub, heldCopy.srcOff, heldCopy.extent);
      if (unlikely(m_completePending))
        completeCarry();
      return;
    }

    flushCmdChunk();
    if (unlikely(prof::g_profEnabled))
      rstats::countClosed(m_rs, cause);

    /* Metal 4 does no implicit render-pass transition: a later encoder that
     * samples or copies this attachment must be ordered after these writes. */
    endEncoder(m_pass.encoder, uint64_t(WMTStageFragment));
    m_pass.encoder = 0;
    m_pass.active = false;
    m_pass.pending = true;
    m_argTablesBound = false;
    for (auto& c : m_pass.clearColor) c = false;
    m_pass.clearDepth = m_pass.clearStencil = false;
  }


  rstats::PassId MtlContextImpl::splitPassId() const {
    rstats::PassId id;
    for (uint32_t i = 0u; i < 5u; i++) {
      const Rc<MtlTextureView>& v = i < kAttDepth ? m_pass.targets.color[i] : m_pass.targets.depthStencil;
      if (v == nullptr)
        continue;
      id.img[i] = v->image.ptr();
      id.sub[i] = (v->key.baseMip << 16u) | v->key.baseLayer;
    }
    return id;
  }


  void MtlContextImpl::splitNoteClosed(rstats::Cause cause) {
    // Present ends the frame's last pass: not a split a flush rule could avoid.
    m_split.closed(m_rs, cause, splitPassId(), m_frameBoundaryFlush);
  }


  void MtlContextImpl::splitCheck(uint64_t loadBytes) {
    m_split.reopened(m_rs, splitPassId(), m_pass.openCauses, loadBytes, m_pass.openCopies);
  }


  rstats::CopyVerdict MtlContextImpl::judgeCopy(const MtlAllocation* dst, const MtlAllocation* src, uint32_t& cls) const {
    using rstats::CopyVerdict;
    const uint64_t pass = m_pass.epoch;
    // A full chunk gives the pass its encoder at the next draw (flushCmdChunk).
    const bool materialized = m_pass.active
      && (m_pass.encoder || m_cmdChunk.approxBytes() >= kCmdChunkFlushBytes);
    if (materialized)
      cls |= rstats::CopyMaterialized;
    if (dst != nullptr && dst->readPass)
      cls &= ~uint32_t(rstats::CopyFirst);

    if (m_visitPending)
      return CopyVerdict::Visit;
    if (!m_pass.active) {
      bool clears = m_pass.clearDepth || m_pass.clearStencil;
      for (bool c : m_pass.clearColor)
        clears = clears || c;
      return m_pass.pending && clears ? CopyVerdict::Clear : CopyVerdict::Closed;
    }
    bool sealed = m_pass.resolveDs != nullptr || m_pass.dsClearedInPass;
    for (const auto& r : m_pass.resolveTo)
      sealed = sealed || r != nullptr;
    if (sealed)
      return CopyVerdict::Sealed;
    if (materialized)
      return CopyVerdict::Materialized;
    if (!(cls & rstats::CopyImmutable) || dst == nullptr || src == nullptr || src == dst
     || src->writePass == pass)
      return CopyVerdict::Source;
    if (dst->readPass == pass)
      return CopyVerdict::Read;
    if (dst->writePass == pass)
      return CopyVerdict::Written;
    if (!m_activeOcclusion.empty() || m_pass.queried)
      return CopyVerdict::Query;
    if (m_pass.synced)
      return CopyVerdict::Sync;
    return m_completePending ? CopyVerdict::Carry : CopyVerdict::Independent;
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
          m_t0 = cheap_clock::steadyNs();
      }
      ~AttTimer() { stop(); }
      // Ends the scope early (before work the pass needs either way).
      void stop() {
        if (m_acc)
          *m_acc += cheap_clock::steadyNs() - m_t0;
        if (m_on)
          s_depth--;
        m_acc = nullptr;
        m_on  = false;
      }
    private:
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


  void MtlContextImpl::carryOpenPass() {
    /* G1, docs/g1-early-commit.md: a deferrable flush in the middle of a pass commits what is
     * recorded before the pass and leaves the pass open under the same serial, instead of
     * ending it (a store now and a load of every attachment when it resumes). The flush
     * itself completes when the pass closes (closePass -> completeCarry). Only when judgeCarry
     * says Carried. */
    if (m_prefixWork) {
      commitPrefix();
      if (unlikely(prof::g_profEnabled))
        m_rs[rstats::CarryPrefixes]++;
    }
    m_carries++;
    m_completePending = true;
    m_device->setCarryOpen(true);
  }


  rstats::CarryOutcome MtlContextImpl::judgeCarry() {
    using Outcome = rstats::CarryOutcome;
    if (!m_earlyCommit || !m_attOpt)
      return Outcome::Off;
    if (m_visitPending)
      return Outcome::Visit;
    if (!m_pass.active)
      return Outcome::NoPass;
    if (m_pass.encoder)
      return Outcome::Encoder;
    if (!m_cmdbuf)
      return Outcome::NoCmdBuf;

    uint64_t bytes = 0u;
    for (uint32_t i = 0u; i < MtlRenderTargets::MaxColorTargets; i++) {
      if (m_pass.targets.color[i] != nullptr)
        bytes += attBytes(m_pass.targets.color[i]->image.ptr(), i);
    }
    if (m_pass.targets.depthStencil != nullptr)
      bytes += attBytes(m_pass.targets.depthStencil->image.ptr(), 4u);
    if (bytes < kEarlyCommitMinBytes)
      return Outcome::Small;

    if (m_carries >= kMaxCarriesPerSerial)
      return Outcome::Cap;

    /* Backlog gate: only while the GPU is still on an earlier frame. Then the pass's draws
     * would queue behind that work anyway; once it has caught up, holding them back would
     * leave it idle (what made perf/pass-splits slower), so the flush goes ahead as before.
     * Re-checked at every carry. */
    SubmissionTracker& st = m_device->submissions();
    if (!m_earlyCommitAlways && (st.completedSerialCached() >= m_frameLastSerial
                              || st.completedSerial() >= m_frameLastSerial))
      return Outcome::FrameDone;

    return Outcome::Carried;
  }


  void MtlContextImpl::completeCarry() {
    /* The carried pass has just ended: the flush it postponed happens now, before the
     * command that ended the pass records, stamps or allocates anything of its own (every
     * such command closes the open pass first), so all of that belongs to the next serial. */
    m_completePending = false;
    submit(false, rstats::Cause::SubmitCarried);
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
      // D3D9 never samples the stencil of a depth-stencil texture (attBindSampled); deferRectClears
      // keeps a shadow map's stencil out of memory by it.
      a.in.sampled = eligible && full && optOn && !a.in.written
        && !(m_deferRectClears && s == kAttStencil) && attSampled(img);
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
      uint64_t loadBytes = 0u;
      for (uint32_t s = 0u; s < m_pass.att.size(); s++) {
        const AttSlot& a = m_pass.att[s];
        if (!a.used)
          continue;
        saved += attopt::bytesSaved(a.in, a.d, attBytes(imgs[s < kAttDepth ? s : 4u], s), skip);
        if (skip)
          continue;
        if (a.d.load == attopt::Load::Load)
          loadBytes += attBytes(imgs[s < kAttDepth ? s : 4u], s);
        m_rs[a.d.load == attopt::Load::Load  ? rstats::LoadLoad
           : a.d.load == attopt::Load::Clear ? rstats::LoadClear : rstats::LoadDontCare]++;
        m_rs[a.d.store == attopt::Store::Store ? rstats::StoreStore : rstats::StoreDontCare]++;
        if (a.d.store == attopt::Store::DontCare)
          prof::bump(prof::CntStoreDontCare);
      }
      m_rs[rstats::BytesSaved] += uint64_t(saved);
      if (skip)
        m_rs[rstats::PassesSkipped]++;
      else
        splitCheck(loadBytes);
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
    // dropUnusedDepthAttachment left the depth-stencil out: no slot below carries its discard.
    if (m_pass.discardDs && !m_pass.att[kAttDepth].used) {
      auto* ds = static_cast<MtlTextureImpl*>(m_pass.targets.depthStencil->image.ptr());
      ds->attDepth.content = ds->attStencil.content = attopt::Content::Undefined;
    }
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
    // Bound to sample: only a draw that does needs held clears or a dropped copy (prepareDraw).
    m_heldBound    = m_heldBound    || (m_heldView != nullptr && m_heldView->image.ptr() == t);
    m_unread.bound = m_unread.bound || m_unread.copy.dst.ptr() == t;
    // Sampling reads the view's aspects only: D3D9 samples the depth of a
    // depth-stencil texture (shadow maps, INTZ), never its stencil, so a
    // stencil cleared but never stored stays Lazy instead of being re-cleared.
    attRead(t, rstore::Reason::Sample, view->key.aspects ? view->key.aspects : MtlAspectColor);
  }


  void MtlContextImpl::attRead(const MtlTexture* img, rstore::Reason why, MtlAspectMask aspects) {
    auto* t = static_cast<MtlTextureImpl*>(const_cast<MtlTexture*>(img));
    if (t == nullptr)
      return;
    if (why != rstore::Reason::Sample) {
      if (unlikely(m_heldView != nullptr) && m_heldView->image.ptr() == img)
        flushHeldClears();
      if (unlikely(m_unread.waiting) && m_unread.copy.dst.ptr() == img)
        readUnreadCopy();
    }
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
    // Partial writes keep the rest of the contents: make memory hold them first.
    attRead(img, why);
    attOverwrite(img);
  }


  void MtlContextImpl::attOverwrite(const MtlTexture* img) {
    if (img == nullptr)
      return;
    if (unlikely(m_heldView != nullptr) && m_heldView->image.ptr() == img)
      dropHeldClears();
    noteCopyOverwritten(img);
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
    if (m_pass.encoder || (m_pass.active && m_pass.epoch != 0u && t->attVisitEpoch == m_pass.epoch)) {
      prof::bump(prof::CntPassCloseBlit);
      closePass(rstats::Cause::XferRestore);
    }
    if (unlikely(prof::g_profEnabled))
      m_split.note(m_rs, rstats::Cause::XferRestore);
    ensureCommandBuffer();
    m_prefixWork = true;
    t->setTrackingSerial(m_currentSerial);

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
    endEncoder(enc, uint64_t(WMTStageFragment));
    m_keepAlive.push_back(Rc<MtlTexture>(t));

    uint8_t restored = 0u;
    if (clearColor)   { t->attColor.content   = attopt::Content::Cleared; restored |= rstore::AspectColor; }
    if (clearDepth)   { t->attDepth.content   = attopt::Content::Cleared; restored |= rstore::AspectDepth; }
    if (clearStencil) { t->attStencil.content = attopt::Content::Cleared; restored |= rstore::AspectStencil; }

    rstore::Key k;
    k.format  = uint32_t(t->format);
    k.width   = t->extent.width;
    k.height  = t->extent.height;
    k.aspects = restored;
    k.reason  = why;
    k.api     = rstore::Api(m_apiTag < uint32_t(rstore::Api::Count) ? m_apiTag : 0u);
    if (unlikely(prof::g_profEnabled)) {
      m_rs[rstats::Restores]++;
      m_rs[rstats::BytesSaved] -= bytes;
      m_device->restoreLog().add(k);
    }

    // att_trace: the restores share the pass decisions' line budget.
    if (unlikely(d9mtdbg::flags() & d9mtdbg::AttTrace) && m_attTraceOn && m_attTraceBudget) {
      m_attTraceBudget--;
      Logger::warn(str::format("D9MT-ATT restore after pass=", m_attEpoch, " ", rstore::describe(k),
        m_apiTag ? "" : " (api tags need D9MT_PROFILE)"));
    }
  }


  void MtlContextImpl::setApiTag(uint32_t api) {
    m_apiTag = api;
  }


  void MtlContextImpl::noteCsChunk(const rstats::CsTally& tally, size_t slack) {
    rstats::countCsChunk(m_rs, tally, slack);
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
    if (unlikely(m_heldView != nullptr) && m_heldView->image == image)
      dropHeldClears();
    t->attColor.content = t->attDepth.content = t->attStencil.content = attopt::Content::Undefined;
  }


  void MtlContextImpl::keepDepthStencil(const Rc<MtlTexture>& image) {
    const Rc<MtlTextureView>& dsv = m_pass.targets.depthStencil;
    if (m_pass.active && dsv != nullptr && image != nullptr && dsv->image.ptr() == image.ptr())
      m_pass.discardDs = false;
  }


  void MtlContextImpl::bindShader(MtlShaderStage stage, Rc<MtlShaderFunction>&& fn) {
    Rc<MtlShaderFunction>& slot = (stage == MtlShaderStage::Vertex ? m_vs : m_fs);
    if (slot == fn)
      return;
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
    if (m_dynamicStride) {
      // The layout decides which strides are dynamic: a stream that stays bound may need a new
      // bind (flushVertexBuffers' shadow drops the ones that don't).
      m_perVertexSize = { };
      for (const MtlVertexLayout& l : m_vertexLayouts) {
        if (l.binding < m_perVertexSize.size() && !l.perInstance)
          m_perVertexSize[l.binding] = l.stride;
      }
      m_psoGenDirty |= PsoGenStride;
      m_dirtyVertexStreams = ~0u;
      m_dirty |= DirtyVertexBuffers;
    }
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

  void MtlContextImpl::bindVertexBuffer(uint32_t binding, MtlBufferSlice&& slice, uint32_t stride) {
    auto& stream = m_vertexStreams[binding];
    if (stream.stride != stride
     && !(dynamicStride(binding) && psoDynamicStride(m_perVertexSize[binding], stride))) {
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
    bindVertexBuffer(binding, MtlBufferSlice(stream.slice.buffer(), stream.slice.storage(),
                                             offset, length), stride);
  }

  void MtlContextImpl::bindIndexBuffer(MtlBufferSlice&& slice, MtlIndexType type) {
    m_indexBuffer = std::move(slice);
    m_indexType = type;
  }

  void MtlContextImpl::bindUniformBuffer(MtlStageMask stages, uint32_t slot, MtlBufferSlice&& slice) {
    for (uint32_t s = 0; s < 2; s++) {
      if (stages & (1u << s)) {
        auto& cbv = m_bindings[s].cbvs[slot];
        cbv.slice = slice;
        cbv.rangeOffset = 0;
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
      if (m_attOpt && (stages & MtlStageVertex) && view != nullptr)
        m_vtxCheck = true;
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
      noteBufferRead(s.slice.storage());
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
      noteBufferRead(m_fanIndices->storage());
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
    noteBufferRead(m_indexBuffer.storage());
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
    realizeVisit();   // a draw on a visit's targets: it is a pass of its own
    if (unlikely(m_viewport.scissorEmpty))
      return false;
    if (!m_pass.pending && !m_pass.active)
      return false;
    if (unlikely(m_pass.resolveDs != nullptr)) {
      prof::bump(prof::CntPassCloseBlit);
      closePass(rstats::Cause::FoldedResolve);
      if (unlikely(prof::g_profEnabled))
        m_split.note(m_rs, rstats::Cause::FoldedResolve);
    }
    if (unlikely(m_heldCopy.dst != nullptr))
      settleHeldCopy();
    if (unlikely(m_heldView != nullptr) && m_heldBound && drawReads(m_heldView->image.ptr(), m_heldBound))
      flushHeldClears();
    if (unlikely(m_unread.waiting) && m_unread.bound) {
      waitForShaders();
      if (drawReads(m_unread.copy.dst.ptr(), m_unread.bound))
        readUnreadCopy();
    }
    prof::Scope profScope(prof::PrepareDraw);
    if (unlikely(!m_pass.active))
      materializePass();
    if (unlikely(m_pass.dsClearedInPass))
      closeIfDrawingSamplesDs();
    if (unlikely(m_vtxCheck))
      resolveVertexHazard();
    const uint32_t dirtyIn = m_dirty;

    if (m_cmdChunk.approxBytes() >= kCmdChunkFlushBytes)
      flushCmdChunk();

    if ((m_dirty & DirtyPso) && !resolvePso())
      return false;

    if (!m_argTablesBound) {
      selectArgumentTablesForPass();
      bindArgumentTables();
      m_argTablesBound = true;
      m_dirty |= DirtyVertexBuffers | DirtyResources | DirtyPush;
      m_dirtyVertexStreams = ~0u;
      m_drawLimitsDirty = true;   // the new pass reads the streams too (noteBufferRead)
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
    if (unlikely(prof::g_profEnabled)) {
      m_rs[rstats::Draws]++;
      if (m_pass.clearsIn | m_pass.clearsOut)
        noteSampledClears();
    }
    return true;
  }


  void MtlContextImpl::prepareDirectEncode(uint32_t passCloseCounter, rstats::Cause cause) {
    realizeVisit();   // then a visit's clears are flushed below, as a pending pass's are
    if (m_pass.active) {
      prof::bump(prof::Counter(passCloseCounter));
      closePass(cause);
    }
    else
      flushPendingClears();
    if (unlikely(prof::g_profEnabled))
      m_split.note(m_rs, cause);
    ensureCommandBuffer();
    m_prefixWork = true;
  }

}
