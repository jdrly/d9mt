#pragma once

#include "../mtl/mtl_device.h"
#include "../cs/dxvk_cs.h"

#include "d3d9_ds_discard.h"
#include "d3d9_flush_pacing.h"
#include "d3d9_draw_range.h"
#include "d3d9_include.h"
#include "d3d9_cursor.h"
#include "d3d9_format.h"
#include "d3d9_multithread.h"
#include "d3d9_adapter.h"
#include "d3d9_constant_buffer.h"
#include "d3d9_constant_copy.h"
#include "d3d9_constant_set.h"

#include "d3d9_state.h"

#include "d3d9_options.h"

#include "d3d9_fixed_function.h"
#include "d3d9_swvp_emu.h"
#include "d3d9_debug.h"
#include "d3d9_staging_stats.h"


#include <cstdint>
#include <memory>
#include <unordered_set>
#include "d3d9_bridge.h"

#include <vector>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>

#include "../util/util_fenced_pool.h"
#include "../util/util_flush.h"
#include "../util/util_lru.h"
#include "../util/util_unmap.h"
#include "../util/util_rt_sample.h"
#include "../util/sync/sync_signal.h"

namespace dxvk {

  class D3D9InterfaceEx;
  class D3D9SwapChainEx;
  class D3D9CommonTexture;
  class D3D9CommonBuffer;
  class D3D9CommonShader;
  class D3D9ShaderModuleSet;
  class D3D9Initializer;
  class D3D9Query;
  class D3D9StateBlock;
  class D3D9UserDefinedAnnotation;

  enum class D3D9DeviceDirtyFlag : uint32_t {
    Framebuffer,
    ClipPlanes,
    DepthStencilState,
    BlendState,
    RasterizerState,
    DepthBias,
    AlphaTestState,
    InputLayout,
    ViewportScissor,
    MultiSampleState,
    VertexBuffers,
    IndexBuffer,
    Fog,
    FFVertexData,
    FFVertexBlend,
    FFVertexShader,
    FFPixelShader,
    FFViewport,
    FFPixelData,
    SharedPixelShaderData,
    DepthBounds,
    PointScale,

    PushDataShared,
    PushDataVs,
    PushDataFfvs,
    PushDataVsDepthBias,
    PushDataFfps,

    SpecializationEntries,
  };

  using D3D9DeviceDirtyFlags = Flags<D3D9DeviceDirtyFlag>;

  enum class D3D9DeviceLostState {
    Ok = 0,
    Lost = 1,
    NotReset = 2,
  };

  struct D3D9DrawInfo {
    uint32_t vertexCount;
    uint32_t instanceCount;
  };

  struct D3D9BufferSlice {
    MtlBufferSlice slice = {};
    void*          mapPtr = nullptr;
  };

  struct D3D9TextureSlotTracking {

    uint32_t depth = 0;

    uint32_t drefClamp = 0;

    uint32_t textureType = 0;

    uint32_t projected = 0;

    uint32_t samplerStateDirty = 0;

    uint32_t fetch4SamplerState = 0;

    uint32_t fetch4 = 0;

    uint32_t textureDirty = 0;

    uint32_t rtUsage = 0;

    uint32_t dsUsage = 0;

    uint32_t unresolvableHazardRT = 0;

    uint32_t unresolvableHazardDS = 0;

    uint32_t hazardRT = 0;

    uint32_t hazardDS = 0;

    uint32_t bound = 0;

    uint32_t needsUpload = 0;

    uint32_t needsMipGen = 0;

    uint32_t ffpsTextures = 0u;
  };

  struct D3D9RTSlotTracking {

    uint8_t canBeSampled = 0;

    uint8_t hasAlphaSwizzle = 0;
  };

  struct D3D9VBSlotTracking {

    uint16_t bound = 0;

    uint16_t needsUpload = 0;

    uint16_t uploadPerDraw = 0;

    uint16_t instanced = 0;

    uint16_t directTracked = 0;  // bound buffer is DIRECT with use tracking
  };

  class D3D9DeviceEx final : public ComObjectClamp<IDirect3DDevice9Ex> {
    constexpr static uint32_t DefaultFrameLatency = 3;
    constexpr static uint32_t MaxFrameLatency     = 20;

    constexpr static uint32_t MinFlushIntervalUs = 750;
    constexpr static uint32_t IncFlushIntervalUs = 250;
    constexpr static uint32_t MaxPendingSubmits = 6;

    // The state cache's key validator (backend/mtl_pso_key.h,
    // kPsoLastVertexBuffer) assumes the null stream is binding MaxStreams.
    constexpr static uint32_t NullStreamIdx = caps::MaxStreams;

    constexpr static MtlDeviceSize StagingBufferSize = 4ull << 20;

    friend class D3D9SwapChainEx;
    friend struct D3D9WindowContext;
    friend class D3D9ConstantBuffer;
    friend class D3D9UserDefinedAnnotation;
    friend class DxvkD3D8Bridge;

    using CbvIndex = D3D9ShaderResourceMapping::CbvIndex;
  public:

    D3D9DeviceEx(
            D3D9InterfaceEx*       pParent,
            D3D9Adapter*           pAdapter,
            D3DDEVTYPE             DeviceType,
            HWND                   hFocusWindow,
            DWORD                  BehaviorFlags,
            Rc<MtlDevice>          dxvkDevice);

    ~D3D9DeviceEx();

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject);

    HRESULT STDMETHODCALLTYPE TestCooperativeLevel();

    UINT    STDMETHODCALLTYPE GetAvailableTextureMem();

    HRESULT STDMETHODCALLTYPE EvictManagedResources();

    HRESULT STDMETHODCALLTYPE GetDirect3D(IDirect3D9** ppD3D9);

    HRESULT STDMETHODCALLTYPE GetDeviceCaps(D3DCAPS9* pCaps);

    HRESULT STDMETHODCALLTYPE GetDisplayMode(UINT iSwapChain, D3DDISPLAYMODE* pMode);

    HRESULT STDMETHODCALLTYPE GetCreationParameters(D3DDEVICE_CREATION_PARAMETERS *pParameters);

    HRESULT STDMETHODCALLTYPE SetCursorProperties(
            UINT               XHotSpot,
            UINT               YHotSpot,
            IDirect3DSurface9* pCursorBitmap);

    void    STDMETHODCALLTYPE SetCursorPosition(int X, int Y, DWORD Flags);

    BOOL    STDMETHODCALLTYPE ShowCursor(BOOL bShow);

    HRESULT STDMETHODCALLTYPE CreateAdditionalSwapChain(
            D3DPRESENT_PARAMETERS* pPresentationParameters,
            IDirect3DSwapChain9**  ppSwapChain);

    HRESULT STDMETHODCALLTYPE GetSwapChain(UINT iSwapChain, IDirect3DSwapChain9** pSwapChain);

    UINT    STDMETHODCALLTYPE GetNumberOfSwapChains();

    HRESULT STDMETHODCALLTYPE Reset(D3DPRESENT_PARAMETERS* pPresentationParameters);

    HRESULT STDMETHODCALLTYPE Present(
      const RECT* pSourceRect,
      const RECT* pDestRect, HWND hDestWindowOverride,
      const RGNDATA* pDirtyRegion);

    HRESULT STDMETHODCALLTYPE GetBackBuffer(
      UINT iSwapChain,
      UINT iBackBuffer,
      D3DBACKBUFFER_TYPE Type,
      IDirect3DSurface9** ppBackBuffer);

    HRESULT STDMETHODCALLTYPE GetRasterStatus(UINT iSwapChain, D3DRASTER_STATUS* pRasterStatus);

    HRESULT STDMETHODCALLTYPE SetDialogBoxMode(BOOL bEnableDialogs);

    void    STDMETHODCALLTYPE SetGammaRamp(
      UINT iSwapChain,
      DWORD Flags,
      const D3DGAMMARAMP* pRamp);

    void    STDMETHODCALLTYPE GetGammaRamp(UINT iSwapChain, D3DGAMMARAMP* pRamp);

    HRESULT STDMETHODCALLTYPE CreateTexture(
            UINT                Width,
            UINT                Height,
            UINT                Levels,
            DWORD               Usage,
            D3DFORMAT           Format,
            D3DPOOL             Pool,
            IDirect3DTexture9** ppTexture,
            HANDLE*             pSharedHandle);

    HRESULT STDMETHODCALLTYPE CreateVolumeTexture(
            UINT                      Width,
            UINT                      Height,
            UINT                      Depth,
            UINT                      Levels,
            DWORD                     Usage,
            D3DFORMAT                 Format,
            D3DPOOL                   Pool,
            IDirect3DVolumeTexture9** ppVolumeTexture,
            HANDLE*                   pSharedHandle);

