#pragma once

#include <array>
#include <chrono>
#include <cstdlib>
#include <unordered_map>
#include <vector>

#include "../mtl/mtl_context.h"
#include "../mtl/mtl_metalfx.h"
#include "../mtl/mtl_presenter.h"

#include "mtl_attachment_opt.h"
#include "mtl_canary_gate.h"
#include "mtl_cmd_chunk.h"
#include "mtl_device_impl.h"
#include "mtl_draw_bounds.h"
#include "mtl_pso_cache.h"
#include "mtl_pso_gen.h"

namespace dxvk::backend {

  class MtlBackendQuery : public MtlQuery {
  public:
    void*        visCpu      = nullptr;
    // Visibility-buffer offsets of every segment this query was active in;
    // the result is their sum (see MtlContextImpl::newVisSegment).
    std::vector<uint64_t> slots;
    uint64_t     serial      = 0u;
    SubmissionTracker* tracker = nullptr;

    MtlGpuQueryStatus getData(MtlQueryData& out) override;
    void waitData() override;
    bool unsubmitted() const override { return tracker && serial && serial >= tracker->nextSerial(); }
  };

  class MtlBackendEvent : public MtlEvent {
  public:
    uint64_t     serial  = 0u;
    SubmissionTracker* tracker = nullptr;

    MtlGpuEventStatus test() override;
    bool unsubmitted() const override { return tracker && serial && serial >= tracker->nextSerial(); }
  };

  enum ContextDirtyBit : uint32_t {
    DirtyPso           = 1u << 0,
    DirtyVertexBuffers = 1u << 1,
    DirtyResources     = 1u << 3,
    DirtyPush          = 1u << 4,
    DirtyViewport      = 1u << 5,
    DirtyDepthStencil  = 1u << 6,
    DirtyBlendColor    = 1u << 7,
    DirtyStencilRef    = 1u << 8,
    DirtyDepthBias     = 1u << 9,
    DirtyRasterizer    = 1u << 10,
    DirtyEverything    = ~0u,
  };

  class MtlContextImpl : public MtlContext {

  public:

    explicit MtlContextImpl(Rc<MtlDeviceImpl> device);
    ~MtlContextImpl();

    void beginRecording() override;
    void endFrame() override;
    void flushCommandList(const char* reason, bool deferrable = false,
                          rstats::Cause origin = rstats::Cause::SubmitOther) override;
    void synchronizeWsi(MtlPresenterSync sync) override;

    void bindShader(MtlShaderStage stage, Rc<MtlShaderFunction>&& fn) override;
    void setVertexLayout(uint32_t nAttr, const MtlVertexAttr* attrs,
                         uint32_t nLayout, const MtlVertexLayout* layouts) override;
    void setPrimitiveTopology(MtlPrimitiveTopology topology) override;
    void setViewports(uint32_t n, const MtlViewport* viewports) override;
    void setRasterizerState(const MtlRasterizerState& rs) override;
    void setMultisampleState(const MtlMultisampleState& ms) override;
    void setDepthStencilState(const MtlDepthStencilState& ds) override;
    void setBlendMode(uint32_t rt, const MtlBlendMode& blend) override;
    void setBlendColor(MtlColor4 color) override;
    void setStencilReference(uint32_t reference) override;
    void setDepthBias(MtlDepthBias bias) override;

    void bindVertexBuffer(uint32_t binding, MtlBufferSlice&& slice, uint32_t stride) override;
    void bindVertexBufferRange(uint32_t binding, MtlDeviceSize offset, MtlDeviceSize length, uint32_t stride) override;
    void bindIndexBuffer(MtlBufferSlice&& slice, MtlIndexType type) override;
    void bindUniformBuffer(MtlStageMask stages, uint32_t slot, MtlBufferSlice&& slice) override;
    void bindUniformBufferRange(MtlStageMask stages, uint32_t slot,
                                MtlDeviceSize offset, MtlDeviceSize length) override;
    void bindTexture(MtlStageMask stages, uint32_t slot, Rc<MtlTextureView>&& view) override;
    void bindSampler(MtlStageMask stages, uint32_t slot, Rc<MtlSamplerState>&& sampler) override;
    void pushData(MtlStageMask stages, uint32_t offset, uint32_t size, const void* data) override;

    void bindRenderTargets(MtlRenderTargets&& targets, MtlFeedbackLoopMask feedbackLoop) override;
    void emitGraphicsBarrier() override;
    void clearRenderTarget(const Rc<MtlTextureView>& view, MtlAspectMask clear,
                           MtlClearValue value, MtlAspectMask discard) override;
    void clearImageView(const Rc<MtlTextureView>& view, MtlOrigin offset, MtlSize extent,
                        MtlAspectMask aspects, MtlClearValue value) override;

    void draw(uint32_t count, const MtlDrawArgs* args) override;
    void drawIndexed(uint32_t count, const MtlDrawIndexedArgs* args) override;

