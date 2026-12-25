#pragma once

#include <cstdint>
#include <array>
#include <type_traits>
#include <vector>

#include "mtl_metalfx.h"
#include "mtl_types.h"
#include "mtl_resource.h"
#include "mtl_device.h"
#include "mtl_compile.h"

#include "../util/rc/util_rc.h"
#include "../util/rc/util_rc_ptr.h"
#include "../util/sync/sync_signal.h"

namespace dxvk {

  struct MtlAcquiredDrawable;

  class MtlShaderFunction : public RcObject {
  public:
    MtlShaderStage  stage = MtlShaderStage::Vertex;
    MtlObjectHandle library = MtlNullHandle;
    // Metal reserves "main"; hand-authored fixed-function shaders use
    // "ffVsMain"/"ffFsMain" instead.
    const char*     entryName = "main";

    std::array<int8_t, 8> cbvSlotMap = { { -1, -1, -1, -1, -1, -1, -1, -1 } };

    // A pixel shader that writes depth (oDepth, texdepth, texm3x2depth): a pass that draws with it
    // keeps its depth-stencil attachment (the app profile's dropUnusedDepthAttachment).
    bool writesDepth = false;

    enum class AbWordKind : uint8_t { Cbv = 0, Texture = 1, Sampler = 2 };
    struct AbWord {
      AbWordKind kind;
      uint8_t    reg;
      uint8_t    dim = 0u;   // a texture's: 0 2D, 1 cube, 2 3D (the null texture of an unbound one)
    };
    uint8_t             abTableIndex = 21u;
    std::vector<AbWord> abWords;
    // The kind of each argument-table texture slot the shader declares: 0 2D, 1 cube, 2 3D,
    // NoTextureDim when it declares none or has no reflection (the fixed-function shaders).
    // An unbound slot gets the null texture of its kind (#62).
    static constexpr uint8_t NoTextureDim = 0xFFu;
    std::array<uint8_t, 16> textureDim = { { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                             0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF } };

    // Set at creation for functions compiled asynchronously (never changed
    // afterwards); every other field is only valid once task->isDone().
    Rc<MtlCompileTask>  task;

    // State cache identity; set at creation, never changed (not copied
    // when functions share a library).
    MtlShaderStateId    stateId;

    // D3DSHADE_FLAT: the pixel shader's colour inputs are flat. Set at
    // creation, never changed. Not part of stateId: the state cache never
    // records a pipeline with a flat function (the session compiles it on
    // first use), so its records and file format are unchanged.
    bool                flat = false;

    // The fixed-function fragment shader (both variants): stage s's texture is bound at the
    // table slot of its kind, s (2D), 8+s (cube) or 16+s (3D), and the null texture of the
    // other two kinds at the others (#152). Set at creation, never changed.
    bool                ffStageTextures = false;

    // A D3D9 vertex shader with the constant depth bias in its IR (#163):
    // z += k * w from the VS depth-bias push block, plus the original
    // near/far planes as clip distances 6 and 7. The backend then sends the
    // hardware constant as 0 and sets the depth clip mode to clamp while
    // k != 0. Only valid once task->isDone(); false for the fixed-function
    // and blit shaders.
    bool                depthBiasHook = false;

    bool ready() const { return task == nullptr || task->isDone(); }
  };

  class MtlCommandBuffer : public RcObject { };

  enum class MtlQueryType : uint32_t { Occlusion, Timestamp };
  enum class MtlGpuQueryStatus : uint32_t { Invalid, Pending, Available, Failed };
  enum class MtlGpuEventStatus : uint32_t { Invalid, Pending, Signaled };

  union MtlQueryData {
    struct { uint64_t samplesPassed; } occlusion;
    struct { uint64_t time; }          timestamp;
  };

  class MtlQuery : public RcObject {
  public:
    MtlQueryType type = MtlQueryType::Occlusion;
    virtual MtlGpuQueryStatus getData(MtlQueryData& out);
    // Blocks until the submission holding the query's end has completed.
    virtual void waitData() { }
    // Its end is recorded in a submission that isn't submitted yet (G1: a poll on it may
    // have to complete a carried flush, docs/g1-early-commit.md §4.5).
    virtual bool unsubmitted() const { return false; }
  };

  class MtlEvent : public RcObject {
  public:
    virtual MtlGpuEventStatus test();
    virtual bool unsubmitted() const { return false; }
  };

  using MtlSignal = sync::Signal;
  class MtlLatencyTracker: public RcObject {
  public:
    bool needsAutoMarkers() const { return false; }
  };

  struct MtlRenderTargets {
    static constexpr uint32_t MaxColorTargets = 4;
    Rc<MtlTextureView> color[MaxColorTargets] = { };
    Rc<MtlTextureView> depthStencil           = { };
  };