    HRESULT STDMETHODCALLTYPE CreateCubeTexture(
          UINT                      EdgeLength,
            UINT                    Levels,
            DWORD                   Usage,
            D3DFORMAT               Format,
            D3DPOOL                 Pool,
            IDirect3DCubeTexture9** ppCubeTexture,
            HANDLE*                 pSharedHandle);

    HRESULT STDMETHODCALLTYPE CreateVertexBuffer(
            UINT                     Length,
            DWORD                    Usage,
            DWORD                    FVF,
            D3DPOOL                  Pool,
            IDirect3DVertexBuffer9** ppVertexBuffer,
            HANDLE*                  pSharedHandle);

    HRESULT STDMETHODCALLTYPE CreateIndexBuffer(
            UINT                    Length,
            DWORD                   Usage,
            D3DFORMAT               Format,
            D3DPOOL                 Pool,
            IDirect3DIndexBuffer9** ppIndexBuffer,
            HANDLE*                 pSharedHandle);

    HRESULT STDMETHODCALLTYPE CreateRenderTarget(
            UINT                Width,
            UINT                Height,
            D3DFORMAT           Format,
            D3DMULTISAMPLE_TYPE MultiSample,
            DWORD               MultisampleQuality,
            BOOL                Lockable,
            IDirect3DSurface9** ppSurface,
            HANDLE*             pSharedHandle);

    HRESULT STDMETHODCALLTYPE CreateDepthStencilSurface(
            UINT                Width,
            UINT                Height,
            D3DFORMAT           Format,
            D3DMULTISAMPLE_TYPE MultiSample,
            DWORD               MultisampleQuality,
            BOOL                Discard,
            IDirect3DSurface9** ppSurface,
            HANDLE*             pSharedHandle);

    HRESULT STDMETHODCALLTYPE UpdateSurface(
            IDirect3DSurface9* pSourceSurface,
      const RECT*              pSourceRect,
            IDirect3DSurface9* pDestinationSurface,
      const POINT*             pDestPoint);

    HRESULT STDMETHODCALLTYPE UpdateTexture(
            IDirect3DBaseTexture9* pSourceTexture,
            IDirect3DBaseTexture9* pDestinationTexture);

    HRESULT STDMETHODCALLTYPE GetRenderTargetData(
            IDirect3DSurface9* pRenderTarget,
            IDirect3DSurface9* pDestSurface);

    HRESULT STDMETHODCALLTYPE GetFrontBufferData(UINT iSwapChain, IDirect3DSurface9* pDestSurface);

    HRESULT STDMETHODCALLTYPE StretchRect(
            IDirect3DSurface9*   pSourceSurface,
      const RECT*                pSourceRect,
            IDirect3DSurface9*   pDestSurface,
      const RECT*                pDestRect,
            D3DTEXTUREFILTERTYPE Filter);

    HRESULT STDMETHODCALLTYPE ColorFill(
            IDirect3DSurface9* pSurface,
      const RECT*              pRect,
            D3DCOLOR           Color);

    HRESULT STDMETHODCALLTYPE CreateOffscreenPlainSurface(
      UINT Width,
      UINT Height,
      D3DFORMAT Format,
      D3DPOOL Pool,
      IDirect3DSurface9** ppSurface,
      HANDLE* pSharedHandle);

    HRESULT STDMETHODCALLTYPE SetRenderTarget(
            DWORD              RenderTargetIndex,
            IDirect3DSurface9* pRenderTarget);

    HRESULT STDMETHODCALLTYPE GetRenderTarget(
            DWORD               RenderTargetIndex,
            IDirect3DSurface9** ppRenderTarget);

    HRESULT STDMETHODCALLTYPE SetDepthStencilSurface(IDirect3DSurface9* pNewZStencil);

    HRESULT STDMETHODCALLTYPE GetDepthStencilSurface(IDirect3DSurface9** ppZStencilSurface);

    HRESULT STDMETHODCALLTYPE BeginScene();

    HRESULT STDMETHODCALLTYPE EndScene();

    HRESULT STDMETHODCALLTYPE Clear(
            DWORD    Count,
      const D3DRECT* pRects,
            DWORD    Flags,
            D3DCOLOR Color,
            float    Z,
            DWORD    Stencil);

    HRESULT STDMETHODCALLTYPE SetTransform(D3DTRANSFORMSTATETYPE State, const D3DMATRIX* pMatrix);

    HRESULT STDMETHODCALLTYPE GetTransform(D3DTRANSFORMSTATETYPE State, D3DMATRIX* pMatrix);

    HRESULT STDMETHODCALLTYPE MultiplyTransform(D3DTRANSFORMSTATETYPE TransformState, const D3DMATRIX* pMatrix);

    HRESULT STDMETHODCALLTYPE SetViewport(const D3DVIEWPORT9* pViewport);

    HRESULT STDMETHODCALLTYPE GetViewport(D3DVIEWPORT9* pViewport);

    HRESULT STDMETHODCALLTYPE SetMaterial(const D3DMATERIAL9* pMaterial);

    HRESULT STDMETHODCALLTYPE GetMaterial(D3DMATERIAL9* pMaterial);

    HRESULT STDMETHODCALLTYPE SetLight(DWORD Index, const D3DLIGHT9* pLight);

    HRESULT STDMETHODCALLTYPE GetLight(DWORD Index, D3DLIGHT9* pLight);

    HRESULT STDMETHODCALLTYPE LightEnable(DWORD Index, BOOL Enable);

    HRESULT STDMETHODCALLTYPE GetLightEnable(DWORD Index, BOOL* pEnable);

    HRESULT STDMETHODCALLTYPE SetClipPlane(DWORD Index, const float* pPlane);

    HRESULT STDMETHODCALLTYPE GetClipPlane(DWORD Index, float* pPlane);

    HRESULT STDMETHODCALLTYPE SetRenderState(D3DRENDERSTATETYPE State, DWORD Value);

    HRESULT STDMETHODCALLTYPE GetRenderState(D3DRENDERSTATETYPE State, DWORD* pValue);

    HRESULT STDMETHODCALLTYPE CreateStateBlock(
            D3DSTATEBLOCKTYPE      Type,
            IDirect3DStateBlock9** ppSB);

    HRESULT STDMETHODCALLTYPE BeginStateBlock();

    HRESULT STDMETHODCALLTYPE EndStateBlock(IDirect3DStateBlock9** ppSB);

    HRESULT STDMETHODCALLTYPE SetClipStatus(const D3DCLIPSTATUS9* pClipStatus);

    HRESULT STDMETHODCALLTYPE GetClipStatus(D3DCLIPSTATUS9* pClipStatus);

    HRESULT STDMETHODCALLTYPE GetTexture(DWORD Stage, IDirect3DBaseTexture9** ppTexture);

    HRESULT STDMETHODCALLTYPE SetTexture(DWORD Stage, IDirect3DBaseTexture9* pTexture);

    HRESULT STDMETHODCALLTYPE GetTextureStageState(
            DWORD                    Stage,
            D3DTEXTURESTAGESTATETYPE Type,
            DWORD*                   pValue);

    HRESULT STDMETHODCALLTYPE SetTextureStageState(
            DWORD                    Stage,
            D3DTEXTURESTAGESTATETYPE Type,
            DWORD                    Value);

    HRESULT STDMETHODCALLTYPE GetSamplerState(
            DWORD               Sampler,
            D3DSAMPLERSTATETYPE Type,
            DWORD*              pValue);

    HRESULT STDMETHODCALLTYPE SetSamplerState(
            DWORD               Sampler,
            D3DSAMPLERSTATETYPE Type,
            DWORD               Value);

    HRESULT STDMETHODCALLTYPE ValidateDevice(DWORD* pNumPasses);

    HRESULT STDMETHODCALLTYPE SetPaletteEntries(UINT PaletteNumber, const PALETTEENTRY* pEntries);

    HRESULT STDMETHODCALLTYPE GetPaletteEntries(UINT PaletteNumber, PALETTEENTRY* pEntries);

    HRESULT STDMETHODCALLTYPE SetCurrentTexturePalette(UINT PaletteNumber);

    HRESULT STDMETHODCALLTYPE GetCurrentTexturePalette(UINT *PaletteNumber);

    HRESULT STDMETHODCALLTYPE SetScissorRect(const RECT* pRect);

    HRESULT STDMETHODCALLTYPE GetScissorRect(RECT* pRect);