    void copyTexture(const Rc<MtlTexture>& dst, MtlSubresourceLayers dstSub, MtlOrigin dstOff,
                     const Rc<MtlTexture>& src, MtlSubresourceLayers srcSub, MtlOrigin srcOff, MtlSize extent) override;
    void copyBuffer(const Rc<MtlBuffer>& dst, MtlDeviceSize dstOff,
                    const Rc<MtlBuffer>& src, MtlDeviceSize srcOff, MtlDeviceSize bytes,
                    uint8_t copyClass = 0u) override;
    void copyTextureToBuffer(const Rc<MtlBuffer>& dst, MtlDeviceSize off, MtlDeviceSize rowAlign,
                             MtlDeviceSize sliceAlign, MtlFormat format, const Rc<MtlTexture>& src,
                             MtlSubresourceLayers srcSub, MtlOrigin srcOff, MtlSize extent) override;
    void copyBufferToTexture(const Rc<MtlTexture>& dst, MtlSubresourceLayers dstSub, MtlOrigin dstOff, MtlSize extent,
                             const Rc<MtlBuffer>& src, MtlDeviceSize off, MtlDeviceSize rowAlign,
                             MtlDeviceSize sliceAlign, MtlFormat format) override;
    bool blitTextureView(const Rc<MtlTextureView>& dst, const MtlOffset3D dstBox[2],
                         const Rc<MtlTextureView>& src, const MtlOffset3D srcBox[2],
                         MtlSamplerFilter filter, bool clearBars) override;
    void resolveTexture(const Rc<MtlTexture>& dst, const Rc<MtlTexture>& src, MtlResolveRegion region,
                        MtlFormat format, MtlResolveMode color) override;
    void generateMipmaps(const Rc<MtlTextureView>& view, MtlSamplerFilter filter) override;

    void initBuffer(const Rc<MtlBuffer>& buffer) override;
    void initImage(const Rc<MtlTexture>& image) override;
    void discardImage(const Rc<MtlTexture>& image) override;
    void keepDepthStencil(const Rc<MtlTexture>& image) override;
    void invalidateBuffer(const Rc<MtlBuffer>& buffer, Rc<MtlAllocation>&& slice) override;

    void beginQuery(const Rc<MtlQuery>& query) override;
    void endQuery(const Rc<MtlQuery>& query) override;
    void writeTimestamp(const Rc<MtlQuery>& query) override;

    void signal(const Rc<MtlSignal>& signal, uint64_t value) override;
    void signalGpuEvent(const Rc<MtlEvent>& event) override;

    void setApiTag(uint32_t api) override;
    void noteCsChunk(const rstats::CsTally& tally, size_t slack) override;

  private:

    static constexpr uint32_t kVertexBufferBaseIndex = 3u;
    static constexpr uint32_t kPushConstantIndex = 20u;
    static constexpr uint32_t kAbIndex = 21u;
    /* The fixed-function fragment shader's texture slots: t2d 0-7, tcube 8-15, t3d 16-23
     * (scripts/build-driver.sh pins them); its stage s reads slot s, 8+s or 16+s by the
     * stage's texture type (#152). */
    static constexpr uint32_t kNullCubeFirstSlot = 8u;
    static constexpr uint32_t kNull3DFirstSlot = 16u;
    static constexpr uint32_t kFfTextureStages = 8u;
    /* texture slots per argument table: the D3D9 samplers' 16, and the FF FS's t3d 16-23 */
    static constexpr uint32_t kTableTextures = 24u;
    static constexpr uint32_t kPushSharedBlockSize = 32u;
    static constexpr size_t kCmdChunkFlushBytes = 1u << 22;

    struct StageBindings {
      std::array<Rc<MtlTextureView>,  16> textures;
      std::array<Rc<MtlSamplerState>, 16> samplers;
      struct CbvBinding {
        MtlBufferSlice slice;
        MtlDeviceSize  rangeOffset = 0;
      };
      std::array<CbvBinding, 8> cbvs;
      std::array<uint8_t, 4096> pushData;
      uint32_t pushDirtyHi = 0;
      uint32_t pushExtent = 0;
      uint64_t pushGpuAddress = 0u;
      uint32_t dirtyTextures = ~0u;
      uint32_t dirtySamplers = ~0u;
      uint32_t dirtyCbvs     = ~0u;
      uint64_t abGpuAddress = 0u;
      std::vector<uint64_t> abShadowWords;
      uint64_t abFnId = 0u;
      uint64_t tableFnId = 0u;   // the shader whose texture kinds the unbound table slots hold
      uint8_t abActive = 0u;
      uint8_t ffTex3DSlots = 0u; // the FF FS's t3d slots (16-23) may hold a texture: reset them for any other shader
    };

    struct ArgTableShadow {
      std::array<uint64_t, 31> bufferGpuAddress = { };
      std::array<uint32_t, 31> bufferStride = { };   // 0: bound without one
      std::array<uint64_t, kTableTextures> textureId = { };
      std::array<uint64_t, 16> samplerId = { };
    };

    struct ArgTablePair {
      std::array<WmtArgTable, 2>    table;
      std::array<ArgTableShadow, 2> shadow;
      uint64_t serial = 0u;
    };

    struct VertexStream {
      MtlBufferSlice slice;
      uint32_t stride = 0;
    };

    struct BlitArgTable {
      WmtArgTable table;
      uint64_t serial = 0u;
    };

    // Attachment load/store optimization: one aspect of the pass's targets
    // (color 0-3, depth, stencil) and what was decided for it.
    struct AttSlot {
      attopt::SlotInput    in;
      attopt::SlotDecision d;
      bool                 used = false;
    };
    static constexpr uint32_t kAttDepth = 4u, kAttStencil = 5u;