  class MtlContext : public RcObject {

  public:

    explicit MtlContext(const Rc<MtlDevice>& device);
    virtual ~MtlContext();

    virtual void beginRecording();
    virtual void endFrame();
    /* deferrable: a heuristic flush nothing waits on. The backend may commit what was
     * recorded before the open pass and keep the pass open under the same submission
     * (docs/g1-early-commit.md); the next flush that isn't deferrable completes it.
     * origin: who asked, for D9MT_PROFILE's counters only. */
    virtual void flushCommandList(const char* reason, MtlSubmitStatus* status, bool deferrable = false,
                                  rstats::Cause origin = rstats::Cause::SubmitOther);
    virtual Rc<MtlCommandBuffer> beginExternalRendering();
    virtual void synchronizeWsi(MtlPresenterSync sync);
    virtual void beginLatencyTracking(const Rc<MtlLatencyTracker>&, uint64_t frameId);
    virtual void endLatencyTracking(const Rc<MtlLatencyTracker>&);

    virtual void bindShader(MtlShaderStage stage, Rc<MtlShaderFunction>&& fn);
    virtual void setFunctionConstants(MtlPipeline pipeline, uint32_t index, uint32_t count, const void* data);
    virtual void setVertexLayout(uint32_t nAttr, const struct MtlVertexAttr* attrs,
                         uint32_t nLayout, const struct MtlVertexLayout* layouts);
    virtual void setPrimitiveTopology(MtlPrimitiveTopology topology);
    virtual void setViewports(uint32_t n, const MtlViewport* viewports);
    virtual void setRasterizerState(const MtlRasterizerState& rs);
    virtual void setMultisampleState(const MtlMultisampleState& ms);
    virtual void setDepthStencilState(const MtlDepthStencilState& ds);
    virtual void setBlendMode(uint32_t rt, const MtlBlendMode& blend);
    virtual void setBlendColor(MtlColor4 color);
    virtual void setStencilReference(uint32_t reference);
    virtual void setDepthBias(MtlDepthBias bias);
    virtual void setDepthBounds(MtlDepthBounds bounds);

    virtual void bindVertexBuffer(uint32_t binding, MtlBufferSlice&& slice, uint32_t stride);
    virtual void bindVertexBufferRange(uint32_t binding, MtlDeviceSize offset, MtlDeviceSize length, uint32_t stride);
    virtual void bindIndexBuffer(MtlBufferSlice&& slice, MtlIndexType type);
    virtual void bindUniformBuffer(MtlStageMask stages, uint32_t slot, MtlBufferSlice&& slice);
    virtual void bindUniformBufferRange(MtlStageMask stages, uint32_t slot, MtlDeviceSize offset, MtlDeviceSize length);
    virtual void bindTexture(MtlStageMask stages, uint32_t slot, Rc<MtlTextureView>&& view);
    virtual void bindSampler(MtlStageMask stages, uint32_t slot, Rc<MtlSamplerState>&& sampler);
    virtual void pushData(MtlStageMask stages, uint32_t offset, uint32_t size, const void* data);

    virtual void bindRenderTargets(MtlRenderTargets&& targets, MtlFeedbackLoopMask feedbackLoop);
    virtual void emitGraphicsBarrier(MtlStageMask srcStages, MtlBarrierScope srcScope,
                             MtlStageMask dstStages, MtlBarrierScope dstScope);

    virtual void draw(uint32_t count, const MtlDrawArgs* args);
    virtual void drawIndexed(uint32_t count, const MtlDrawIndexedArgs* args);

    virtual void clearRenderTarget(const Rc<MtlTextureView>& view, MtlAspectMask clear,
                           MtlClearValue value, MtlAspectMask discard);
    virtual void clearImageView(const Rc<MtlTextureView>& view, MtlOrigin offset, MtlSize extent,
                        MtlAspectMask aspects, MtlClearValue value);