    HRESULT STDMETHODCALLTYPE SetSoftwareVertexProcessing(BOOL bSoftware);

    BOOL    STDMETHODCALLTYPE GetSoftwareVertexProcessing();

    HRESULT STDMETHODCALLTYPE SetNPatchMode(float nSegments);

    float   STDMETHODCALLTYPE GetNPatchMode();

    HRESULT STDMETHODCALLTYPE DrawPrimitive(
            D3DPRIMITIVETYPE PrimitiveType,
            UINT             StartVertex,
            UINT             PrimitiveCount);

    HRESULT STDMETHODCALLTYPE DrawIndexedPrimitive(
            D3DPRIMITIVETYPE PrimitiveType,
            INT              BaseVertexIndex,
            UINT             MinVertexIndex,
            UINT             NumVertices,
            UINT             StartIndex,
            UINT             PrimitiveCount);

    HRESULT STDMETHODCALLTYPE DrawPrimitiveUP(
            D3DPRIMITIVETYPE PrimitiveType,
            UINT             PrimitiveCount,
      const void*            pVertexStreamZeroData,
            UINT             VertexStreamZeroStride);

    HRESULT STDMETHODCALLTYPE DrawIndexedPrimitiveUP(
            D3DPRIMITIVETYPE PrimitiveType,
            UINT             MinVertexIndex,
            UINT             NumVertices,
            UINT             PrimitiveCount,
      const void*            pIndexData,
            D3DFORMAT        IndexDataFormat,
      const void*            pVertexStreamZeroData,
            UINT             VertexStreamZeroStride);

    HRESULT STDMETHODCALLTYPE ProcessVertices(
            UINT                         SrcStartIndex,
            UINT                         DestIndex,
            UINT                         VertexCount,
            IDirect3DVertexBuffer9*      pDestBuffer,
            IDirect3DVertexDeclaration9* pVertexDecl,
            DWORD                        Flags);

    HRESULT STDMETHODCALLTYPE CreateVertexDeclaration(
      const D3DVERTEXELEMENT9*            pVertexElements,
            IDirect3DVertexDeclaration9** ppDecl);

    HRESULT STDMETHODCALLTYPE SetVertexDeclaration(IDirect3DVertexDeclaration9* pDecl);

    HRESULT STDMETHODCALLTYPE GetVertexDeclaration(IDirect3DVertexDeclaration9** ppDecl);

    HRESULT STDMETHODCALLTYPE SetFVF(DWORD FVF);

    HRESULT STDMETHODCALLTYPE GetFVF(DWORD* pFVF);

    HRESULT STDMETHODCALLTYPE CreateVertexShader(
      const DWORD*                   pFunction,
            IDirect3DVertexShader9** ppShader);

    HRESULT STDMETHODCALLTYPE SetVertexShader(IDirect3DVertexShader9* pShader);

    HRESULT STDMETHODCALLTYPE GetVertexShader(IDirect3DVertexShader9** ppShader);

    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantF(
            UINT   StartRegister,
      const float* pConstantData,
            UINT   Vector4fCount);

    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantF(
            UINT   StartRegister,
            float* pConstantData,
            UINT   Vector4fCount);

    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantI(
            UINT StartRegister,
      const int* pConstantData,
            UINT Vector4iCount);

    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantI(
            UINT StartRegister,
            int* pConstantData,
            UINT Vector4iCount);

    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantB(
            UINT  StartRegister,
      const BOOL* pConstantData,
            UINT  BoolCount);

    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantB(
            UINT  StartRegister,
            BOOL* pConstantData,
            UINT  BoolCount);

    HRESULT STDMETHODCALLTYPE SetStreamSource(
            UINT                    StreamNumber,
            IDirect3DVertexBuffer9* pStreamData,
            UINT                    OffsetInBytes,
            UINT                    Stride);

    HRESULT STDMETHODCALLTYPE GetStreamSource(
            UINT                     StreamNumber,
            IDirect3DVertexBuffer9** ppStreamData,
            UINT*                    pOffsetInBytes,
            UINT*                    pStride);

    HRESULT STDMETHODCALLTYPE SetStreamSourceFreq(UINT StreamNumber, UINT Setting);

    HRESULT STDMETHODCALLTYPE GetStreamSourceFreq(UINT StreamNumber, UINT* pSetting);

    HRESULT STDMETHODCALLTYPE SetIndices(IDirect3DIndexBuffer9* pIndexData);

    HRESULT STDMETHODCALLTYPE GetIndices(IDirect3DIndexBuffer9** ppIndexData);

    HRESULT STDMETHODCALLTYPE CreatePixelShader(
      const DWORD*                  pFunction,
            IDirect3DPixelShader9** ppShader);

    HRESULT STDMETHODCALLTYPE SetPixelShader(IDirect3DPixelShader9* pShader);

    HRESULT STDMETHODCALLTYPE GetPixelShader(IDirect3DPixelShader9** ppShader);

    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantF(
            UINT   StartRegister,
      const float* pConstantData,
            UINT   Vector4fCount);

    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantF(
            UINT   StartRegister,
            float* pConstantData,
            UINT   Vector4fCount);

    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantI(
            UINT StartRegister,
      const int* pConstantData,
            UINT Vector4iCount);

    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantI(
            UINT StartRegister,
            int* pConstantData,
            UINT Vector4iCount);

    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantB(
            UINT  StartRegister,
      const BOOL* pConstantData,
            UINT  BoolCount);

    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantB(
            UINT  StartRegister,
            BOOL* pConstantData,
            UINT  BoolCount);

    HRESULT STDMETHODCALLTYPE DrawRectPatch(
            UINT               Handle,
      const float*             pNumSegs,
      const D3DRECTPATCH_INFO* pRectPatchInfo);

    HRESULT STDMETHODCALLTYPE DrawTriPatch(
            UINT              Handle,
      const float*            pNumSegs,
      const D3DTRIPATCH_INFO* pTriPatchInfo);

    HRESULT STDMETHODCALLTYPE DeletePatch(UINT Handle);

    HRESULT STDMETHODCALLTYPE CreateQuery(D3DQUERYTYPE Type, IDirect3DQuery9** ppQuery);


    HRESULT STDMETHODCALLTYPE SetConvolutionMonoKernel(
            UINT   width,
            UINT   height,
            float* rows,
            float* columns);

    HRESULT STDMETHODCALLTYPE ComposeRects(
            IDirect3DSurface9*      pSrc,
            IDirect3DSurface9*      pDst,
            IDirect3DVertexBuffer9* pSrcRectDescs,
            UINT                    NumRects,
            IDirect3DVertexBuffer9* pDstRectDescs,
            D3DCOMPOSERECTSOP       Operation,
            int                     Xoffset,
            int                     Yoffset);

    HRESULT STDMETHODCALLTYPE GetGPUThreadPriority(INT* pPriority);

    HRESULT STDMETHODCALLTYPE SetGPUThreadPriority(INT Priority);

    HRESULT STDMETHODCALLTYPE WaitForVBlank(UINT iSwapChain);