    bool attachResolve(const Rc<MtlTexture>& dst, const Rc<MtlTexture>& src);
    bool attachDepthResolve(const Rc<MtlTexture>& dst, const Rc<MtlTexture>& src,
                            const MtlResolveRegion& region, uint8_t depthFilter);
    bool passTargetsMatch(const MtlExtent3D& extent) const;

    // A copyTexture of a pass's resolveDs, recorded right after the pass. No dst: none.
    struct HeldCopy {
      Rc<MtlTexture>       dst;
      MtlSubresourceLayers dstSub = { }, srcSub = { };
      MtlOrigin            dstOff = { }, srcOff = { };
      MtlSize              extent = { };
    };

    // A part-surface depth/stencil clear not drawn yet (deferRectClears).
    struct RectClear {
      WMTViewport    vp;
      WMTScissorRect sc;
      uint32_t       stencil;
      float          depth;
      bool           clearDepth, clearStencil;
    };

    struct PendingPass {
      MtlRenderTargets targets;
      std::vector<RectClear> rectClears;   // after the full clears above, before the pass's first draw
      bool active = false;
      bool pending = false;
      std::array<bool, 4> clearColor = { };
      std::array<MtlClearValue, 4> clearValues = { };
      bool clearDepth = false, clearStencil = false;
      float depthClear = 1.f; uint32_t stencilClear = 0;
      obj_handle_t encoder = 0;
      uint64_t encodedDraws = 0;
      bool     dsUsed = false;   // a draw tested or wrote depth or stencil, wrote depth from the
                                 // pixel shader, or counted an occlusion query (dropUnusedDepthAttachment)
      bool     dsSampled = false;       // a draw in this pass sampled the depth-stencil image
      bool     dsClearedInPass = false; // an in-pass partial clear wrote a ShaderRead depth-stencil
      // m_attOpt only: the encoder is created when the pass ends (or its
      // commands must be encoded before), once its load/store actions are known.
      std::array<AttSlot, 6> att = { };
      std::array<Rc<MtlTexture>, 4> resolveTo = { };  // MSAA color resolves folded into the store
      // The MSAA depth-stencil resolve folded into the store (foldDepthResolve). The pass is sealed
      // from then on: another resolve may still fold, but no draw or clear may join it, since the
      // store resolves the depth-stencil as the pass leaves it.
      Rc<MtlTexture> resolveDs;
      uint8_t  resolveDsFilter = 0u;
      HeldCopy resolveDsCopy;
      uint64_t epoch = 0u;         // m_attEpoch when the pass started: its number, never 0 once active
      bool     queried = false;    // a query began, ended or was stamped in the pass
      bool     synced  = false;    // a fence, an event or a barrier was recorded in it
      std::array<uint32_t, 2> sampledSlots = { };  // MSAA pass: texture slots its draws' shaders read, per stage
      uint8_t  writtenMask = 0u;   // aspects (AttSlot index bits) a draw may have written
      bool     discardDs = false;  // the depth-stencil is discarded right after the pass
      uint8_t  discardMask = 0u;   // aspects (AttSlot index bits) a full clear overwrites right after the pass
      // D9MT_PROFILE: m_split's causes when the pass started (splitCheck), and the part-surface
      // depth/stencil clears of these targets, inside the pass or not, no later draw has sampled
      uint32_t openCauses = 0u, clearsIn = 0u, clearsOut = 0u;
      rstats::CopySpan openCopies;   // D9MT_PROFILE: the buffer copies before the pass
    };

    Rc<MtlDeviceImpl>  m_device;

    /* Bound wherever nothing is (Metal API validation asserts on a slot a function
     * declares and the table never set, e.g. the FF ubershader's null stream, its
     * vertex-blend buffer and its cube textures): a zeroed buffer, a 1x1 2D and a
     * 1x1 cube texture, a default sampler. Written into every argument table once at
     * creation and wherever a slot is unbound, so the table never holds 0. */
    Rc<MtlBuffer>       m_nullBuffer;
    Rc<MtlTexture>      m_nullImage2D, m_nullImageCube, m_nullImage3D;
    Rc<MtlTextureView>  m_nullView2D, m_nullViewCube, m_nullView3D;
    Rc<MtlSamplerState> m_nullSampler;
    uint64_t            m_nullAddress = 0u, m_null2DId = 0u, m_nullCubeId = 0u, m_null3DId = 0u, m_nullSamplerId = 0u;

    WmtCommandBuffer   m_cmdbuf;
    PendingPass        m_pass;
    // The app profile's keepPassOverClearVisit (C2): while m_pass stays open, the targets bound
    // after it, with the clears folded into them and no draw yet. Back on m_pass's targets, a
    // visit that would be a skipped pass leaves m_pass open (resolveVisit); anything else ends
    // m_pass first, and closePass turns the visit into the pending pass it would have been.
    PendingPass        m_visit;
    bool               m_visitPending  = false;
    uint32_t           m_visitFeedback = 0u;
    uint32_t           m_passFeedbackLoop = 0u;

    /* deferRectClears: the part-surface clears of a depth-stencil whose pass or visit drew nothing.
     * Memory doesn't hold them yet. They become the first draws of the next pass on that view, or a
     * pass of their own before a draw that samples the image or any other reader (attRead). */
    static constexpr size_t kMaxRectClears = 32u;
    Rc<MtlTextureView>     m_heldView;
    std::vector<RectClear> m_heldClears;
    bool                   m_heldBound = false;   // m_heldView's image may be bound for sampling (drawReads)