    virtual void copyTexture(const Rc<MtlTexture>& dst, MtlSubresourceLayers dstSub, MtlOrigin dstOff,
                     const Rc<MtlTexture>& src, MtlSubresourceLayers srcSub, MtlOrigin srcOff, MtlSize extent);
    // copyClass: rstats::CopyClass bits. They decide whether the copy may run before the open pass.
    virtual void copyBuffer(const Rc<MtlBuffer>& dst, MtlDeviceSize dstOff,
                    const Rc<MtlBuffer>& src, MtlDeviceSize srcOff, MtlDeviceSize bytes,
                    uint8_t copyClass = 0u);
    virtual void copyTextureToBuffer(const Rc<MtlBuffer>& dst, MtlDeviceSize off, MtlDeviceSize rowAlign,
                             MtlDeviceSize sliceAlign, MtlFormat format, const Rc<MtlTexture>& src,
                             MtlSubresourceLayers srcSub, MtlOrigin srcOff, MtlSize extent);
    virtual void copyBufferToTexture(const Rc<MtlTexture>& dst, MtlSubresourceLayers dstSub, MtlOrigin dstOff, MtlSize extent,
                             const Rc<MtlBuffer>& src, MtlDeviceSize off, MtlDeviceSize rowAlign,
                             MtlDeviceSize sliceAlign, MtlFormat format);
    virtual void resolveTexture(const Rc<MtlTexture>& dst, const Rc<MtlTexture>& src, MtlResolveRegion region,
                        MtlFormat format, MtlResolveMode color, MtlResolveMode stencil);
    virtual bool blitTextureView(const Rc<MtlTextureView>& dst, const MtlOffset3D dstBox[2],
                         const Rc<MtlTextureView>& src, const MtlOffset3D srcBox[2],
                         MtlSamplerFilter filter, bool clearBars = false);
    virtual void drawOverlay(const MtlAcquiredDrawable&, overlay::Display&, uint64_t) { }
    virtual void upscaleTexture(const Rc<MtlTextureView>& src, const Rc<MtlTextureView>& dst, float scale, const char* trigger);
    virtual WMTFXStatus presentUpscale(const MtlAcquiredDrawable& dst, const Rc<MtlTexture>& src, MtlRect fit);
    virtual void generateMipmaps(const Rc<MtlTextureView>& view, MtlSamplerFilter filter);
    virtual void transformImage(const Rc<MtlTexture>& image, MtlSubresourceRange range, MtlBarrierScope scope);

    virtual void initBuffer(const Rc<MtlBuffer>& buffer);
    virtual void initImage(const Rc<MtlTexture>& image);
    // The image's contents are no longer needed (D3D9 discard of the auto
    // depth-stencil at Present). A hint: a no-op where unsupported.
    virtual void discardImage(const Rc<MtlTexture>& image);
    // Takes back a discardImage of a depth-stencil the open pass still renders into: the pass stores
    // it again. A pass that already ended keeps what it decided.
    virtual void keepDepthStencil(const Rc<MtlTexture>& image);
    // Buffer binds resolve against the storage snapshot captured at record
    // time; a rename only reaches already-bound slices through this call's
    // CS-time refresh, so ordering here is what keeps renames from
    // retargeting draws already recorded against the old storage.
    virtual void invalidateBuffer(const Rc<MtlBuffer>& buffer, Rc<MtlAllocation>&& slice);
    virtual void uploadBuffer(const Rc<MtlBuffer>& dst, MtlDeviceSize dstOff,
                      const Rc<MtlBuffer>& staging, MtlDeviceSize srcOff, MtlDeviceSize size);
    virtual bool ensureTextureUsage(const Rc<MtlTexture>& image, MtlTextureUsage usage);

    virtual void beginQuery(const Rc<MtlQuery>& query);
    virtual void endQuery(const Rc<MtlQuery>& query);
    virtual void writeTimestamp(const Rc<MtlQuery>& query);

    virtual void signal(const Rc<MtlSignal>& signal, uint64_t value);
    virtual void signalGpuEvent(const Rc<MtlEvent>& event);

    virtual void track(Rc<MtlResource>&& resource);

    virtual void beginDebugLabel(const char* label);
    virtual void endDebugLabel();
    virtual void insertDebugLabel(const char* label);

    // D9MT_PROFILE: the D3D9 call the following commands come from
    // (rstore::Api), for the RESTORE attribution. A no-op where unsupported.
    virtual void setApiTag(uint32_t api);

    // D9MT_PROFILE: a CS chunk about to run, and the bytes it left unused.
    virtual void noteCsChunk(const rstats::CsTally& tally, size_t slack);

  private:

    Rc<MtlDevice> m_device;

  };

  struct MtlVertexAttr {
    uint32_t  location   = 0;
    uint32_t  binding    = 0;
    MtlFormat format     = MtlFormat::Invalid;
    uint32_t  offset     = 0;
  };

  struct MtlVertexLayout {
    uint32_t binding    = 0;
    uint32_t stride     = 0;
    bool     perInstance = false;
    // Explicit, so the struct has no padding bytes: setVertexLayout and the PSO MRU's layout
    // generations compare it as raw bytes, and "= {}" with default member initializers
    // doesn't zero implicit padding (equal layouts would compare unequal).
    uint8_t  padding[3] = { };
    uint32_t divisor    = 0;
  };

  static_assert(std::has_unique_object_representations_v<MtlVertexAttr>
             && std::has_unique_object_representations_v<MtlVertexLayout>,
    "MtlVertexAttr and MtlVertexLayout are compared as raw bytes: no padding");

}