    HRESULT STDMETHODCALLTYPE CheckResourceResidency(IDirect3DResource9** pResourceArray, UINT32 NumResources);

    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT MaxLatency);

    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* pMaxLatency);

    HRESULT STDMETHODCALLTYPE CheckDeviceState(HWND hDestinationWindow);

    HRESULT STDMETHODCALLTYPE PresentEx(
      const RECT*    pSourceRect,
      const RECT*    pDestRect,
            HWND     hDestWindowOverride,
      const RGNDATA* pDirtyRegion,
            DWORD    dwFlags);

    HRESULT STDMETHODCALLTYPE CreateRenderTargetEx(
            UINT                Width,
            UINT                Height,
            D3DFORMAT           Format,
            D3DMULTISAMPLE_TYPE MultiSample,
            DWORD               MultisampleQuality,
            BOOL                Lockable,
            IDirect3DSurface9** ppSurface,
            HANDLE*             pSharedHandle,
            DWORD               Usage);

    HRESULT STDMETHODCALLTYPE CreateOffscreenPlainSurfaceEx(
            UINT                Width,
            UINT                Height,
            D3DFORMAT           Format,
            D3DPOOL             Pool,
            IDirect3DSurface9** ppSurface,
            HANDLE*             pSharedHandle,
            DWORD               Usage);

    HRESULT STDMETHODCALLTYPE CreateDepthStencilSurfaceEx(
            UINT                Width,
            UINT                Height,
            D3DFORMAT           Format,
            D3DMULTISAMPLE_TYPE MultiSample,
            DWORD               MultisampleQuality,
            BOOL                Discard,
            IDirect3DSurface9** ppSurface,
            HANDLE*             pSharedHandle,
            DWORD               Usage);

    HRESULT STDMETHODCALLTYPE ResetEx(
            D3DPRESENT_PARAMETERS* pPresentationParameters,
            D3DDISPLAYMODEEX*      pFullscreenDisplayMode);

    HRESULT STDMETHODCALLTYPE GetDisplayModeEx(
            UINT                iSwapChain,
            D3DDISPLAYMODEEX*   pMode,
            D3DDISPLAYROTATION* pRotation);

    HRESULT STDMETHODCALLTYPE CreateAdditionalSwapChainEx(
            D3DPRESENT_PARAMETERS* pPresentationParameters,
      const D3DDISPLAYMODEEX*      pFullscreenDisplayMode,
            IDirect3DSwapChain9**  ppSwapChain);

    HRESULT SetStateSamplerState(
        DWORD               StateSampler,
        D3DSAMPLERSTATETYPE Type,
        DWORD               Value);

    HRESULT SetStateTexture(DWORD StateSampler, IDirect3DBaseTexture9* pTexture);

    HRESULT SetStateTransform(uint32_t idx, const D3DMATRIX* pMatrix);

    HRESULT SetStateTextureStageState(
            DWORD                      Stage,
            D3D9TextureStageStateTypes Type,
            DWORD                      Value);

    MtlStageMask GetEnabledShaderStages() const {
      return m_dxvkDevice->getShaderStages();
    }

    bool SupportsSWVP();

    bool SupportsVCacheQuery() const;

    bool IsExtended();

    HWND GetWindow();

    const Rc<MtlDevice>& GetDXVKDevice() {
      return m_dxvkDevice;
    }

    D3D9_MTL_FORMAT_MAPPING LookupFormat(
      D3D9Format            Format) const;

    const MtlFormatInfo* UnsupportedFormatInfo(
      D3D9Format            Format) const;

    bool WaitForResource(
      const MtlResource&            Resource,
            uint64_t                SequenceNumber,
            DWORD                   MapFlags,
            stats::LockWait         What);

    HRESULT LockImage(
            D3D9CommonTexture* pResource,
            UINT                    Face,
            UINT                    Mip,
            D3DLOCKED_BOX*          pLockedBox,
      const D3DBOX*                 pBox,
            DWORD                   Flags);

    uint32_t CalcImageLockOffset(
            uint32_t                SlicePitch,
            uint32_t                RowPitch,
      const MtlFormatInfo*          FormatInfo,
      const D3DBOX*                 pBox);

    HRESULT UnlockImage(
            D3D9CommonTexture*      pResource,
            UINT                    Face,
            UINT                    MipLevel);

    HRESULT FlushImage(
            D3D9CommonTexture*      pResource,
            UINT                    Subresource);

    void UpdateTextureFromBuffer(
            D3D9CommonTexture*      pDestTexture,
            D3D9CommonTexture*      pSrcTexture,
            UINT                    DestSubresource,
            UINT                    SrcSubresource,
            MtlOrigin               SrcOffset,
            MtlExtent3D             SrcExtent,
            MtlOrigin               DestOffset);

    void EmitGenerateMips(
            D3D9CommonTexture* pResource);

    HRESULT LockBuffer(
            D3D9CommonBuffer*       pResource,
            UINT                    OffsetToLock,
            UINT                    SizeToLock,
            void**                  ppbData,
            DWORD                   Flags);

    HRESULT FlushBuffer(
            D3D9CommonBuffer*       pResource,
            stats::StagingUse       Use);

    HRESULT UnlockBuffer(
            D3D9CommonBuffer*       pResource);

    void UploadPerDrawData(
            UINT&                   FirstVertexIndex,
            UINT                    NumVertices,
            UINT&                   FirstIndex,
            UINT                    NumIndices,
            INT&                    BaseVertexIndex,
            bool*                   pDynamicVBOs,
            bool*                   pDynamicIBO);

    // An indexed fan's triangle list in an UP buffer, bound as the index buffer
    // (d3d9_fan_indices.h, #187). Returns its index count, 0 when nothing draws.
    uint32_t BindIndexedFanAsList(
            UINT                    StartIndex,
            UINT                    PrimitiveCount);


    void SetupFPU();

    int64_t DetermineInitialTextureMemory();

    void CreateConstantBuffers();

    // Returns whether the CS thread was behind, so the call waited: with D9MT_PROFILE only
    // (STATS lockCs=), false without.
    bool SynchronizeCsThread(uint64_t SequenceNumber);

    void Flush(stats::FlushOrigin Origin);
    void FlushAndSync9On12();

    // Live debug facility (d3d9_debug.cpp), API thread under the device lock.
    void     DebugOnPresent();
    uint32_t DebugFlags() const { return m_dbg.flags; }
    bool     DebugHooks() const { return m_dbg.hooks; }
    uint64_t DebugFrame() const { return m_dbg.frame; }
    static uint32_t DebugNewQueryId();
    void     DebugOnQueryIssue(uint32_t id, bool begin, bool unread, uint32_t polls);
    void     DebugOnQueryData(uint32_t id, HRESULT hr, DWORD samples, uint32_t polls,
                              uint64_t endFrame, bool flush, const char* note);
    void     DebugSyncQuery();

    void BeginFrame(Rc<MtlLatencyTracker> LatencyTracker, uint64_t FrameId);
    void EndFrame(Rc<MtlLatencyTracker> LatencyTracker);

    template <uint32_t Index>
    void UpdateAnyColorWrites();

    void UpdateTextureBitmasks(uint32_t index, DWORD combinedUsage);

    void UpdateActiveHazardsRT(uint32_t texMask);

    void UpdateActiveHazardsDS(uint32_t texMask);

    void EmitFeedbackLoopBarriers();

    void UpdateActiveFetch4(uint32_t stateSampler);

    void UploadManagedTexture(D3D9CommonTexture* pResource);

    void UploadManagedTextures(uint32_t mask);

    void GenerateTextureMips(uint32_t mask);

    void MarkTextureMipsDirty(D3D9CommonTexture* pResource);

    void MarkTextureMipsUnDirty(D3D9CommonTexture* pResource);

    void MarkTextureUploaded(D3D9CommonTexture* pResource);

    void UpdatePointMode(bool pointList);

    void UpdateFog();

    std::pair<float, float> ComputeWNearFar() const;

    void ReleaseSceneScale();
    void ResetSceneScale();
    void FinishSceneScale(const char* trigger, bool present = false);
    D3D9Surface* SceneSurface(D3D9Surface* surface) const;

    void BindFramebuffer();

    void BindViewportAndScissor();

    inline bool IsNVDepthBoundsTestEnabled () {
      if (unlikely(m_isD3D8Compatible))
        return false;

      return m_state.renderStates[D3DRS_ADAPTIVETESS_X] == uint32_t(D3D9Format::NVDB);
    }

    void UpdateAlphaToCoverangeAndAlphaTest();

    inline bool IsZTestEnabled() {
      return m_state.renderStates[D3DRS_ZENABLE] && m_state.depthStencil != nullptr;
    }

    void BindMultiSampleState();

    void BindBlendState();

    void BindBlendFactor();

    void BindDepthStencilState();

    void BindDepthStencilReference();

    void BindRasterizerState();

    void BindDepthBias();

    uint8_t DepthBiasDrawBits(D3DPRIMITIVETYPE PrimitiveType);

    template<D3D9ShaderType ShaderType>
    void UpdateShaderConstants();

    void UpdateClipPlanes();

    template<typename T>
    void UpdatePushDataBlock(const T& Block);

    void UpdatePushData();

    void BindSampler(DWORD Sampler);

    void BindTexture(DWORD SamplerSampler);

    void UnbindTextures(uint32_t mask);

    void UndirtySamplers(uint32_t mask);

    void UndirtyTextures(uint32_t usedMask);

    void MarkTextureBindingDirty(IDirect3DBaseTexture9* texture);

    void MarkTextureWritten(D3D9CommonTexture* pResource);

    bool SamplerUsesBorderColor(DWORD Sampler) const;

    HRESULT STDMETHODCALLTYPE SetRenderTargetInternal(
            DWORD              RenderTargetIndex,
            IDirect3DSurface9* pRenderTarget);

    D3D9DrawInfo GenerateDrawInfo(
      D3DPRIMITIVETYPE PrimitiveType,
      UINT             PrimitiveCount,
      UINT             InstanceCount);

    uint32_t GetInstanceCount() const;

    void PrepareDraw(D3DPRIMITIVETYPE PrimitiveType, bool UploadVBOs, bool UploadIBOs, bool Indexed = false);

    /// The draw's effective flat shading: D3DSHADE_FLAT on a topology d9mt
    /// draws flat (triangle lists and strips, line lists and strips). Triangle
    /// fans, whose expansion would give Metal's provoking vertex as the hub
    /// instead of D3D9's vertex t+1 (until the fan index rotation, #170), and
    /// points stay Gouraud. Logs the session's first FLAT draw.
    bool EffectiveFlatShading(D3DPRIMITIVETYPE PrimitiveType, bool Indexed);

    void EnsureSamplerLimit();

    template <D3D9ShaderType ShaderStage>
    void BindShader(
    const D3D9CommonShader*                 pShaderModule);

    template <D3D9ShaderType ShaderStage>
    void BindFFUbershader();

    void BindProgrammablePixelShaderLinkage(bool Flat);

    void BindInputLayout();

    void BindVertexBuffer(
            UINT                              Slot,
            D3D9VertexBuffer*                 pBuffer,
            UINT                              Offset,
            UINT                              Length,
            UINT                              Stride);

    template<bool AllowFlush = true>
    void BindVertexBufferRange(UINT slot, D3D9VertexRange range, UINT stride) {
      EmitCs<AllowFlush>([slot, range, stride] (MtlContext* ctx) {
        range.bind(ctx, slot, stride);
      });
    }

    template<bool AllowFlush = true>
    void MaterializeVertexRange() {
      if (unlikely(m_csBatch.pending()))
        BindVertexBufferRange<AllowFlush>(0, m_csBatch.take(), m_state.vertexBuffers[0].stride);
    }

    void MaterializeRangeAtBufferLock() {
      if (unlikely(m_d3d9Options.drawVbRange)
       && (m_multithread.heldByCaller() || m_csBatch.recordedBy(this_thread::get_id())))
        MaterializeVertexRange();
    }

    void BindIndices();

    D3D9DeviceLock LockDevice() {
      if (likely(!hitch::g_enabled))
        return m_multithread.AcquireLock();
      return LockDeviceProfiled();
    }

    // D9MT_PROFILE only. Out of line (and cold) so the profile-off LockDevice stays small enough
    // to inline into every API entry point.
    [[gnu::noinline, gnu::cold]] D3D9DeviceLock LockDeviceProfiled() {
      const uint64_t t0 = hitch::ticks();
      D3D9DeviceLock lock = m_multithread.AcquireLock();
      lock.AttachHitch(&m_hitch, t0, m_hitch.enter());
      return lock;
    }

    hitch::Profiler& Hitch() { return m_hitch; }

    // D9MT_PROFILE: the game entered Present (PACE, d3d9_pace.h).
    void PaceEntry() { m_paceWindow.presentEntry(hitch::nowNs()); }

    // D9MT_DIAG_BURN_US (d3d9_diag_burn.h): cheap-clock ticks to spin at Present's entry, 0 = none.
    uint64_t DiagBurnTicks() const { return m_diagBurnTicks; }

    // D9MT_PROFILE: end of a Present (all swapchains); logs a HITCH line for
    // a long frame, and a STATS line (plus RESTORE when there were restores)
    // once a second.
    void HitchFrameEnd();

    // D9MT_PROFILE: tags the CS stream with the D3D9 call its next commands
    // come from (rstore::Api), so the backend can attribute restores. Emitted
    // only when the call kind changes; nothing without D9MT_PROFILE.
    // Call it only where the same call emits CS work anyway: without
    // D3DCREATE_MULTITHREADED the device lock is a no-op, and a game may make
    // CPU-only calls (LockRect of a managed or system-memory texture) from its
    // streaming threads; a CS command from there races the render thread's
    // and corrupts the chunk (0.0.6-dev.2: SWTOR hung at startup).
    void ProfApi(rstore::Api api) {
      if (likely(!hitch::g_enabled) || api == m_profApi)
        return;
      m_profApi = api;
      EmitCs([cApi = uint32_t(api)] (MtlContext* ctx) {
        ctx->setApiTag(cApi);
      });
    }

    // D9MT_PROFILE: counts a StretchRect / ColorFill path (d3d9_xfer_stats.h).
    void ProfXfer(xfer::Counter c) {
      if (unlikely(hitch::g_enabled))
        m_xferStats.add(c);
    }

    // Present with D3DPRESENTFLAG_DISCARD_DEPTHSTENCIL: the auto depth-stencil's
    // contents are undefined afterwards (as wined3d does), so the pass still
    // rendering into it needn't store them.
    void DiscardAutoDepthStencilAtPresent();
    // discardDepthAtPresent's discard point (`where`: EndScene or Present), behind DsDiscardGuard
    // `discarded`: the flag's discard already ran at this Present
    void DiscardAutoDepthStencilGuarded(const char* where, bool discarded = false);
    // a first use of the implicit depth-stencil in the guard's window; takes back the last discard
    // when the use isn't a full clear (keepDepthStencil)
    void NoteDsUse(DsDiscardGuard::Use use, const DsUse& how);
    void NoteDsUse(DsUse::Kind kind) {
      DsUse how;
      how.kind = kind;
      NoteDsUse(DsDiscardGuard::Use::Other, how);
    }
    uint32_t AutoDsSamples() const {
      return m_autoDepthStencil->GetCommonTexture()->GetImage()->info().sampleCount;
    }
    // the implicit depth-stencil exists and is the bound one
    bool AutoDsBound() const {
      return m_autoDepthStencil != nullptr && m_state.depthStencil.ptr() == m_autoDepthStencil.ptr();
    }

    const D3D9Options* GetOptions() const {
      return &m_d3d9Options;
    }

    Direct3DState9* GetRawState() {
      return &m_state;
    }

    void Begin(D3D9Query* pQuery);
    void End(D3D9Query* pQuery);

    void SetVertexBoolBitfield(uint32_t idx, uint32_t mask, uint32_t bits);
    void SetPixelBoolBitfield (uint32_t idx, uint32_t mask, uint32_t bits);

    /* AllowDefer: a pure heuristic flush (CS chunk full, EndScene) that nothing waits on.
     * Render target and depth changes don't pass it: their pass ends at the next draw anyway
     * (docs/g1-early-commit.md §4.4). The backend may then commit the work recorded before
     * the open pass and keep the pass open (docs/g1-early-commit.md, D9MT_EARLY_COMMIT=0
     * turns that off); the next flush that isn't deferrable completes it. */
    void ConsiderFlush(GpuFlushType FlushType, stats::FlushOrigin Origin, bool AllowDefer = false);

    void BeginPresent() { m_flushPacer.beginPresent(); }
    bool FlushHintHeld() const { return m_flushPacer.held(); }

    /* Before a blocking wait on GPU progress (the staging throttle): the last flush was
     * deferrable and the CS thread either hasn't run it yet or carried it (the backend kept a
     * pass open under its submission), so submit for real first (docs/g1-early-commit.md §4.5). */
    void FlushIfCarried(stats::FlushOrigin Origin) {
      if (m_flushDeferPending.load(std::memory_order_acquire)
       && (m_csThread.lastSequenceNumber() < m_flushSeqNum || m_dxvkDevice->carryOpen()))
        ExecuteFlush(Origin, false);
    }

    /* The backend keeps a pass open under a carried flush (G1). */
    bool CarryOpen() const { return m_dxvkDevice->carryOpen(); }

    bool ChangeReportedMemory(int64_t delta) {
      if (IsExtended())
        return true;

      int64_t availableMemory = m_availableMemory.fetch_add(delta);

      return !m_d3d9Options.memoryTrackTest || availableMemory >= delta;
    }

    void ResolveZ();

    // RESZ of an MSAA depth through the source's resolve image and a copy (MtlPfvImages);
    // false: not possible, resolve directly
    bool ResolveZViaImage(
            D3D9CommonTexture*       pSrc,
            D3D9CommonTexture*       pDst,
      const MtlSubresourceLayers&    SrcSubresource,
      const MtlSubresourceLayers&    DstSubresource);

    void TransformImage(
            D3D9CommonTexture*       pResource,
      const MtlSubresourceRange*     pSubresources);

    const D3D9ConstantLayout& GetVertexConstantLayout() { return m_consts[uint32_t(D3D9ShaderType::VertexShader)].layout; }
    const D3D9ConstantLayout& GetPixelConstantLayout()  { return m_consts[uint32_t(D3D9ShaderType::PixelShader)].layout; }

    void InvalidateCsVsConstants() {
      if (m_csVsConstants)
        m_csVsConstants->Invalidate();
    }

    void ResetState(D3DPRESENT_PARAMETERS* pPresentationParameters);
    HRESULT ResetSwapChain(D3DPRESENT_PARAMETERS* pPresentationParameters, D3DDISPLAYMODEEX* pFullscreenDisplayMode);

    HRESULT InitialReset(D3DPRESENT_PARAMETERS* pPresentationParameters, D3DDISPLAYMODEEX* pFullscreenDisplayMode);

    MemoryFilePool* GetAllocator() {
      return &m_memoryAllocator;
    }

    void* MapTexture(D3D9CommonTexture* pTexture, UINT Subresource);

    void TouchMappedTexture(D3D9CommonTexture* pTexture);

    void RemoveMappedTexture(D3D9CommonTexture* pTexture);

    bool ShouldRecord() const {
      return m_recorder != nullptr;
    }

    bool IsD3D8Compatible() const {
      return m_isD3D8Compatible;
    }

    bool IsDeviceLost() const {
      return m_deviceLostState != D3D9DeviceLostState::Ok;
    }

    void NotifyFullscreen(HWND window, bool fullscreen);
    void NotifyWindowActivated(HWND window, bool activated);

    void IncrementLosableCounter() {
      m_losableResourceCounter++;
    }

    void DecrementLosableCounter() {
      m_losableResourceCounter--;
    }

    bool CanOnlySWVP() const {
      return m_behaviorFlags & D3DCREATE_SOFTWARE_VERTEXPROCESSING;
    }

    bool CanSWVP() const {
      return m_behaviorFlags & (D3DCREATE_MIXED_VERTEXPROCESSING | D3DCREATE_SOFTWARE_VERTEXPROCESSING);
    }

    bool IsSWVP() const {
      return m_isSWVP;
    }

    UINT GetSWVPShaderCount() const {
      return m_swvpEmulator.GetShaderCount();
    }

    void InjectCsChunk(
            DxvkCsChunkRef&&            Chunk,
            bool                        Synchronize);

    template<typename Fn>
    void InjectCs(
            Fn&&                        Command) {
      auto chunk = AllocCsChunk();
      chunk->push(std::move(Command));

      InjectCsChunk(std::move(chunk), false);
    }

    DxvkCsChunkRef AllocCsChunk() {
      DxvkCsChunk* chunk = m_csChunkPool.allocChunk(DxvkCsChunkFlag::SingleUse);
      return DxvkCsChunkRef(chunk, &m_csChunkPool);
    }

    bool Is9On12Device() const {
      return m_d3d9On12Args.Enable9On12;
    }

    D3D9Adapter* GetAdapter() const {
      return m_adapter;
    }


    const D3D9ConstantBufferCopy* GetOrCreateConstantLayout(
            D3D9ConstantBufferLayout  FloatLayout,
            D3D9ConstantBufferLayout  IntLayout,
            D3D9ConstantBufferLayout  BoolLayout);

  private:

    template<bool AllowFlush = true, typename Cmd>
    void EmitCs(Cmd&& command) {
      if (unlikely(m_csBatch.type != D3D9CmdType::None)) {
        MaterializeVertexRange<AllowFlush>();
        m_csData = nullptr;
        m_csBatch.type = D3D9CmdType::None;
      }

      if (unlikely(!m_csChunk->push(command))) {
        EmitCsChunk(std::move(m_csChunk));
        m_csChunk = AllocCsChunk();

        if constexpr (AllowFlush)
          ConsiderFlush(GpuFlushType::ImplicitWeakHint, stats::FlushOrigin::ChunkFull, true);

        m_csChunk->push(command);
      }
    }

    /* The command that uses what was just charged to the staging window (a staging slice's copy,
     * a DISCARD's rename). Only once it is recorded may a flush signal its bytes: EmitCs itself
     * flushes before it pushes the command when the chunk is full. */
    template<typename Cmd>
    void EmitStagingCs(stats::StagingUse Use, MtlDeviceSize Requested, Cmd&& command) {
      EmitCs(std::forward<Cmd>(command));

      const MtlDeviceSize recorded = GetStagingMemoryStatistics().allocated;
      if (unlikely(hitch::g_enabled))
        m_stagingStats.counts.noteCharge(Use, Requested, recorded - m_stagingMemoryRecorded);
      m_stagingMemoryRecorded = recorded;
    }

    template<typename M, bool AllowFlush = true, typename Cmd>
    DxvkCsDataBlock* EmitCsCmd(D3D9CmdType type, size_t count, Cmd&& command) {
      if constexpr (std::is_same_v<M, MtlDrawArgs> || std::is_same_v<M, MtlDrawIndexedArgs>) {
        if (unlikely(m_csBatch.pending()))
          return PushCsCmd<M, AllowFlush>(type, count, m_csBatch.fuse(m_state.vertexBuffers[0].stride, command));
      } else {
        MaterializeVertexRange<AllowFlush>();
      }
      return PushCsCmd<M, AllowFlush>(type, count, std::move(command));
    }

    template<typename M, bool AllowFlush, typename Cmd>
    DxvkCsDataBlock* PushCsCmd(D3D9CmdType type, size_t count, Cmd&& command) {
      m_csBatch.type = type;
      m_csData = m_csChunk->pushCmd<M, Cmd>(command, count);

      if (unlikely(!m_csData)) {
        EmitCsChunk(std::move(m_csChunk));
        m_csChunk = AllocCsChunk();

        if constexpr (AllowFlush)
          ConsiderFlush(GpuFlushType::ImplicitWeakHint, stats::FlushOrigin::ChunkFull, true);

        m_csData = m_csChunk->pushCmd<M, Cmd>(command, count);
        if (m_d3d9Options.csRetryAppend && m_csData)
          m_csBatch.type = type;
      }

      return m_csData;
    }

    void EmitCsChunk(DxvkCsChunkRef&& chunk);

    void FlushCsChunk() {
      MaterializeVertexRange();
      if (likely(!m_csChunk->empty())) {
        EmitCsChunk(std::move(m_csChunk));
        m_csChunk = AllocCsChunk();
      }
    }

    uint32_t GetResetCounter() {
      return m_resetCtr;
    }

    void ExecuteFlush(stats::FlushOrigin Origin, bool Synchronize9On12, bool Deferrable = false);

    void        DebugInitPath();
    void        DebugPoll();
    void        DebugSetFlags(uint32_t flags);
    void        DebugUpdateHooks();
    void        DebugLog(const std::string& line);
    void        DebugLogRaw(const std::string& line);
    void        DebugBeginDump();
    void        DebugEndDump();
    uint32_t    DebugObjId(const void* p);
    std::string DebugSurfaceDesc(D3D9CommonTexture* tex);
    void        DebugWriteShader(const std::string& name, const void* code, size_t size);
    void        DebugWriteShaderAlways(const std::string& name, const void* code, size_t size);
    template <typename Shader>
    std::string DebugShaderName(Shader* shader);
    void        DebugEvent(const std::string& text);
    void        DebugQueryLine(const std::string& text);
    void        DebugOnDraw(D3DPRIMITIVETYPE type, UINT count, const char* api, UINT instances);

    void DetermineConstantLayouts(bool canSWVP);

    D3D9BufferSlice AllocUPBuffer(MtlDeviceSize size);

    D3D9BufferSlice AllocStagingBuffer(MtlDeviceSize size);

    void ThrottleAllocation(stats::StagingUse Use);

    // D9MT_PROFILE: ThrottleAllocation's wait, timed and counted
    void WaitStagingProfiled(stats::StagingUse Use, uint64_t Prior, uint64_t Target);

    MtlStagingBufferStats GetStagingMemoryStatistics() const;

    HRESULT CreateShaderModule(
            D3D9CommonShader*     pShaderModule,
            size_t*               pLength,
            D3D9ShaderType        ShaderType,
      const DWORD*                pShaderBytecode,
            size_t                KnownLength = 0u);   // 0: up to the end token

    inline uint32_t GetUPDataSize(uint32_t vertexCount, uint32_t stride) {
      return vertexCount * stride;
    }

    inline uint32_t GetUPBufferSize(uint32_t vertexCount, uint32_t stride) {
      return (vertexCount - 1) * stride + std::max(m_state.vertexDecl->GetSize(0), stride);
    }

    inline void FillUPVertexBuffer(void* buffer, const void* userData, uint32_t dataSize, uint32_t bufferSize) {
      uint8_t* data = reinterpret_cast<uint8_t*>(buffer);
      dataSize = std::min(dataSize, bufferSize);
      std::memcpy(data, userData, dataSize);
      if (dataSize < bufferSize)
        std::memset(data + dataSize, 0, bufferSize - dataSize);
    }

    template <D3D9ShaderType ShaderType, D3D9ConstantType ConstantType>
    inline static constexpr uint32_t DetermineSoftwareRegCount() {
      constexpr bool isVS = ShaderType == D3D9ShaderType::VertexShader;

      switch (ConstantType) {
        default:
        case D3D9ConstantType::Float:  return isVS ? caps::MaxFloatConstantsSoftware : caps::MaxSM3FloatConstantsPS;
        case D3D9ConstantType::Int:    return isVS ? caps::MaxOtherConstantsSoftware : caps::MaxOtherConstants;
        case D3D9ConstantType::Bool:   return isVS ? caps::MaxOtherConstantsSoftware : caps::MaxOtherConstants;
      }
    }

    template<D3D9ShaderType ShaderType, D3D9ConstantType ConstantType>
    inline uint32_t DetermineHardwareRegCount() const {
      constexpr bool isVS = ShaderType == D3D9ShaderType::VertexShader;

      switch (ConstantType) {
        default:
        case D3D9ConstantType::Float:  return isVS ? caps::MaxFloatConstantsVS : caps::MaxSM3FloatConstantsPS;
        case D3D9ConstantType::Int:    return caps::MaxOtherConstants;
        case D3D9ConstantType::Bool:   return caps::MaxOtherConstants;
      }
    }

    inline uint32_t GetFrameLatency() {
      return m_frameLatency;
    }

    template <
      D3D9ShaderType   ShaderType,
      D3D9ConstantType ConstantType,
      typename         T>
      HRESULT SetShaderConstants(
              UINT  StartRegister,
        const T*    pConstantData,
              UINT  Count);

    template <
      D3D9ShaderType   ShaderType,
      D3D9ConstantType ConstantType,
      typename         T>
    HRESULT GetShaderConstants(
            UINT StartRegister,
            T*   pConstantData,
            UINT Count) {
      auto GetHelper = [&] (const auto& set) {
        const     uint32_t regCountHardware = DetermineHardwareRegCount<ShaderType, ConstantType>();
        constexpr uint32_t regCountSoftware = DetermineSoftwareRegCount<ShaderType, ConstantType>();

        if (StartRegister + Count > regCountSoftware)
          return D3DERR_INVALIDCALL;

        Count = UINT(
          std::max<INT>(
            std::clamp<INT>(Count + StartRegister, 0, regCountHardware) - INT(StartRegister),
            0));

        if (Count == 0)
          return D3D_OK;

        if (pConstantData == nullptr)
          return D3DERR_INVALIDCALL;

        if constexpr (ConstantType == D3D9ConstantType::Float) {
          const float* source = set->fConsts[StartRegister].data;
          const size_t size   = Count * sizeof(Vector4);

          std::memcpy(pConstantData, source, size);
        }
        else if constexpr (ConstantType == D3D9ConstantType::Int) {
          const int*  source = set->iConsts[StartRegister].data;
          const size_t size  = Count * sizeof(Vector4i);

          std::memcpy(pConstantData, source, size);
        }
        else {
          for (uint32_t i = 0; i < Count; i++) {
            const uint32_t constantIdx = StartRegister + i;
            const uint32_t arrayIdx    = constantIdx / 32;
            const uint32_t bitIdx      = constantIdx % 32;

            const uint32_t bit         = (1u << bitIdx);

            bool constValue = set->bConsts[arrayIdx] & bit;
            pConstantData[i] = constValue ? TRUE : FALSE;
          }
        }

        return D3D_OK;
      };

      return ShaderType == D3D9ShaderType::VertexShader
        ? GetHelper(m_state.vsConsts)
        : GetHelper(m_state.psConsts);
    }

    void UpdateFixedFunctionVS();

    void UpdateFixedFunctionPS();

    void ApplyPrimitiveType(D3DPRIMITIVETYPE PrimType);

    bool UseProgrammableVS();

    bool UseProgrammablePS();

    uint32_t GetAlphaTestPrecision(D3D9Surface* rt);

    void BindAlphaTestState();

    void BindSpecConstants();

    // Stamps the DIRECT (use-tracked) buffers the draw just emitted reads:
    // the bound vertex streams and, for indexed draws, the index buffer.
    void TrackDirectBufferUses(bool Indexed);

    void TrackBufferMappingBufferSequenceNumber(
      D3D9CommonBuffer* pResource);

    void TrackTextureMappingBufferSequenceNumber(
      D3D9CommonTexture* pResource,
      UINT Subresource);

    uint64_t GetCurrentSequenceNumber();

    void UnmapTextures();

    D3D9SwapChainEx* GetMostRecentlyUsedSwapchain() {
      return m_mostRecentlyUsedSwapchain;
    }

    void SetMostRecentlyUsedSwapchain(D3D9SwapChainEx* swapchain) {
      m_mostRecentlyUsedSwapchain = swapchain;
    }

    void ResetMostRecentlyUsedSwapchain() {
      m_mostRecentlyUsedSwapchain = m_implicitSwapchain.ptr();
    }

    bool IsTextureBoundAsAttachment(const D3D9CommonTexture* pTexture) const {
      if (unlikely(pTexture->IsRenderTarget())) {
        for (uint32_t i = 0u; i < m_state.renderTargets.size(); i++) {
          if (m_state.renderTargets[i] == nullptr)
            continue;

          auto texInfo = m_state.renderTargets[i]->GetCommonTexture();
          if (unlikely(texInfo == pTexture)) {
            return true;
          }
        }
      } else if (unlikely(pTexture->IsDepthStencil() && m_state.depthStencil != nullptr)) {
        auto texInfo = m_state.depthStencil->GetCommonTexture();
        if (unlikely(texInfo == pTexture)) {
          return true;
        }
      }
      return false;
    }

    inline bool HasRenderTargetBound(uint32_t Index) const {
      return m_state.renderTargets[Index] != nullptr
        && !m_state.renderTargets[Index]->IsNull();
    }

    inline D3D9ShaderMasks VSShaderMasks() const {
      return m_state.vertexShader != nullptr
        ? m_state.vertexShader->GetCommonShader()->GetShaderMask()
        : D3D9ShaderMasks();
    }

    inline D3D9ShaderMasks PSShaderMasks() const {
      return m_state.pixelShader != nullptr
        ? m_state.pixelShader->GetCommonShader()->GetShaderMask()
        : D3D9ShaderMasks { m_textureSlotTracking.ffpsTextures, 0x1u };
    }

    inline static uint16_t EncodePointSize(DWORD Value) {
      return uint16_t(std::clamp(bit::cast<float>(Value) * 8.0f, 0.0f, 65535.0f));
    }

    D3D9ConstantBuffer& GetConstantBuffer(CbvIndex Index) {
      return m_constantBuffers[uint32_t(Index)];
    }

    GpuFlushType GetMaxFlushType() const;

    bool ValidateSharedTexture(
      HANDLE                          handle,
      D3DRESOURCETYPE                 type,
      const D3D9_COMMON_TEXTURE_DESC& textureDesc) const;

    bool ValidateSharedBuffer(
      HANDLE                        handle,
      const dxvk::D3D9_BUFFER_DESC& bufferDesc) const;

    bool HasFormatsUnlocked() const { return m_unlockAdditionalFormats; }

    void InitShaderOptions();

    void InitStateCache();

    /// Lets the state cache create stored shaders ahead of the game. Last in
    /// the constructor: they are created on the state cache's writer thread.
    void StartShaderStore();

    static uint32_t GetTextureStageArgMask(
            D3DTEXTUREOP          Op);

    static D3D9TextureStageStateFlags GetTextureStageStateFlags(
            D3DTEXTUREOP          Op,
            UINT                  Arg0,
            UINT                  Arg1,
            UINT                  Arg2,
            bool                  Premodulate);

    Com<D3D9InterfaceEx>            m_parent;
    D3D9Options                     m_d3d9Options;
    D3DDEVTYPE                      m_deviceType;
    HWND                            m_window;
    WORD                            m_behaviorFlags;

    D3D9Adapter*                    m_adapter;
    Rc<MtlDevice>                   m_dxvkDevice;

    MemoryFilePool                  m_memoryAllocator;

    MemoryFilePool                  m_shaderAllocator;

    uint32_t                        m_frameLatency = DefaultFrameLatency;

    D3D9Initializer*                m_initializer = nullptr;

    D3D9FFShaderModuleSet           m_ffModules;
    D3D9SWVPEmulator                m_swvpEmulator;

    // Programs of the PS bound at draw time and the VS it was linked to, and
    // whether that function is the flat one (D3DSHADE_FLAT, the effective
    // flat of the draw that bound it).
    const void*                     m_boundPs     = nullptr;
    const void*                     m_boundPsPrev = nullptr;
    bool                            m_boundPsFlat = false;
    // The fixed-function FS bound is the flat one (D3DSHADE_FLAT).
    bool                            m_boundFfFsFlat = false;

    Com<D3D9StateBlock, false>      m_recorder;

    Rc<D3D9ShaderModuleSet>         m_shaderModules;

    std::array<D3D9ConstantBuffer, CbvIndex::Count> m_constantBuffers;

    Rc<MtlBuffer>                   m_upBuffer;
    Rc<MtlAllocation>               m_upBufferAllocation;
    MtlDeviceSize                   m_upBufferOffset  = 0ull;
    void*                           m_upBufferMapPtr  = nullptr;

    MtlStagingBuffer                m_stagingBuffer;
    Rc<sync::Fence>                 m_stagingBufferFence;
    // Staging window totals: the bytes whose command is recorded, and those the last flush signals.
    MtlDeviceSize                   m_stagingMemoryRecorded = 0ull;
    MtlDeviceSize                   m_stagingMemorySignaled = 0ull;
    MtlDeviceSize                   m_stagingAllocatedBase = 0ull;
    // Full 4 MiB staging blocks, reused once m_stagingBufferFence passes the
    // staging total at which they filled up.
    FencedPool<Rc<MtlBuffer>>       m_stagingPool;
    MtlDeviceSize                   m_stagingMaxInFlight = 90ull << 20;

    MtlDeviceSize                   m_discardMemoryCounter = 0u;

    bool                            m_memStats = false;

    hitch::Profiler                 m_hitch;
    double                          m_hitchMs = 50.0;
    stats::Window                   m_statsWindow;
    pace::Window                    m_paceWindow;
    rstore::Window                  m_restoreWindow;
    xfer::Stats                     m_xferStats;       // D9MT_PROFILE: StretchRect / ColorFill paths
    stats::FlushCounts              m_flushCounts;     // D9MT_PROFILE: flush requests by origin (STATS)
    stats::ConstCounts              m_constCounts;     // D9MT_PROFILE: constant writes and uploads (STATS)
    stats::LockWaitCounts           m_lockWaits;       // D9MT_PROFILE: lock waits and demotions (STATS)
    stats::StagingStats             m_stagingStats;    // D9MT_PROFILE: the staging window's charges and waits (STAGING)
    rstore::Api                     m_profApi = rstore::Api::Unknown;
    bool                            m_discardLogged = false;
    DsDiscardGuard                  m_dsGuard;         // the app profile's discardDepthAtPresent (C7)
    uint64_t                        m_dsWindows = 0u;  // discard points seen by the guard (EndScene, Present)
    bool                            m_dsDiscardLogged = false;

    D3D9Cursor                      m_cursor;

    Com<D3D9Surface, false>         m_autoDepthStencil;
    backend::fx::SceneScale         m_scene;
    bool                            m_sceneMsaaLogged = false;
    D3D9Surface*                    m_nativeBB = nullptr;
    Com<D3D9Surface, false>         m_sceneBB, m_sceneDS;

    Com<D3D9SwapChainEx, false>     m_implicitSwapchain;

    D3D9ShaderOptions               m_shaderOptions;

    std::unordered_map<
      DWORD,
      Com<D3D9VertexDecl,
      false>>                       m_fvfTable;

    D3D9Multithread                 m_multithread;
    D3D9InputAssemblyState          m_iaState;

    D3D9DeviceDirtyFlags            m_dirty;

    D3D9TextureSlotTracking         m_textureSlotTracking;

    D3D9RTSlotTracking              m_rtSlotTracking;

    D3D9VBSlotTracking              m_vbSlotTracking;

    bool                            m_isSWVP;
    bool                            m_isD3D8Compatible;
    bool                            m_ffZTest          = false;

    bool                            m_alphaTestEnabled = false;
    bool                            m_atocEnabled      = false;
    bool                            m_nvdbEnabled      = false;

    bool                            m_inScene          = false;
    bool                            m_validSampleMask  = false;


    uint32_t                        m_resetCtr = 0u;

    float                           m_depthBiasScale  = 0.0f;
    // The bound depth-stencil is float-backed (Depth32Float*): the constant
    // depth bias goes into the vertex shader there (BindDepthBias, #163).
    bool                            m_depthBiasFloatDs = false;
    // The per-draw conditions of the VS depth-bias path (DepthBiasDrawBits)
    // as BindDepthBias last used them.
    enum : uint8_t {
      DepthBiasFloatDs        = 1u << 0,
      DepthBiasProgrammableVs = 1u << 1,
      DepthBiasTriangles      = 1u << 2,
      DepthBiasNoPsDepth      = 1u << 3,
      DepthBiasAllBits        = 0xfu,
    };
    uint8_t                         m_depthBiasDrawBits = 0u;

    uint32_t                        m_robustSSBOAlignment     = 1;
    uint32_t                        m_robustUBOAlignment      = 1;

    std::unique_ptr<D3D9CsVsConstants> m_csVsConstants;
    D3D9ConstantSets                m_consts[uint32_t(D3D9ShaderType::PixelShader) + 1];

    D3D9UserDefinedAnnotation*      m_annotation = nullptr;

    D3D9ViewportInfo                m_viewportInfo;

    DxvkCsChunkPool                 m_csChunkPool;
    DxvkCsThread                    m_csThread;
    DxvkCsChunkRef                  m_csChunk;
    uint64_t                        m_csSeqNum = 0ull;

    D3D9DrawBatch                   m_csBatch;
    DxvkCsDataBlock*                m_csData = nullptr;

    Rc<sync::Fence>                 m_submissionFence;
    uint64_t                        m_submissionId = 0ull;
    MtlSubmitStatus                 m_submitStatus;

    uint64_t                        m_flushSeqNum = 0ull;
    std::atomic<bool>               m_flushDeferPending = { false };
    GpuFlushTracker                 m_flushTracker;
    FlushPacer                      m_flushPacer;      // the app profile's frameFlushPacing

    std::atomic<int64_t>            m_availableMemory = { 0 };

    D3D9DeviceLostState             m_deviceLostState          = D3D9DeviceLostState::Ok;
    HWND                            m_fullscreenWindow         = NULL;
    std::atomic<uint32_t>           m_losableResourceCounter   = { 0 };

    D3D9SwapChainEx*                m_mostRecentlyUsedSwapchain = nullptr;