    // A whole-surface colour copy between images of one size and format. via: the resolve image an
    // MSAA source goes through on its way to dst, or null.
    struct ColorCopy {
      Rc<MtlTexture> dst, src, via;
    };
    /* skipUnreadCopy: a copy of the open pass's colour target, not made yet. Held only while that pass
     * stays open and nothing has drawn over the source since: the next draw settles it
     * (settleHeldCopy), and whatever ends the pass makes it first (closePass). */
    ColorCopy          m_heldCopy;
    bool               m_makingCopy = false;   // inside makeCopy
    /* The last settled copy, until something reads or overwrites its destination: that tells whether
     * the copy was needed. src is null if it was made. */
    struct UnreadCopy {
      ColorCopy copy;
      uint32_t  unread  = 0u;      // copies to copy.dst in a row that a draw settled and nothing read
      bool      waiting = false;
      bool      bound   = false;   // copy.dst may be bound for sampling (drawReads)
    };
    static constexpr uint32_t kUnreadCopies = 8u;
    UnreadCopy         m_unread;

    CmdChunk           m_cmdChunk;

    bool m_frameBoundaryFlush = false;

    // Pool grows on demand: a fixed ring of 3 forced CPU/GPU lockstep at
    // ~12 command buffers per frame (recording buffer N waited for N-3).
    static constexpr uint32_t kMaxAllocators = 32u;
    std::vector<WmtAllocator> m_allocators;
    std::vector<uint64_t>     m_allocatorSerial;
    uint32_t     m_allocatorCursor = 0u;
    uint32_t     m_allocatorSlot = 0u;
    obj_handle_t m_allocator    = 0u;

    std::vector<ArgTablePair> m_argTables;
    uint32_t                 m_argTableCursor = 0u;

    uint64_t     m_lastStampSerial = ~0ull;
    Rc<RenderPsoCache::Entry> m_lastEncodedPso;
    // D9MT_ASYNC_SKIP=1: drop draws whose shaders/PSO are still compiling
    // instead of waiting (no stalls, but objects pop in a few frames late).
    // Needs compile workers, or nothing would ever finish.
    bool         m_asyncSkip = false;
    // d9mt.pipelineWaitBudgetMs / D9MT_PSO_WAIT_MS > 0: wait for such
    // shaders/PSOs at most what is left of the frame's budget, then drop the
    // draws like m_asyncSkip. Off by default (wait as long as it takes).
    MtlCompileWaitBudget m_waitBudget;
    Rc<MtlCompileTask> m_lastBoosted[2];
    void boostPendingShaders();
    bool         m_dynValid        = false;
    MtlViewport  m_lastViewport    = {};
    MtlRect      m_lastScissor     = {};
    obj_handle_t m_lastDsso        = 0u;
    uint32_t     m_lastStencilRef  = 0u;
    MtlColor4    m_lastBlendColor  = {};
    uint64_t     m_lastCullMode    = 0u;
    uint64_t     m_lastWinding     = 0u;
    MtlDepthBias m_lastDepthBias   = {};

    uint64_t s_diagVbStale  = 0u;
    uint64_t s_diagCbvStale = 0u;
    uint32_t                 m_currentArgTable = 0u;
    bool                     m_argTablesBound = false;

    uint32_t           m_dirty = DirtyEverything;

    Rc<MtlShaderFunction> m_vs, m_fs;
    std::vector<MtlVertexAttr>   m_vertexAttrs;
    std::vector<MtlVertexLayout> m_vertexLayouts;
    MtlPrimitiveTopology m_topology = { };
    std::array<MtlBlendMode, 4> m_blend = { };
    MtlMultisampleState m_msaa = { };
    MtlRasterizerState  m_rasterizer = { };
    MtlDepthStencilState m_depthStencil = { };
    MtlViewport m_viewport = { };
    MtlColor4   m_blendColor = { };
    uint32_t    m_stencilRef = 0;
    MtlDepthBias m_depthBias = { };

    std::array<StageBindings, 2> m_bindings;
    std::array<VertexStream, 16> m_vertexStreams;
    uint32_t                     m_dirtyVertexStreams = ~0u;
    // dynamicVertexStride: per stream, the bytes the vertex layout reads per vertex (0: none, or
    // not per vertex). All 0 with the field off.
    std::array<uint32_t, 16>     m_perVertexSize = { };
    bool                         m_dynamicStride = false;
    // The stride a stream is bound with, or 0 if the PSO's vertex descriptor has it. The PSO key
    // and the bind both come from this, so a slot is bound the way the pipeline declares it.
    uint32_t dynamicStride(uint32_t stream) const {
      return psoDynamicStride(m_perVertexSize[stream], m_vertexStreams[stream].stride);
    }
    // #61: how far draws may fetch from the bound streams; recomputed when a stream or the
    // layout changes (updateDrawLimits), applied by draw() and drawIndexed().
    drawbounds::Limits           m_drawLimits;
    bool                         m_drawLimitsDirty = true;
    MtlBufferSlice m_indexBuffer;
    MtlIndexType   m_indexType = { };

    RenderPsoCache m_psoCache;

    std::vector<Rc<MtlResource>> m_keepAlive;

    // Releases recorded for the open command buffer; handed to the tracker at submit.
    std::unique_ptr<RetireBatch> m_retire;
    RetireBatch& retireBatch() {
      if (unlikely(m_retire == nullptr))
        m_retire = std::make_unique<RetireBatch>();
      return *m_retire;
    }

    uint64_t m_currentSerial = 0;

    // GPU canary (D9MT_GPU_CANARY, on by default): an encoder of the command buffers armCanary
    // picks fills their serial's 8-byte slot in a shared buffer. A sampled command buffer whose
    // serial completed with its slot still empty was discarded by the GPU. After a GPU page fault
    // that is always true of the command buffers queued after it ("innocent victims", several
    // per fault), and of the faulting one itself if the fault came before the fill ran (no
    // barrier orders the fill after the command buffer's other work: one would keep the next
    // command buffer from overlapping with this one). Logged as D9MT-GPU-LOST in wine.log; the
    // bridge's commit feedback logs the commit's own error there as D9MT-GPU-ERROR.
    static constexpr uint32_t kCanarySlots = 512u;
    static constexpr uint64_t kCanaryFilled = 0xa5a5a5a5a5a5a5a5ull;
    // a present copy carries the canary; a command buffer that presents otherwise (a scaled
    // blit, MetalFX) gets a canary encoder of its own every time; one that doesn't present gets
    // one on every 4th, and only once CanaryGate allows it (mtl_canary_gate.h)
    static constexpr uint32_t kCanaryEvery = 4u;
    struct CanarySlot {
      uint64_t    serial = 0u;  // armed for this serial, 0 = not armed
      uint32_t    frame  = 0u;
      const char* reason = nullptr;
      uint64_t    offset = 0u;  // in the canary buffer (the test fault's is elsewhere)
    };
    WmtBuffer   m_canaryBuffer;
    uint64_t*   m_canaryCpu     = nullptr;
    std::array<CanarySlot, kCanarySlots> m_canarySlots = { };
    uint64_t    m_canaryChecked = 0u;  // serials up to here are checked
    uint64_t    m_canaryLost    = 0u;
    uint64_t    m_canaryLostUnlogged = 0u;  // after the first 20: counted for the 10 s summary
    std::chrono::steady_clock::time_point m_canaryLostAt = { };
    // Unused: nothing armed yet; Armed: armed, no mark seen yet; On: a mark arrived (logged);
    // Failed: no buffer, or no mark in 64 command buffers (logged, no canary any more)
    enum class CanaryState : uint8_t { Unused, Armed, On, Failed };
    CanaryState m_canaryState   = CanaryState::Unused;
    uint64_t    m_canaryArmed   = 0u;  // D9MT_GPU_CANARY_TEST_FAULT's count
    uint32_t    m_canaryOwn     = 0u;  // command buffers that could have had an encoder of their own
    CanaryGate  m_canaryGate;          // when the last canary of any kind was armed
    bool        m_cmdbufPresents = false;  // the command buffer being recorded presents (synchronizeWsi)
    const char* m_submitReason  = nullptr;

    static constexpr uint32_t kVisSlots = 65536u;
    WmtBuffer m_visBuffer;
    void*     m_visCpu   = nullptr;
    uint64_t  m_visSlot  = 0u;
    // Metal counts into one offset at a time and the mode is per-encoder.
    // Every change of the active query set starts a new segment slot that
    // all active queries own, so overlapping queries each see every sample
    // drawn while they were active. The segment is re-armed on each new
    // render encoder.
    std::vector<Rc<MtlQuery>> m_activeOcclusion;
    uint64_t  m_visSegment = 0u;
    bool      m_lastDepthClamp = false;
    bool      m_lastFillLines  = false;

    Rc<MtlShaderFunction>      m_blitVs, m_blitFs;
    Rc<MtlShaderFunction>      m_fillFs;
    Rc<MtlShaderFunction>      m_depthClearVs;
    std::array<Rc<MtlSamplerState>, 2> m_blitSamplers;
    bool                       m_blitInitFailed = false;
    std::vector<BlitArgTable>  m_blitArgTables;
    uint32_t                   m_blitArgCursor = 0u;

    struct OverlayPipeline {
      bool attempted = false;
      uint32_t build = 0;
      WmtRenderPso pipeline;
      Rc<MtlTextureImpl> atlas;
    };
    std::unordered_map<uint32_t, OverlayPipeline> m_overlayPipelines;
    struct OverlayTiming : WMTOverlayTiming {
      bool discontinuity = false;
      ~OverlayTiming() { if (storage) NSObject_release(storage); }
    };
    OverlayTiming m_overlayTiming = {};
    void endTimedFrame(bool whole);
    bool m_countDrawArgs = false;

    // Metal has no fan primitive: one shared index buffer holds the fan
    // pattern, and a fan of N vertices consumes its first 3*(N-2) indices.
    static constexpr uint32_t  kFanMaxVerts = 16386u;
    Rc<MtlBuffer>              m_fanIndices;
    bool ensureFanIndices();