#ifdef DXVK_USE_UNMAPPABLE_MEMORY
    lru_list<D3D9CommonTexture*>    m_mappedTextures;
#endif

    dxvk::mutex                     m_constantLayoutMutex;
    std::unordered_set<D3D9ConstantBufferCopy,
      DxvkHash, DxvkEq>             m_constantLayouts;

    // Members below are destroyed first; their objects can call back into the device on teardown.
    Direct3DState9                  m_state;
    D3D9PushData                    m_pushData = {};
    D3D9SpecData                    m_specData = {};

    D3D9ON12_ARGS                   m_d3d9On12Args = { };
    DxvkD3D8Bridge                  m_d3d8Bridge;

    // Pipeline state cache (nullptr: off). Shut down in the destructor,
    // before the shader module sets it points into.
    Rc<MtlStateCache>               m_stateCache;

    constexpr static uint32_t       SamplerCountBits = 12u;
    constexpr static uint64_t       SamplerCountMask = (1u << SamplerCountBits) - 1u;

    uint64_t                        m_samplerBindCount = 0u;

    uint64_t                        m_lastSamplerLiveCount = 0u;
    uint64_t                        m_lastSamplerBindCount = 0u;

    alignas(CACHE_LINE_SIZE)
    std::atomic<uint64_t>           m_lastSamplerStats = { 0u };

    bool m_unlockAdditionalFormats = false;

    D3D9DebugState                  m_dbg;

    // D9MT_DIAG_BURN_US, D9MT_DIAG_BURN_CS_US (d3d9_diag_burn.h): ticks, 0 = none. Last, so no
    // other member moves.
    uint64_t                        m_diagBurnTicks   = 0u;
    uint64_t                        m_diagBurnCsTicks = 0u;

    // D9MT_RT_SAMPLE (util_rt_sample.h): the sampler of the thread that created the device, empty
    // when off. Last, so no other member moves.
    rtsample::Handle                m_rtSample;
  };

}