    void drawOverlay(const MtlAcquiredDrawable&, overlay::Display&, uint64_t) override;
    void commitSceneScale();
    struct FxSlot : MtlResource {
      uint64_t serial = 0;
      WmtAllocator allocator;
      WmtRef<struct FxScalerTag> scaler;
      Rc<MtlTextureView> output;
    };
    WMTFXStatus encodeUpscale(fx::Pool<Rc<FxSlot>>& pool, const Rc<MtlTexture>& src,
                              const Rc<MtlTextureView>& dstView, MtlRect fit,
                              bool framebufferOnly, bool direct);
    bool blitTextureViewImpl(const Rc<MtlTextureView>& dst, const MtlOffset3D dstBox[2],
                             const Rc<MtlTextureView>& src, const MtlOffset3D srcBox[2],
                             MtlSamplerFilter filter, bool clearBars, bool overwriteDst);
    void upscaleTexture(const Rc<MtlTextureView>& src, const Rc<MtlTextureView>& dst, float scale, const char* trigger) override;
    WMTFXStatus presentUpscale(const MtlAcquiredDrawable& dst, const Rc<MtlTexture>& src, MtlRect fit) override;
    fx::Pool<Rc<FxSlot>> m_fx;
    fx::Pool<Rc<FxSlot>> m_fxScene;
    obj_handle_t m_fxPrefix = 0;
    uint32_t m_fxLogged = 0;
    std::array<bool, 2> m_fxRejected = {};
    Rc<FxSlot> createFxSlot(fx::Pool<Rc<FxSlot>>& pool, const Rc<FxSlot>& first, obj_handle_t directOutput);
    void logFx(WMTFXStatus status);
    void clearDepthStencilRect(const Rc<MtlTextureView>& view, MtlOrigin offset,
                               MtlSize extent, MtlAspectMask aspects, MtlClearValue value);
    // The app profile's inpassClear (#129): a part-surface depth/stencil clear of the open pass's
    // own depth-stencil drawn inside it. False: not eligible, nothing recorded.
    bool clearDepthStencilInPass(const Rc<MtlTextureView>& view, const WMTViewport& vp,
                                 const WMTScissorRect& sc, bool clearDepth, bool clearStencil,
                                 uint32_t stencilRef, float depth);
    bool rejectInpassClear(rstats::InpassReject why);
    uint32_t noteClear(const MtlTextureView* view, bool ds, bool rect);   // D9MT_PROFILE: counts and returns its shape
    void noteSampledClears();
    void resolveDepthStencil(const Rc<MtlTexture>& dst, const Rc<MtlTexture>& src,
                             const MtlResolveRegion& region, const MtlFormatInfo* fi,
                             MtlResolveMode depthMode);

    void ensureCommandBuffer();
    obj_handle_t newRenderEncoder(obj_handle_t cmdbuf, WMTRenderPassInfo* info);
    void materializePass();
    void flushPendingClears();
    // `cause`: what ends it, for D9MT_PROFILE's counters only.
    void closePass(rstats::Cause cause = rstats::Cause::None);
    void flushCmdChunk();

    // Attachment load/store optimization (mtl_attachment_opt.h). Off with
    // D9MT_NO_ATTACHMENT_OPT=1 / d9mt.attachmentOpt = False.
    bool         m_attOpt = false;
    bool         m_deferRectClears = false;    // the app profile's deferRectClears, with inpassClear and the attachment optimization
    bool         m_skipUnreadCopy = false;     // the app profile's skipUnreadCopy; off for good after a late read (readUnreadCopy)
    bool         m_inpassClear = false;   // the app profile's inpassClear
    bool         m_keepPassOverVisit = false;  // the app profile's keepPassOverClearVisit, with the attachment optimization
    bool         m_foldDepthResolve = false;   // the app profile's foldDepthResolve, with the attachment optimization
    bool         m_dropUnusedDs = false;       // the app profile's dropUnusedDepthAttachment, with the attachment optimization
    uint64_t     m_attEpoch = 0u;
    uint8_t      m_attWriteMask = 0u;   // aspects the current blend/depth-stencil state writes
    uint32_t     m_attTraceBudget = 0u;
    bool         m_attTraceOn = false;
    uint32_t     m_attFrame = 1u;       // 1-based frame counter for the read hint (attopt::readRecently)
    uint32_t     m_apiTag = 0u;         // D9MT_PROFILE: rstore::Api of the commands being recorded
    // dryRun: decide the load and store actions of a pass with no draws and nothing recorded
    // (a visit), create no encoder and restore nothing; true when it would need a pass.
    bool         createPassEncoder(bool early, bool dryRun = false);
    bool         resolveVisit();
    // A pending visit becomes the pending pass it would have been: the open pass ends first.
    void         realizeVisit();
    bool         drawSamplesImage(const MtlTexture* img) const;
    __attribute__((noinline, cold)) void closeIfDrawingSamplesDs();
    bool         foldClear(PendingPass& p, const Rc<MtlTextureView>& view, MtlAspectMask clear,
                           const MtlClearValue& value);
    uint32_t     m_visitCauses = 0u;   // D9MT_PROFILE: the clears folded into the visit (m_split's once it is realized)
    void         attApplyAfter();
    uint8_t      attComputeWriteMask() const;
    bool         attSampled(const MtlTexture* img) const;
    bool         passSampled(const MtlTexture* img) const;
    uint32_t     shaderTextureSlots(const MtlShaderFunction& fn, uint32_t stage) const;
    // `why`: the operation that needs memory to hold the contents, for the
    // RESTORE attribution. `aspects`: the aspects it reads (sampling a
    // depth-stencil image reads depth only).
    void         attBindSampled(const MtlTextureView* view);
    void         attRestore(MtlTextureImpl* img, rstore::Reason why, MtlAspectMask aspects);
    void         attRead(const MtlTexture* img, rstore::Reason why,
                         MtlAspectMask aspects = MtlAspectColor | MtlAspectDepth | MtlAspectStencil);
    void         attWrite(const MtlTexture* img, rstore::Reason why);
    void         attOverwrite(const MtlTexture* img);
    void         keepRectClear(std::vector<RectClear>& list, const RectClear& c);
    void         dropRectClears(std::vector<RectClear>& list, bool depth, bool stencil);
    bool         dsHolds(const PendingPass& p, uint32_t slot, float depth, uint32_t stencil) const;
    bool         canHoldRectClears(const PendingPass& p) const;
    void         holdRectClears(PendingPass& p);
    void         takeHeldClears();
    void         flushHeldClears();
    void         dropHeldClears();
    void         splitRectClears();
    void         drawPendingRectClears();
    void         drawRectClear(const RectClear& c, obj_handle_t pso);
    obj_handle_t rectClearPso(const MtlRenderTargets& targets);
    obj_handle_t rectClearState(bool clearDepth, bool clearStencil);
    bool         drawReads(const MtlTexture* img, bool& bound) const;
    bool         holdCopy(const Rc<MtlTexture>& dst, const Rc<MtlTexture>& src);
    void         makeCopy(const ColorCopy& c);
    void         flushHeldCopy();
    void         settleHeldCopy();
    void         waitForShaders();
    void         noteCopyOverwritten(const MtlTexture* img);
    void         readUnreadCopy();
    void         dropReleased();
    bool         chunkHasNoWork() const;

    // D9MT_PROFILE: render-thread totals, published at endFrame (mtl_render_stats.h).
    uint64_t     m_rs[rstats::Count] = { };

    // D9MT_PROFILE: pass splits (rstats::Splits) and their causes.
    rstats::SplitWatch m_split;
    rstats::PassId splitPassId() const;
    void         splitNoteClosed(rstats::Cause cause);
    void         splitCheck(uint64_t loadBytes);
    // Whether a buffer copy recorded now can run before the open pass (copyBuffer, and the COPY
    // line). Adds to or takes from cls what only the back end knows.
    rstats::CopyVerdict judgeCopy(const MtlAllocation* dst, const MtlAllocation* src, uint32_t& cls) const;
    // Where a draw's stream (updateDrawLimits), index or constant buffer address is taken, at the
    // latest its first use in the pass; and where a copy is encoded. All other writes end the pass.
    void         noteBufferRead(const Rc<MtlAllocation>& storage) const {
      if (storage != nullptr)
        storage->readPass = m_pass.epoch;
    }
    void         noteBufferWrite(const Rc<MtlAllocation>& storage) const {
      if (storage != nullptr)
        storage->writePass = m_pass.epoch;
    }

    void prepareDirectEncode(uint32_t passCloseCounter, rstats::Cause cause);

    void appendTableAddress(ArgTableShadow& shadow, obj_handle_t table, uint64_t gpuAddress, uint32_t index,
                            uint32_t stride = 0u);
    void appendTableTexture(ArgTableShadow& shadow, obj_handle_t table, uint64_t gpuResourceId, uint32_t index);
    void appendTableSampler(ArgTableShadow& shadow, obj_handle_t table, uint64_t gpuResourceId, uint32_t index);
    bool prepareDraw();
    bool resolvePso();
    bool emitPso(RenderPsoCache::Entry* pso);
    // Waits for PSOs still compiling and patches their SetPSO commands; must
    // run before m_cmdChunk is encoded or handed off.
    void resolvePsoPatches();
    // Turns a SetPSO and the draws after it (up to the next SetPSO) into
    // NOPs; returns the number of draws dropped.
    static uint32_t dropPsoBind(wmtcmd_mtl4_setpso* cmd);

    struct PsoPatch {
      wmtcmd_mtl4_setpso*       cmd;
      Rc<RenderPsoCache::Entry> pso;
    };
    std::vector<PsoPatch> m_psoPatches;

    struct PsoSnapshot {
      const void* vs = nullptr;
      const void* fs = nullptr;
      uint32_t colorFmt[4] = { };
      uint32_t layoutGen = 0u, strideGen = 0u, blendGen = 0u;
      uint32_t msaaPacked = 0u;
    };
    PsoSnapshot  m_psoMruKey[4] = { };
    Rc<RenderPsoCache::Entry> m_psoMruPso[4];
    uint32_t     m_psoMruCursor = 0u;
    uint32_t     m_layoutGen = 0u, m_strideGen = 0u, m_blendGen = 0u;
    // State changed since the last resolvePso (PsoGen* bits); its generation is interned there.
    enum : uint32_t { PsoGenBlend = 1u, PsoGenLayout = 2u, PsoGenStride = 4u };
    uint32_t     m_psoGenDirty = 0u;
    struct VertexLayoutState {
      std::vector<MtlVertexAttr>   attrs;
      std::vector<MtlVertexLayout> layouts;
    };
    PsoGenRing<std::array<MtlBlendMode, 4>, 8> m_blendGens;
    PsoGenRing<VertexLayoutState, 8>           m_layoutGens;
    PsoGenRing<std::array<uint32_t, 17>, 8>    m_strideGens;   // [16]: which are dynamic, and count as 0
    // Out of line and cold: resolvePso's MRU-hit path stays as it was.
    __attribute__((noinline, cold)) void internPsoGens();
    __attribute__((noinline)) void updateDrawLimits();
    ArgTablePair createArgumentTablePair() const;
    void initNullBindings(ArgTablePair& pair) const;
    /* The null texture for an unbound table slot: of the kind the shader declares there (#62),
     * else the fixed-function shader's (2D; cube for fragment slots 8-15, 3D for 16-23). */
    uint64_t nullTextureId(uint32_t stage, uint32_t slot, const MtlShaderFunction* fn = nullptr) const {
      const uint8_t kind = tableTextureKind(stage, slot, fn);
      return kind == 2u ? m_null3DId : kind == 1u ? m_nullCubeId : m_null2DId;
    }
    /* The kind a table slot's texture must have (#150), as nullTextureId picks the null texture:
     * the shader's declared one (texkind::k2D, kCube, k3D), else the fixed-function shader's. */
    uint8_t tableTextureKind(uint32_t stage, uint32_t slot, const MtlShaderFunction* fn) const {
      const uint8_t dim = fn != nullptr && slot < fn->textureDim.size()
        ? fn->textureDim[slot] : MtlShaderFunction::NoTextureDim;
      if (dim <= 2u)
        return dim;
      if (stage == 1u && slot >= kNull3DFirstSlot)
        return 2u;
      return stage == 1u && slot >= kNullCubeFirstSlot ? 1u : 0u;
    }
    void selectArgumentTablesForPass();
    void forgetTextures(ArgTablePair& pair) const;
    void bindArgumentTables();
    void flushVertexBuffers();
    void flushResources();
    void flushDynamicState();
    void submit(bool waitCompleted, rstats::Cause origin);
    // A2, commit != complete: commitRecorded() ends and commits the recorded command buffers
    // with no serial; submit() adds the serial and its bookkeeping; commitPrefix() begins the
    // next command buffer under the same serial (G1, carryOpenPass).
    // commitRecorded() returns false only at process detach, when the residency set couldn't be
    // committed (#63): nothing was committed, the device's submissions are abandoned, and the
    // caller leaves its submit path at once through abandonRecording(): no serial, no
    // retirement, no wait, no canary check.
    bool commitRecorded();
    void abandonRecording();
    void commitPrefix();
    void carryOpenPass();
    rstats::CarryOutcome judgeCarry();
    void completeCarry();
    static constexpr uint32_t kMaxCarriesPerSerial = 2u;
    bool     m_earlyCommit         = false;       // D9MT_EARLY_COMMIT (default on with attOpt)
    bool     m_earlyCommitAlways   = false;       // =always: no backlog gate (tests)
    static constexpr uint64_t kEarlyCommitMinBytes = 8ull << 20;
    uint32_t m_carries             = 0u;          // carries of the open serial
    bool     m_completePending     = false;       // a carried flush completes when its pass closes
    bool     m_frameEnding         = false;       // endFrame ran: the next submit is the frame's last
    uint64_t m_frameLastSerial     = 0u;          // that submit's serial (the backlog gate)
    bool     m_prefixWork          = false;       // the command buffer holds encoded work
    bool     m_serialPrefixCommitted = false;     // commitPrefix() ran for the open serial
    uint64_t canarySlot(const char* reason);
    void armCanary();
    void checkCanaries(uint64_t completed);

    void         ensureVisBuffer();
    void         armVisibility();
    void         newVisSegment();
    bool         removeActiveOcclusion(const MtlQuery* query);

    bool         ensureBlitPipeline();
    obj_handle_t selectBlitArgTable();

    // Metal 4 has no driver hazard tracking: a producer barrier on the
    // outgoing encoder orders its writes ahead of all later queue stages so
    // a subsequent encoder observes them. Metal waits for `afterStages` of
    // this encoder and of every earlier one on the queue (also in earlier
    // command buffers), and holds `beforeStages` of every later encoder.
    // An `afterStages` with Fragment also waits on Vertex (#64).
    void         emitProducerBarrier(obj_handle_t encoder, uint64_t afterStages,
                                     uint64_t beforeStages = uint64_t(WMTStageAll));
    // Its producer barrier, then ends and releases the encoder.
    void         endEncoder(obj_handle_t encoder, uint64_t afterStages);

    // Narrowed end-of-pass barrier (docs/gpu-4k.md, candidate 1): with the
    // attachment optimization, a draw pass ends with after Fragment before
    // Fragment|Blit|Dispatch, so the next pass's vertex work can run while
    // this pass's fragment work does. The one GPU-written input of a vertex
    // stage is a D3D9 vertex texture (vertex samplers); vertex and index
    // buffers come from the CPU or from copies, whose barriers hold every
    // stage. So an image such a pass rendered gets the current m_vtxEpoch
    // (MtlTextureImpl::vtxEpoch), every barrier after Fragment before Vertex
    // at the end of an encoder starts a new epoch (not the in-pass feedback
    // barrier: it orders later encoders only, not the pass's own later
    // draws), and a draw whose vertex stage has an image of the current
    // epoch bound gets a fence first (resolveVertexHazard).
    bool         m_vtxCheck      = false;  // look at the vertex-stage textures at the next draw
    uint64_t     m_vtxEpoch      = 1u;
    void         markVertexHazards();
    void         vertexFence(uint64_t beforeStages);
    void         resolveVertexHazard();

  };

}
