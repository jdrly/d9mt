#include "d3d9_device.h"

#include "d3d9_annotation.h"
#include "d3d9_common_texture.h"
#include "d3d9_interface.h"
#include "d3d9_swapchain.h"
#include "d3d9_caps.h"
#include "d3d9_util.h"
#include "d3d9_texture.h"
#include "d3d9_buffer.h"
#include "d3d9_vertex_declaration.h"
#include "d3d9_shader.h"
#include "d3d9_shader_compiler.h"
#include "d3d9_query.h"
#include "d3d9_stateblock.h"
#include "d3d9_monitor.h"
#include "d3d9_names.h"
#include "d3d9_format_helpers.h"
#include "d3d9_fan_indices.h"

#include "../mtl/mtl_device.h"
#include "../mtl/mtl_pfv.h"

#include "../util/util_bit.h"
#include "../util/util_math.h"
#include "../util/util_image_math.h"

#include "d3d9_initializer.h"
#include "../util/util_exit_trace.h"
#include "../util/util_fatal_log.h"

#include <algorithm>
#include <cfloat>
#ifdef MSC_VER
#pragma fenv_access (on)
#endif

namespace dxvk {

  D3D9DeviceEx::D3D9DeviceEx(
          D3D9InterfaceEx*       pParent,
          D3D9Adapter*           pAdapter,
          D3DDEVTYPE             DeviceType,
          HWND                   hFocusWindow,
          DWORD                  BehaviorFlags,
          Rc<MtlDevice>         dxvkDevice)
    : m_parent             ( pParent )
    , m_d3d9Options        ( dxvkDevice, pParent->GetInstance()->config() )
    , m_deviceType         ( DeviceType )
    , m_window             ( hFocusWindow )
    , m_behaviorFlags      ( BehaviorFlags )
    , m_adapter            ( pAdapter )
    , m_dxvkDevice         ( dxvkDevice )
    , m_memoryAllocator    ( )
    , m_shaderAllocator    ( )
    , m_ffModules          ( )
    , m_shaderModules      ( new D3D9ShaderModuleSet )
    , m_stagingBuffer      ( dxvkDevice, StagingBufferSize )
    , m_stagingBufferFence ( new sync::Fence() )
    , m_multithread        ( BehaviorFlags & D3DCREATE_MULTITHREADED )
    , m_isSWVP             ( (BehaviorFlags & D3DCREATE_SOFTWARE_VERTEXPROCESSING) != 0 )
    , m_isD3D8Compatible   ( pParent->IsD3D8Compatible() )
    , m_csThread           ( dxvkDevice, dxvkDevice->createContext() )
    , m_csChunk            ( AllocCsChunk() )
    , m_submissionFence    ( new sync::Fence() )
    , m_flushTracker       ( GetMaxFlushType() )
    , m_d3d9On12Args       ( pAdapter->Get9On12Args() )
    , m_d3d8Bridge         ( this ) {

    m_dsGuard = DsDiscardGuard(m_d3d9Options.discardDepthAtPresent);
    m_flushPacer = FlushPacer(m_d3d9Options.frameFlushPacing);

    InitShaderOptions();

    m_ffModules.Initialize(m_dxvkDevice);

    InitStateCache();

    bool canSWVP = CanSWVP();
    DetermineConstantLayouts(canSWVP);

    if (canSWVP)
      Logger::info("D3D9DeviceEx: Using extended constant set for software vertex processing.");

    m_annotation = new D3D9UserDefinedAnnotation(this);

    m_initializer      = new D3D9Initializer(this);

    EmitCs<CsFamily::Control>([] (MtlContext* ctx) {
      ctx->beginRecording();
    });

    SynchronizeCsThread(DxvkCsThread::SynchronizeAll);

    if (!(BehaviorFlags & D3DCREATE_FPU_PRESERVE))
      SetupFPU();


    CreateConstantBuffers();

    m_availableMemory = DetermineInitialTextureMemory();
    m_memStats = m_dxvkDevice->memoryProfile().statsInterval != 0u;
    m_hitchMs  = hitch::thresholdFromEnv();

    m_stagingPool.setCapacity(m_dxvkDevice->memoryProfile().stagingBlocks);
    m_stagingMaxInFlight = MtlDeviceSize(env::is32BitHostPlatform()
      ? std::min(m_dxvkDevice->memoryProfile().stagingInFlightMB, 30u)
      : m_dxvkDevice->memoryProfile().stagingInFlightMB) << 20u;


    m_dirty.set(D3D9DeviceDirtyFlag::Framebuffer,
                D3D9DeviceDirtyFlag::ClipPlanes,
                D3D9DeviceDirtyFlag::DepthStencilState,
                D3D9DeviceDirtyFlag::BlendState,
                D3D9DeviceDirtyFlag::RasterizerState,
                D3D9DeviceDirtyFlag::DepthBias,
                D3D9DeviceDirtyFlag::AlphaTestState,
                D3D9DeviceDirtyFlag::InputLayout,
                D3D9DeviceDirtyFlag::ViewportScissor,
                D3D9DeviceDirtyFlag::MultiSampleState,
                D3D9DeviceDirtyFlag::Fog,
                D3D9DeviceDirtyFlag::FFVertexData,
                D3D9DeviceDirtyFlag::FFVertexBlend,
                D3D9DeviceDirtyFlag::FFPixelShader,
                D3D9DeviceDirtyFlag::FFViewport,
                D3D9DeviceDirtyFlag::SharedPixelShaderData,
                D3D9DeviceDirtyFlag::DepthBounds,
                D3D9DeviceDirtyFlag::PointScale,
                D3D9DeviceDirtyFlag::SpecializationEntries);

    m_specData.setDrefScale(m_d3d9Options.drefScaling);

    BindFFUbershader<D3D9ShaderType::VertexShader>();
    BindFFUbershader<D3D9ShaderType::PixelShader>();

    m_unlockAdditionalFormats = m_parent->HasFormatsUnlocked();

    StartShaderStore();
  }


  D3D9DeviceEx::~D3D9DeviceEx() {
    // D9MT_RT_SAMPLE: the sampler's last window, first, so it holds none of the teardown. At
    // process exit it isn't waited for (its thread has been ended already)
    if (unlikely(m_rtSample.stop != nullptr))
      rtsample::stop(m_rtSample, !this_thread::isInModuleDetachment());

    if (m_dbg.dumpFile)
      std::fclose(m_dbg.dumpFile);
    if (m_dbg.logFile)
      std::fclose(m_dbg.logFile);

    if (this_thread::isInModuleDetachment())
      return;

    {
      ExitScope trace("cs-sync enter", "cs-sync leave");
      ExecuteFlush(stats::FlushOrigin::Other, true);
      SynchronizeCsThread(DxvkCsThread::SynchronizeAll);
    }

    // Stops the prewarm and writes the file while shaders, the compiler and
    // the CS thread are all still alive.
    if (m_stateCache != nullptr)
      m_stateCache->shutdown();

    // D9MT_PROFILE: the session's restores (a game that exits without
    // releasing the device has only its RESTORE lines).
    if (unlikely(hitch::g_enabled)) {
      Logger::warn(rstore::summary(m_dxvkDevice->renderStats().snapshot().v[rstats::Frames],
        m_dxvkDevice->restoreLog().snapshot()));
      Logger::warn(m_xferStats.summary());
    }

    if (m_annotation)
      delete m_annotation;

    delete m_initializer;

    m_dxvkDevice->waitForIdle();
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::QueryInterface(REFIID riid, void** ppvObject) {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    bool extended = m_parent->IsExtended()
                 && riid == __uuidof(IDirect3DDevice9Ex);

    if (riid == __uuidof(IUnknown)
     || riid == __uuidof(IDirect3DDevice9)
     || extended) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (riid == __uuidof(IDxvkD3D8Bridge)) {
      *ppvObject = ref(&m_d3d8Bridge);
      return S_OK;
    }


    if (riid == __uuidof(IDirect3DDevice9Ex))
      return E_NOINTERFACE;

    if (logQueryInterfaceError(__uuidof(IDirect3DDevice9), riid)) {
      Logger::warn("D3D9DeviceEx::QueryInterface: Unknown interface query");
      Logger::warn(str::format(riid));
    }

    return E_NOINTERFACE;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::TestCooperativeLevel() {
    D3D9DeviceLock lock = LockDevice();

    if (likely(m_deviceLostState == D3D9DeviceLostState::Ok)) {
      return D3D_OK;
    } else if (m_deviceLostState == D3D9DeviceLostState::NotReset) {
      return D3DERR_DEVICENOTRESET;
    } else {
      return D3DERR_DEVICELOST;
    }
  }


  UINT    STDMETHODCALLTYPE D3D9DeviceEx::GetAvailableTextureMem() {

    constexpr UINT range = 0xfff00000;

    int64_t memory = std::min(std::max<int64_t>(m_availableMemory.load(), 0), static_cast<int64_t>(range));

    return UINT(memory) & range;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::EvictManagedResources() {
    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetDirect3D(IDirect3D9** ppD3D9) {
    if (ppD3D9 == nullptr)
      return D3DERR_INVALIDCALL;

    *ppD3D9 = m_parent.ref();
    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetDeviceCaps(D3DCAPS9* pCaps) {
    if (pCaps == nullptr)
      return D3DERR_INVALIDCALL;

    m_adapter->GetDeviceCaps(m_deviceType, pCaps);

    pCaps->MaxVertexBlendMatrixIndex = m_isSWVP ? 255 : 8;

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetDisplayMode(UINT iSwapChain, D3DDISPLAYMODE* pMode) {
    if (unlikely(iSwapChain != 0))
      return D3DERR_INVALIDCALL;

    return m_implicitSwapchain->GetDisplayMode(pMode);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetCreationParameters(D3DDEVICE_CREATION_PARAMETERS *pParameters) {
    if (pParameters == nullptr)
      return D3DERR_INVALIDCALL;

    pParameters->AdapterOrdinal = m_adapter->GetOrdinal();
    pParameters->BehaviorFlags  = m_behaviorFlags;
    pParameters->DeviceType     = m_deviceType;
    pParameters->hFocusWindow   = m_window;

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetCursorProperties(
          UINT               XHotSpot,
          UINT               YHotSpot,
          IDirect3DSurface9* pCursorBitmap) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(pCursorBitmap == nullptr))
      return D3DERR_INVALIDCALL;

    auto* cursorTex = GetCommonTexture(pCursorBitmap);
    if (unlikely(cursorTex->Desc()->Format != D3D9Format::A8R8G8B8))
      return D3DERR_INVALIDCALL;

    const uint32_t inputWidth  = cursorTex->Desc()->Width;
    const uint32_t inputHeight = cursorTex->Desc()->Height;

    if (unlikely((inputWidth  && (inputWidth  & (inputWidth  - 1)))
              || (inputHeight && (inputHeight & (inputHeight - 1)))))
      return D3DERR_INVALIDCALL;

    if (unlikely((inputWidth  && (XHotSpot > inputWidth  - 1))
              || (inputHeight && (YHotSpot > inputHeight - 1))))
      return D3DERR_INVALIDCALL;

    D3DDISPLAYMODEEX mode = { };
    mode.Size = sizeof(D3DDISPLAYMODEEX);
    m_adapter->GetAdapterDisplayModeEx(&mode, nullptr);

    if (unlikely(inputWidth  > mode.Width
              || inputHeight > mode.Height))
      return D3DERR_INVALIDCALL;

    D3DPRESENT_PARAMETERS params;
    m_implicitSwapchain->GetPresentParameters(&params);

    const bool hwCursor = (inputWidth  == HardwareCursorWidth &&
                           inputHeight == HardwareCursorHeight)
                          || params.Windowed;

    D3DLOCKED_BOX lockedBox;
    HRESULT hr = LockImage(cursorTex, 0, 0, &lockedBox, nullptr, D3DLOCK_READONLY);
    if (unlikely(FAILED(hr)))
      return hr;

    const uint8_t* data = reinterpret_cast<const uint8_t*>(lockedBox.pBits);

    if (hwCursor) {
      CursorBitmap bitmap = { 0 };
      const size_t copyPitch = std::min<size_t>(
        HardwareCursorPitch,
        inputWidth * HardwareCursorFormatSize);
      const size_t copyHeight = std::min<size_t>(
        HardwareCursorHeight,
        inputHeight);

      for (uint32_t h = 0; h < copyHeight; h++)
        std::memcpy(&bitmap[h * HardwareCursorPitch], &data[h * lockedBox.RowPitch], copyPitch);

      hr = UnlockImage(cursorTex, 0, 0);
      if (unlikely(FAILED(hr)))
        return hr;

      m_cursor.SetHardwareCursor(XHotSpot, YHotSpot, bitmap);
    } else {
      const size_t copyPitch = inputWidth * HardwareCursorFormatSize;
      std::vector<uint8_t> bitmap(inputHeight * copyPitch, 0);

      for (uint32_t h = 0; h < inputHeight; h++)
        std::memcpy(&bitmap[h * copyPitch], &data[h * lockedBox.RowPitch], copyPitch);

      hr = UnlockImage(cursorTex, 0, 0);
      if (unlikely(FAILED(hr)))
        return hr;

      m_implicitSwapchain->SetCursorTexture(inputWidth, inputHeight, &bitmap[0]);

      m_cursor.SetSoftwareCursor(XHotSpot, YHotSpot, inputWidth, inputHeight);
    }

    return D3D_OK;
  }


  void    STDMETHODCALLTYPE D3D9DeviceEx::SetCursorPosition(int X, int Y, DWORD Flags) {
    D3D9DeviceLock lock = LockDevice();

    m_cursor.UpdateCursor(X, Y);
  }


  BOOL    STDMETHODCALLTYPE D3D9DeviceEx::ShowCursor(BOOL bShow) {
    D3D9DeviceLock lock = LockDevice();

    return m_cursor.ShowCursor(bShow);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::CreateAdditionalSwapChain(
          D3DPRESENT_PARAMETERS* pPresentationParameters,
          IDirect3DSwapChain9**  ppSwapChain) {
    return CreateAdditionalSwapChainEx(pPresentationParameters, nullptr, ppSwapChain);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetSwapChain(UINT iSwapChain, IDirect3DSwapChain9** pSwapChain) {
    D3D9DeviceLock lock = LockDevice();

    InitReturnPtr(pSwapChain);

    if (unlikely(pSwapChain == nullptr))
      return D3DERR_INVALIDCALL;


    if (unlikely(iSwapChain != 0))
      return D3DERR_INVALIDCALL;

    *pSwapChain = static_cast<IDirect3DSwapChain9*>(m_implicitSwapchain.ref());

    return D3D_OK;
  }


  UINT    STDMETHODCALLTYPE D3D9DeviceEx::GetNumberOfSwapChains() {

    return 1;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::Reset(D3DPRESENT_PARAMETERS* pPresentationParameters) {
    D3D9DeviceLock lock = LockDevice();

    Logger::info("Device reset");
    m_deviceLostState = D3D9DeviceLostState::Ok;

    HRESULT hr;
    if (likely(m_deviceType != D3DDEVTYPE_NULLREF)) {
      hr = m_parent->ValidatePresentationParameters(pPresentationParameters);

      if (unlikely(FAILED(hr)))
        return hr;
    }

    if (unlikely(m_scene.active()))
      ReleaseSceneScale();

    if (!IsExtended()) {
      ResetState(pPresentationParameters);
      m_implicitSwapchain->DestroyBackBuffers();
      m_autoDepthStencil = nullptr;

      EmitCs<CsFamily::Geometry>([] (MtlContext* ctx) {
        ctx->bindIndexBuffer(MtlBufferSlice(), MtlIndexType::Uint32);

        for (uint32_t i = 0; i < caps::MaxStreams; i++)
          ctx->bindVertexBuffer(i, MtlBufferSlice(), 0);
      });

      m_inScene = false;
    } else {
      const float MinZ = m_state.viewport.MinZ;
      const float MaxZ = m_state.viewport.MaxZ;

      for (uint32_t i = 0; i < caps::MaxSimultaneousRenderTargets; i++) {
        SetRenderTargetInternal(i, nullptr);
      }

      m_state.viewport.MinZ = MinZ;
      m_state.viewport.MaxZ = MaxZ;

      SetDepthStencilSurface(nullptr);
    }

    m_cursor.ResetCursor();

    if (unlikely(m_losableResourceCounter.load() != 0 && !IsExtended() && m_d3d9Options.countLosableResources)) {
      Logger::warn(str::format("Device reset failed because device still has alive losable resources: Device not reset. Remaining resources: ", m_losableResourceCounter.load()));
      m_deviceLostState = D3D9DeviceLostState::NotReset;
      return m_isD3D8Compatible ? D3DERR_DEVICELOST : D3DERR_INVALIDCALL;
    }

    hr = ResetSwapChain(pPresentationParameters, nullptr);
    if (unlikely(FAILED(hr))) {
      if (!IsExtended()) {
        Logger::warn("Device reset failed: Device not reset");
        m_deviceLostState = D3D9DeviceLostState::NotReset;
      }
      return hr;
    }

    ExecuteFlush(stats::FlushOrigin::Other, true);
    SynchronizeCsThread(DxvkCsThread::SynchronizeAll);
    BeginPresent();   // no hint is held until the next Present, as on a new device

    if (m_d3d9Options.deferSurfaceCreation)
      m_resetCtr++;

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::Present(
    const RECT*    pSourceRect,
    const RECT*    pDestRect,
          HWND     hDestWindowOverride,
    const RGNDATA* pDirtyRegion) {
    return PresentEx(
      pSourceRect,
      pDestRect,
      hDestWindowOverride,
      pDirtyRegion,
      0);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetBackBuffer(
          UINT                iSwapChain,
          UINT                iBackBuffer,
          D3DBACKBUFFER_TYPE  Type,
          IDirect3DSurface9** ppBackBuffer) {
    InitReturnPtr(ppBackBuffer);

    if (unlikely(iSwapChain != 0))
      return D3DERR_INVALIDCALL;

    return m_implicitSwapchain->GetBackBuffer(iBackBuffer, Type, ppBackBuffer);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetRasterStatus(UINT iSwapChain, D3DRASTER_STATUS* pRasterStatus) {
    if (unlikely(iSwapChain != 0))
      return D3DERR_INVALIDCALL;

    return m_implicitSwapchain->GetRasterStatus(pRasterStatus);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetDialogBoxMode(BOOL bEnableDialogs) {
    return m_implicitSwapchain->SetDialogBoxMode(bEnableDialogs);
  }


  void    STDMETHODCALLTYPE D3D9DeviceEx::SetGammaRamp(
          UINT          iSwapChain,
          DWORD         Flags,
    const D3DGAMMARAMP* pRamp) {
    if (unlikely(iSwapChain != 0))
      return;

    m_implicitSwapchain->SetGammaRamp(Flags, pRamp);
  }


  void    STDMETHODCALLTYPE D3D9DeviceEx::GetGammaRamp(UINT iSwapChain, D3DGAMMARAMP* pRamp) {
    if (unlikely(iSwapChain != 0))
      return;

    m_implicitSwapchain->GetGammaRamp(pRamp);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::CreateTexture(
          UINT                Width,
          UINT                Height,
          UINT                Levels,
          DWORD               Usage,
          D3DFORMAT           Format,
          D3DPOOL             Pool,
          IDirect3DTexture9** ppTexture,
          HANDLE*             pSharedHandle) {
    InitReturnPtr(ppTexture);

    if (unlikely(ppTexture == nullptr))
      return D3DERR_INVALIDCALL;

    D3D9_COMMON_TEXTURE_DESC desc;
    desc.Width              = Width;
    desc.Height             = Height;
    desc.Depth              = 1;
    desc.ArraySize          = 1;
    desc.MipLevels          = Levels;
    desc.Usage              = Usage;
    desc.Format             = EnumerateFormat(Format);
    desc.Pool               = Pool;
    desc.Discard            = FALSE;
    desc.MultiSample        = D3DMULTISAMPLE_NONE;
    desc.MultisampleQuality = 0;
    desc.IsBackBuffer       = FALSE;
    desc.IsAttachmentOnly   = FALSE;
    desc.IsLockable         = Pool != D3DPOOL_DEFAULT
                            || (Usage & D3DUSAGE_DYNAMIC)
                            || IsVendorFormat(EnumerateFormat(Format));

    if (unlikely(m_d3d9Options.sceneScale && (Usage & D3DUSAGE_RENDERTARGET) && Levels == 1
              && !(Usage & D3DUSAGE_AUTOGENMIPMAP))) {
      D3D9DeviceLock lock = LockDevice();
      if (m_scene.active() && m_scene.native == MtlExtent2D{Width, Height})
        desc.sceneExtent = m_scene.scaled;
    }

    HRESULT hr = D3D9CommonTexture::NormalizeTextureProperties(this, D3DRTYPE_TEXTURE, &desc);
    if (FAILED(hr))
      return hr;

    try {
      void* initialData = nullptr;

      if (unlikely(pSharedHandle != nullptr && Pool == D3DPOOL_SYSTEMMEM && Levels == 1)) {
        initialData = *(reinterpret_cast<void**>(pSharedHandle));
        pSharedHandle = nullptr;
      }

      if (unlikely(pSharedHandle != nullptr && Pool != D3DPOOL_DEFAULT))
        return D3DERR_INVALIDCALL;

      if (unlikely(pSharedHandle != nullptr && *pSharedHandle != nullptr &&
                   !ValidateSharedTexture(*pSharedHandle, D3DRTYPE_TEXTURE, desc)))
        return E_INVALIDARG;

      hitch::Scope hs(m_hitch, hitch::TexCreate, true);
      const Com<D3D9Texture2D> texture = new D3D9Texture2D(this, &desc, IsExtended(), pSharedHandle);

      m_initializer->InitTexture(texture->GetCommonTexture(), initialData);
      *ppTexture = texture.ref();
      hs.addBytes(texture->GetCommonTexture()->GetTotalSize());

      if (desc.Pool == D3DPOOL_DEFAULT)
        m_losableResourceCounter++;

      return D3D_OK;
    }
    catch (const DxvkError& e) {
      Logger::err(e.message());
      return D3DERR_OUTOFVIDEOMEMORY;
    }
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::CreateVolumeTexture(
          UINT                      Width,
          UINT                      Height,
          UINT                      Depth,
          UINT                      Levels,
          DWORD                     Usage,
          D3DFORMAT                 Format,
          D3DPOOL                   Pool,
          IDirect3DVolumeTexture9** ppVolumeTexture,
          HANDLE*                   pSharedHandle) {
    InitReturnPtr(ppVolumeTexture);

    if (unlikely(ppVolumeTexture == nullptr))
      return D3DERR_INVALIDCALL;

    if (unlikely(pSharedHandle != nullptr && Pool != D3DPOOL_DEFAULT))
      return D3DERR_INVALIDCALL;

    if (unlikely(pSharedHandle))
        Logger::err("CreateVolumeTexture: Shared volume textures not supported");

    D3D9_COMMON_TEXTURE_DESC desc;
    desc.Width              = Width;
    desc.Height             = Height;
    desc.Depth              = Depth;
    desc.ArraySize          = 1;
    desc.MipLevels          = Levels;
    desc.Usage              = Usage;
    desc.Format             = EnumerateFormat(Format);
    desc.Pool               = Pool;
    desc.Discard            = FALSE;
    desc.MultiSample        = D3DMULTISAMPLE_NONE;
    desc.MultisampleQuality = 0;
    desc.IsBackBuffer       = FALSE;
    desc.IsAttachmentOnly   = FALSE;
    desc.IsLockable         = Pool != D3DPOOL_DEFAULT
                            || (Usage & D3DUSAGE_DYNAMIC);

    HRESULT hr = D3D9CommonTexture::NormalizeTextureProperties(this, D3DRTYPE_VOLUMETEXTURE, &desc);
    if (FAILED(hr))
      return hr;

    if (unlikely(pSharedHandle != nullptr && *pSharedHandle != nullptr &&
                 !ValidateSharedTexture(*pSharedHandle, D3DRTYPE_VOLUMETEXTURE, desc)))
      return E_INVALIDARG;

    try {
      hitch::Scope hs(m_hitch, hitch::TexCreate, true);
      const Com<D3D9Texture3D> texture = new D3D9Texture3D(this, &desc, IsExtended());
      m_initializer->InitTexture(texture->GetCommonTexture());
      *ppVolumeTexture = texture.ref();
      hs.addBytes(texture->GetCommonTexture()->GetTotalSize());

      if (desc.Pool == D3DPOOL_DEFAULT)
        m_losableResourceCounter++;

      return D3D_OK;
    }
    catch (const DxvkError& e) {
      Logger::err(e.message());
      return D3DERR_OUTOFVIDEOMEMORY;
    }
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::CreateCubeTexture(
          UINT                    EdgeLength,
          UINT                    Levels,
          DWORD                   Usage,
          D3DFORMAT               Format,
          D3DPOOL                 Pool,
          IDirect3DCubeTexture9** ppCubeTexture,
          HANDLE*                 pSharedHandle) {
    InitReturnPtr(ppCubeTexture);

    if (unlikely(ppCubeTexture == nullptr))
      return D3DERR_INVALIDCALL;

    if (unlikely(pSharedHandle != nullptr && Pool != D3DPOOL_DEFAULT))
      return D3DERR_INVALIDCALL;

    if (unlikely(pSharedHandle))
        Logger::err("CreateCubeTexture: Shared cube textures not supported");

    D3D9_COMMON_TEXTURE_DESC desc;
    desc.Width              = EdgeLength;
    desc.Height             = EdgeLength;
    desc.Depth              = 1;
    desc.ArraySize          = 6;
    desc.MipLevels          = Levels;
    desc.Usage              = Usage;
    desc.Format             = EnumerateFormat(Format);
    desc.Pool               = Pool;
    desc.Discard            = FALSE;
    desc.MultiSample        = D3DMULTISAMPLE_NONE;
    desc.MultisampleQuality = 0;
    desc.IsBackBuffer       = FALSE;
    desc.IsAttachmentOnly   = FALSE;
    desc.IsLockable         = Pool != D3DPOOL_DEFAULT
                            || (Usage & D3DUSAGE_DYNAMIC)
                            || IsVendorFormat(EnumerateFormat(Format));

    HRESULT hr = D3D9CommonTexture::NormalizeTextureProperties(this, D3DRTYPE_CUBETEXTURE, &desc);
    if (FAILED(hr))
      return hr;

    if (unlikely(pSharedHandle != nullptr && *pSharedHandle != nullptr &&
                 !ValidateSharedTexture(*pSharedHandle, D3DRTYPE_CUBETEXTURE, desc)))
      return E_INVALIDARG;

    try {
      hitch::Scope hs(m_hitch, hitch::TexCreate, true);
      const Com<D3D9TextureCube> texture = new D3D9TextureCube(this, &desc, IsExtended());
      m_initializer->InitTexture(texture->GetCommonTexture());
      *ppCubeTexture = texture.ref();
      hs.addBytes(texture->GetCommonTexture()->GetTotalSize());

      if (desc.Pool == D3DPOOL_DEFAULT)
        m_losableResourceCounter++;

      return D3D_OK;
    }
    catch (const DxvkError& e) {
      Logger::err(e.message());
      return D3DERR_OUTOFVIDEOMEMORY;
    }
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::CreateVertexBuffer(
          UINT                     Length,
          DWORD                    Usage,
          DWORD                    FVF,
          D3DPOOL                  Pool,
          IDirect3DVertexBuffer9** ppVertexBuffer,
          HANDLE*                  pSharedHandle) {
    InitReturnPtr(ppVertexBuffer);

    if (unlikely(ppVertexBuffer == nullptr))
      return D3DERR_INVALIDCALL;

    if (unlikely(pSharedHandle != nullptr && Pool != D3DPOOL_DEFAULT))
      return D3DERR_NOTAVAILABLE;

    if (unlikely(pSharedHandle))
        Logger::err("CreateVertexBuffer: Shared vertex buffers not supported");

    D3D9_BUFFER_DESC desc;
    desc.Format = D3D9Format::VERTEXDATA;
    desc.FVF    = FVF;
    desc.Pool   = Pool;
    desc.Size   = Length;
    desc.Type   = D3DRTYPE_VERTEXBUFFER;
    desc.Usage  = Usage;

    if (FAILED(D3D9CommonBuffer::ValidateBufferProperties(&desc, IsExtended())))
      return D3DERR_INVALIDCALL;

    if (unlikely(pSharedHandle != nullptr && *pSharedHandle != nullptr &&
                 !ValidateSharedBuffer(*pSharedHandle, desc)))
      return E_INVALIDARG;

    try {
      hitch::Scope hs(m_hitch, hitch::BufCreate, true);
      hs.addBytes(desc.Size);
      const Com<D3D9VertexBuffer> buffer = new D3D9VertexBuffer(this, &desc, IsExtended());
      m_initializer->InitBuffer(buffer->GetCommonBuffer());
      *ppVertexBuffer = buffer.ref();

      if (desc.Pool == D3DPOOL_DEFAULT)
        m_losableResourceCounter++;

      return D3D_OK;
    }
    catch (const D3D9BufferAllocationError& e) {
      Logger::err(e.message());
      return D3DERR_OUTOFVIDEOMEMORY;
    }
    catch (const DxvkError & e) {
      Logger::err(e.message());
      return D3DERR_INVALIDCALL;
    }
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::CreateIndexBuffer(
          UINT                    Length,
          DWORD                   Usage,
          D3DFORMAT               Format,
          D3DPOOL                 Pool,
          IDirect3DIndexBuffer9** ppIndexBuffer,
          HANDLE*                 pSharedHandle) {
    InitReturnPtr(ppIndexBuffer);

    if (unlikely(ppIndexBuffer == nullptr))
      return D3DERR_INVALIDCALL;

    if (unlikely(pSharedHandle != nullptr && Pool != D3DPOOL_DEFAULT))
      return D3DERR_NOTAVAILABLE;

    if (unlikely(pSharedHandle))
        Logger::err("CreateIndexBuffer: Shared index buffers not supported");

    D3D9_BUFFER_DESC desc;
    desc.Format = EnumerateFormat(Format);
    desc.Pool   = Pool;
    desc.Size   = Length;
    desc.Type   = D3DRTYPE_INDEXBUFFER;
    desc.Usage  = Usage;

    if (FAILED(D3D9CommonBuffer::ValidateBufferProperties(&desc, IsExtended())))
      return D3DERR_INVALIDCALL;

    if (unlikely(pSharedHandle != nullptr && *pSharedHandle != nullptr &&
                 !ValidateSharedBuffer(*pSharedHandle, desc)))
      return E_INVALIDARG;

    try {
      hitch::Scope hs(m_hitch, hitch::BufCreate, true);
      hs.addBytes(desc.Size);
      const Com<D3D9IndexBuffer> buffer = new D3D9IndexBuffer(this, &desc, IsExtended());
      m_initializer->InitBuffer(buffer->GetCommonBuffer());
      *ppIndexBuffer = buffer.ref();

      if (desc.Pool == D3DPOOL_DEFAULT)
        m_losableResourceCounter++;

      return D3D_OK;
    }
    catch (const D3D9BufferAllocationError& e) {
      Logger::err(e.message());
      return D3DERR_OUTOFVIDEOMEMORY;
    }
    catch (const DxvkError & e) {
      Logger::err(e.message());
      return D3DERR_INVALIDCALL;
    }
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::CreateRenderTarget(
          UINT                Width,
          UINT                Height,
          D3DFORMAT           Format,
          D3DMULTISAMPLE_TYPE MultiSample,
          DWORD               MultisampleQuality,
          BOOL                Lockable,
          IDirect3DSurface9** ppSurface,
          HANDLE*             pSharedHandle) {
    return CreateRenderTargetEx(
      Width,
      Height,
      Format,
      MultiSample,
      MultisampleQuality,
      Lockable,
      ppSurface,
      pSharedHandle,
      0);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::CreateDepthStencilSurface(
          UINT                Width,
          UINT                Height,
          D3DFORMAT           Format,
          D3DMULTISAMPLE_TYPE MultiSample,
          DWORD               MultisampleQuality,
          BOOL                Discard,
          IDirect3DSurface9** ppSurface,
          HANDLE*             pSharedHandle) {
    return CreateDepthStencilSurfaceEx(
      Width,
      Height,
      Format,
      MultiSample,
      MultisampleQuality,
      Discard,
      ppSurface,
      pSharedHandle,
      0);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::UpdateSurface(
          IDirect3DSurface9* pSourceSurface,
    const RECT*              pSourceRect,
          IDirect3DSurface9* pDestinationSurface,
    const POINT*             pDestPoint) {
    D3D9DeviceLock lock = LockDevice();

    D3D9Surface* src = static_cast<D3D9Surface*>(pSourceSurface);
    D3D9Surface* dst = static_cast<D3D9Surface*>(pDestinationSurface);

    if (unlikely(src == nullptr || dst == nullptr))
      return D3DERR_INVALIDCALL;

    D3D9CommonTexture* srcTextureInfo = src->GetCommonTexture();
    D3D9CommonTexture* dstTextureInfo = dst->GetCommonTexture();

    if (unlikely(dstTextureInfo->Desc()->isSceneScaled()))
      return D3DERR_INVALIDCALL;

    if (unlikely(srcTextureInfo->Desc()->Pool != D3DPOOL_SYSTEMMEM || dstTextureInfo->Desc()->Pool != D3DPOOL_DEFAULT))
      return D3DERR_INVALIDCALL;

    // discardDepthAtPresent: an upload into part of the implicit depth-stencil keeps the rest of it
    if (unlikely(m_dsGuard.watching()) && dst == m_autoDepthStencil.ptr())
      NoteDsUse(DsUse::Kind::UpdateSurface);

    if (unlikely(srcTextureInfo->Desc()->Format != dstTextureInfo->Desc()->Format))
      return D3DERR_INVALIDCALL;

    if (unlikely(srcTextureInfo->Desc()->MultiSample != D3DMULTISAMPLE_NONE))
      return D3DERR_INVALIDCALL;

    if (unlikely(dstTextureInfo->Desc()->MultiSample != D3DMULTISAMPLE_NONE))
      return D3DERR_INVALIDCALL;

    const MtlFormatInfo* formatInfo = lookupFormatInfo(dstTextureInfo->GetFormatMapping().FormatColor);

    MtlOrigin srcOffset = { 0u, 0u, 0u };
    MtlOrigin dstOffset = { 0u, 0u, 0u };
    MtlExtent3D texLevelExtent = srcTextureInfo->GetExtentMip(src->GetSubresource());
    MtlExtent3D extent = texLevelExtent;

    if (pSourceRect != nullptr) {
      srcOffset = { pSourceRect->left,
                    pSourceRect->top,
                    0u };

      extent = { uint32_t(pSourceRect->right - pSourceRect->left), uint32_t(pSourceRect->bottom - pSourceRect->top), 1 };

      const bool extentAligned = extent.width % formatInfo->blockWidth == 0
        && extent.height % formatInfo->blockHeight == 0;

      if (pSourceRect->left < 0
        || pSourceRect->top < 0
        || pSourceRect->right <= pSourceRect->left
        || pSourceRect->bottom <= pSourceRect->top
        || pSourceRect->left % formatInfo->blockWidth != 0
        || pSourceRect->top % formatInfo->blockHeight != 0
        || (extent != texLevelExtent && !extentAligned))
        return D3DERR_INVALIDCALL;
    }

    if (pDestPoint != nullptr) {
      if (pDestPoint->x % formatInfo->blockWidth != 0
        || pDestPoint->y % formatInfo->blockHeight != 0
        || pDestPoint->x < 0
        || pDestPoint->y < 0)
        return D3DERR_INVALIDCALL;

      dstOffset = { pDestPoint->x,
                    pDestPoint->y,
                    0u };
    }

    if (unlikely(dstTextureInfo->GetFormatMapping().ConversionFormatInfo.FormatType != D3D9ConversionFormat_None)) {
      auto dstExtent = dstTextureInfo->GetExtentMip(dst->GetSubresource());
      if (srcOffset.x + extent.width > texLevelExtent.width || srcOffset.y + extent.height > texLevelExtent.height
       || dstOffset.x + extent.width > dstExtent.width || dstOffset.y + extent.height > dstExtent.height)
        return D3DERR_INVALIDCALL;
    }

    ProfApi(rstore::Api::UpdateSurface);
    HRESULT hr = UpdateTextureFromBuffer(dstTextureInfo, srcTextureInfo, dst->GetSubresource(), src->GetSubresource(), srcOffset, extent, dstOffset);
    if (unlikely(FAILED(hr)))
      return hr;

    dstTextureInfo->SetNeedsReadback(dst->GetSubresource(), true);

    if (dstTextureInfo->IsAutomaticMip())
      MarkTextureMipsDirty(dstTextureInfo);

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::UpdateTexture(
          IDirect3DBaseTexture9* pSourceTexture,
          IDirect3DBaseTexture9* pDestinationTexture) {
    D3D9DeviceLock lock = LockDevice();

    if (!pDestinationTexture || !pSourceTexture)
      return D3DERR_INVALIDCALL;

    D3D9CommonTexture* dstTexInfo = GetCommonTexture(pDestinationTexture);
    D3D9CommonTexture* srcTexInfo = GetCommonTexture(pSourceTexture);

    if (unlikely(dstTexInfo->Desc()->isSceneScaled()))
      return D3DERR_INVALIDCALL;

    if (unlikely(srcTexInfo->Desc()->Pool != D3DPOOL_SYSTEMMEM || dstTexInfo->Desc()->Pool != D3DPOOL_DEFAULT))
      return D3DERR_INVALIDCALL;

    if (unlikely(srcTexInfo->Desc()->MipLevels < dstTexInfo->Desc()->MipLevels && !dstTexInfo->IsAutomaticMip()))
      return D3DERR_INVALIDCALL;

    if (unlikely(dstTexInfo->Desc()->Format != srcTexInfo->Desc()->Format))
      return D3DERR_INVALIDCALL;

    if (unlikely(srcTexInfo->IsAutomaticMip() && !dstTexInfo->IsAutomaticMip()))
      return D3DERR_INVALIDCALL;

    const Rc<MtlTexture> dstImage  = dstTexInfo->GetImage();
    uint32_t srcMipLevels = srcTexInfo->IsAutomaticMip() ? 1 : srcTexInfo->Desc()->MipLevels;
    uint32_t dstMipLevels = dstTexInfo->IsAutomaticMip() ? 1 : dstTexInfo->Desc()->MipLevels;
    uint32_t arraySlices = std::min(srcTexInfo->Desc()->ArraySize, dstTexInfo->Desc()->ArraySize);

    uint32_t srcMipOffset = 0;
    MtlExtent3D srcFirstMipExtent = srcTexInfo->GetExtent();
    MtlExtent3D dstFirstMipExtent = dstTexInfo->GetExtent();

    if (srcMipLevels > 1 || dstMipLevels > 1) {
      if (srcFirstMipExtent != dstFirstMipExtent) {

        srcMipOffset = srcTexInfo->Desc()->MipLevels - dstMipLevels;
        srcFirstMipExtent = util::computeMipLevelExtent(srcTexInfo->GetExtent(), srcMipOffset);
        dstFirstMipExtent = dstTexInfo->GetExtent();
      }

      if (srcFirstMipExtent != dstFirstMipExtent)
        return D3DERR_INVALIDCALL;
    } else {
      if (unlikely(srcFirstMipExtent.width  > dstFirstMipExtent.width
                || srcFirstMipExtent.height > dstFirstMipExtent.height
                || srcFirstMipExtent.depth  > dstFirstMipExtent.depth))
        Logger::warn("D3D9DeviceEx::UpdateTexture: Source dimensions exceed the destination");
    }

    ProfApi(rstore::Api::UpdateTexture);
    for (uint32_t a = 0; a < arraySlices; a++) {
      const D3DBOX& box = srcTexInfo->GetDirtyBox(a);
      { static int n=0; if (n++<8) Logger::info(str::format(
          "D9MT-UPDTEX box L", box.Left, " T", box.Top, " R", box.Right,
          " B", box.Bottom, " F", box.Front, " K", box.Back)); }
      if (box.Left >= box.Right || box.Top >= box.Bottom || box.Front >= box.Back)
        continue;

      MtlExtent3D mip0Extent = {
        uint32_t(box.Right - box.Left),
        uint32_t(box.Bottom - box.Top),
        uint32_t(box.Back - box.Front)
      };
      MtlOrigin mip0Offset = { int32_t(box.Left), int32_t(box.Top), int32_t(box.Front) };

      for (uint32_t dstMip = 0; dstMip < dstMipLevels; dstMip++) {
        uint32_t srcMip = dstMip + srcMipOffset;
        uint32_t srcSubresource = srcTexInfo->CalcSubresource(a, srcMip);
        uint32_t dstSubresource = dstTexInfo->CalcSubresource(a, dstMip);
        MtlExtent3D extent = util::computeMipLevelExtent(mip0Extent, srcMip);
        MtlOrigin offset = util::computeMipLevelOffset(mip0Offset, srcMip);

        // The source keeps its dirty boxes, so another UpdateTexture copies all of them.
        HRESULT hr = UpdateTextureFromBuffer(dstTexInfo, srcTexInfo, dstSubresource, srcSubresource, offset, extent, offset);
        if (unlikely(FAILED(hr)))
          return hr;

        dstTexInfo->SetNeedsReadback(dstSubresource, true);
      }
    }

    srcTexInfo->ClearDirtyBoxes();
    if (dstTexInfo->IsAutomaticMip() && dstMipLevels != dstTexInfo->Desc()->MipLevels)
      MarkTextureMipsDirty(dstTexInfo);

    ConsiderFlush(GpuFlushType::ImplicitWeakHint, stats::FlushOrigin::Texture);

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetRenderTargetData(
          IDirect3DSurface9* pRenderTarget,
          IDirect3DSurface9* pDestSurface) {
    D3D9DeviceLock lock = LockDevice();
    ProfApi(rstore::Api::GetRenderTargetData);

    if (unlikely(IsDeviceLost())) {
      return D3DERR_DEVICELOST;
    }

    D3D9Surface* src = static_cast<D3D9Surface*>(pRenderTarget);
    D3D9Surface* dst = static_cast<D3D9Surface*>(pDestSurface);

    if (unlikely(src == nullptr || dst == nullptr))
      return D3DERR_INVALIDCALL;

    if (pRenderTarget == pDestSurface)
      return D3D_OK;

    // discardDepthAtPresent: a readback of the implicit depth-stencil reads it
    if (unlikely(m_dsGuard.watching()) && src == m_autoDepthStencil.ptr())
      NoteDsUse(DsUse::Kind::GetRenderTargetData);

    D3D9CommonTexture* dstTexInfo = GetCommonTexture(dst);
    D3D9CommonTexture* srcTexInfo = GetCommonTexture(src);

    if (srcTexInfo->Desc()->Format != dstTexInfo->Desc()->Format)
      return D3DERR_INVALIDCALL;

    if (src->GetSurfaceExtent() != dst->GetSurfaceExtent())
      return D3DERR_INVALIDCALL;

    if (dstTexInfo->Desc()->Pool == D3DPOOL_DEFAULT)
      return this->StretchRect(pRenderTarget, nullptr, pDestSurface, nullptr, D3DTEXF_NONE);

    if (unlikely(srcTexInfo->Desc()->isSceneScaled() || (m_scene.inScene() && src == m_nativeBB))) {
      const auto* desc = srcTexInfo->Desc();
      Com<IDirect3DSurface9> native;
      HRESULT hr = CreateRenderTarget(desc->Width, desc->Height, D3DFORMAT(desc->Format),
        D3DMULTISAMPLE_NONE, 0, FALSE, &native, nullptr);
      if (FAILED(hr))
        return hr;
      hr = StretchRect(src, nullptr, native.ptr(), nullptr, D3DTEXF_LINEAR);
      return FAILED(hr) ? hr : GetRenderTargetData(native.ptr(), dst);
    }

    MtlExtent3D dstTexExtent = dstTexInfo->GetExtentMip(dst->GetMipLevel());
    MtlExtent3D srcTexExtent = srcTexInfo->GetExtentMip(src->GetMipLevel());

    const bool clearDst = dstTexInfo->Desc()->MipLevels > 1
                       || dstTexExtent.width > srcTexExtent.width
                       || dstTexExtent.height > srcTexExtent.height;

    if (unlikely(!dstTexInfo->CreateBuffer(clearDst, dstTexInfo->GetTotalSize())))
      return D3DERR_OUTOFVIDEOMEMORY;
    MtlBufferSlice dstBufferSlice      = dstTexInfo->GetBufferSlice(dst->GetSubresource());
    Rc<MtlTexture> srcImage              = srcTexInfo->GetImage();
    const MtlFormatInfo* srcFormatInfo = lookupFormatInfo(srcImage->info().format);

    const MtlSubresourceLayers srcSubresource = srcTexInfo->GetSubresourceFromIndex(srcFormatInfo->aspects, src->GetSubresource());
    MtlSubresourceLayers srcSubresourceLayers = {
      srcSubresource.aspects,
      srcSubresource.mipLevel,
      srcSubresource.baseLayer, 1 };

    EmitCs<CsFamily::Resource>([
      cBufferSlice  = std::move(dstBufferSlice),
      cImage        = srcImage,
      cSubresources = srcSubresourceLayers,
      cLevelExtent  = srcTexExtent
    ] (MtlContext* ctx) {
      ctx->copyTextureToBuffer(cBufferSlice.buffer(), cBufferSlice.offset(),
        4, 0, MtlFormat::Invalid, cImage, cSubresources,
        MtlOrigin { 0, 0, 0 }, cLevelExtent);
    });

    dstTexInfo->SetNeedsReadback(dst->GetSubresource(), true);
    TrackTextureMappingBufferSequenceNumber(dstTexInfo, dst->GetSubresource());

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetFrontBufferData(UINT iSwapChain, IDirect3DSurface9* pDestSurface) {
    if (unlikely(iSwapChain != 0))
      return D3DERR_INVALIDCALL;

    D3D9DeviceLock lock = LockDevice();
    ProfApi(rstore::Api::GetFrontBufferData);

    return m_mostRecentlyUsedSwapchain->GetFrontBufferData(pDestSurface);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::StretchRect(
          IDirect3DSurface9*   pSourceSurface,
    const RECT*                pSourceRect,
          IDirect3DSurface9*   pDestSurface,
    const RECT*                pDestRect,
          D3DTEXTUREFILTERTYPE Filter) {
    D3D9DeviceLock lock = LockDevice();
    ProfApi(rstore::Api::StretchRect);

    D3D9Surface* dst = static_cast<D3D9Surface*>(pDestSurface);
    D3D9Surface* src = static_cast<D3D9Surface*>(pSourceSurface);

    if (unlikely(src == nullptr || dst == nullptr))
      return D3DERR_INVALIDCALL;

    if (unlikely(src == dst))
      return D3DERR_INVALIDCALL;

    // discardDepthAtPresent: a copy from or into the implicit depth-stencil uses it
    if (unlikely(m_dsGuard.watching())
     && (src == m_autoDepthStencil.ptr() || dst == m_autoDepthStencil.ptr()))
      NoteDsUse(DsUse::Kind::StretchRect);

    src = SceneSurface(src);
    dst = SceneSurface(dst);
    RECT srcRect, dstRect;
    auto scaleBox = [](D3D9Surface* surface, const RECT*& box, RECT& out) {
      auto* desc = surface->GetCommonTexture()->Desc();
      if (!box || !desc->isSceneScaled())
        return;
      auto x = [&](LONG edge) { return LONG(backend::fx::scaleEdge(std::max(0L, edge), desc->Width, desc->sceneExtent.width)); };
      auto y = [&](LONG edge) { return LONG(backend::fx::scaleEdge(std::max(0L, edge), desc->Height, desc->sceneExtent.height)); };
      out = {x(box->left), y(box->top), x(box->right), y(box->bottom)};
      box = &out;
    };
    if (unlikely(m_d3d9Options.sceneScale)) {
      scaleBox(src, pSourceRect, srcRect);
      scaleBox(dst, pDestRect, dstRect);
    }

    bool fastPath = true;

    D3D9CommonTexture* dstTextureInfo = dst->GetCommonTexture();
    D3D9CommonTexture* srcTextureInfo = src->GetCommonTexture();

    if (unlikely(dstTextureInfo->Desc()->Pool != D3DPOOL_DEFAULT ||
                 srcTextureInfo->Desc()->Pool != D3DPOOL_DEFAULT))
      return D3DERR_INVALIDCALL;

    Rc<MtlTexture> dstImage = dstTextureInfo->GetImage();
    Rc<MtlTexture> srcImage = srcTextureInfo->GetImage();

    if (dstImage == nullptr || srcImage == nullptr)
        return D3DERR_INVALIDCALL;

    const MtlFormatInfo* dstFormatInfo = lookupFormatInfo(dstImage->info().format);
    const MtlFormatInfo* srcFormatInfo = lookupFormatInfo(srcImage->info().format);

    const MtlSubresourceLayers dstSubresource = dstTextureInfo->GetSubresourceFromIndex(dstFormatInfo->aspects, dst->GetSubresource());
    const MtlSubresourceLayers srcSubresource = srcTextureInfo->GetSubresourceFromIndex(srcFormatInfo->aspects, src->GetSubresource());

    if (unlikely(Filter != D3DTEXF_NONE && Filter != D3DTEXF_LINEAR && Filter != D3DTEXF_POINT))
      return D3DERR_INVALIDCALL;

    if (unlikely(m_dbg.dumping)) {
      auto rectStr = [] (const RECT* r) {
        return r ? str::format("[", r->left, ",", r->top, ",", r->right, ",", r->bottom, "]")
                 : std::string("[full]");
      };
      DebugEvent(str::format("STRETCH ", DebugSurfaceDesc(srcTextureInfo), rectStr(pSourceRect),
        " -> ", DebugSurfaceDesc(dstTextureInfo), rectStr(pDestRect), " filter=", uint32_t(Filter)));
    }

    MtlExtent3D srcExtent = srcImage->mipLevelExtent(srcSubresource.mipLevel);
    MtlExtent3D dstExtent = dstImage->mipLevelExtent(dstSubresource.mipLevel);

    D3D9Format srcFormat = srcTextureInfo->Desc()->Format;
    D3D9Format dstFormat = dstTextureInfo->Desc()->Format;

    bool similar = AreFormatsSimilar(srcFormat, dstFormat);

    fastPath &= similar;

    auto needsResolve = false;
    if (srcImage->info().sampleCount != dstImage->info().sampleCount) {
      needsResolve = srcImage->info().sampleCount != 1u;
      auto fbBlit = dstImage->info().sampleCount != 1u;
      fastPath &= !fbBlit;
    }

    if (pSourceRect != nullptr) {
      fastPath       &=  (pSourceRect->left   % srcFormatInfo->blockWidth  == 0);
      fastPath       &=  (pSourceRect->right  % srcFormatInfo->blockWidth  == 0);
      fastPath       &=  (pSourceRect->top    % srcFormatInfo->blockHeight == 0);
      fastPath       &=  (pSourceRect->bottom % srcFormatInfo->blockHeight == 0);
    }

    if (pDestRect != nullptr) {
      fastPath       &=  (pDestRect->left     % dstFormatInfo->blockWidth  == 0);
      fastPath       &=  (pDestRect->top      % dstFormatInfo->blockHeight == 0);
    }

    MtlSubresourceLayers dstSubresourceLayers = {
      dstSubresource.aspects,
      dstSubresource.mipLevel,
      dstSubresource.baseLayer, 1 };

    MtlSubresourceLayers srcSubresourceLayers = {
      srcSubresource.aspects,
      srcSubresource.mipLevel,
      srcSubresource.baseLayer, 1 };

    struct MtlBlitRegion {
      MtlSubresourceLayers dstSubresource;
      MtlSubresourceLayers srcSubresource;
      MtlOffset3D          dstOffsets[2];
      MtlOffset3D          srcOffsets[2];
    } blitInfo;
    blitInfo.dstSubresource = dstSubresourceLayers;
    blitInfo.srcSubresource = srcSubresourceLayers;

    blitInfo.dstOffsets[0] = pDestRect != nullptr
      ? MtlOffset3D{ int32_t(pDestRect->left), int32_t(pDestRect->top), 0 }
      : MtlOffset3D{ 0,                        0,                       0 };

    blitInfo.dstOffsets[1] = pDestRect != nullptr
      ? MtlOffset3D{ int32_t(pDestRect->right), int32_t(pDestRect->bottom), 1 }
      : MtlOffset3D{ int32_t(dstExtent.width),  int32_t(dstExtent.height),  1 };

    blitInfo.srcOffsets[0] = pSourceRect != nullptr
      ? MtlOffset3D{ int32_t(pSourceRect->left), int32_t(pSourceRect->top), 0 }
      : MtlOffset3D{ 0,                          0,                         0 };

    blitInfo.srcOffsets[1] = pSourceRect != nullptr
      ? MtlOffset3D{ int32_t(pSourceRect->right), int32_t(pSourceRect->bottom), 1 }
      : MtlOffset3D{ int32_t(srcExtent.width),    int32_t(srcExtent.height),    1 };

    if (unlikely(IsBlitRegionInvalid(blitInfo.srcOffsets, srcExtent)))
      return D3DERR_INVALIDCALL;

    if (unlikely(IsBlitRegionInvalid(blitInfo.dstOffsets, dstExtent)))
      return D3DERR_INVALIDCALL;

    MtlExtent3D srcCopyExtent =
    { uint32_t(blitInfo.srcOffsets[1].x - blitInfo.srcOffsets[0].x),
      uint32_t(blitInfo.srcOffsets[1].y - blitInfo.srcOffsets[0].y),
      uint32_t(blitInfo.srcOffsets[1].z - blitInfo.srcOffsets[0].z) };

    MtlExtent3D dstCopyExtent =
    { uint32_t(blitInfo.dstOffsets[1].x - blitInfo.dstOffsets[0].x),
      uint32_t(blitInfo.dstOffsets[1].y - blitInfo.dstOffsets[0].y),
      uint32_t(blitInfo.dstOffsets[1].z - blitInfo.dstOffsets[0].z) };

    bool srcIsDS = IsDepthStencilFormat(srcFormat);
    bool dstIsDS = IsDepthStencilFormat(dstFormat);
    if (unlikely(srcIsDS || dstIsDS)) {
      if (unlikely(!srcIsDS || !dstIsDS))
        return D3DERR_INVALIDCALL;

      // Depth-stencil copies keep the format (D3D9 converts no depth formats).
      if (unlikely(srcFormat != dstFormat))
        return D3DERR_INVALIDCALL;

      if (unlikely(srcTextureInfo->Desc()->Discard || dstTextureInfo->Desc()->Discard))
        return D3DERR_INVALIDCALL;

      if (unlikely(srcCopyExtent.width != srcExtent.width || srcCopyExtent.height != srcExtent.height))
        return D3DERR_INVALIDCALL;

      if (unlikely(m_inScene))
        return D3DERR_INVALIDCALL;
    }

    bool stretch = srcCopyExtent != dstCopyExtent;

    bool dstHasAttachmentUsage = (dstTextureInfo->Desc()->Usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)) != 0;
    bool dstIsSurface = dstTextureInfo->GetType() == D3DRTYPE_SURFACE;
    if (stretch) {
      if (unlikely(pSourceSurface == pDestSurface))
        return D3DERR_INVALIDCALL;

      if (unlikely(dstIsDS))
        return D3DERR_INVALIDCALL;

      if (unlikely(!dstIsSurface && !dstHasAttachmentUsage))
        return D3DERR_INVALIDCALL;
    } else {
      bool srcIsSurface = srcTextureInfo->GetType() == D3DRTYPE_SURFACE;
      bool srcHasAttachmentUsage = (srcTextureInfo->Desc()->Usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)) != 0;

      bool isCopy = IsExtended()
        && pSourceRect == nullptr && pDestRect == nullptr
        && srcTextureInfo->Desc()->Pool == D3DPOOL_DEFAULT
        && dstTextureInfo->Desc()->Pool == D3DPOOL_DEFAULT
        && srcTextureInfo->Desc()->Format == dstTextureInfo->Desc()->Format;

      if (unlikely((!dstHasAttachmentUsage && (!dstIsSurface || !srcIsSurface || srcHasAttachmentUsage)) && !m_isD3D8Compatible && !isCopy))
        return D3DERR_INVALIDCALL;
    }

    fastPath &= !stretch;

    if (!fastPath || needsResolve) {
      if (dstFormatInfo->flags & MtlFormatFlagCompressed)
        return D3DERR_INVALIDCALL;
    }

    if (fastPath) {
      ProfXfer(needsResolve ? xfer::StretchResolve : xfer::StretchCopy);
      if (needsResolve) {
        static bool s_dsResolveLogged = false;
        if (unlikely(srcIsDS && !s_dsResolveLogged)) {
          s_dsResolveLogged = true;
          Logger::warn(str::format("D3D9DeviceEx::StretchRect: depth-stencil MSAA resolve src=", srcFormat,
            " samples=", srcImage->info().sampleCount, " dst=", dstFormat));
        }
        MtlResolveRegion region;
        region.srcSubresource = blitInfo.srcSubresource;
        region.srcOffset      = MtlOrigin{ blitInfo.srcOffsets[0].x, blitInfo.srcOffsets[0].y, blitInfo.srcOffsets[0].z };
        region.dstSubresource = blitInfo.dstSubresource;
        region.dstOffset      = MtlOrigin{ blitInfo.dstOffsets[0].x, blitInfo.dstOffsets[0].y, blitInfo.dstOffsets[0].z };
        region.extent         = srcCopyExtent;

        // Metal resolves a pass's whole render area into (0,0) of a resolve texture of its
        // size: a colour sub-rect, an offset or a destination of another size resolves the
        // whole source into its resolve image, and the rect is copied from there (as the
        // stretching path below does). A depth-stencil copy is whole-surface (checked above).
        // Where resolve images get no lossless compression (MtlPfvImages, by default on GPUs
        // before Apple10) the destination, a game's image that keeps it, isn't written by the
        // resolve either: every resolve goes through the resolve image and a copy. Only into a
        // destination a resolve can write (render-target usage), so no mode writes a texture the
        // direct resolve leaves alone.
        const bool viaResolveImage = MtlPfvImages::resolveViaImage(
            m_dxvkDevice->deviceInfo().pfvImages, srcIsDS)
          && (dstImage->info().usage & MtlTextureUsageRenderTarget);
        const bool wholeResolve = !viaResolveImage && (srcIsDS
          || (region.srcOffset.x == 0 && region.srcOffset.y == 0
           && region.dstOffset.x == 0 && region.dstOffset.y == 0
           && srcCopyExtent.width  == srcExtent.width  && srcCopyExtent.height == srcExtent.height
           && dstExtent.width      == srcExtent.width  && dstExtent.height     == srcExtent.height));

        if (wholeResolve) {
          EmitCs<CsFamily::Resource>([
            cDstImage    = dstImage,
            cSrcImage    = srcImage,
            cRegion      = region
          ] (MtlContext* ctx) {
            ctx->resolveTexture(cDstImage, cSrcImage, cRegion, cSrcImage->info().format,
              MtlResolveMode::Average, MtlResolveMode::SampleZero);
          });
        } else {
          Rc<MtlTexture> resolved = srcTextureInfo->GetResolveImage();
          if (resolved == nullptr)
            return D3DERR_INVALIDCALL;
          MtlResolveRegion whole;
          whole.srcSubresource = blitInfo.srcSubresource;
          whole.srcOffset      = MtlOrigin{ 0, 0, 0 };
          whole.dstSubresource = blitInfo.srcSubresource;
          whole.dstOffset      = MtlOrigin{ 0, 0, 0 };
          whole.extent         = srcExtent;

          EmitCs<CsFamily::Resource>([
            cDstImage  = dstImage,
            cResolved  = std::move(resolved),
            cSrcImage  = srcImage,
            cWhole     = whole,
            cRegion    = region
          ] (MtlContext* ctx) {
            ctx->resolveTexture(cResolved, cSrcImage, cWhole, cSrcImage->info().format,
              MtlResolveMode::Average, MtlResolveMode::SampleZero);
            ctx->copyTexture(
              cDstImage, cRegion.dstSubresource, cRegion.dstOffset,
              cResolved, cRegion.srcSubresource, cRegion.srcOffset,
              cRegion.extent);
          });
        }
      } else {
        EmitCs<CsFamily::Resource>([
          cDstImage  = dstImage,
          cSrcImage  = srcImage,
          cDstLayers = blitInfo.dstSubresource,
          cSrcLayers = blitInfo.srcSubresource,
          cDstOffset = MtlOrigin{ blitInfo.dstOffsets[0].x, blitInfo.dstOffsets[0].y, blitInfo.dstOffsets[0].z },
          cSrcOffset = MtlOrigin{ blitInfo.srcOffsets[0].x, blitInfo.srcOffsets[0].y, blitInfo.srcOffsets[0].z },
          cExtent    = srcCopyExtent
        ] (MtlContext* ctx) {
          ctx->copyTexture(
            cDstImage, cDstLayers, cDstOffset,
            cSrcImage, cSrcLayers, cSrcOffset,
            cExtent);
        });
      }
    }
    else {
      // The blit renders into the destination.
      if (unlikely(!(dstImage->info().usage & MtlTextureUsageRenderTarget))) {
        ProfXfer(xfer::StretchSkip);
        static bool warned = false;
        if (!warned) {
          warned = true;
          Logger::warn(str::format("D3D9DeviceEx::StretchRect: ", dstFormat,
            " destination without render-target usage, not drawn"));
        }
        return D3D_OK;
      }
      ProfXfer(xfer::StretchBlit);
      if (stretch)
        ProfXfer(xfer::BlitScaled);
      if (stretch && DecodeFilter(Filter) == MtlSamplerFilter::Linear)
        ProfXfer(xfer::BlitLinear);
      if (!similar)
        ProfXfer(xfer::BlitConvert);

      // A multisampled source can't be sampled: resolve it into the
      // texture's single-sampled resolve image first (as DXVK does).
      if (srcImage->info().sampleCount > 1u) {
        ProfXfer(xfer::BlitMsaa);
        Rc<MtlTexture> resolved = srcTextureInfo->GetResolveImage();
        if (resolved == nullptr)
          return D3DERR_INVALIDCALL;
        MtlResolveRegion region;
        region.srcSubresource = blitInfo.srcSubresource;
        region.srcOffset      = MtlOrigin{ 0, 0, 0 };
        region.dstSubresource = blitInfo.srcSubresource;
        region.dstOffset      = MtlOrigin{ 0, 0, 0 };
        region.extent         = srcExtent;
        EmitCs<CsFamily::Resource>([
          cDstImage = resolved,
          cSrcImage = srcImage,
          cRegion   = region
        ] (MtlContext* ctx) {
          ctx->resolveTexture(cDstImage, cSrcImage, cRegion, cSrcImage->info().format,
            MtlResolveMode::Average, MtlResolveMode::SampleZero);
        });
        srcImage = std::move(resolved);
      }

      MtlImageViewKey dstViewInfo;
      dstViewInfo.viewType = MtlTextureViewType::e2DArray;
      dstViewInfo.usage = MtlTextureUsageRenderTarget;
      dstViewInfo.format = dstImage->info().format;
      dstViewInfo.aspects = blitInfo.dstSubresource.aspects;
      dstViewInfo.baseMip = blitInfo.dstSubresource.mipLevel;
      dstViewInfo.mipCount = 1;
      dstViewInfo.baseLayer = blitInfo.dstSubresource.baseLayer;
      dstViewInfo.layerCount = blitInfo.dstSubresource.layerCount;

      MtlImageViewKey srcViewInfo;
      srcViewInfo.viewType = blitInfo.srcSubresource.layerCount > 1u
        ? MtlTextureViewType::e2DArray : MtlTextureViewType::e2D;
      srcViewInfo.usage = MtlTextureUsageShaderRead;
      srcViewInfo.format = srcImage->info().format;
      srcViewInfo.aspects = blitInfo.srcSubresource.aspects;
      srcViewInfo.baseMip = blitInfo.srcSubresource.mipLevel;
      srcViewInfo.mipCount = 1;
      srcViewInfo.baseLayer = blitInfo.srcSubresource.baseLayer;
      srcViewInfo.layerCount = blitInfo.srcSubresource.layerCount;
      // The source format's component mapping, as when sampling it (X8:
      // alpha 1; L8 / A8 / R16F...: their channels), folded with the inverse
      // of the destination's, so that sampling the destination gives what
      // sampling the source did (A8: alpha lands in the stored red channel).
      srcViewInfo.swizzle = ResolveBlitSrcMapping(
        dstTextureInfo->GetMapping().Swizzle, srcTextureInfo->GetMapping().Swizzle);

      EmitCs<CsFamily::Resource>([
        cDstView  = dstImage->createView(dstViewInfo),
        cSrcView  = srcImage->createView(srcViewInfo),
        cBlitInfo = blitInfo,
        cFilter   = stretch ? DecodeFilter(Filter) : MtlSamplerFilter::Nearest
      ] (MtlContext* ctx) {
        ctx->blitTextureView(
          cDstView, cBlitInfo.dstOffsets,
          cSrcView, cBlitInfo.srcOffsets,
          cFilter);
      });
    }

    dstTextureInfo->SetNeedsReadback(dst->GetSubresource(), true);
    MarkTextureWritten(dstTextureInfo);

    if (dstTextureInfo->IsAutomaticMip())
      MarkTextureMipsDirty(dstTextureInfo);

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::ColorFill(
          IDirect3DSurface9* pSurface,
    const RECT*              pRect,
          D3DCOLOR           Color) {
    D3D9DeviceLock lock = LockDevice();
    ProfApi(rstore::Api::ColorFill);

    D3D9Surface* dst = static_cast<D3D9Surface*>(pSurface);

    if (unlikely(dst == nullptr))
      return D3DERR_INVALIDCALL;

    dst = SceneSurface(dst);
    D3D9CommonTexture* dstTextureInfo = dst->GetCommonTexture();

    if (dstTextureInfo->IsNull())
      return D3D_OK;

    if (unlikely(dstTextureInfo->Desc()->Pool != D3DPOOL_DEFAULT))
      return D3DERR_INVALIDCALL;

    // D3D9 fills render targets and off-screen plain surfaces only: a
    // texture's surface needs D3DUSAGE_RENDERTARGET (as on Windows).
    if (unlikely(dstTextureInfo->GetType() != D3DRTYPE_SURFACE
              && !(dstTextureInfo->Desc()->Usage & D3DUSAGE_RENDERTARGET)))
      return D3DERR_INVALIDCALL;

    if (unlikely(m_dbg.dumping))
      DebugEvent(str::format("COLORFILL ", DebugSurfaceDesc(dstTextureInfo),
        pRect ? " rect" : " full", " color=0x", std::hex, Color, std::dec));

    MtlExtent3D mipExtent = dstTextureInfo->GetExtentMip(dst->GetSubresource());

    MtlOrigin offset = MtlOrigin{ 0u, 0u, 0u };
    MtlSize extent = mipExtent;

    if (pRect != nullptr) {
      // Empty, inverted or outside the surface: invalid, nothing filled.
      if (unlikely(pRect->left < 0 || pRect->top < 0
                || pRect->right <= pRect->left || pRect->bottom <= pRect->top
                || uint32_t(pRect->right) > mipExtent.width || uint32_t(pRect->bottom) > mipExtent.height))
        return D3DERR_INVALIDCALL;
      ConvertRect(*pRect, offset, extent);
    }

    if (unlikely(dstTextureInfo->Desc()->isSceneScaled())) {
      auto r = backend::fx::scaleRect({uint32_t(offset.x), uint32_t(offset.y), extent.width, extent.height},
        dst->GetSurfaceExtent(), dstTextureInfo->Desc()->sceneExtent);
      if (!r.width || !r.height)
        return D3D_OK;
      offset = {int32_t(r.x), int32_t(r.y), 0};
      extent = {r.width, r.height, 1};
    }

    MtlClearValue clearValue = { };
    DecodeD3DCOLOR(Color, clearValue.color.float32);
    MapClearColor(dstTextureInfo->GetMapping().Swizzle, clearValue.color.float32);

    Rc<MtlTexture> image = dstTextureInfo->GetImage();

    if (image->formatInfo()->aspects != MtlAspectColor)
      return D3DERR_INVALIDCALL;

    MtlSubresourceLayers subresource = { };
    subresource.aspects = MtlAspectColor;
    subresource.mipLevel = dst->GetMipLevel();

    if (dst->GetFace() == D3D9CommonTexture::AllLayers) {
      subresource.baseLayer = 0u;
      subresource.layerCount = image->info().numLayers;
    } else {
      subresource.baseLayer = dst->GetFace();
      subresource.layerCount = 1u;
    }

    if (image->formatInfo()->flags & MtlFormatFlagCompressed) {
      // Whole blocks of the solid colour, uploaded like texture data: Metal
      // has no view that reinterprets block-compressed data. The rect covers
      // every block it touches.
      uint8_t block[16];
      const uint32_t blockBytes = util::encodeSolidBlock(image->info().format, Color, block);
      if (!blockBytes) {
        ProfXfer(xfer::FillSkip);
        static bool warned = false;
        if (!warned) {
          warned = true;
          Logger::warn(str::format("D3D9DeviceEx::ColorFill: ", dstTextureInfo->Desc()->Format,
            " not filled (BC4/BC5)"));
        }
        return D3D_OK;
      }
      const MtlExtent3D blockSize = util::formatBlockSize(image->formatInfo());
      // Whole blocks only: a rect edge inside a block is invalid, except
      // where it is the mip's edge (as wined3d checks box dimensions).
      if (unlikely(uint32_t(offset.x) % blockSize.width || uint32_t(offset.y) % blockSize.height
                || ((uint32_t(offset.x) + extent.width) % blockSize.width
                 && uint32_t(offset.x) + extent.width != mipExtent.width)
                || ((uint32_t(offset.y) + extent.height) % blockSize.height
                 && uint32_t(offset.y) + extent.height != mipExtent.height)))
        return D3DERR_INVALIDCALL;
      ProfXfer(xfer::FillBc);

      const uint32_t x1 = std::min(uint32_t(offset.x) + extent.width,  mipExtent.width);
      const uint32_t y1 = std::min(uint32_t(offset.y) + extent.height, mipExtent.height);
      if (uint32_t(offset.x) >= x1 || uint32_t(offset.y) >= y1)
        return D3D_OK;
      const uint32_t bx0 = uint32_t(offset.x) / blockSize.width, by0 = uint32_t(offset.y) / blockSize.height;
      const uint32_t bx1 = (x1 + blockSize.width - 1u) / blockSize.width;
      const uint32_t by1 = (y1 + blockSize.height - 1u) / blockSize.height;
      const uint32_t blocks = (bx1 - bx0) * (by1 - by0);

      ThrottleAllocation(stats::StagingUse::Fill);
      D3D9BufferSlice slice = AllocStagingBuffer(MtlDeviceSize(blocks) * blockBytes);
      if (unlikely(slice.mapPtr == nullptr))
        return D3DERR_OUTOFVIDEOMEMORY;

      for (uint32_t i = 0u; i < blocks; i++)
        std::memcpy(static_cast<uint8_t*>(slice.mapPtr) + size_t(i) * blockBytes, block, blockBytes);

      // In texels, ending at the mip's edge where its last block is partial.
      const MtlOrigin copyOffset = MtlOrigin{ int32_t(bx0 * blockSize.width), int32_t(by0 * blockSize.height), 0 };
      const MtlExtent3D copyExtent = {
        std::min(bx1 * blockSize.width,  mipExtent.width)  - uint32_t(copyOffset.x),
        std::min(by1 * blockSize.height, mipExtent.height) - uint32_t(copyOffset.y), 1u };

      EmitStagingCs(stats::StagingUse::Fill, MtlDeviceSize(blocks) * blockBytes, [
        cImage       = std::move(image),
        cSubresource = subresource,
        cSlice       = std::move(slice.slice),
        cOffset      = copyOffset,
        cExtent      = copyExtent
      ] (MtlContext* ctx) {
        ctx->copyBufferToTexture(cImage, cSubresource, cOffset, cExtent,
          cSlice.buffer(), cSlice.offset(), 0, 0, MtlFormat::Invalid);
      });
    } else {
      // Filled by rendering. Render targets and off-screen plain surfaces
      // (render-target usage where the format renders) are all that get
      // here; anything else is left alone rather than rendered into.
      if (unlikely(!(image->info().usage & MtlTextureUsageRenderTarget))) {
        ProfXfer(xfer::FillSkip);
        static bool warned = false;
        if (!warned) {
          warned = true;
          Logger::warn(str::format("D3D9DeviceEx::ColorFill: ", dstTextureInfo->Desc()->Format,
            " surface without render-target usage not filled"));
        }
        return D3D_OK;
      }
      ProfXfer(offset == MtlOrigin() && extent == mipExtent ? xfer::FillRt : xfer::FillRect);
      EmitCs<CsFamily::Target>([
        cImage      = std::move(image),
        cSubresource = subresource,
        cOffset     = offset,
        cExtent     = extent,
        cClearValue = clearValue
      ] (MtlContext* ctx) {
        MtlTextureUsage usage = MtlTextureUsageRenderTarget;

        ctx->ensureTextureUsage(cImage, usage);

        MtlImageViewKey viewKey = { };
        viewKey.viewType = MtlTextureViewType::e2DArray;
        viewKey.format = cImage->info().format;
        viewKey.usage = MtlTextureUsageRenderTarget;
        viewKey.aspects = cSubresource.aspects;
        viewKey.baseMip = cSubresource.mipLevel;
        viewKey.mipCount = 1u;
        viewKey.baseLayer = cSubresource.baseLayer;
        viewKey.layerCount = cSubresource.layerCount;

        Rc<MtlTextureView> view = cImage->createView(viewKey);

        if (cOffset == MtlOrigin() && cExtent == cImage->mipLevelExtent(viewKey.baseMip)) {
          ctx->clearRenderTarget(view, cSubresource.aspects, cClearValue, 0u);
        } else {
          ctx->clearImageView(view, cOffset, cExtent,
            cSubresource.aspects, cClearValue);
        }
      });
    }

    dstTextureInfo->SetNeedsReadback(dst->GetSubresource(), true);

    if (dstTextureInfo->IsAutomaticMip())
      MarkTextureMipsDirty(dstTextureInfo);

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::CreateOffscreenPlainSurface(
    UINT Width,
    UINT Height,
    D3DFORMAT Format,
    D3DPOOL Pool,
    IDirect3DSurface9** ppSurface,
    HANDLE* pSharedHandle) {
    return CreateOffscreenPlainSurfaceEx(
      Width,     Height,
      Format,    Pool,
      ppSurface, pSharedHandle,
      0);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetRenderTarget(
          DWORD              RenderTargetIndex,
          IDirect3DSurface9* pRenderTarget) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(pRenderTarget == nullptr && RenderTargetIndex == 0))
      return D3DERR_INVALIDCALL;

    D3D9Surface* rt = static_cast<D3D9Surface*>(pRenderTarget);
    if (unlikely(rt != nullptr && rt->GetDevice() != this))
      return D3DERR_INVALIDCALL;

    return SetRenderTargetInternal(RenderTargetIndex, pRenderTarget);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetRenderTargetInternal(
          DWORD              RenderTargetIndex,
          IDirect3DSurface9* pRenderTarget) {
    if (unlikely(RenderTargetIndex >= caps::MaxSimultaneousRenderTargets))
      return D3DERR_INVALIDCALL;

    D3D9Surface* rt = static_cast<D3D9Surface*>(pRenderTarget);
    D3D9CommonTexture* texInfo = rt != nullptr
      ? rt->GetCommonTexture()
      : nullptr;

    if (unlikely(rt != nullptr && !(texInfo->Desc()->Usage & D3DUSAGE_RENDERTARGET)))
      return D3DERR_INVALIDCALL;

    if (RenderTargetIndex == 0) {
      if (unlikely(m_scene.active())) {
        if (texInfo && texInfo->Desc()->isSceneScaled() && m_scene.bindScaled())
          m_dirty.set(D3D9DeviceDirtyFlag::Framebuffer);
        m_dirty.set(D3D9DeviceDirtyFlag::ViewportScissor);
      }
      D3DVIEWPORT9 viewport;
      viewport.X       = 0;
      viewport.Y       = 0;
      viewport.MinZ    = 0.0f;
      viewport.MaxZ    = 1.0f;

      RECT scissorRect;
      scissorRect.left    = 0;
      scissorRect.top     = 0;

      if (likely(rt != nullptr)) {
        auto rtSize = rt->GetSurfaceExtent();
        viewport.Width  = rtSize.width;
        viewport.Height = rtSize.height;
        scissorRect.right  = rtSize.width;
        scissorRect.bottom = rtSize.height;
      } else {
        viewport.Width  = 0;
        viewport.Height = 0;
        scissorRect.right  = 0;
        scissorRect.bottom = 0;
      }

      if (m_state.viewport != viewport) {
        m_dirty.set(D3D9DeviceDirtyFlag::FFViewport);
        m_dirty.set(D3D9DeviceDirtyFlag::PointScale);
        m_dirty.set(D3D9DeviceDirtyFlag::ViewportScissor);
        m_state.viewport = viewport;
      }

      if (m_state.scissorRect != scissorRect) {
        m_dirty.set(D3D9DeviceDirtyFlag::ViewportScissor);
        m_state.scissorRect = scissorRect;
      }

      if (m_specData.setAlphaPrecision(GetAlphaTestPrecision(rt)))
        m_dirty.set(D3D9DeviceDirtyFlag::SpecializationEntries);
    }

    if (m_state.renderTargets[RenderTargetIndex] == rt)
      return D3D_OK;

    m_state.renderTargets[RenderTargetIndex] = rt;

    ConsiderFlush(RenderTargetIndex == 0
      ? GpuFlushType::ImplicitStrongHint
      : GpuFlushType::ImplicitWeakHint, stats::FlushOrigin::RenderTarget);

    m_dirty.set(D3D9DeviceDirtyFlag::Framebuffer);

    uint32_t oldAlphaSwizzleRTs = m_rtSlotTracking.hasAlphaSwizzle;
    const uint32_t bit = 1u << RenderTargetIndex;
    m_rtSlotTracking.canBeSampled    &= ~bit;
    m_rtSlotTracking.hasAlphaSwizzle &= ~bit;

    if (texInfo != nullptr) {
      m_rtSlotTracking.canBeSampled |= uint8_t(!texInfo->IsNull() &&
        rt->GetBaseTexture() != nullptr) << RenderTargetIndex;

      m_rtSlotTracking.hasAlphaSwizzle |= uint8_t(texInfo->GetMapping().Swizzle.a == MtlSwizzle::One) << RenderTargetIndex;

      if (texInfo->IsAutomaticMip())
        texInfo->SetNeedsMipGen(true);
    }


    UpdateActiveHazardsRT(std::numeric_limits<uint32_t>::max());

    if (oldAlphaSwizzleRTs != m_rtSlotTracking.hasAlphaSwizzle)
      m_dirty.set(D3D9DeviceDirtyFlag::BlendState);

    if (RenderTargetIndex == 0) {
      UpdateAlphaToCoverangeAndAlphaTest();

      if (likely(texInfo != nullptr)) {
        if (m_alphaTestEnabled)
          m_dirty.set(D3D9DeviceDirtyFlag::AlphaTestState);

        bool oldValidSampleMask = m_validSampleMask;
        m_validSampleMask = texInfo->Desc()->MultiSample > D3DMULTISAMPLE_NONMASKABLE;
        if (m_validSampleMask != oldValidSampleMask)
          m_dirty.set(D3D9DeviceDirtyFlag::MultiSampleState);
      } else {
        m_validSampleMask = false;
        m_dirty.set(D3D9DeviceDirtyFlag::MultiSampleState);
        m_dirty.set(D3D9DeviceDirtyFlag::AlphaTestState);
      }

      m_dirty.set(D3D9DeviceDirtyFlag::FFPixelShader);
    }

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetRenderTarget(
          DWORD               RenderTargetIndex,
          IDirect3DSurface9** ppRenderTarget) {
    D3D9DeviceLock lock = LockDevice();

    InitReturnPtr(ppRenderTarget);

    if (unlikely(ppRenderTarget == nullptr || RenderTargetIndex > caps::MaxSimultaneousRenderTargets))
      return D3DERR_INVALIDCALL;

    if (m_state.renderTargets[RenderTargetIndex] == nullptr)
      return D3DERR_NOTFOUND;

    *ppRenderTarget = m_state.renderTargets[RenderTargetIndex].ref();

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetDepthStencilSurface(IDirect3DSurface9* pNewZStencil) {
    D3D9DeviceLock lock = LockDevice();

    D3D9Surface* ds = static_cast<D3D9Surface*>(pNewZStencil);

    if (unlikely(ds && !(ds->GetCommonTexture()->Desc()->Usage & D3DUSAGE_DEPTHSTENCIL)))
      return D3DERR_INVALIDCALL;

    if (m_state.depthStencil == ds)
      return D3D_OK;

    ConsiderFlush(GpuFlushType::ImplicitWeakHint, stats::FlushOrigin::DepthStencil);
    m_dirty.set(D3D9DeviceDirtyFlag::Framebuffer);

    // Metal's depthBias is in units of r like Vulkan's (measured on Apple GPUs:
    // float depth r = 2^(exp(z)-23), i.e. 2^-24 for z in [0.5,1)). D3D9 bias is
    // absolute, so scale by 1/r of the actual Metal format; for float formats
    // (D24S8 is backed by Depth32Float_Stencil8) use the [0.5,1) value, which
    // is the force-unorm path. On float formats that is exact only for z in
    // [0.5,1), so there the constant term goes into the vertex shader instead
    // (BindDepthBias); the hardware scale stays for the paths that keep it.
    if (ds != nullptr) {
      const MtlFormat format = ds->GetCommonTexture()->GetFormatMapping().FormatColor;
      const float rValue = GetDepthBufferRValue(format, 0, true, true);
      // Tracked only with D9MT_DEPTH_BIAS_VS=1: off, it stays false and
      // this function marks the depth bias exactly as it did before.
      const bool  isFloat = D3D9DepthBiasVsEnabled()
                         && (format == MtlFormat::Depth32Float
                          || format == MtlFormat::Depth32Float_Stencil8);
      if (m_depthBiasScale != rValue || m_depthBiasFloatDs != isFloat) {
        m_depthBiasScale = rValue;
        m_depthBiasFloatDs = isFloat;
        m_dirty.set(D3D9DeviceDirtyFlag::DepthBias);
      }
    } else if (m_depthBiasFloatDs) {
      m_depthBiasFloatDs = false;
      m_dirty.set(D3D9DeviceDirtyFlag::DepthBias);
    }

    m_state.depthStencil = ds;

    UpdateActiveHazardsDS(std::numeric_limits<uint32_t>::max());

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetDepthStencilSurface(IDirect3DSurface9** ppZStencilSurface) {
    D3D9DeviceLock lock = LockDevice();

    InitReturnPtr(ppZStencilSurface);

    if (unlikely(ppZStencilSurface == nullptr))
      return D3DERR_INVALIDCALL;

    if (m_state.depthStencil == nullptr)
      return D3DERR_NOTFOUND;

    *ppZStencilSurface = m_state.depthStencil.ref();

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::BeginScene() {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(m_inScene))
      return D3DERR_INVALIDCALL;

    m_inScene = true;

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::EndScene() {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(!m_inScene))
      return D3DERR_INVALIDCALL;

    // discardDepthAtPresent: before EndScene's flush, which can end the frame's last pass (and decide its
    // stores) before Present
    if (unlikely(m_dsGuard.enabled()) && m_autoDepthStencil != nullptr
     && dsGuardEndsAtEndScene(m_d3d9Options.frameFlushPacing, AutoDsSamples()))
      DiscardAutoDepthStencilGuarded("EndScene");

    ConsiderFlush(GpuFlushType::ImplicitStrongHint, stats::FlushOrigin::EndScene, true);

    m_inScene = false;

    if (m_state.indices == nullptr) {
      EmitCs<CsFamily::Geometry>([](MtlContext* ctx) {
        ctx->bindIndexBuffer(MtlBufferSlice(), MtlIndexType::Uint32);
      });
    }

    for (uint32_t i : bit::BitMask(~static_cast<uint32_t>(m_vbSlotTracking.bound) & ((1 << 16) - 1))) {
      if (m_state.vertexBuffers[i].vertexBuffer == nullptr) {
        EmitCs<CsFamily::Geometry>([cIndex = i](MtlContext* ctx) {
          ctx->bindVertexBuffer(cIndex, MtlBufferSlice(), 0);
        });
      }
    }

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::Clear(
          DWORD    Count,
    const D3DRECT* pRects,
          DWORD    Flags,
          D3DCOLOR Color,
          float    Z,
          DWORD    Stencil) {
    if (unlikely(!Count && pRects))
      return D3D_OK;

    if (d9mtTrace())
      Logger::info(str::format("D3D9::Clear Flags=0x", std::hex, Flags, std::dec,
        " (TARGET=", (Flags & D3DCLEAR_TARGET) ? 1 : 0,
        " ZB=", (Flags & D3DCLEAR_ZBUFFER) ? 1 : 0,
        ") Count=", Count, " Color=0x", std::hex, Color, std::dec));

    D3D9DeviceLock lock = LockDevice();
    ProfApi(rstore::Api::Clear);
    const DWORD rawCount = Count;

    const auto& vp = m_state.viewport;
    const auto& sc = m_state.scissorRect;

    bool srgb      = m_state.renderStates[D3DRS_SRGBWRITEENABLE];
    bool scissor   = m_state.renderStates[D3DRS_SCISSORTESTENABLE];

    MtlOrigin offset = { int32_t(vp.X),    int32_t(vp.Y),      0  };
    MtlExtent3D extent = {         vp.Width,         vp.Height,  1u };

    if (scissor) {
      const int32_t x1 = std::min<int32_t>(offset.x + int32_t(extent.width),  sc.right);
      const int32_t y1 = std::min<int32_t>(offset.y + int32_t(extent.height), sc.bottom);
      offset.x = std::max<int32_t> (offset.x, sc.left);
      offset.y = std::max<int32_t> (offset.y, sc.top);

      // Signed: a scissor outside the viewport must clear nothing, not wrap.
      extent.width  = uint32_t(std::max<int32_t>(0, x1 - offset.x));
      extent.height = uint32_t(std::max<int32_t>(0, y1 - offset.y));
    }

    if (Count) {
      if (!pRects)
        Count = 0;
      else if (pRects[0].x1 <= offset.x                         && pRects[0].y1 <= offset.y
            && pRects[0].x2 >= offset.x + int32_t(extent.width) && pRects[0].y2 >= offset.y + int32_t(extent.height))
        Count = 0;
    }

    MtlClearValue clearValueDepth;
    clearValueDepth.depth   = Z;
    clearValueDepth.stencil = Stencil;

    MtlClearValue clearValueColor;
    DecodeD3DCOLOR(Color, clearValueColor.color.float32);

    MtlAspectMask depthAspectMask = 0;
    if (m_state.depthStencil != nullptr) {
      if (Flags & D3DCLEAR_ZBUFFER)
        depthAspectMask |= MtlAspectDepth;

      if (Flags & D3DCLEAR_STENCIL)
        depthAspectMask |= MtlAspectStencil;

      depthAspectMask &= lookupFormatInfo(m_state.depthStencil->GetCommonTexture()->GetFormatMapping().FormatColor)->aspects;
    }

    if (unlikely(m_scene.clearStencil()) && (Flags & D3DCLEAR_STENCIL)
     && m_state.renderTargets[0].ptr() == m_nativeBB && depthAspectMask && extent.width && extent.height)
      FinishSceneScale("stencil");

    // discardDepthAtPresent: the window's first use of the implicit depth-stencil, a full clear of every
    // aspect it has or a use (d3d9_ds_discard.h). Before BindFramebuffer: a target change there can end
    // the pass a pending discard would leave unstored, so a take-back has to come first.
    if (unlikely(m_dsGuard.watching()) && depthAspectMask != 0 && extent.width != 0 && extent.height != 0
     && AutoDsBound()) {
      const D3D9_COMMON_TEXTURE_DESC* dsDesc = m_autoDepthStencil->GetCommonTexture()->Desc();
      const MtlAspectMask dsAspects = lookupFormatInfo(
        m_autoDepthStencil->GetCommonTexture()->GetFormatMapping().FormatColor)->aspects;
      const bool full = dsClearIsFull((depthAspectMask & MtlAspectDepth) != 0,
        (depthAspectMask & MtlAspectStencil) != 0, (dsAspects & MtlAspectStencil) != 0, Count != 0,
        offset.x, offset.y, extent.width, extent.height, dsDesc->Width, dsDesc->Height);
      DsUse how;
      how.kind    = DsUse::Kind::Clear;
      how.depth   = (depthAspectMask & MtlAspectDepth) != 0;
      how.stencil = (depthAspectMask & MtlAspectStencil) != 0;
      how.scissor = scissor;
      how.rects   = rawCount;
      how.x = offset.x;
      how.y = offset.y;
      how.w = extent.width;
      how.h = extent.height;
      NoteDsUse(full ? DsDiscardGuard::Use::FullClear : DsDiscardGuard::Use::Other, how);
    }

    BindFramebuffer();

    if (unlikely(m_dbg.dumping)) {
      DebugEvent(str::format("CLEAR ",
        (Flags & D3DCLEAR_TARGET) ? "T" : "", (Flags & D3DCLEAR_ZBUFFER) ? "Z" : "",
        (Flags & D3DCLEAR_STENCIL) ? "S" : "",
        " color=0x", std::hex, Color, std::dec, " z=", Z, " s=", Stencil, " rects=", rawCount,
        " sc=", m_state.renderStates[D3DRS_SCISSORTESTENABLE] ? 1 : 0,
        " rt0=", DebugSurfaceDesc(GetCommonTexture(m_state.renderTargets[0].ptr())),
        " ds=", DebugSurfaceDesc(GetCommonTexture(m_state.depthStencil.ptr()))));
    }

    if (unlikely(m_state.depthStencil == nullptr
            && (Flags & (D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL))))
      return D3DERR_INVALIDCALL;


    auto ClearImageView = [this](
      uint32_t                 alignment,
      MtlOrigin               offset,
      MtlExtent3D               extent,
      const Rc<MtlTextureView>& imageView,
      MtlAspectMask       aspectMask,
      MtlClearValue             clearValue) {

      MtlExtent3D imageExtent = imageView->image->mipLevelExtent(imageView->key.baseMip);
      extent.width = std::min(imageExtent.width, extent.width);
      extent.height = std::min(imageExtent.height, extent.height);

      if (unlikely(uint32_t(offset.x) >= imageExtent.width || uint32_t(offset.y) >= imageExtent.height))
        return;

      const bool fullClear = align(extent.width, alignment) == align(imageExtent.width, alignment)
        && align(extent.height, alignment) == align(imageExtent.height, alignment)
        && offset.x == 0
        && offset.y == 0;

      if (fullClear) {
        EmitCs<CsFamily::Target>([
          cClearValue = clearValue,
          cAspectMask = aspectMask,
          cImageView  = imageView
        ] (MtlContext* ctx) {
          ctx->clearRenderTarget(cImageView,
            cAspectMask, cClearValue, 0u);
        });
      }
      else {
        EmitCs<CsFamily::Target>([
          cClearValue = clearValue,
          cAspectMask = aspectMask,
          cImageView  = imageView,
          cOffset     = offset,
          cExtent     = extent
        ] (MtlContext* ctx) {
          ctx->clearImageView(
            cImageView,
            cOffset, cExtent,
            cAspectMask,
            cClearValue);
        });
      }
    };

    auto ClearViewRect = [&](
      uint32_t           alignment,
      MtlOrigin         offset,
      MtlExtent3D         extent) {
      auto clearSurface = [&](D3D9Surface* surface, MtlAspectMask mask, MtlClearValue value) {
        auto clear = [&](D3D9Surface* target) {
          const auto& view = mask == MtlAspectColor ? target->GetRenderTargetView(srgb)
                                                   : target->GetDepthStencilView(true);
          if (!view)
            return;
          const auto* desc = target->GetCommonTexture()->Desc();
          if (unlikely(desc->isSceneScaled())) {
            auto r = backend::fx::scaleRect({uint32_t(offset.x), uint32_t(offset.y), extent.width, extent.height},
              target->GetSurfaceExtent(), desc->sceneExtent);
            if (r.width && r.height)
              ClearImageView(1, {int32_t(r.x), int32_t(r.y), 0}, {r.width, r.height, 1}, view, mask, value);
          } else {
            ClearImageView(alignment, offset, extent, view, mask, value);
          }
        };
        clear(SceneSurface(surface));
        if (unlikely(m_scene.mirrorClear())) {
          if (surface == m_nativeBB)
            clear(m_sceneBB.ptr());
          if (surface == m_autoDepthStencil.ptr())
            clear(m_sceneDS.ptr());
        }
      };
      if (depthAspectMask != 0)
        clearSurface(m_state.depthStencil.ptr(), depthAspectMask, clearValueDepth);

      if (Flags & D3DCLEAR_TARGET) {
        for (uint32_t rt = 0u; rt < m_state.renderTargets.size(); rt++) {
          if (!HasRenderTargetBound(rt))
            continue;
          const auto& rts = m_state.renderTargets[rt];
          if (likely(!rts->IsNull())) {
            D3D9CommonTexture* dstTexture = rts->GetCommonTexture();

            // Formats with a component mapping (A8, A8L8, A4R4G4B4) store
            // the colour in other channels (util MapClearColor).
            MtlClearValue rtClear = clearValueColor;
            MapClearColor(dstTexture->GetMapping().Swizzle, rtClear.color.float32);
            clearSurface(rts.ptr(), MtlAspectColor, rtClear);

            if (dstTexture->IsAutomaticMip())
              MarkTextureMipsDirty(dstTexture);
          }
        }
      }
    };

    uint32_t alignment = m_d3d9Options.lenientClear ? 8 : 1;

    if (extent.width == 0 || extent.height == 0) {
      return D3D_OK;
    }

    if (!Count) {
      ClearViewRect(alignment, offset, extent);
    }
    else {
      for (uint32_t i = 0; i < Count; i++) {
        MtlOrigin rectOffset = {
          std::max<int32_t>(pRects[i].x1, offset.x),
          std::max<int32_t>(pRects[i].y1, offset.y),
          0
        };

        if (std::min<int32_t>(pRects[i].x2, offset.x + extent.width) <= rectOffset.x
          || std::min<int32_t>(pRects[i].y2, offset.y + extent.height) <= rectOffset.y) {
          continue;
        }

        MtlExtent3D rectExtent = {
          std::min<uint32_t>(pRects[i].x2, offset.x + extent.width)  - rectOffset.x,
          std::min<uint32_t>(pRects[i].y2, offset.y + extent.height) - rectOffset.y,
          1u
        };

        ClearViewRect(alignment, rectOffset, rectExtent);
      }
    }

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetTransform(D3DTRANSFORMSTATETYPE State, const D3DMATRIX* pMatrix) {
    return SetStateTransform(GetTransformIndex(State), pMatrix);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetTransform(D3DTRANSFORMSTATETYPE State, D3DMATRIX* pMatrix) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(pMatrix == nullptr))
      return D3DERR_INVALIDCALL;

    *pMatrix = bit::cast<D3DMATRIX>(m_state.transforms[GetTransformIndex(State)]);

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::MultiplyTransform(D3DTRANSFORMSTATETYPE TransformState, const D3DMATRIX* pMatrix) {
    D3D9DeviceLock lock = LockDevice();

    const uint32_t idx = GetTransformIndex(TransformState);

    m_state.transforms[idx] = m_state.transforms[idx] * ConvertMatrix(pMatrix);

    m_dirty.set(D3D9DeviceDirtyFlag::FFVertexData);

    if (idx == GetTransformIndex(D3DTS_VIEW) || idx >= GetTransformIndex(D3DTS_WORLD))
      m_dirty.set(D3D9DeviceDirtyFlag::FFVertexBlend);

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetViewport(const D3DVIEWPORT9* pViewport) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(pViewport == nullptr))
      return D3DERR_INVALIDCALL;

    if (unlikely(ShouldRecord()))
      return m_recorder->SetViewport(pViewport);

    if (m_state.viewport == *pViewport)
      return D3D_OK;

    const float oldMinZ = m_state.viewport.MinZ;
    const float oldMaxZ = m_state.viewport.MaxZ;

    m_state.viewport.X = pViewport->X;
    m_state.viewport.Y = pViewport->Y;
    m_state.viewport.Width = pViewport->Width;
    m_state.viewport.Height = pViewport->Height;
    m_state.viewport.MinZ = pViewport->MinZ;
    m_state.viewport.MaxZ = pViewport->MinZ < pViewport->MaxZ ? pViewport->MaxZ : pViewport->MinZ + 0.001f;

    // The VS depth bias is DEPTHBIAS / the depth range (D9MT_DEPTH_BIAS_VS=1 only).
    if (D3D9DepthBiasVsEnabled()
     && (oldMinZ != m_state.viewport.MinZ || oldMaxZ != m_state.viewport.MaxZ))
      m_dirty.set(D3D9DeviceDirtyFlag::DepthBias);

    m_dirty.set(D3D9DeviceDirtyFlag::ViewportScissor);
    m_dirty.set(D3D9DeviceDirtyFlag::FFViewport);
    m_dirty.set(D3D9DeviceDirtyFlag::PointScale);
    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetViewport(D3DVIEWPORT9* pViewport) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(pViewport == nullptr))
      return D3DERR_INVALIDCALL;

    *pViewport = m_state.viewport;

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetMaterial(const D3DMATERIAL9* pMaterial) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(pMaterial == nullptr))
      return D3DERR_INVALIDCALL;

    if (unlikely(ShouldRecord()))
      return m_recorder->SetMaterial(pMaterial);

    m_state.material = *pMaterial;
    m_dirty.set(D3D9DeviceDirtyFlag::FFVertexData);

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetMaterial(D3DMATERIAL9* pMaterial) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(pMaterial == nullptr))
      return D3DERR_INVALIDCALL;

    *pMaterial = m_state.material;

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetLight(DWORD Index, const D3DLIGHT9* pLight) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(pLight == nullptr))
      return D3DERR_INVALIDCALL;

    if (unlikely(ShouldRecord())) {
      m_recorder->SetLight(Index, pLight);
      return D3D_OK;
    }

    if (Index >= m_state.lights.size())
      m_state.lights.resize(Index + 1);

    auto& light = m_state.lights[Index];
    light.isValid = true;
    light.light = *pLight;

    if (light.isEnabled)
      m_dirty.set(D3D9DeviceDirtyFlag::FFVertexData);

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetLight(DWORD Index, D3DLIGHT9* pLight) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(pLight == nullptr))
      return D3DERR_INVALIDCALL;

    if (unlikely(Index >= m_state.lights.size()))
      return D3DERR_INVALIDCALL;

    auto& light = m_state.lights[Index];

    if (unlikely(!light.isValid))
      return D3DERR_INVALIDCALL;

    *pLight = m_state.lights[Index].light;
    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::LightEnable(DWORD Index, BOOL Enable) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(ShouldRecord())) {
      m_recorder->LightEnable(Index, Enable);
      return D3D_OK;
    }

    if (unlikely(Index >= m_state.lights.size()))
      m_state.lights.resize(Index + 1);

    auto& light = m_state.lights[Index];

    if (light.isEnabled == bool(Enable))
      return D3D_OK;

    light.isValid = true;
    light.isEnabled = bool(Enable);

    m_dirty.set(D3D9DeviceDirtyFlag::FFVertexData);
    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetLightEnable(DWORD Index, BOOL* pEnable) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(pEnable == nullptr))
      return D3DERR_INVALIDCALL;

    if (unlikely(Index >= m_state.lights.size()))
      return D3DERR_INVALIDCALL;

    auto& light = m_state.lights[Index];

    if (unlikely(!light.isValid))
      return D3DERR_INVALIDCALL;

    *pEnable = light.isEnabled ? 128 : 0;
    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetClipPlane(DWORD Index, const float* pPlane) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(!pPlane))
      return D3DERR_INVALIDCALL;

    if (unlikely(Index >= caps::MaxClipPlanes))
      Index = caps::MaxClipPlanes - 1;

    if (unlikely(ShouldRecord()))
      return m_recorder->SetClipPlane(Index, pPlane);

    bool dirty = false;

    for (uint32_t i = 0; i < 4; i++) {
      dirty |= m_state.clipPlanes[Index].coeff[i] != pPlane[i];
      m_state.clipPlanes[Index].coeff[i] = pPlane[i];
    }

    bool enabled = m_state.renderStates[D3DRS_CLIPPLANEENABLE] & (1u << Index);
    dirty &= enabled;

    if (dirty)
      m_dirty.set(D3D9DeviceDirtyFlag::ClipPlanes);

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetClipPlane(DWORD Index, float* pPlane) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(!pPlane))
      return D3DERR_INVALIDCALL;

    if (unlikely(Index >= caps::MaxClipPlanes))
      Index = caps::MaxClipPlanes - 1;

    for (uint32_t i = 0; i < 4; i++)
      pPlane[i] = m_state.clipPlanes[Index].coeff[i];

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetRenderState(D3DRENDERSTATETYPE State, DWORD Value) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(State > 255 || (State < D3DRS_ZENABLE && State != 0))) {
      return D3D_OK;
    }

    if (unlikely(ShouldRecord()))
      return m_recorder->SetRenderState(State, Value);

    auto& states         = m_state.renderStates;
    const DWORD oldValue = states[State];

    if (likely(Value != oldValue)) {
      constexpr uint32_t nvidiaVendorId = uint32_t(MtlGpuVendor::Nvidia);
      constexpr uint32_t amdVendorId    = uint32_t(MtlGpuVendor::Amd);
      constexpr uint32_t intelVendorId  = uint32_t(MtlGpuVendor::Intel);

      states[State] = Value;

      switch (State) {
        case D3DRS_SEPARATEALPHABLENDENABLE:
        case D3DRS_ALPHABLENDENABLE:
        case D3DRS_BLENDOP:
        case D3DRS_BLENDOPALPHA:
        case D3DRS_DESTBLEND:
        case D3DRS_DESTBLENDALPHA:
        case D3DRS_SRCBLEND:
        case D3DRS_SRCBLENDALPHA:
          m_dirty.set(D3D9DeviceDirtyFlag::BlendState);
          break;

        case D3DRS_COLORWRITEENABLE:
          if (likely(!Value != !oldValue))
            UpdateAnyColorWrites<0>();
          m_dirty.set(D3D9DeviceDirtyFlag::BlendState);
          break;
        case D3DRS_COLORWRITEENABLE1:
          if (likely(!Value != !oldValue))
            UpdateAnyColorWrites<1>();
          m_dirty.set(D3D9DeviceDirtyFlag::BlendState);
          break;
        case D3DRS_COLORWRITEENABLE2:
          if (likely(!Value != !oldValue))
            UpdateAnyColorWrites<2>();
          m_dirty.set(D3D9DeviceDirtyFlag::BlendState);
          break;
        case D3DRS_COLORWRITEENABLE3:
          if (likely(!Value != !oldValue))
            UpdateAnyColorWrites<3>();
          m_dirty.set(D3D9DeviceDirtyFlag::BlendState);
          break;

        case D3DRS_ALPHATESTENABLE: {
          UpdateAlphaToCoverangeAndAlphaTest();
          break;
        }

        case D3DRS_ALPHAFUNC:
          m_dirty.set(D3D9DeviceDirtyFlag::AlphaTestState);
          break;

        case D3DRS_BLENDFACTOR:
          BindBlendFactor();
          break;

        case D3DRS_MULTISAMPLEMASK:
          if (m_validSampleMask)
            m_dirty.set(D3D9DeviceDirtyFlag::MultiSampleState);
          break;

        case D3DRS_ZWRITEENABLE:
          if (likely(!Value != !oldValue)) {
            if (likely(m_state.depthStencil != nullptr
              && m_state.renderStates[D3DRS_ZENABLE])) {
              UpdateActiveHazardsDS(std::numeric_limits<uint32_t>::max());
            }

            m_dirty.set(D3D9DeviceDirtyFlag::DepthStencilState);
          }
          break;

        case D3DRS_STENCILENABLE:
          if (likely(!Value != !oldValue)) {
            m_dirty.set(D3D9DeviceDirtyFlag::DepthStencilState);
          }
          break;

        case D3DRS_ZENABLE:
          if (likely(!Value != !oldValue)) {
            if (likely(m_state.depthStencil != nullptr)) {
              UpdateActiveHazardsDS(std::numeric_limits<uint32_t>::max());
            }

            m_dirty.set(D3D9DeviceDirtyFlag::DepthStencilState);
          }
          break;

        case D3DRS_ZFUNC:
        case D3DRS_TWOSIDEDSTENCILMODE:
        case D3DRS_STENCILFAIL:
        case D3DRS_STENCILZFAIL:
        case D3DRS_STENCILPASS:
        case D3DRS_STENCILFUNC:
        case D3DRS_CCW_STENCILFAIL:
        case D3DRS_CCW_STENCILZFAIL:
        case D3DRS_CCW_STENCILPASS:
        case D3DRS_CCW_STENCILFUNC:
        case D3DRS_STENCILMASK:
        case D3DRS_STENCILWRITEMASK:
          m_dirty.set(D3D9DeviceDirtyFlag::DepthStencilState);
          break;

        case D3DRS_STENCILREF:
          BindDepthStencilReference();
          break;

        case D3DRS_SCISSORTESTENABLE:
          m_dirty.set(D3D9DeviceDirtyFlag::ViewportScissor);
          break;

        case D3DRS_SRGBWRITEENABLE:
          m_dirty.set(D3D9DeviceDirtyFlag::Framebuffer);
          break;

        case D3DRS_DEPTHBIAS:
        case D3DRS_SLOPESCALEDEPTHBIAS:
          m_dirty.set(D3D9DeviceDirtyFlag::DepthBias);
          break;

        case D3DRS_CULLMODE:
        case D3DRS_FILLMODE:
        case D3DRS_MULTISAMPLEANTIALIAS:
          m_dirty.set(D3D9DeviceDirtyFlag::RasterizerState);
          break;

        case D3DRS_CLIPPLANEENABLE:
          if (!Value != !oldValue)
            m_dirty.set(D3D9DeviceDirtyFlag::FFVertexData);

          m_dirty.set(D3D9DeviceDirtyFlag::ClipPlanes);
          break;

        case D3DRS_ALPHAREF:
          m_pushData.shared.alphaRef = Value;
          m_dirty.set(D3D9DeviceDirtyFlag::PushDataShared);
          break;

        case D3DRS_TEXTUREFACTOR:
          m_pushData.ffps.textureFactor = Value;
          m_dirty.set(D3D9DeviceDirtyFlag::PushDataFfps);
          break;

        case D3DRS_DIFFUSEMATERIALSOURCE:
        case D3DRS_AMBIENTMATERIALSOURCE:
        case D3DRS_SPECULARMATERIALSOURCE:
        case D3DRS_EMISSIVEMATERIALSOURCE:
        case D3DRS_COLORVERTEX:
        case D3DRS_LIGHTING:
        case D3DRS_NORMALIZENORMALS:
        case D3DRS_LOCALVIEWER:
          m_dirty.set(D3D9DeviceDirtyFlag::FFVertexData);
          break;

        case D3DRS_AMBIENT:
          m_dirty.set(D3D9DeviceDirtyFlag::FFVertexData);
          break;

        case D3DRS_SPECULARENABLE:
          if (m_specData.setGlobalSpecular(bool(Value)))
            m_dirty.set(D3D9DeviceDirtyFlag::SpecializationEntries);
          break;

        case D3DRS_FOGENABLE:
        case D3DRS_FOGVERTEXMODE:
        case D3DRS_FOGTABLEMODE:
        case D3DRS_FOGCOLOR:
        case D3DRS_FOGSTART:
        case D3DRS_FOGEND:
        case D3DRS_FOGDENSITY:
          m_dirty.set(D3D9DeviceDirtyFlag::Fog);
          break;

        case D3DRS_RANGEFOGENABLE:
          m_dirty.set(D3D9DeviceDirtyFlag::FFVertexData);
          break;

        case D3DRS_POINTSIZE: {
          // AMD/Nvidia expose ATOC, RESZ and related driver hacks as magic values
          // written through D3DRS_POINTSIZE; real point-size values never collide with them.
          const uint32_t vendorId = m_adapter->GetVendorId();

          if (likely(vendorId != intelVendorId)) {
            constexpr uint32_t AlphaToCoverageEnable  = uint32_t(D3D9Format::A2M1);
            constexpr uint32_t AlphaToCoverageDisable = uint32_t(D3D9Format::A2M0);

            if ((Value == AlphaToCoverageEnable
              || Value == AlphaToCoverageDisable) &&
                 vendorId == amdVendorId &&
                 !m_isD3D8Compatible) {
              UpdateAlphaToCoverangeAndAlphaTest();
              break;
            }

            constexpr uint32_t RESZ = 0x7fa05000;
            if (unlikely(Value == RESZ && vendorId == amdVendorId)) {
              ResolveZ();
              break;
            }

            if (unlikely(Value == uint32_t(D3D9Format::INST) &&
                         vendorId == amdVendorId &&
                         !m_isD3D8Compatible)) {
              break;
            }

            if (unlikely(Value == uint32_t(D3D9Format::CENT) &&
                         !m_isD3D8Compatible)) {
              break;
            }
          }

          m_pushData.vs.pointSize = EncodePointSize(Value);
          m_dirty.set(D3D9DeviceDirtyFlag::PushDataVs);
          break;
        }

        case D3DRS_POINTSIZE_MIN:
          m_pushData.vs.pointSizeMin = EncodePointSize(Value);
          m_dirty.set(D3D9DeviceDirtyFlag::PushDataVs);
          break;

        case D3DRS_POINTSIZE_MAX:
          m_pushData.vs.pointSizeMax = EncodePointSize(Value);
          m_dirty.set(D3D9DeviceDirtyFlag::PushDataVs);
          break;

        case D3DRS_POINTSCALE_A:
        case D3DRS_POINTSCALE_B:
        case D3DRS_POINTSCALE_C:
          m_dirty.set(D3D9DeviceDirtyFlag::PointScale);
          break;

        case D3DRS_POINTSCALEENABLE:
        case D3DRS_POINTSPRITEENABLE:
          break;

        case D3DRS_SHADEMODE:
          m_dirty.set(D3D9DeviceDirtyFlag::RasterizerState);
          // The PS function is chosen by the draw's effective flat.
          m_boundPs = nullptr;
          break;

        case D3DRS_TWEENFACTOR:
          m_dirty.set(D3D9DeviceDirtyFlag::FFVertexData);
          break;

        case D3DRS_VERTEXBLEND:
          m_dirty.set(D3D9DeviceDirtyFlag::FFVertexData);
          break;

        case D3DRS_INDEXEDVERTEXBLENDENABLE:
          if (CanSWVP() && Value)
            m_dirty.set(D3D9DeviceDirtyFlag::FFVertexBlend);

          m_dirty.set(D3D9DeviceDirtyFlag::FFVertexData);
          break;

        case D3DRS_ADAPTIVETESS_Y: {
          const uint32_t vendorId = m_adapter->GetVendorId();

          if (likely(vendorId != amdVendorId && !m_isD3D8Compatible)) {
            constexpr uint32_t AlphaToCoverageEnable  = uint32_t(D3D9Format::ATOC);
            constexpr uint32_t AlphaToCoverageDisable = 0;

            if (Value == AlphaToCoverageEnable
             || Value == AlphaToCoverageDisable) {
              UpdateAlphaToCoverangeAndAlphaTest();
              break;
            }

            if (unlikely(Value == uint32_t(D3D9Format::COPM) &&
                         vendorId == nvidiaVendorId)) {
              static bool s_copmErrorShown;

              if (!std::exchange(s_copmErrorShown, true))
                Logger::info("D3D9DeviceEx::SetRenderState: MinimalNVIDIADriverShaderOptimization is unsupported");

              break;
            }

            if (unlikely(Value == uint32_t(D3D9Format::SSAA) &&
                         vendorId == nvidiaVendorId)) {
              static bool s_ssaaErrorShown;

              if (!std::exchange(s_ssaaErrorShown, true))
                Logger::warn("D3D9DeviceEx::SetRenderState: Transparency supersampling (SSAA) is unsupported");

              break;
            }
          }
          break;
        }

        case D3DRS_ADAPTIVETESS_X:
        case D3DRS_ADAPTIVETESS_Z:
        case D3DRS_ADAPTIVETESS_W: {
          const uint32_t vendorId = m_adapter->GetVendorId();

          const bool nvdbEnabled = vendorId == nvidiaVendorId && IsNVDepthBoundsTestEnabled();

          if (nvdbEnabled || m_nvdbEnabled) {
            m_dirty.set(D3D9DeviceDirtyFlag::DepthBounds);

            if (likely(IsZTestEnabled()))
              m_dirty.set(D3D9DeviceDirtyFlag::Framebuffer);

            if (State == D3DRS_ADAPTIVETESS_X && nvdbEnabled != m_nvdbEnabled)
              m_nvdbEnabled = nvdbEnabled;
          }
          break;
        }

        default:
          static bool s_errorShown[256];

          if (!std::exchange(s_errorShown[State], true))
            Logger::warn(str::format("D3D9DeviceEx::SetRenderState: Unhandled render state ", State));
          break;
      }
    }

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetRenderState(D3DRENDERSTATETYPE State, DWORD* pValue) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(pValue == nullptr))
      return D3DERR_INVALIDCALL;

    if (unlikely(State > 255 || (State < D3DRS_ZENABLE && State != 0))) {
      return D3DERR_INVALIDCALL;
    }

    if (State < D3DRS_ZENABLE || State > D3DRS_BLENDOPALPHA)
      *pValue = 0;
    else
      *pValue = m_state.renderStates[State];

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::CreateStateBlock(
          D3DSTATEBLOCKTYPE      Type,
          IDirect3DStateBlock9** ppSB) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(ShouldRecord()))
      return D3DERR_INVALIDCALL;

    InitReturnPtr(ppSB);

    if (unlikely(ppSB == nullptr))
      return D3DERR_INVALIDCALL;

    D3D9StateBlockType stateBlockType = ConvertStateBlockType(Type);

    if (unlikely(stateBlockType == D3D9StateBlockType::Unknown)) {
      Logger::warn(str::format("D3D9DeviceEx::CreateStateBlock: Invalid state block type: ", Type));
      return D3DERR_INVALIDCALL;
    }

    try {
      const Com<D3D9StateBlock> sb = new D3D9StateBlock(this, stateBlockType);
      *ppSB = sb.ref();
      if (!m_isD3D8Compatible)
        m_losableResourceCounter++;

      return D3D_OK;
    }
    catch (const DxvkError & e) {
      Logger::err(e.message());
      return D3DERR_INVALIDCALL;
    }
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::BeginStateBlock() {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(ShouldRecord()))
      return D3DERR_INVALIDCALL;

    m_recorder = new D3D9StateBlock(this, D3D9StateBlockType::None);

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::EndStateBlock(IDirect3DStateBlock9** ppSB) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(ppSB == nullptr || !ShouldRecord()))
      return D3DERR_INVALIDCALL;

    InitReturnPtr(ppSB);

    *ppSB = m_recorder.ref();
    if (!m_isD3D8Compatible)
      m_losableResourceCounter++;
    m_recorder = nullptr;

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetClipStatus(const D3DCLIPSTATUS9* pClipStatus) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(pClipStatus == nullptr))
      return D3DERR_INVALIDCALL;

    m_state.clipStatus = *pClipStatus;

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetClipStatus(D3DCLIPSTATUS9* pClipStatus) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(pClipStatus == nullptr))
      return D3DERR_INVALIDCALL;

    *pClipStatus = m_state.clipStatus;

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetTexture(DWORD Stage, IDirect3DBaseTexture9** ppTexture) {
    D3D9DeviceLock lock = LockDevice();

    if (ppTexture == nullptr)
      return D3DERR_INVALIDCALL;

    *ppTexture = nullptr;

    if (unlikely(InvalidSampler(Stage)))
      return D3D_OK;

    DWORD stateSampler = RemapSamplerState(Stage);

    *ppTexture = ref(m_state.textures[stateSampler]);

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetTexture(DWORD Stage, IDirect3DBaseTexture9* pTexture) {
    if (unlikely(InvalidSampler(Stage)))
      return D3D_OK;

    DWORD stateSampler = RemapSamplerState(Stage);

    return SetStateTexture(stateSampler, pTexture);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetTextureStageState(
          DWORD                    Stage,
          D3DTEXTURESTAGESTATETYPE Type,
          DWORD*                   pValue) {
    auto dxvkType = RemapTextureStageStateType(Type);

    if (unlikely(pValue == nullptr))
      return D3DERR_INVALIDCALL;

    Stage = std::min(Stage, DWORD(caps::TextureStageCount - 1));
    dxvkType = std::min(dxvkType, D3D9TextureStageStateTypes(DXVK_TSS_COUNT - 1));

    *pValue = m_state.textureStages[Stage][dxvkType];

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetTextureStageState(
          DWORD                    Stage,
          D3DTEXTURESTAGESTATETYPE Type,
          DWORD                    Value) {
    return SetStateTextureStageState(Stage, RemapTextureStageStateType(Type), Value);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetSamplerState(
          DWORD               Sampler,
          D3DSAMPLERSTATETYPE Type,
          DWORD*              pValue) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(pValue == nullptr))
      return D3DERR_INVALIDCALL;

    *pValue = 0;

    if (unlikely(InvalidSampler(Sampler)))
      return D3D_OK;

    Sampler = RemapSamplerState(Sampler);

    *pValue = m_state.samplerStates[Sampler][Type];

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetSamplerState(
          DWORD               Sampler,
          D3DSAMPLERSTATETYPE Type,
          DWORD               Value) {
    if (unlikely(InvalidSampler(Sampler)))
      return D3D_OK;

    uint32_t stateSampler = RemapSamplerState(Sampler);

    return SetStateSamplerState(stateSampler, Type, Value);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::ValidateDevice(DWORD* pNumPasses) {
    D3D9DeviceLock lock = LockDevice();

    if (pNumPasses != nullptr)
      *pNumPasses = 1;

    return IsDeviceLost() ? D3DERR_DEVICELOST : D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetPaletteEntries(UINT PaletteNumber, const PALETTEENTRY* pEntries) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(pEntries == nullptr))
      return D3DERR_INVALIDCALL;

    auto texturePalettesIter = m_state.texturePalettes.find(PaletteNumber);

    if (likely(texturePalettesIter == m_state.texturePalettes.end())) {
      std::array<PALETTEENTRY, PaletteEntryCount> paletteEntry;
      memcpy(&paletteEntry[0], pEntries, sizeof(PALETTEENTRY) * PaletteEntryCount);

      m_state.texturePalettes.emplace(std::piecewise_construct,
                                      std::forward_as_tuple(PaletteNumber),
                                      std::forward_as_tuple(paletteEntry));
    } else {
      memcpy(&texturePalettesIter->second[0], pEntries, sizeof(PALETTEENTRY) * PaletteEntryCount);
    }

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetPaletteEntries(UINT PaletteNumber, PALETTEENTRY* pEntries) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(pEntries == nullptr))
      return D3DERR_INVALIDCALL;

    auto texturePalettesIter = m_state.texturePalettes.find(PaletteNumber);

    if (unlikely(texturePalettesIter == m_state.texturePalettes.end())) {
      Logger::warn(str::format("D3D9DeviceEx::GetPaletteEntries: Invalid PaletteNumber: ", PaletteNumber));
      return D3DERR_INVALIDCALL;
    }

    memcpy(pEntries, &texturePalettesIter->second[0], sizeof(PALETTEENTRY) * PaletteEntryCount);

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetCurrentTexturePalette(UINT PaletteNumber) {
    D3D9DeviceLock lock = LockDevice();

    m_state.texturePaletteNumber = PaletteNumber;

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetCurrentTexturePalette(UINT *PaletteNumber) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(PaletteNumber == nullptr))
      return D3DERR_INVALIDCALL;

    *PaletteNumber = m_state.texturePaletteNumber;

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetScissorRect(const RECT* pRect) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(pRect == nullptr))
      return D3DERR_INVALIDCALL;

    if (unlikely(ShouldRecord()))
      return m_recorder->SetScissorRect(pRect);

    if (m_state.scissorRect == *pRect)
      return D3D_OK;

    m_state.scissorRect = *pRect;

    m_dirty.set(D3D9DeviceDirtyFlag::ViewportScissor);

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetScissorRect(RECT* pRect) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(pRect == nullptr))
      return D3DERR_INVALIDCALL;

    *pRect = m_state.scissorRect;

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetSoftwareVertexProcessing(BOOL bSoftware) {
    D3D9DeviceLock lock = LockDevice();

    if (bSoftware && !CanSWVP())
      return D3DERR_INVALIDCALL;

    if (!bSoftware && (m_behaviorFlags & D3DCREATE_SOFTWARE_VERTEXPROCESSING))
      return D3DERR_INVALIDCALL;

    m_isSWVP = bSoftware;

    return D3D_OK;
  }


  BOOL    STDMETHODCALLTYPE D3D9DeviceEx::GetSoftwareVertexProcessing() {
    D3D9DeviceLock lock = LockDevice();

    return m_isSWVP;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetNPatchMode(float nSegments) {
    D3D9DeviceLock lock = LockDevice();

    m_state.nPatchSegments = nSegments;

    return D3D_OK;
  }


  float   STDMETHODCALLTYPE D3D9DeviceEx::GetNPatchMode() {
    D3D9DeviceLock lock = LockDevice();

    return m_state.nPatchSegments;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::DrawPrimitive(
          D3DPRIMITIVETYPE PrimitiveType,
          UINT             StartVertex,
          UINT             PrimitiveCount) {
    auto lock = stats::lockAndCount(*this, [this] { m_statsWindow.frontend.drawCalls++; });

    if (unlikely(m_state.vertexDecl == nullptr))
      return D3DERR_INVALIDCALL;

    if (unlikely(!PrimitiveCount))
      return D3D_OK;

    bool dynamicSysmemVBOs = false;

    uint32_t firstIndex     = 0;
    int32_t baseVertexIndex = 0;
    uint32_t vertexCount    = GetVertexCount(PrimitiveType, PrimitiveCount);

    HRESULT hr = UploadPerDrawData(StartVertex, vertexCount, firstIndex, 0,
      baseVertexIndex, &dynamicSysmemVBOs, nullptr, nullptr);
    if (unlikely(FAILED(hr)))
      return hr;

    hr = PrepareDraw(PrimitiveType, !dynamicSysmemVBOs, false);
    if (unlikely(FAILED(hr)))
      return hr;

    if (unlikely(m_dbg.hooks))
      DebugOnDraw(PrimitiveType, PrimitiveCount, "DP", 1u);

    MtlDrawArgs draw = {};
    draw.vertexCount = GetVertexCount(PrimitiveType, PrimitiveCount);
    draw.instanceCount = 1u;
    draw.firstVertex = StartVertex;

    if (m_csDataType == D3D9CmdType::Draw) {
      auto* drawArgs = m_csChunk->pushData(m_csData, 1u);

      if (likely(drawArgs)) {
        new (drawArgs) MtlDrawArgs(draw);
        if (unlikely(hitch::g_enabled))
          m_csChunk->notePush(CsFamily::Draw, 0u);
        TrackDirectBufferUses(false);
        return D3D_OK;
      }
    }

    EmitCsCmd<CsFamily::Draw, MtlDrawArgs>(D3D9CmdType::Draw, 1u,
      [this] (MtlContext* ctx, const MtlDrawArgs* drawArgs, uint32_t drawCount) {
        ctx->draw(drawCount, drawArgs);
      });

    new (m_csData->first()) MtlDrawArgs(draw);
    TrackDirectBufferUses(false);
    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::DrawIndexedPrimitive(
          D3DPRIMITIVETYPE PrimitiveType,
          INT              BaseVertexIndex,
          UINT             MinVertexIndex,
          UINT             NumVertices,
          UINT             StartIndex,
          UINT             PrimitiveCount) {
    auto lock = stats::lockAndCount(*this, [this] { m_statsWindow.frontend.drawCalls++; });

    if (unlikely(m_state.vertexDecl == nullptr))
      return D3DERR_INVALIDCALL;

    if (unlikely(!PrimitiveCount || !NumVertices))
      return D3D_OK;

    bool dynamicSysmemVBOs = false;
    bool dynamicSysmemIBO = false;

    uint32_t indexCount = GetVertexCount(PrimitiveType, PrimitiveCount);

    // Metal has no fan: the draw reads the expanded list, the bound index buffer
    // comes back with the next draw (#187).
    const bool isFan = PrimitiveType == D3DPT_TRIANGLEFAN;
    fan::Source fan;
    if (unlikely(isFan)) {
      fan = GetIndexedFan(StartIndex, PrimitiveCount);
      if (unlikely(!fan.count))
        return D3D_OK;
    }

    HRESULT hr = UploadPerDrawData(MinVertexIndex, NumVertices, StartIndex, indexCount,
      BaseVertexIndex, &dynamicSysmemVBOs, &dynamicSysmemIBO, isFan ? &fan : nullptr);
    if (unlikely(FAILED(hr)))
      return hr;

    if (unlikely(isFan)) {
      hr = BindIndexedFanAsList(fan);
      if (unlikely(FAILED(hr)))
        return hr;
      indexCount = 3u * fan.count;
      StartIndex = 0u;
    }

    hr = PrepareDraw(PrimitiveType, !dynamicSysmemVBOs, !dynamicSysmemIBO && !isFan, true);
    if (unlikely(FAILED(hr)))
      return hr;

    if (unlikely(m_dbg.hooks))
      DebugOnDraw(PrimitiveType, PrimitiveCount, "DIP", GetInstanceCount());

    MtlDrawIndexedArgs draw = {};
    draw.indexCount = indexCount;
    draw.instanceCount = GetInstanceCount();
    draw.firstIndex = StartIndex;
    draw.vertexOffset = BaseVertexIndex;

    if (m_csDataType == D3D9CmdType::DrawIndexed) {
      auto* drawArgs = m_csChunk->pushData(m_csData, 1u);

      if (likely(drawArgs)) {
        new (drawArgs) MtlDrawIndexedArgs(draw);
        if (unlikely(hitch::g_enabled))
          m_csChunk->notePush(CsFamily::Draw, 0u);
        TrackDirectBufferUses(!isFan);   // a fan's GPU reads the UP copy
        return D3D_OK;
      }
    }

    EmitCsCmd<CsFamily::Draw, MtlDrawIndexedArgs>(D3D9CmdType::DrawIndexed, 1u,
      [this] (MtlContext* ctx, MtlDrawIndexedArgs* drawArgs, uint32_t drawCount) {
      if (unlikely(m_iaState.streamsInstanced && !(m_iaState.streamsInstanced & m_iaState.streamsUsed))) {
        for (uint32_t i = 0u; i < drawCount; i++)
          drawArgs[i].instanceCount = 1u;
      }

      ctx->drawIndexed(drawCount, drawArgs);
    });

    new (m_csData->first()) MtlDrawIndexedArgs(draw);
    TrackDirectBufferUses(!isFan);   // a fan's GPU reads the UP copy
    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::DrawPrimitiveUP(
          D3DPRIMITIVETYPE PrimitiveType,
          UINT             PrimitiveCount,
    const void*            pVertexStreamZeroData,
          UINT             VertexStreamZeroStride) {
    auto lock = stats::lockAndCount(*this, [this] { m_statsWindow.frontend.drawCalls++; });

    if (unlikely(!VertexStreamZeroStride))
      return D3DERR_INVALIDCALL;

    if (unlikely(m_state.vertexDecl == nullptr))
      return D3DERR_INVALIDCALL;

    if (unlikely(!PrimitiveCount))
      return D3D_OK;

    HRESULT hr = PrepareDraw(PrimitiveType, false, false);
    if (unlikely(FAILED(hr)))
      return hr;

    if (unlikely(m_dbg.hooks))
      DebugOnDraw(PrimitiveType, PrimitiveCount, "DPUP", 1u);

    uint32_t vertexCount = GetVertexCount(PrimitiveType, PrimitiveCount);

    const uint32_t dataSize = GetUPDataSize(vertexCount, VertexStreamZeroStride);
    const uint32_t bufferSize = GetUPBufferSize(vertexCount, VertexStreamZeroStride);

    auto upSlice = AllocUPBuffer(bufferSize);
    if (unlikely(upSlice.mapPtr == nullptr))
      return D3DERR_OUTOFVIDEOMEMORY;

    FillUPVertexBuffer(upSlice.mapPtr, pVertexStreamZeroData, dataSize, bufferSize);

    EmitCs<CsFamily::Draw>([this,
      cBufferSlice  = std::move(upSlice.slice),
      cPrimType     = PrimitiveType,
      cStride       = VertexStreamZeroStride,
      cVertexCount  = vertexCount
    ](MtlContext* ctx) mutable {
      MtlDrawArgs draw = { };
      draw.vertexCount = cVertexCount;
      draw.instanceCount = 1u;

      ctx->bindVertexBuffer(0, std::move(cBufferSlice), cStride);
      ctx->draw(1u, &draw);
      ctx->bindVertexBuffer(0, MtlBufferSlice(), 0);
    });

    // Streams other than 0 stay bound and are read by this draw.
    TrackDirectBufferUses(false);

    m_state.vertexBuffers[0].vertexBuffer = nullptr;
    m_state.vertexBuffers[0].offset       = 0;
    m_state.vertexBuffers[0].length       = 0;
    m_state.vertexBuffers[0].stride       = 0;
    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::DrawIndexedPrimitiveUP(
          D3DPRIMITIVETYPE PrimitiveType,
          UINT             MinVertexIndex,
          UINT             NumVertices,
          UINT             PrimitiveCount,
    const void*            pIndexData,
          D3DFORMAT        IndexDataFormat,
    const void*            pVertexStreamZeroData,
          UINT             VertexStreamZeroStride) {
    auto lock = stats::lockAndCount(*this, [this] { m_statsWindow.frontend.drawCalls++; });

    if (unlikely(!VertexStreamZeroStride))
      return D3DERR_INVALIDCALL;

    if (unlikely(m_state.vertexDecl == nullptr))
      return D3DERR_INVALIDCALL;

    if (unlikely(!PrimitiveCount || !NumVertices))
      return D3D_OK;

    HRESULT hr = PrepareDraw(PrimitiveType, false, false, true);
    if (unlikely(FAILED(hr)))
      return hr;

    if (unlikely(m_dbg.hooks))
      DebugOnDraw(PrimitiveType, PrimitiveCount, "DIPUP", GetInstanceCount());

    uint32_t vertexCount = GetVertexCount(PrimitiveType, PrimitiveCount);

    const uint32_t vertexDataSize = GetUPDataSize(MinVertexIndex + NumVertices, VertexStreamZeroStride);
    const uint32_t vertexBufferSize = GetUPBufferSize(MinVertexIndex + NumVertices, VertexStreamZeroStride);

    // Metal has no fan: the UP buffer holds the expanded list (#187).
    const bool isFan = PrimitiveType == D3DPT_TRIANGLEFAN;
    const uint32_t indexCount = isFan ? 3u * PrimitiveCount : vertexCount;

    const uint32_t indexSize = IndexDataFormat == D3DFMT_INDEX16 ? 2 : 4;
    const uint32_t indicesSize = indexCount * indexSize;

    const uint32_t upSize = vertexBufferSize + indicesSize;

    auto upSlice = AllocUPBuffer(upSize);
    if (unlikely(upSlice.mapPtr == nullptr))
      return D3DERR_OUTOFVIDEOMEMORY;

    uint8_t* data = reinterpret_cast<uint8_t*>(upSlice.mapPtr);
    FillUPVertexBuffer(data, pVertexStreamZeroData, vertexDataSize, vertexBufferSize);
    if (unlikely(isFan))
      fan::expand(data + vertexBufferSize, pIndexData, PrimitiveCount, indexSize);
    else
      std::memcpy(data + vertexBufferSize, pIndexData, indicesSize);

    EmitCs<CsFamily::Draw>([this,
      cVertexSize   = vertexBufferSize,
      cBufferSlice  = std::move(upSlice.slice),
      cPrimType     = PrimitiveType,
      cPrimCount    = PrimitiveCount,
      cIndexCount   = indexCount,
      cStride       = VertexStreamZeroStride,
      cInstanceCount = GetInstanceCount(),
      cIndexType    = DecodeIndexType(
                        static_cast<D3D9Format>(IndexDataFormat))
    ](MtlContext* ctx) {
      auto drawInfo = GenerateDrawInfo(cPrimType, cPrimCount, cInstanceCount);

      MtlDrawIndexedArgs draw = { };
      draw.indexCount    = cIndexCount;
      draw.instanceCount = drawInfo.instanceCount;

      ctx->bindVertexBuffer(0, cBufferSlice.subSlice(0, cVertexSize), cStride);
      ctx->bindIndexBuffer(cBufferSlice.subSlice(cVertexSize, cBufferSlice.length() - cVertexSize), cIndexType);
      ctx->drawIndexed(1u, &draw);
      ctx->bindVertexBuffer(0, MtlBufferSlice(), 0);
      ctx->bindIndexBuffer(MtlBufferSlice(), MtlIndexType::Uint32);
    });

    TrackDirectBufferUses(false);

    m_state.vertexBuffers[0].vertexBuffer = nullptr;
    m_state.vertexBuffers[0].offset       = 0;
    m_state.vertexBuffers[0].length       = 0;
    m_state.vertexBuffers[0].stride       = 0;

    m_state.indices = nullptr;
    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::ProcessVertices(
          UINT                         SrcStartIndex,
          UINT                         DestIndex,
          UINT                         VertexCount,
          IDirect3DVertexBuffer9*      pDestBuffer,
          IDirect3DVertexDeclaration9* pVertexDecl,
          DWORD                        Flags) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(pDestBuffer == nullptr))
      return D3DERR_INVALIDCALL;

    if (UseProgrammableVS()) {
      const auto& programInfo = GetCommonShader(m_state.vertexShader)->GetInfo();

      if (unlikely(programInfo.getVersion().first >= 3) && (pVertexDecl == nullptr))
        return D3DERR_INVALIDCALL;
    }

    if (!SupportsSWVP()) {
      static bool s_errorShown = false;

      if (!std::exchange(s_errorShown, true))
        Logger::err("D3D9DeviceEx::ProcessVertices: SWVP emu unsupported (vertexPipelineStoresAndAtomics)");

      return D3D_OK;
    }

    if (unlikely(!VertexCount))
      return D3D_OK;

    D3D9CommonBuffer* dst  = static_cast<D3D9VertexBuffer*>(pDestBuffer)->GetCommonBuffer();
    D3D9VertexDecl*   decl = static_cast<D3D9VertexDecl*>  (pVertexDecl);

    bool dynamicSysmemVBOs;
    uint32_t firstIndex     = 0;
    int32_t baseVertexIndex = 0;
    HRESULT hr = UploadPerDrawData(
      SrcStartIndex,
      VertexCount,
      firstIndex,
      0,
      baseVertexIndex,
      &dynamicSysmemVBOs,
      nullptr,
      nullptr
    );
    if (unlikely(FAILED(hr)))
      return hr;

    hr = PrepareDraw(D3DPT_FORCE_DWORD, !dynamicSysmemVBOs, false);
    if (unlikely(FAILED(hr)))
      return hr;

    if (decl == nullptr) {
      DWORD FVF = dst->Desc()->FVF;

      auto iter = m_fvfTable.find(FVF);

      if (iter == m_fvfTable.end()) {
        decl = new D3D9VertexDecl(this, FVF);
        m_fvfTable.insert(std::make_pair(FVF, decl));
      }
      else
        decl = iter->second.ptr();
    }

    D3D9CompactVertexElements elements;
    for (const D3DVERTEXELEMENT9& element : decl->GetElements()) {
      elements.emplace_back(element);
    }

    uint32_t dstSliceOffset = DestIndex * decl->GetSize(0);
    uint32_t dstSliceLength = VertexCount * decl->GetSize(0);

    EmitCs<CsFamily::Resource>([this,
      cVertexElements = std::move(elements),
      cVertexCount    = VertexCount,
      cStartIndex     = SrcStartIndex,
      cInstanceCount  = GetInstanceCount(),
      cBufferSlice    = dst->GetBufferSlice<D3D9_COMMON_BUFFER_TYPE_REAL>(dstSliceOffset, dstSliceLength)
    ](MtlContext* ctx) mutable {
      (void) ctx;
      (void) cVertexElements; (void) cVertexCount; (void) cStartIndex;
      (void) cInstanceCount;  (void) cBufferSlice;
      Logger::warn("D3D9DeviceEx::ProcessVertices: SWVP stream-out unimplemented on Metal (PHASE-E)");
    });

    if (m_state.pixelShader != nullptr) {
      BindShader<D3D9ShaderType::PixelShader>(
        GetCommonShader(m_state.pixelShader));
    } else {
      m_dirty.set(D3D9DeviceDirtyFlag::FFPixelShader);
      BindFFUbershader<D3D9ShaderType::PixelShader>();
    }

    if (dst->GetMapMode() == D3D9_COMMON_BUFFER_MAP_MODE_BUFFER) {
      EmitCs<CsFamily::Resource>([
        cSrcBuffer = dst->GetBuffer<D3D9_COMMON_BUFFER_TYPE_REAL>(),
        cDstBuffer = dst->GetBuffer<D3D9_COMMON_BUFFER_TYPE_MAPPING>(),
        cOffset    = dstSliceOffset,
        cCopySize  = dstSliceLength
      ](MtlContext* ctx) {
        ctx->copyBuffer(cDstBuffer, cOffset, cSrcBuffer, cOffset, cCopySize);
      });
    }

    dst->SetNeedsReadback(true);
    TrackBufferMappingBufferSequenceNumber(dst);
    TrackDirectBufferUses(false);

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::CreateVertexDeclaration(
    const D3DVERTEXELEMENT9*            pVertexElements,
          IDirect3DVertexDeclaration9** ppDecl) {
    InitReturnPtr(ppDecl);

    if (unlikely(ppDecl == nullptr || pVertexElements == nullptr))
      return D3DERR_INVALIDCALL;

    const D3DVERTEXELEMENT9* counter = pVertexElements;
    while (counter->Stream != 0xFF)
      counter++;

    const uint32_t declCount = uint32_t(counter - pVertexElements);

    try {
      const Com<D3D9VertexDecl> decl = new D3D9VertexDecl(this, pVertexElements, declCount);
      *ppDecl = decl.ref();
      return D3D_OK;
    }
    catch (const DxvkError & e) {
      Logger::err(e.message());
      return D3DERR_INVALIDCALL;
    }
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetVertexDeclaration(IDirect3DVertexDeclaration9* pDecl) {
    D3D9DeviceLock lock = LockDevice();

    D3D9VertexDecl* decl = static_cast<D3D9VertexDecl*>(pDecl);

    if (unlikely(ShouldRecord()))
      return m_recorder->SetVertexDeclaration(decl);

    if (decl == m_state.vertexDecl.ptr())
      return D3D_OK;

    bool dirtyFFShader = decl == nullptr || m_state.vertexDecl == nullptr;
    if (!dirtyFFShader)
      dirtyFFShader |= decl->GetFlags()        != m_state.vertexDecl->GetFlags()
                    || decl->GetTexcoordMask() != m_state.vertexDecl->GetTexcoordMask();

    if (dirtyFFShader)
      m_dirty.set(D3D9DeviceDirtyFlag::FFVertexData);

    const bool wasUsingProgrammableVS = UseProgrammableVS();

    m_state.vertexDecl = decl;

    const bool usesProgrammableVS = UseProgrammableVS();

    if (unlikely(usesProgrammableVS != wasUsingProgrammableVS)) {
      if (usesProgrammableVS) {
        BindShader<D3D9ShaderType::VertexShader>(GetCommonShader(m_state.vertexShader));
      } else {
        m_dirty.set(D3D9DeviceDirtyFlag::FFVertexData);
        BindFFUbershader<D3D9ShaderType::VertexShader>();
      }
    }

    m_dirty.set(D3D9DeviceDirtyFlag::InputLayout, D3D9DeviceDirtyFlag::Fog);
    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetVertexDeclaration(IDirect3DVertexDeclaration9** ppDecl) {
    D3D9DeviceLock lock = LockDevice();

    InitReturnPtr(ppDecl);

    if (unlikely(ppDecl == nullptr))
      return D3DERR_INVALIDCALL;

    if (m_state.vertexDecl == nullptr)
      return D3D_OK;

    *ppDecl = m_state.vertexDecl.ref();

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetFVF(DWORD FVF) {
    D3D9DeviceLock lock = LockDevice();

    if (FVF == 0)
      return D3D_OK;

    D3D9VertexDecl* decl = nullptr;

    auto iter = m_fvfTable.find(FVF);

    if (iter == m_fvfTable.end()) {
      decl = new D3D9VertexDecl(this, FVF);
      m_fvfTable.insert(std::make_pair(FVF, decl));
    }
    else
      decl = iter->second.ptr();

    return this->SetVertexDeclaration(decl);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetFVF(DWORD* pFVF) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(pFVF == nullptr))
      return D3DERR_INVALIDCALL;

    *pFVF = m_state.vertexDecl != nullptr
      ? m_state.vertexDecl->GetFVF()
      : 0;

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::CreateVertexShader(
    const DWORD*                   pFunction,
          IDirect3DVertexShader9** ppShader) {

    if (unlikely(ppShader == nullptr))
      return D3DERR_INVALIDCALL;

    hitch::Scope hs(m_hitch, hitch::ShaderCreate, true);

    D3D9CommonShader module;
    size_t bytecodeLength;

    if (FAILED(this->CreateShaderModule(&module,
      &bytecodeLength,
      D3D9ShaderType::VertexShader,
      pFunction)))
      return D3DERR_INVALIDCALL;

    *ppShader = ref(new D3D9VertexShader(this,
      &m_shaderAllocator,
      module,
      pFunction,
      uint32_t(bytecodeLength)));

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetVertexShader(IDirect3DVertexShader9* pShader) {
    D3D9DeviceLock lock = LockDevice();

    D3D9VertexShader* shader = static_cast<D3D9VertexShader*>(pShader);

    if (unlikely(ShouldRecord()))
      return m_recorder->SetVertexShader(shader);

    if (shader == m_state.vertexShader.ptr())
      return D3D_OK;

    auto* oldShader = GetCommonShader(m_state.vertexShader);
    auto* newShader = GetCommonShader(shader);

    auto oldLayout = oldShader ? oldShader->GetConstantLayout() : nullptr;
    auto newLayout = newShader ? newShader->GetConstantLayout() : nullptr;

    auto& vsConstants = m_consts[uint32_t(D3D9ShaderType::VertexShader)];
    vsConstants.dirty |= oldLayout != newLayout;
    vsConstants.shaderConstantsInfo = newShader ? newShader->GetConstantsInfo() : D3D9ShaderConstantsInfo();

    const bool wasUsingProgrammableVS = UseProgrammableVS();

    m_state.vertexShader = shader;

    const bool usesProgrammableVS = UseProgrammableVS();

    if (usesProgrammableVS) {
      BindShader<D3D9ShaderType::VertexShader>(GetCommonShader(shader));
    } else if (wasUsingProgrammableVS) {
      m_dirty.set(D3D9DeviceDirtyFlag::FFVertexData);
      BindFFUbershader<D3D9ShaderType::VertexShader>();
    }

    m_dirty.set(D3D9DeviceDirtyFlag::InputLayout,
                D3D9DeviceDirtyFlag::Fog);
    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetVertexShader(IDirect3DVertexShader9** ppShader) {
    D3D9DeviceLock lock = LockDevice();

    InitReturnPtr(ppShader);

    if (unlikely(ppShader == nullptr))
      return D3DERR_INVALIDCALL;

    *ppShader = m_state.vertexShader.ref();

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetVertexShaderConstantF(
          UINT   StartRegister,
    const float* pConstantData,
          UINT   Vector4fCount) {
    D3D9DeviceLock lock = LockDevice();

    return SetShaderConstants<
      D3D9ShaderType::VertexShader,
      D3D9ConstantType::Float>(
        StartRegister,
        pConstantData,
        Vector4fCount);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetVertexShaderConstantF(
          UINT   StartRegister,
          float* pConstantData,
          UINT   Vector4fCount) {
    D3D9DeviceLock lock = LockDevice();

    return GetShaderConstants<
      D3D9ShaderType::VertexShader,
      D3D9ConstantType::Float>(
        StartRegister,
        pConstantData,
        Vector4fCount);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetVertexShaderConstantI(
          UINT StartRegister,
    const int* pConstantData,
          UINT Vector4iCount) {
    D3D9DeviceLock lock = LockDevice();

    return SetShaderConstants<
      D3D9ShaderType::VertexShader,
      D3D9ConstantType::Int>(
        StartRegister,
        pConstantData,
        Vector4iCount);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetVertexShaderConstantI(
          UINT StartRegister,
          int* pConstantData,
          UINT Vector4iCount) {
    D3D9DeviceLock lock = LockDevice();

    return GetShaderConstants<
      D3D9ShaderType::VertexShader,
      D3D9ConstantType::Int>(
        StartRegister,
        pConstantData,
        Vector4iCount);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetVertexShaderConstantB(
          UINT  StartRegister,
    const BOOL* pConstantData,
          UINT  BoolCount) {
    D3D9DeviceLock lock = LockDevice();

    return SetShaderConstants<
      D3D9ShaderType::VertexShader,
      D3D9ConstantType::Bool>(
        StartRegister,
        pConstantData,
        BoolCount);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetVertexShaderConstantB(
          UINT  StartRegister,
          BOOL* pConstantData,
          UINT  BoolCount) {
    D3D9DeviceLock lock = LockDevice();

    return GetShaderConstants<
      D3D9ShaderType::VertexShader,
      D3D9ConstantType::Bool>(
        StartRegister,
        pConstantData,
        BoolCount);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetStreamSource(
          UINT                    StreamNumber,
          IDirect3DVertexBuffer9* pStreamData,
          UINT                    OffsetInBytes,
          UINT                    Stride) {
    D3D9VertexBuffer* buffer = static_cast<D3D9VertexBuffer*>(pStreamData);
    auto lock = stats::lockAndCount(*this, [&] {
      if (StreamNumber < caps::MaxStreams && !ShouldRecord()) {
        const auto& vbo = m_state.vertexBuffers[StreamNumber];
        m_statsWindow.frontend.noteStream(StreamNumber, vbo.vertexBuffer == buffer, buffer != nullptr,
          vbo.offset, OffsetInBytes, vbo.stride, Stride);
      }
    });

    if (unlikely(StreamNumber >= caps::MaxStreams))
      return D3DERR_INVALIDCALL;

    if (unlikely(ShouldRecord())) {
      return m_recorder->SetStreamSource(
        StreamNumber, buffer, OffsetInBytes, Stride);
    }

    auto& vbo = m_state.vertexBuffers[StreamNumber];

    if (vbo.vertexBuffer != buffer) {
      const uint32_t bit = 1u << StreamNumber;
      m_vbSlotTracking.uploadPerDraw &= ~bit;
      m_vbSlotTracking.needsUpload &= ~bit;
      m_vbSlotTracking.directTracked &= ~bit;

      if (likely(buffer)) {
        const D3D9CommonBuffer* commonBuffer = GetCommonBuffer(buffer);
        m_vbSlotTracking.bound |= bit;

        if (commonBuffer->TracksUses())
          m_vbSlotTracking.directTracked |= bit;

        if (commonBuffer->DoPerDrawUpload() || CanOnlySWVP())
          m_vbSlotTracking.uploadPerDraw |= bit;

        if (commonBuffer->NeedsUpload())
          m_vbSlotTracking.needsUpload |= bit;

        vbo.vertexBuffer = buffer;
        vbo.length = commonBuffer->Desc()->Size;
        vbo.offset = OffsetInBytes;
        vbo.stride = Stride;

        BindVertexBuffer(StreamNumber, buffer,
          vbo.offset, vbo.length, vbo.stride);
      } else {
        m_vbSlotTracking.bound &= ~bit;

        vbo.vertexBuffer = nullptr;
        vbo.offset = 0u;
        vbo.length = 0u;
        vbo.stride = 0u;
      }
    } else if (likely(buffer && (vbo.offset != OffsetInBytes || vbo.stride != Stride))) {
      vbo.offset = OffsetInBytes;
      vbo.stride = Stride;

      BindVertexBufferRange(StreamNumber,
        vbo.offset, vbo.length, vbo.stride);
    }

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetStreamSource(
          UINT                     StreamNumber,
          IDirect3DVertexBuffer9** ppStreamData,
          UINT*                    pOffsetInBytes,
          UINT*                    pStride) {
    D3D9DeviceLock lock = LockDevice();

    InitReturnPtr(ppStreamData);

    if (likely(pOffsetInBytes != nullptr))
      *pOffsetInBytes = 0;

    if (likely(pStride != nullptr))
      *pStride = 0;

    if (unlikely(ppStreamData == nullptr || pOffsetInBytes == nullptr || pStride == nullptr))
      return D3DERR_INVALIDCALL;

    if (unlikely(StreamNumber >= caps::MaxStreams))
      return D3DERR_INVALIDCALL;

    const auto& vbo = m_state.vertexBuffers[StreamNumber];

    *ppStreamData   = vbo.vertexBuffer.ref();
    *pOffsetInBytes = vbo.offset;
    *pStride        = vbo.stride;

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetStreamSourceFreq(UINT StreamNumber, UINT Setting) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(StreamNumber >= caps::MaxStreams))
      return D3DERR_INVALIDCALL;

    const bool indexed  = Setting & D3DSTREAMSOURCE_INDEXEDDATA;
    const bool instanced = Setting & D3DSTREAMSOURCE_INSTANCEDATA;

    if (unlikely(StreamNumber == 0 && instanced))
      return D3DERR_INVALIDCALL;

    if (unlikely(instanced && indexed))
      return D3DERR_INVALIDCALL;

    if (unlikely(Setting == 0))
      return D3DERR_INVALIDCALL;

    if (unlikely(ShouldRecord()))
      return m_recorder->SetStreamSourceFreq(StreamNumber, Setting);

    UINT oldSetting = m_state.streamFreq[StreamNumber];

    if (oldSetting == Setting)
      return D3D_OK;

    m_state.streamFreq[StreamNumber] = Setting;

    if (instanced)
      m_vbSlotTracking.instanced |=   1u << StreamNumber;
    else
      m_vbSlotTracking.instanced &= ~(1u << StreamNumber);

    if ((oldSetting | Setting) & D3DSTREAMSOURCE_INSTANCEDATA)
      m_dirty.set(D3D9DeviceDirtyFlag::InputLayout);

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetStreamSourceFreq(UINT StreamNumber, UINT* pSetting) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(StreamNumber >= caps::MaxStreams))
      return D3DERR_INVALIDCALL;

    if (unlikely(pSetting == nullptr))
      return D3DERR_INVALIDCALL;

    *pSetting = m_state.streamFreq[StreamNumber];

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetIndices(IDirect3DIndexBuffer9* pIndexData) {
    D3D9DeviceLock lock = LockDevice();

    D3D9IndexBuffer* buffer = static_cast<D3D9IndexBuffer*>(pIndexData);

    if (unlikely(ShouldRecord()))
      return m_recorder->SetIndices(buffer);

    if (buffer == m_state.indices.ptr())
      return D3D_OK;

    m_state.indices = buffer;

    if (buffer != nullptr)
      BindIndices();

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetIndices(IDirect3DIndexBuffer9** ppIndexData) {
    D3D9DeviceLock lock = LockDevice();
    InitReturnPtr(ppIndexData);

    if (unlikely(ppIndexData == nullptr))
      return D3DERR_INVALIDCALL;

    *ppIndexData = m_state.indices.ref();

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::CreatePixelShader(
    const DWORD*                  pFunction,
          IDirect3DPixelShader9** ppShader) {
    InitReturnPtr(ppShader);

    if (unlikely(ppShader == nullptr))
      return D3DERR_INVALIDCALL;

    hitch::Scope hs(m_hitch, hitch::ShaderCreate, true);

    D3D9CommonShader module;
    size_t bytecodeLength;

    if (FAILED(this->CreateShaderModule(&module,
      &bytecodeLength,
      D3D9ShaderType::PixelShader,
      pFunction)))
      return D3DERR_INVALIDCALL;

    *ppShader = ref(new D3D9PixelShader(this,
      &m_shaderAllocator,
      module,
      pFunction,
      uint32_t(bytecodeLength)));

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetPixelShader(IDirect3DPixelShader9* pShader) {
    D3D9DeviceLock lock = LockDevice();

    D3D9PixelShader* shader = static_cast<D3D9PixelShader*>(pShader);

    if (unlikely(ShouldRecord()))
      return m_recorder->SetPixelShader(shader);

    if (shader == m_state.pixelShader.ptr())
      return D3D_OK;

    auto* oldShader = GetCommonShader(m_state.pixelShader);
    auto* newShader = GetCommonShader(shader);

    auto oldLayout = oldShader ? oldShader->GetConstantLayout() : nullptr;
    auto newLayout = newShader ? newShader->GetConstantLayout() : nullptr;

    auto& psConstants = m_consts[uint32_t(D3D9ShaderType::PixelShader)];
    psConstants.dirty |= oldLayout != newLayout;
    psConstants.shaderConstantsInfo = newShader ? newShader->GetConstantsInfo() : D3D9ShaderConstantsInfo();

    const D3D9ShaderMasks oldShaderMasks = PSShaderMasks();
    m_state.pixelShader = shader;
    const D3D9ShaderMasks newShaderMasks = PSShaderMasks();

    // Bound (linked to the current VS) by the next draw.
    m_boundPs = nullptr;

    if (shader != nullptr) {
      const auto& programInfo = GetCommonShader(m_state.pixelShader)->GetInfo();

      if (m_specData.setPsShaderModel(programInfo.getVersion().first))
        m_dirty.set(D3D9DeviceDirtyFlag::SpecializationEntries);
    }
    else {
      m_specData.setPsShaderModel(0u);

      m_dirty.set(D3D9DeviceDirtyFlag::FFPixelShader,
                  D3D9DeviceDirtyFlag::SpecializationEntries);

      BindFFUbershader<D3D9ShaderType::PixelShader>();
    }

    if (likely(oldShaderMasks.samplerMask != newShaderMasks.samplerMask ||
      oldShaderMasks.rtMask != newShaderMasks.rtMask))
      UpdateActiveHazardsRT(oldShaderMasks.samplerMask | newShaderMasks.samplerMask);

    if (likely(oldShaderMasks.samplerMask != newShaderMasks.samplerMask))
      UpdateActiveHazardsDS(oldShaderMasks.samplerMask | newShaderMasks.samplerMask);

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetPixelShader(IDirect3DPixelShader9** ppShader) {
    D3D9DeviceLock lock = LockDevice();

    InitReturnPtr(ppShader);

    if (unlikely(ppShader == nullptr))
      return D3DERR_INVALIDCALL;

    *ppShader = m_state.pixelShader.ref();

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetPixelShaderConstantF(
    UINT   StartRegister,
    const float* pConstantData,
    UINT   Vector4fCount) {
    D3D9DeviceLock lock = LockDevice();

    return SetShaderConstants <
      D3D9ShaderType::PixelShader,
      D3D9ConstantType::Float>(
        StartRegister,
        pConstantData,
        Vector4fCount);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetPixelShaderConstantF(
    UINT   StartRegister,
    float* pConstantData,
    UINT   Vector4fCount) {
    D3D9DeviceLock lock = LockDevice();

    return GetShaderConstants<
      D3D9ShaderType::PixelShader,
      D3D9ConstantType::Float>(
        StartRegister,
        pConstantData,
        Vector4fCount);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetPixelShaderConstantI(
    UINT StartRegister,
    const int* pConstantData,
    UINT Vector4iCount) {
    D3D9DeviceLock lock = LockDevice();

    return SetShaderConstants<
      D3D9ShaderType::PixelShader,
      D3D9ConstantType::Int>(
        StartRegister,
        pConstantData,
        Vector4iCount);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetPixelShaderConstantI(
    UINT StartRegister,
    int* pConstantData,
    UINT Vector4iCount) {
    D3D9DeviceLock lock = LockDevice();

    return GetShaderConstants<
      D3D9ShaderType::PixelShader,
      D3D9ConstantType::Int>(
        StartRegister,
        pConstantData,
        Vector4iCount);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetPixelShaderConstantB(
    UINT  StartRegister,
    const BOOL* pConstantData,
    UINT  BoolCount) {
    D3D9DeviceLock lock = LockDevice();

    return SetShaderConstants<
      D3D9ShaderType::PixelShader,
      D3D9ConstantType::Bool>(
        StartRegister,
        pConstantData,
        BoolCount);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetPixelShaderConstantB(
    UINT  StartRegister,
    BOOL* pConstantData,
    UINT  BoolCount) {
    D3D9DeviceLock lock = LockDevice();

    return GetShaderConstants<
      D3D9ShaderType::PixelShader,
      D3D9ConstantType::Bool>(
        StartRegister,
        pConstantData,
        BoolCount);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::DrawRectPatch(
          UINT               Handle,
    const float*             pNumSegs,
    const D3DRECTPATCH_INFO* pRectPatchInfo) {
    static bool s_errorShown = false;

    if (!std::exchange(s_errorShown, true))
      Logger::warn("D3D9DeviceEx::DrawRectPatch: Stub");

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::DrawTriPatch(
          UINT              Handle,
    const float*            pNumSegs,
    const D3DTRIPATCH_INFO* pTriPatchInfo) {
    static bool s_errorShown = false;

    if (!std::exchange(s_errorShown, true))
      Logger::warn("D3D9DeviceEx::DrawTriPatch: Stub");

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::DeletePatch(UINT Handle) {
    static bool s_errorShown = false;

    if (!std::exchange(s_errorShown, true))
      Logger::warn("D3D9DeviceEx::DeletePatch: Stub");

    return D3DERR_INVALIDCALL;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::CreateQuery(D3DQUERYTYPE Type, IDirect3DQuery9** ppQuery) {
    HRESULT hr = D3D9Query::QuerySupported(this, Type);

    if (ppQuery == nullptr || hr != D3D_OK)
      return hr;

    try {
      *ppQuery = ref(new D3D9Query(this, Type));
      return D3D_OK;
    }
    catch (const DxvkError & e) {
      Logger::err(e.message());
      return D3DERR_NOTAVAILABLE;
    }
  }

  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetConvolutionMonoKernel(
          UINT   width,
          UINT   height,
          float* rows,
          float* columns) {
    return D3DERR_INVALIDCALL;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::ComposeRects(
          IDirect3DSurface9*      pSrc,
          IDirect3DSurface9*      pDst,
          IDirect3DVertexBuffer9* pSrcRectDescs,
          UINT                    NumRects,
          IDirect3DVertexBuffer9* pDstRectDescs,
          D3DCOMPOSERECTSOP       Operation,
          int                     Xoffset,
          int                     Yoffset) {
    static bool s_errorShown = false;

    if (!std::exchange(s_errorShown, true))
      Logger::warn("D3D9DeviceEx::ComposeRects: Stub");

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetGPUThreadPriority(INT* pPriority) {
    static bool s_errorShown = false;

    if (!std::exchange(s_errorShown, true))
      Logger::warn("D3D9DeviceEx::GetGPUThreadPriority: Stub");

    if (unlikely(pPriority == nullptr))
      return D3DERR_INVALIDCALL;

    *pPriority = 0;

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetGPUThreadPriority(INT Priority) {
    static bool s_errorShown = false;

    if (!std::exchange(s_errorShown, true))
      Logger::warn("D3D9DeviceEx::SetGPUThreadPriority: Stub");

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::WaitForVBlank(UINT iSwapChain) {
    if (unlikely(iSwapChain != 0))
      return D3DERR_INVALIDCALL;

    return m_implicitSwapchain->WaitForVBlank();
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::CheckResourceResidency(IDirect3DResource9** pResourceArray, UINT32 NumResources) {
    static bool s_errorShown = false;

    if (!std::exchange(s_errorShown, true))
      Logger::warn("D3D9DeviceEx::CheckResourceResidency: Stub");

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::SetMaximumFrameLatency(UINT MaxLatency) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(MaxLatency > 30))
      return D3DERR_INVALIDCALL;

    if (MaxLatency == 0)
      MaxLatency = DefaultFrameLatency;

    if (MaxLatency > MaxFrameLatency)
      MaxLatency = MaxFrameLatency;

    m_frameLatency = MaxLatency;

    m_implicitSwapchain->SyncFrameLatency();

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetMaximumFrameLatency(UINT* pMaxLatency) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(pMaxLatency == nullptr))
      return D3DERR_INVALIDCALL;

    *pMaxLatency = m_frameLatency;

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::CheckDeviceState(HWND hDestinationWindow) {
    static bool s_errorShown = false;

    if (!std::exchange(s_errorShown, true))
      Logger::warn("D3D9DeviceEx::CheckDeviceState: Stub");

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::PresentEx(
    const RECT* pSourceRect,
    const RECT* pDestRect,
          HWND hDestWindowOverride,
    const RGNDATA* pDirtyRegion,
          DWORD dwFlags) {

    if (m_cursor.IsSoftwareCursor()) {
      D3D9_SOFTWARE_CURSOR* pSoftwareCursor = m_cursor.GetSoftwareCursor();

      UINT cursorWidth  = pSoftwareCursor->DrawCursor ? pSoftwareCursor->Width  : 0;
      UINT cursorHeight = pSoftwareCursor->DrawCursor ? pSoftwareCursor->Height : 0;

      m_implicitSwapchain->SetCursorPosition(pSoftwareCursor->X - pSoftwareCursor->XHotSpot,
                                             pSoftwareCursor->Y - pSoftwareCursor->YHotSpot,
                                             cursorWidth, cursorHeight);

      if (unlikely(pSoftwareCursor->ClearCursor)) {
        pSoftwareCursor->Width       = 0;
        pSoftwareCursor->Height      = 0;
        pSoftwareCursor->XHotSpot    = 0;
        pSoftwareCursor->YHotSpot    = 0;
        pSoftwareCursor->ClearCursor = false;
      }
    }

    return m_implicitSwapchain->Present(
      pSourceRect,
      pDestRect,
      hDestWindowOverride,
      pDirtyRegion,
      dwFlags);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::CreateRenderTargetEx(
          UINT                Width,
          UINT                Height,
          D3DFORMAT           Format,
          D3DMULTISAMPLE_TYPE MultiSample,
          DWORD               MultisampleQuality,
          BOOL                Lockable,
          IDirect3DSurface9** ppSurface,
          HANDLE*             pSharedHandle,
          DWORD               Usage) {
    InitReturnPtr(ppSurface);

    if (unlikely(ppSurface == nullptr))
      return D3DERR_INVALIDCALL;

    if (unlikely(Usage & ~(D3DUSAGE_RESTRICTED_CONTENT | D3DUSAGE_RESTRICT_SHARED_RESOURCE | D3DUSAGE_RESTRICT_SHARED_RESOURCE_DRIVER)))
      return D3DERR_INVALIDCALL;

    if (unlikely((Usage & (D3DUSAGE_RESTRICT_SHARED_RESOURCE | D3DUSAGE_RESTRICT_SHARED_RESOURCE_DRIVER)) != 0
      && pSharedHandle == nullptr))
      return D3DERR_INVALIDCALL;

    D3D9_COMMON_TEXTURE_DESC desc;
    desc.Width              = Width;
    desc.Height             = Height;
    desc.Depth              = 1;
    desc.ArraySize          = 1;
    desc.MipLevels          = 1;
    desc.Usage              = Usage | D3DUSAGE_RENDERTARGET;
    desc.Format             = EnumerateFormat(Format);
    desc.Pool               = D3DPOOL_DEFAULT;
    desc.Discard            = FALSE;
    desc.MultiSample        = MultiSample;
    desc.MultisampleQuality = MultisampleQuality;
    desc.IsBackBuffer       = FALSE;
    desc.IsAttachmentOnly   = TRUE;
    desc.IsLockable         = Lockable;

    HRESULT hr = D3D9CommonTexture::NormalizeTextureProperties(this, D3DRTYPE_SURFACE, &desc);
    if (FAILED(hr))
      return hr;

    if (unlikely(pSharedHandle != nullptr && *pSharedHandle != nullptr &&
                 !ValidateSharedTexture(*pSharedHandle, D3DRTYPE_SURFACE, desc)))
      return E_INVALIDARG;

    try {
      hitch::Scope hs(m_hitch, hitch::TexCreate, true);
      const Com<D3D9Surface> surface = new D3D9Surface(this, &desc, IsExtended(), nullptr, pSharedHandle);
      hs.addBytes(surface->GetCommonTexture()->GetTotalSize());
      m_initializer->InitTexture(surface->GetCommonTexture());
      *ppSurface = surface.ref();
      m_losableResourceCounter++;

      return D3D_OK;
    }
    catch (const DxvkError& e) {
      Logger::err(e.message());
      return D3DERR_OUTOFVIDEOMEMORY;
    }
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::CreateOffscreenPlainSurfaceEx(
          UINT                Width,
          UINT                Height,
          D3DFORMAT           Format,
          D3DPOOL             Pool,
          IDirect3DSurface9** ppSurface,
          HANDLE*             pSharedHandle,
          DWORD               Usage) {
    InitReturnPtr(ppSurface);

    if (unlikely(ppSurface == nullptr))
      return D3DERR_INVALIDCALL;

    if (unlikely(Usage & ~(D3DUSAGE_RESTRICTED_CONTENT | D3DUSAGE_RESTRICT_SHARED_RESOURCE | D3DUSAGE_RESTRICT_SHARED_RESOURCE_DRIVER)))
      return D3DERR_INVALIDCALL;

    if (unlikely((Usage & (D3DUSAGE_RESTRICT_SHARED_RESOURCE | D3DUSAGE_RESTRICT_SHARED_RESOURCE_DRIVER)) != 0
      && pSharedHandle == nullptr))
      return D3DERR_INVALIDCALL;

    D3D9_COMMON_TEXTURE_DESC desc;
    desc.Width              = Width;
    desc.Height             = Height;
    desc.Depth              = 1;
    desc.ArraySize          = 1;
    desc.MipLevels          = 1;
    desc.Usage              = Usage;
    desc.Format             = EnumerateFormat(Format);
    desc.Pool               = Pool;
    desc.Discard            = FALSE;
    desc.MultiSample        = D3DMULTISAMPLE_NONE;
    desc.MultisampleQuality = 0;
    desc.IsBackBuffer       = FALSE;
    desc.IsAttachmentOnly   = TRUE;
    desc.IsLockable         = TRUE;

    if (unlikely(IsDepthStencilFormat(desc.Format) && !IsLockableDepthStencilFormat(desc.Format)))
      return D3DERR_INVALIDCALL;

    HRESULT hr = D3D9CommonTexture::NormalizeTextureProperties(this, D3DRTYPE_SURFACE, &desc);
    if (FAILED(hr))
      return hr;

    try {
      void* initialData = nullptr;

      if (unlikely(pSharedHandle != nullptr && Pool == D3DPOOL_SYSTEMMEM)) {
        initialData = *(reinterpret_cast<void**>(pSharedHandle));
        pSharedHandle = nullptr;
      }

      if (unlikely(pSharedHandle != nullptr && Pool != D3DPOOL_DEFAULT))
        return D3DERR_INVALIDCALL;

      if (unlikely(pSharedHandle != nullptr && *pSharedHandle != nullptr &&
                   !ValidateSharedTexture(*pSharedHandle, D3DRTYPE_SURFACE, desc)))
        return E_INVALIDARG;

      hitch::Scope hs(m_hitch, hitch::TexCreate, true);
      const Com<D3D9Surface> surface = new D3D9Surface(this, &desc, IsExtended(), nullptr, pSharedHandle);
      hs.addBytes(surface->GetCommonTexture()->GetTotalSize());
      m_initializer->InitTexture(surface->GetCommonTexture(), initialData);
      *ppSurface = surface.ref();

      if (desc.Pool == D3DPOOL_DEFAULT)
        m_losableResourceCounter++;

      return D3D_OK;
    }
    catch (const DxvkError& e) {
      Logger::err(e.message());
      return D3DERR_OUTOFVIDEOMEMORY;
    }
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::CreateDepthStencilSurfaceEx(
          UINT                Width,
          UINT                Height,
          D3DFORMAT           Format,
          D3DMULTISAMPLE_TYPE MultiSample,
          DWORD               MultisampleQuality,
          BOOL                Discard,
          IDirect3DSurface9** ppSurface,
          HANDLE*             pSharedHandle,
          DWORD               Usage) {
    InitReturnPtr(ppSurface);

    if (unlikely(ppSurface == nullptr))
      return D3DERR_INVALIDCALL;

    if (unlikely(Usage & ~(D3DUSAGE_RESTRICTED_CONTENT | D3DUSAGE_RESTRICT_SHARED_RESOURCE | D3DUSAGE_RESTRICT_SHARED_RESOURCE_DRIVER)))
      return D3DERR_INVALIDCALL;

    if (unlikely((Usage & (D3DUSAGE_RESTRICT_SHARED_RESOURCE | D3DUSAGE_RESTRICT_SHARED_RESOURCE_DRIVER)) != 0
      && pSharedHandle == nullptr))
      return D3DERR_INVALIDCALL;

    D3D9_COMMON_TEXTURE_DESC desc;
    desc.Width              = Width;
    desc.Height             = Height;
    desc.Depth              = 1;
    desc.ArraySize          = 1;
    desc.MipLevels          = 1;
    desc.Usage              = Usage | D3DUSAGE_DEPTHSTENCIL;
    desc.Format             = EnumerateFormat(Format);
    desc.Pool               = D3DPOOL_DEFAULT;
    desc.Discard            = Discard;
    desc.MultiSample        = MultiSample;
    desc.MultisampleQuality = MultisampleQuality;
    desc.IsBackBuffer       = FALSE;
    desc.IsAttachmentOnly   = TRUE;
    desc.IsLockable         = IsLockableDepthStencilFormat(desc.Format);

    HRESULT hr = D3D9CommonTexture::NormalizeTextureProperties(this, D3DRTYPE_SURFACE, &desc);
    if (FAILED(hr))
      return hr;

    if (unlikely(pSharedHandle != nullptr && *pSharedHandle != nullptr &&
                 !ValidateSharedTexture(*pSharedHandle, D3DRTYPE_SURFACE, desc)))
      return E_INVALIDARG;

    try {
      hitch::Scope hs(m_hitch, hitch::TexCreate, true);
      const Com<D3D9Surface> surface = new D3D9Surface(this, &desc, IsExtended(), nullptr, pSharedHandle);
      hs.addBytes(surface->GetCommonTexture()->GetTotalSize());
      m_initializer->InitTexture(surface->GetCommonTexture());
      *ppSurface = surface.ref();
      m_losableResourceCounter++;

      return D3D_OK;
    }
    catch (const DxvkError& e) {
      Logger::err(e.message());
      return D3DERR_OUTOFVIDEOMEMORY;
    }
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::ResetEx(
          D3DPRESENT_PARAMETERS* pPresentationParameters,
          D3DDISPLAYMODEEX*      pFullscreenDisplayMode) {
    D3D9DeviceLock lock = LockDevice();

    HRESULT hr;
    if (likely(m_deviceType != D3DDEVTYPE_NULLREF)) {
      hr = m_parent->ValidatePresentationParametersEx(pPresentationParameters, pFullscreenDisplayMode);

      if (unlikely(FAILED(hr)))
        return hr;
    }

    if (unlikely(m_scene.active()))
      ReleaseSceneScale();
    hr = ResetSwapChain(pPresentationParameters, pFullscreenDisplayMode);
    if (FAILED(hr))
      return hr;

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::GetDisplayModeEx(
          UINT                iSwapChain,
          D3DDISPLAYMODEEX*   pMode,
          D3DDISPLAYROTATION* pRotation) {
    if (unlikely(iSwapChain != 0))
      return D3DERR_INVALIDCALL;

    return m_implicitSwapchain->GetDisplayModeEx(pMode, pRotation);
  }


  HRESULT STDMETHODCALLTYPE D3D9DeviceEx::CreateAdditionalSwapChainEx(
          D3DPRESENT_PARAMETERS* pPresentationParameters,
    const D3DDISPLAYMODEEX*      pFullscreenDisplayMode,
          IDirect3DSwapChain9**  ppSwapChain) {
    D3D9DeviceLock lock = LockDevice();

    InitReturnPtr(ppSwapChain);

    if (ppSwapChain == nullptr || pPresentationParameters == nullptr)
      return D3DERR_INVALIDCALL;

    if (!pPresentationParameters->Windowed)
      return D3DERR_INVALIDCALL;

    if (!m_implicitSwapchain->GetPresentParams()->Windowed)
      return D3DERR_INVALIDCALL;

    if (unlikely(IsDeviceLost())) {
      return D3DERR_DEVICELOST;
    }

    m_implicitSwapchain->Invalidate(pPresentationParameters->hDeviceWindow);

    try {
      auto* swapchain = new D3D9SwapChainEx(this, pPresentationParameters, pFullscreenDisplayMode, false);
      *ppSwapChain = ref(swapchain);
      m_losableResourceCounter++;
    }
    catch (const DxvkError & e) {
      Logger::err(e.message());
      return D3DERR_NOTAVAILABLE;
    }

    return D3D_OK;
  }


  HRESULT D3D9DeviceEx::SetStateSamplerState(
    DWORD               StateSampler,
    D3DSAMPLERSTATETYPE Type,
    DWORD               Value) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(ShouldRecord()))
      return m_recorder->SetStateSamplerState(StateSampler, Type, Value);

    auto& state = m_state.samplerStates;

    if (state[StateSampler][Type] == Value)
      return D3D_OK;

    state[StateSampler][Type] = Value;

    const uint32_t samplerBit = 1u << StateSampler;

    m_textureSlotTracking.samplerStateDirty |= samplerBit;

    if (Type == D3DSAMP_SRGBTEXTURE && (m_textureSlotTracking.bound & samplerBit))
      m_textureSlotTracking.textureDirty |= samplerBit;

    constexpr DWORD Fetch4Enabled  = MAKEFOURCC('G', 'E', 'T', '4');
    constexpr DWORD Fetch4Disabled = MAKEFOURCC('G', 'E', 'T', '1');

    if (unlikely(Type == D3DSAMP_MIPMAPLODBIAS)) {
      if (unlikely(Value == Fetch4Enabled))
        m_textureSlotTracking.fetch4SamplerState |= samplerBit;
      else if (unlikely(Value == Fetch4Disabled))
        m_textureSlotTracking.fetch4SamplerState &= ~samplerBit;

      UpdateActiveFetch4(StateSampler);
    }

    if (unlikely(Type == D3DSAMP_MAGFILTER && (m_textureSlotTracking.fetch4SamplerState & samplerBit)))
      UpdateActiveFetch4(StateSampler);

    return D3D_OK;
  }


  HRESULT D3D9DeviceEx::SetStateTexture(DWORD StateSampler, IDirect3DBaseTexture9* pTexture) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(ShouldRecord()))
      return m_recorder->SetStateTexture(StateSampler, pTexture);

    if (m_state.textures[StateSampler] == pTexture)
      return D3D_OK;

    auto oldTexture = GetCommonTexture(m_state.textures[StateSampler]);
    auto newTexture = GetCommonTexture(pTexture);

    const bool isPSSampler = StateSampler < caps::MaxTexturesPS;
    if (isPSSampler) {
      if (newTexture == nullptr || oldTexture == nullptr)
        m_dirty.set(D3D9DeviceDirtyFlag::FFPixelShader);
    }

    bool oldTextureIsCube = oldTexture != nullptr && oldTexture->IsCube();
    bool newTextureIsCube = newTexture != nullptr && newTexture->IsCube();
    if (unlikely(oldTextureIsCube != newTextureIsCube))
      m_textureSlotTracking.samplerStateDirty |= 1u << StateSampler;

    bool oldTextureHasMultipleMips = oldTexture != nullptr && oldTexture->Desc()->MipLevels > 1u;
    bool newTextureHasMultipleMips = newTexture != nullptr && newTexture->Desc()->MipLevels > 1u;
    if (unlikely(oldTextureHasMultipleMips != newTextureHasMultipleMips))
      m_textureSlotTracking.samplerStateDirty |= 1u << StateSampler;

    DWORD oldUsage = oldTexture != nullptr ? oldTexture->Desc()->Usage : 0;
    DWORD newUsage = newTexture != nullptr ? newTexture->Desc()->Usage : 0;
    DWORD combinedUsage = oldUsage | newUsage;
    TextureChangePrivate(m_state.textures[StateSampler], pTexture);
    m_textureSlotTracking.textureDirty |= 1u << StateSampler;
    UpdateTextureBitmasks(StateSampler, combinedUsage);

    if ((!oldTexture || !newTexture || oldTexture->Desc()->Format != newTexture->Desc()->Format)
      && SamplerUsesBorderColor(StateSampler))
        m_textureSlotTracking.samplerStateDirty |= 1u << StateSampler;

    return D3D_OK;
  }


  HRESULT D3D9DeviceEx::SetStateTransform(uint32_t idx, const D3DMATRIX* pMatrix) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(ShouldRecord()))
      return m_recorder->SetStateTransform(idx, pMatrix);

    m_state.transforms[idx] = ConvertMatrix(pMatrix);

    m_dirty.set(D3D9DeviceDirtyFlag::FFVertexData);

    if (idx == GetTransformIndex(D3DTS_VIEW)
     || idx >= GetTransformIndex(D3DTS_WORLD))
      m_dirty.set(D3D9DeviceDirtyFlag::FFVertexBlend);

    if (idx == GetTransformIndex(D3DTS_PROJECTION))
      m_dirty.set(D3D9DeviceDirtyFlag::Fog);

    return D3D_OK;
  }


  HRESULT D3D9DeviceEx::SetStateTextureStageState(
          DWORD                      Stage,
          D3D9TextureStageStateTypes Type,
          DWORD                      Value) {

    Stage = std::min(Stage, DWORD(caps::TextureStageCount - 1));
    Type = std::min(Type, D3D9TextureStageStateTypes(DXVK_TSS_COUNT - 1));

    D3D9DeviceLock lock = LockDevice();

    if (unlikely(ShouldRecord()))
      return m_recorder->SetStateTextureStageState(Stage, Type, Value);

    if (likely(m_state.textureStages[Stage][Type] != Value)) {
      m_state.textureStages[Stage][Type] = Value;

      switch (Type) {
        case DXVK_TSS_COLOROP:
        case DXVK_TSS_COLORARG0:
        case DXVK_TSS_COLORARG1:
        case DXVK_TSS_COLORARG2:
        case DXVK_TSS_ALPHAOP:
        case DXVK_TSS_ALPHAARG0:
        case DXVK_TSS_ALPHAARG1:
        case DXVK_TSS_ALPHAARG2:
        case DXVK_TSS_RESULTARG:
          m_dirty.set(D3D9DeviceDirtyFlag::FFPixelShader);
          break;

        case DXVK_TSS_TEXCOORDINDEX:
          m_dirty.set(D3D9DeviceDirtyFlag::FFVertexData);
          break;

        case DXVK_TSS_TEXTURETRANSFORMFLAGS:
          m_textureSlotTracking.projected &= ~(1 << Stage);
          if (Value & D3DTTFF_PROJECTED)
            m_textureSlotTracking.projected |= 1 << Stage;

          m_dirty.set(D3D9DeviceDirtyFlag::FFVertexData);
          m_dirty.set(D3D9DeviceDirtyFlag::FFPixelShader);
          break;

        case DXVK_TSS_BUMPENVMAT00:
        case DXVK_TSS_BUMPENVMAT01:
        case DXVK_TSS_BUMPENVMAT10:
        case DXVK_TSS_BUMPENVMAT11:
        case DXVK_TSS_BUMPENVLSCALE:
        case DXVK_TSS_BUMPENVLOFFSET:
        case DXVK_TSS_CONSTANT:
          m_dirty.set(D3D9DeviceDirtyFlag::SharedPixelShaderData);
          break;

        default: break;
      }
    }

    return D3D_OK;
  }


  bool D3D9DeviceEx::IsExtended() {
    return m_parent->IsExtended();
  }


  bool D3D9DeviceEx::SupportsSWVP() {
    return true;
  }


  bool D3D9DeviceEx::SupportsVCacheQuery() const {
    return m_adapter->GetVendorId() == uint32_t(MtlGpuVendor::Nvidia);
  }


  HWND D3D9DeviceEx::GetWindow() {
    return m_window;
  }


  void D3D9DeviceEx::DetermineConstantLayouts(bool canSWVP) {
    D3D9ConstantSets& vsConstSet    = m_consts[uint32_t(D3D9ShaderType::VertexShader)];
    vsConstSet.layout.floatCount    = canSWVP ? caps::MaxFloatConstantsSoftware : caps::MaxFloatConstantsVS;
    vsConstSet.layout.intCount      = canSWVP ? caps::MaxOtherConstantsSoftware : caps::MaxOtherConstants;
    vsConstSet.layout.boolCount     = canSWVP ? caps::MaxOtherConstantsSoftware : caps::MaxOtherConstants;
    vsConstSet.layout.bitmaskCount  = align(vsConstSet.layout.boolCount, 32) / 32;

    D3D9ConstantSets& psConstSet   = m_consts[uint32_t(D3D9ShaderType::PixelShader)];
    psConstSet.layout.floatCount   = caps::MaxSM3FloatConstantsPS;
    psConstSet.layout.intCount     = caps::MaxOtherConstants;
    psConstSet.layout.boolCount    = caps::MaxOtherConstants;
    psConstSet.layout.bitmaskCount = align(psConstSet.layout.boolCount, 32) / 32;
  }


  D3D9BufferSlice D3D9DeviceEx::AllocUPBuffer(MtlDeviceSize size) {
    constexpr MtlDeviceSize UPBufferSize = 1 << 20;

    auto isUsable = [] (const Rc<MtlAllocation>& storage) {
      return storage != nullptr && storage->handle && storage->mapPtr != nullptr;
    };

    if (unlikely(m_upBuffer == nullptr || size > UPBufferSize)) {
      MtlBufferCreateInfo info;
      info.size      = std::max(UPBufferSize, size);
      info.usage     = MtlUsage::VertexBuffer | MtlUsage::IndexBuffer;
      info.cpuAccess = MtlCpuAccess::Write;
      info.category  = MtlMemCategory::UP;
      info.requireHostMemory = true;

      Rc<MtlBuffer> buffer = m_dxvkDevice->createBuffer(info);
      if (unlikely(buffer == nullptr || !isUsable(buffer->storage())))
        return D3D9BufferSlice();

      if (size <= UPBufferSize) {
        m_upBuffer = std::move(buffer);
        m_upBufferAllocation = m_upBuffer->storage();
        m_upBufferMapPtr = m_upBufferAllocation->mapPtr;
      } else {
        D3D9BufferSlice result;
        result.mapPtr = buffer->mapPtr(0);
        result.slice = MtlBufferSlice(std::move(buffer), 0, size);
        return result;
      }
    }

    MtlDeviceSize alignedSize = align(size, CACHE_LINE_SIZE);

    if (unlikely(m_upBufferOffset + alignedSize > UPBufferSize)) {
      auto slice = m_upBuffer->tryAllocateStorage();
      if (unlikely(!isUsable(slice)))
        return D3D9BufferSlice();

      m_upBufferOffset = 0;
      m_upBufferAllocation = slice;
      m_upBufferMapPtr = slice->mapPtr;

      EmitCs<CsFamily::Resource>([
        cBuffer = m_upBuffer,
        cSlice  = std::move(slice)
      ] (MtlContext* ctx) mutable {
        Rc<MtlAllocation> oldSlice =
          cBuffer->assignStorage(std::move(cSlice));
        ctx->invalidateBuffer(cBuffer, std::move(oldSlice));
      });
    }

    D3D9BufferSlice result;
    result.slice = MtlBufferSlice(m_upBuffer, m_upBufferAllocation, m_upBufferOffset, size);
    result.mapPtr = reinterpret_cast<char*>(m_upBufferMapPtr) + m_upBufferOffset;

    m_upBufferOffset += alignedSize;
    return result;
  }


  D3D9BufferSlice D3D9DeviceEx::AllocStagingBuffer(MtlDeviceSize size) {
    D3D9BufferSlice result;
    result.slice = m_stagingBuffer.alloc(size);
    if (unlikely(!result.slice.defined())) {
      // Every slice of the full block is counted in this total, and a flush
      // signals only bytes whose copy it contains (EmitStagingCs); the fence
      // reaching it means a flush after all of them has completed on the GPU.
      const MtlDeviceSize retireAt = GetStagingMemoryStatistics().allocated;
      m_stagingAllocatedBase += m_stagingBuffer.stats().allocated;

      if (m_stagingBuffer.size() == StagingBufferSize) {
        if (Rc<MtlBuffer> full = m_stagingBuffer.takeBuffer(); full != nullptr)
          m_stagingPool.retire(std::move(full), retireAt);
      }

      Rc<MtlBuffer> block;
      if (size <= StagingBufferSize && m_stagingPool.take(m_stagingBufferFence->value(), block)) {
        m_stagingBuffer.reuse(std::move(block), StagingBufferSize);
        m_dxvkDevice->frontendStats().stagingReused.fetch_add(1u, std::memory_order_relaxed);
      } else {
        MtlDeviceSize newSize = std::max<MtlDeviceSize>(size, StagingBufferSize);
        if (likely(m_stagingBuffer.reinit(GetDXVKDevice(), newSize)))
          m_dxvkDevice->frontendStats().stagingNew.fetch_add(1u, std::memory_order_relaxed);
      }
      result.slice = m_stagingBuffer.alloc(size);
    }

    result.mapPtr = result.slice.mapPtr(0);
    return result;
  }


  // Before a charge. Counts only recorded bytes, which is what a flush signals: past the limit the
  // forced flush signals all of them, so the wait's target is always a submitted value.
  void D3D9DeviceEx::ThrottleAllocation(stats::StagingUse Use) {
    // Memory profile: 90 MiB (30 per submission) on ultra/unlimited, as before.
    const MtlDeviceSize MaxMemoryInFlight = m_stagingMaxInFlight;

    const MtlDeviceSize MaxMemoryPerSubmission = MaxMemoryInFlight / 3u;

    const MtlDeviceSize recorded = m_stagingMemoryRecorded;
    const MtlDeviceSize signaled = m_stagingMemorySignaled;

    if (recorded > signaled + MaxMemoryPerSubmission) {
      const bool force = recorded > signaled + MaxMemoryInFlight;
      if (!force)
        ConsiderFlush(GpuFlushType::ImplicitSynchronization, stats::FlushOrigin::Throttle);
      else
        ExecuteFlush(stats::FlushOrigin::Throttle, false);

      if (unlikely(hitch::g_enabled))
        m_stagingStats.counts.noteFlush(force, m_stagingMemorySignaled != signaled);
    }

    if (recorded > MaxMemoryInFlight) {
      const uint64_t target = recorded - MaxMemoryInFlight;
      if (m_stagingBufferFence->value() < target) {
        const uint64_t submission = m_submissionId;
        FlushIfCarried(stats::FlushOrigin::Throttle);

        if (unlikely(hitch::g_enabled)) {
          m_stagingStats.counts.carried += m_submissionId != submission ? 1u : 0u;
          WaitStagingProfiled(Use, signaled, target);
        } else {
          m_stagingBufferFence->wait(target);
        }
      }
    }
  }


  void D3D9DeviceEx::WaitStagingProfiled(stats::StagingUse Use, uint64_t Prior, uint64_t Target) {
    stats::StagingWait wait;
    wait.prior      = Prior;
    wait.target     = Target;
    wait.completed  = m_stagingBufferFence->value();
    wait.recorded   = m_stagingMemoryRecorded;
    wait.submission = m_submissionId;
    if (wait.completed >= Target)
      return;

    const uint64_t t0 = hitch::nowNs();
    { hitch::Scope hs(m_hitch, hitch::Throttle);
      m_stagingBufferFence->wait(Target);
    }
    wait.ns = hitch::nowNs() - t0;
    m_stagingStats.counts.noteWait(Use, wait, m_stagingBufferFence->value());
  }


  MtlStagingBufferStats D3D9DeviceEx::GetStagingMemoryStatistics() const {
    MtlStagingBufferStats stats = m_stagingBuffer.stats();
    stats.allocated += m_stagingAllocatedBase;
    stats.allocated += m_discardMemoryCounter;
    return stats;
  }


  D3D9_MTL_FORMAT_MAPPING D3D9DeviceEx::LookupFormat(
    D3D9Format            Format) const {
    return m_adapter->GetFormatMapping(Format);
  }


  const MtlFormatInfo* D3D9DeviceEx::UnsupportedFormatInfo(
    D3D9Format            Format) const {
    return m_adapter->GetUnsupportedFormatInfo(Format);
  }


  bool D3D9DeviceEx::WaitForResource(
    const MtlResource&                Resource,
          uint64_t                          SequenceNumber,
          DWORD                             MapFlags,
          stats::LockWait                   What) {
    // D9MT_PROFILE: the calls that waited, by what for and how (STATS lockCs= … readWait=).
    const bool counted = unlikely(hitch::g_enabled);
    const auto t0 = counted ? high_resolution_clock::now() : high_resolution_clock::time_point();
    bool csWaited = false, gpuBlocked = false, done = true;

    // One reading decides. Idle: sync the CS thread (a draw still queued there hasn't marked the
    // resource), then read again. Busy: the branch below flushes and syncs. Two independent
    // readings could see busy, then idle once the GPU retired an older use, and skip the sync.
    bool inUse = m_dxvkDevice->isResourceInUse(Resource);
    if (!inUse) {
      csWaited = SynchronizeCsThread(SequenceNumber);
      inUse = m_dxvkDevice->isResourceInUse(Resource);
    }

    if (inUse) {
      if (MapFlags & D3DLOCK_DONOTWAIT) {
        // A poll on a resource the open, carried submission uses: complete the carry, or the
        // poll could wait for a submit that only the end of the pass brings. The same after a
        // hint that frame flush pacing held. Otherwise a hint, as before
        // (docs/g1-early-commit.md §4.5, §7).
        if ((m_dxvkDevice->carryOpen() || m_flushPacer.held())
         && Resource.trackingSerial() >= m_dxvkDevice->getNextSerial())
          ExecuteFlush(stats::FlushOrigin::Wait, false);
        else
          ConsiderFlush(GpuFlushType::ImplicitWeakHint, stats::FlushOrigin::Wait);
        done = false;
      } else {
        ExecuteFlush(stats::FlushOrigin::Wait, false);
        csWaited |= SynchronizeCsThread(SequenceNumber);
        // the GPU may have retired it during the flush and the sync: then the wait returns at once
        gpuBlocked = counted && m_dxvkDevice->isResourceInUse(Resource);

        { hitch::Scope hs(m_hitch, hitch::GpuWait);
          m_dxvkDevice->waitForResource(Resource);
        }

        if (unlikely(m_memStats))
          m_dxvkDevice->frontendStats().resourceGpuWaits.fetch_add(1u, std::memory_order_relaxed);
      }
    }

    if (unlikely(counted) && (csWaited || gpuBlocked))
      m_lockWaits.noteWait(What, gpuBlocked, uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        high_resolution_clock::now() - t0).count()));

    return done;
  }


  uint32_t D3D9DeviceEx::CalcImageLockOffset(
            uint32_t                SlicePitch,
            uint32_t                RowPitch,
      const MtlFormatInfo*         FormatInfo,
      const D3DBOX*                 pBox) {
    if (pBox == nullptr)
      return 0;

    std::array<uint32_t, 3> offsets = { pBox->Front, pBox->Top, pBox->Left };

    uint32_t elementSize = 1;

    if (FormatInfo != nullptr) {
      elementSize = FormatInfo->elementSize;
      MtlExtent3D blockSize = util::formatBlockSize(FormatInfo);
      if (unlikely(FormatInfo->flags & MtlFormatFlagMultiPlane)) {
        elementSize = FormatInfo->planes[0].elementSize;
        blockSize = { FormatInfo->planes[0].blockWidth, FormatInfo->planes[0].blockHeight, 1u };
      }

      offsets[0] = offsets[0] / blockSize.depth;
      offsets[1] = offsets[1] / blockSize.height;
      offsets[2] = offsets[2] / blockSize.width;
    }

    return offsets[0] * SlicePitch +
           offsets[1] * RowPitch   +
           offsets[2] * elementSize;
  }


  HRESULT D3D9DeviceEx::LockImage(
            D3D9CommonTexture*      pResource,
            UINT                    Face,
            UINT                    MipLevel,
            D3DLOCKED_BOX*          pLockedBox,
      const D3DBOX*                 pBox,
            DWORD                   Flags) {
    D3D9DeviceLock lock = LockDevice();
    // No ProfApi here: games lock managed and system-memory textures from their streaming
    // threads, on devices without D3DCREATE_MULTITHREADED (SWTOR), where the device lock
    // is a no-op. Such a lock touches only system memory and must not emit CS work; the
    // tag goes in below, where the readback emits commands anyway.
    hitch::Scope hs(m_hitch, hitch::TexLock);

    // discardDepthAtPresent: a lock of the implicit depth-stencil uses it. The resource's own usage is
    // checked first: streaming threads lock other textures without the device lock, and never get past it.
    if (unlikely(pResource->Desc()->Usage & D3DUSAGE_DEPTHSTENCIL)
     && m_dsGuard.watching() && m_autoDepthStencil != nullptr && pResource == m_autoDepthStencil->GetCommonTexture())
      NoteDsUse(DsUse::Kind::Lock);

    UINT Subresource = pResource->CalcSubresource(Face, MipLevel);

    if (unlikely(pResource->GetLocked(Subresource)))
      return D3DERR_INVALIDCALL;

    auto& desc = *(pResource->Desc());

    if (unlikely((Flags & (D3DLOCK_DISCARD | D3DLOCK_READONLY)) == (D3DLOCK_DISCARD | D3DLOCK_READONLY)
               && desc.Pool == D3DPOOL_DEFAULT))
      return D3DERR_INVALIDCALL;

    Flags &= ~D3DLOCK_DONOTWAIT;

    if (unlikely((Flags & (D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE)) == (D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE)))
      Flags &= ~D3DLOCK_DISCARD;

    if (unlikely(m_deviceLostState != D3D9DeviceLostState::Ok))
      Flags &= ~D3DLOCK_DISCARD;

    if (unlikely(!desc.IsLockable || desc.isSceneScaled()))
      return D3DERR_INVALIDCALL;

    if (unlikely(pBox != nullptr)) {
      D3DRESOURCETYPE type = pResource->GetType();
      D3D9_FORMAT_BLOCK_SIZE blockSize = GetFormatAlignedBlockSize(desc.Format);

      bool isBlockAlignedFormat = blockSize.Width > 0 && blockSize.Height > 0;
      bool isNotLeftAligned   = pBox->Left   && (pBox->Left   & (blockSize.Width  - 1));
      bool isNotTopAligned    = pBox->Top    && (pBox->Top    & (blockSize.Height - 1));
      bool isNotRightAligned  = pBox->Right  && (pBox->Right  & (blockSize.Width  - 1));
      bool isNotBottomAligned = pBox->Bottom && (pBox->Bottom & (blockSize.Height - 1));

      if (MipLevel == 0 && isBlockAlignedFormat
        && (type == D3DRTYPE_VOLUMETEXTURE ||
            desc.Pool == D3DPOOL_DEFAULT)
        && (isNotLeftAligned  || isNotTopAligned ||
            isNotRightAligned || isNotBottomAligned))
        return D3DERR_INVALIDCALL;
    }

    auto& formatMapping = pResource->GetFormatMapping();
    const MtlFormatInfo* formatInfo = formatMapping.IsValid()
      ? lookupFormatInfo(formatMapping.FormatColor) : UnsupportedFormatInfo(pResource->Desc()->Format);

    auto subresource = pResource->GetSubresourceFromIndex(
        formatInfo->aspects, Subresource);

    MtlExtent3D levelExtent = pResource->GetExtentMip(MipLevel);
    if (unlikely(pBox && desc.Pool == D3DPOOL_DEFAULT && formatMapping.ConversionFormatInfo.FormatType != D3D9ConversionFormat_None)) {
      if (pBox->Left >= pBox->Right || pBox->Top >= pBox->Bottom || pBox->Front >= pBox->Back
       || pBox->Right > levelExtent.width || pBox->Bottom > levelExtent.height || pBox->Back > levelExtent.depth)
        return D3DERR_INVALIDCALL;
    }

    MtlExtent3D blockCount  = util::computeBlockCount(levelExtent, util::formatBlockSize(formatInfo));

    bool fullResource = pBox == nullptr;
    if (unlikely(!fullResource)) {
      MtlOrigin lockOffset;
      MtlSize lockExtent;

      ConvertBox(*pBox, lockOffset, lockExtent);

      fullResource = lockOffset == MtlOrigin{ 0, 0, 0 }
                  && lockExtent.width  >= levelExtent.width
                  && lockExtent.height >= levelExtent.height
                  && lockExtent.depth  >= levelExtent.depth;
    }

    if (!fullResource || desc.Pool != D3DPOOL_DEFAULT)
      Flags &= ~D3DLOCK_DISCARD;

    if (desc.Usage & D3DUSAGE_WRITEONLY)
      Flags &= ~D3DLOCK_READONLY;

    bool renderable = desc.Usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL);
    bool needsReadback = pResource->NeedsReadback(Subresource)
      || (renderable && !pResource->NeedsUpload(Subresource));

    needsReadback &= pResource->GetImage() != nullptr || !(Flags & D3DLOCK_DISCARD);

    const bool needsBuffer = pResource->GetMapMode() == D3D9_COMMON_TEXTURE_MAP_MODE_BACKED || needsReadback;

    void* mapPtr = nullptr;
    if (likely(!needsBuffer || pResource->CreateBuffer(!needsReadback, pResource->GetTotalSize())))
      mapPtr = pResource->GetData(Subresource);

    // The readback is still due: the next Lock that gets the memory does it.
    if (unlikely(mapPtr == nullptr)) {
      UnmapTextures();
      pLockedBox->pBits = nullptr;
      return D3DERR_OUTOFVIDEOMEMORY;
    }

    pResource->SetNeedsReadback(Subresource, false);

    if (unlikely(needsReadback)) {

      MtlBufferSlice mappedBufferSlice = pResource->GetBufferSlice(Subresource);
      const Rc<MtlBuffer> mappedBuffer = pResource->GetBuffer();

      if (pResource->GetImage() != nullptr) {
        ProfApi(rstore::Api::LockRect);
        Rc<MtlTexture> resourceImage = pResource->GetImage();

        Rc<MtlTexture> mappedImage;
        if (resourceImage->info().sampleCount != 1) {
            mappedImage = pResource->GetResolveImage();
        } else {
            mappedImage = std::move(resourceImage);
        }

        auto subresourceLayers = subresource;

        if (resourceImage != nullptr) {
          EmitCs<CsFamily::Resource>([
            cMainImage    = resourceImage,
            cResolveImage = mappedImage,
            cSubresource  = subresourceLayers
          ] (MtlContext* ctx) {
            MtlFormat format = cMainImage->info().format;

            MtlResolveRegion region;
            region.srcSubresource = cSubresource;
            region.srcOffset      = MtlOrigin { 0, 0, 0 };
            region.dstSubresource = cSubresource;
            region.dstOffset      = MtlOrigin { 0, 0, 0 };
            region.extent         = cMainImage->mipLevelExtent(cSubresource.mipLevel);

            ctx->resolveTexture(cResolveImage, cMainImage, region, format,
              MtlResolveMode::Average, MtlResolveMode::SampleZero);
          });
        }

        MtlFormat packedFormat = GetPackedDepthStencilFormat(desc.Format);

        EmitCs<CsFamily::Resource>([
          cImageBufferSlice = std::move(mappedBufferSlice),
          cImage            = std::move(mappedImage),
          cSubresources     = subresourceLayers,
          cLevelExtent      = levelExtent,
          cPackedFormat     = packedFormat
        ] (MtlContext* ctx) {
          ctx->copyTextureToBuffer(cImageBufferSlice.buffer(),
            cImageBufferSlice.offset(), 4, 0, cPackedFormat,
            cImage, cSubresources, MtlOrigin { 0, 0, 0 },
            cLevelExtent);
        });
        TrackTextureMappingBufferSequenceNumber(pResource, Subresource);
      }

      if (!WaitForResource(*mappedBuffer, pResource->GetMappingBufferSequenceNumber(Subresource), Flags,
                           stats::LockWait::Readback))
        return D3DERR_WASSTILLDRAWING;

      if (unlikely(formatMapping.ConversionFormatInfo.FormatType != D3D9ConversionFormat_None))
        D3D9BumpFormat::Get(formatMapping.ConversionFormatInfo.FormatType).PackReadback(mapPtr, levelExtent);
    }

    const bool atiHack = desc.Format == D3D9Format::ATI1 || desc.Format == D3D9Format::ATI2;
    if (atiHack) {
      pLockedBox->RowPitch   = align(std::max(desc.Width >> MipLevel, 1u), 4);
      pLockedBox->SlicePitch = pLockedBox->RowPitch * std::max(desc.Height >> MipLevel, 1u);
    }
    else if (likely(!(formatInfo->flags & MtlFormatFlagMultiPlane))) {
      pLockedBox->RowPitch   = align(formatInfo->elementSize * blockCount.width, 4);
      pLockedBox->SlicePitch = pLockedBox->RowPitch * blockCount.height;
    } else {
      auto plane = &formatInfo->planes[0];
      uint32_t planeElementSize = plane->elementSize;
      MtlExtent3D planeBlockSize = { plane->blockWidth, plane->blockHeight, 1u };
      MtlExtent3D blockCount  = util::computeBlockCount(levelExtent, planeBlockSize);
      pLockedBox->RowPitch   = align(planeElementSize * blockCount.width, 4);
      pLockedBox->SlicePitch = pLockedBox->RowPitch * blockCount.height;
    }

    pResource->SetLocked(Subresource, true);
    if (!IsPoolManaged(desc.Pool))
      pResource->SetNeedsUpload(Subresource, false);   // this Lock's Unlock uploads what one before it couldn't

    UnmapTextures();

    const bool readOnly = Flags & D3DLOCK_READONLY;
    const bool noDirtyUpdate = Flags & D3DLOCK_NO_DIRTY_UPDATE;
    if ((desc.Pool == D3DPOOL_DEFAULT || !noDirtyUpdate) && !readOnly) {
      if (pBox && MipLevel != 0) {
        D3DBOX scaledBox = *pBox;
        scaledBox.Left   <<= MipLevel;
        scaledBox.Right    = std::min(scaledBox.Right << MipLevel, pResource->Desc()->Width);
        scaledBox.Top    <<= MipLevel;
        scaledBox.Bottom   = std::min(scaledBox.Bottom << MipLevel, pResource->Desc()->Height);
        scaledBox.Back   <<= MipLevel;
        scaledBox.Front    = std::min(scaledBox.Front << MipLevel, pResource->Desc()->Depth);
        pResource->AddDirtyBox(&scaledBox, Face);
      } else {
        pResource->AddDirtyBox(pBox, Face);
      }
    }

    if (IsPoolManaged(desc.Pool) && !readOnly) {
      MarkTextureNeedsUpload(pResource, Subresource);
    }

    const uint32_t offset = CalcImageLockOffset(
      pLockedBox->SlicePitch,
      pLockedBox->RowPitch,
      (!atiHack) ? formatInfo : nullptr,
      pBox);

    uint8_t* data = reinterpret_cast<uint8_t*>(mapPtr);
    data += offset;
    pLockedBox->pBits = data;
    return D3D_OK;
  }


  HRESULT D3D9DeviceEx::UnlockImage(
        D3D9CommonTexture*      pResource,
        UINT                    Face,
        UINT                    MipLevel) {
    D3D9DeviceLock lock = LockDevice();
    hitch::Scope hs(m_hitch, hitch::TexLock);
    hs.noCount();

    UINT Subresource = pResource->CalcSubresource(Face, MipLevel);

    // A failed Unlock can be called again: its upload is pending.
    if (unlikely(!pResource->GetLocked(Subresource)
              && (pResource->IsManaged() || !pResource->NeedsUpload(Subresource)))) {
      if (pResource->GetType() == D3DRTYPE_TEXTURE)
        return D3D_OK;
      else
        return D3DERR_INVALIDCALL;
    }

    MapTexture(pResource, Subresource);
    pResource->SetLocked(Subresource, false);

    const D3DBOX& box = pResource->GetDirtyBox(Face);
    bool shouldFlush  = pResource->GetMapMode() == D3D9_COMMON_TEXTURE_MAP_MODE_BACKED;
         shouldFlush &= box.Left < box.Right && box.Top < box.Bottom && box.Front < box.Back;
         shouldFlush &= !pResource->IsManaged();

    HRESULT hr = D3D_OK;
    if (shouldFlush) {
        hr = this->FlushImage(pResource, Subresource);
        // The CPU copy and the face's box stay until the next Unlock of this subresource or a draw
        // that samples the texture has uploaded them.
        if (unlikely(FAILED(hr))) {
          MarkTextureNeedsUpload(pResource, Subresource);
          // Bound already, it has to go through BindFramebuffer again, which drops the upload.
          m_dirty.set(D3D9DeviceDirtyFlag::Framebuffer);
        } else {
          pResource->SetNeedsUpload(Subresource, false);
        }

        if (!pResource->IsAnySubresourceLocked() && !pResource->NeedsAnyUpload())
          pResource->ClearDirtyBoxes();
    }

    bool shouldToss  = pResource->GetMapMode() == D3D9_COMMON_TEXTURE_MAP_MODE_BACKED;
         shouldToss &= !pResource->IsDynamic();
         shouldToss &= !pResource->IsManaged();
         shouldToss &= !pResource->IsAnySubresourceLocked();
         shouldToss &= !pResource->NeedsAnyUpload();

    shouldToss &= pResource->GetFormatMapping().ConversionFormatInfo.FormatType == D3D9ConversionFormat_None;

    if (shouldToss)
      pResource->DestroyBuffer();

    UnmapTextures();
    return hr;
  }


  HRESULT D3D9DeviceEx::FlushImage(
        D3D9CommonTexture*      pResource,
        UINT                    Subresource) {

    const Rc<MtlTexture> image = pResource->GetImage();
    auto formatInfo  = lookupFormatInfo(image->info().format);
    auto subresource = pResource->GetSubresourceFromIndex(
      formatInfo->aspects, Subresource);

    const D3DBOX& box = pResource->GetDirtyBox(subresource.baseLayer);

    MtlExtent3D mip0Extent = { box.Right - box.Left, box.Bottom - box.Top, box.Back - box.Front };
    MtlExtent3D extent = util::computeMipLevelExtent(mip0Extent, subresource.mipLevel);
    MtlOrigin mip0Offset = { int32_t(box.Left), int32_t(box.Top), int32_t(box.Front) };
    MtlOrigin offset = util::computeMipLevelOffset(mip0Offset, subresource.mipLevel);

    HRESULT hr = UpdateTextureFromBuffer(pResource, pResource, Subresource, Subresource, offset, extent, offset);
    if (unlikely(FAILED(hr)))
      return hr;

    if (pResource->IsAutomaticMip())
      MarkTextureMipsDirty(pResource);

    return D3D_OK;
  }

  HRESULT D3D9DeviceEx::UpdateTextureFromBuffer(
    D3D9CommonTexture* pDestTexture,
    D3D9CommonTexture* pSrcTexture,
    UINT DestSubresource,
    UINT SrcSubresource,
    MtlOrigin SrcOffset,
    MtlExtent3D SrcExtent,
    MtlOrigin DestOffset) {
    hitch::Scope hs(m_hitch, hitch::TexUpload);
    ThrottleAllocation(stats::StagingUse::Texture);

    const Rc<MtlTexture> image = pDestTexture->GetImage();


    auto formatInfo = lookupFormatInfo(pDestTexture->GetFormatMapping().FormatColor);
    auto srcSubresource = pSrcTexture->GetSubresourceFromIndex(
      formatInfo->aspects, SrcSubresource);

    auto dstSubresource = pDestTexture->GetSubresourceFromIndex(
      formatInfo->aspects, DestSubresource);
    MtlSubresourceLayers dstLayers = { dstSubresource.aspects, dstSubresource.mipLevel, dstSubresource.baseLayer, 1 };

    MtlExtent3D dstTexLevelExtent = image->mipLevelExtent(dstSubresource.mipLevel);
    MtlExtent3D srcTexLevelExtent = util::computeMipLevelExtent(pSrcTexture->GetExtent(), srcSubresource.mipLevel);

    auto convertFormat = pDestTexture->GetFormatMapping().ConversionFormatInfo;

    const bool convert = convertFormat.FormatType != D3D9ConversionFormat_None;
    if (unlikely(convert)) {
      if (pSrcTexture->Desc()->Format != pDestTexture->Desc()->Format
       || uint32_t(SrcOffset.x) >= srcTexLevelExtent.width || uint32_t(SrcOffset.y) >= srcTexLevelExtent.height
       || uint32_t(SrcOffset.z) >= srcTexLevelExtent.depth || uint32_t(DestOffset.x) >= dstTexLevelExtent.width
       || uint32_t(DestOffset.y) >= dstTexLevelExtent.height || uint32_t(DestOffset.z) >= dstTexLevelExtent.depth)
        return D3D_OK;
      SrcExtent = util::snapExtent3D(SrcOffset, SrcExtent, srcTexLevelExtent);
      SrcExtent = util::snapExtent3D(DestOffset, SrcExtent, dstTexLevelExtent);
    }

    const void* mapPtr = MapTexture(pSrcTexture, SrcSubresource);
    if (unlikely(mapPtr == nullptr)) {
      UnmapTextures();
      return D3DERR_OUTOFVIDEOMEMORY;
    }

    if (unlikely(pSrcTexture->NeedsReadback(SrcSubresource))) {
      const Rc<MtlBuffer>& buffer = pSrcTexture->GetBuffer();
      WaitForResource(*buffer, pSrcTexture->GetMappingBufferSequenceNumber(SrcSubresource), 0,
                      stats::LockWait::Readback);
      if (unlikely(convert))
        D3D9BumpFormat::Get(convertFormat.FormatType).PackReadback(pSrcTexture->GetData(SrcSubresource), srcTexLevelExtent);
      pSrcTexture->SetNeedsReadback(SrcSubresource, false);
    }

    {
      MtlOrigin alignedDestOffset = {
        int32_t(alignDown(DestOffset.x, formatInfo->blockWidth)),
        int32_t(alignDown(DestOffset.y, formatInfo->blockHeight)),
        int32_t(alignDown(DestOffset.z, 1u))
      };
      MtlOrigin alignedSrcOffset = {
        int32_t(alignDown(SrcOffset.x, formatInfo->blockWidth)),
        int32_t(alignDown(SrcOffset.y, formatInfo->blockHeight)),
        int32_t(alignDown(SrcOffset.z, 1u))
      };
      SrcExtent.width += SrcOffset.x - alignedSrcOffset.x;
      SrcExtent.height += SrcOffset.y - alignedSrcOffset.y;
      SrcExtent.depth += SrcOffset.z - alignedSrcOffset.z;
      MtlExtent3D extentBlockCount = util::computeBlockCount(SrcExtent, util::formatBlockSize(formatInfo));
      MtlExtent3D alignedExtent = util::computeBlockExtent(extentBlockCount, util::formatBlockSize(formatInfo));

      alignedExtent = util::snapExtent3D(alignedDestOffset, alignedExtent, dstTexLevelExtent);
      alignedExtent = util::snapExtent3D(alignedSrcOffset, alignedExtent, srcTexLevelExtent);

      MtlOrigin srcOffsetBlockCount = util::computeBlockOffset(alignedSrcOffset, util::formatBlockSize(formatInfo));
      MtlExtent3D srcTexLevelExtentBlockCount = util::computeBlockCount(srcTexLevelExtent, util::formatBlockSize(formatInfo));
      MtlDeviceSize pitch = align(srcTexLevelExtentBlockCount.width * formatInfo->elementSize, 4);
      MtlDeviceSize copySrcOffset = srcOffsetBlockCount.z * srcTexLevelExtentBlockCount.height * pitch
          + srcOffsetBlockCount.y * pitch
          + srcOffsetBlockCount.x * formatInfo->elementSize;

      const uint32_t uploadBytes = convert ? image->formatInfo()->elementSize : formatInfo->elementSize;
      MtlDeviceSize dirtySize = MtlDeviceSize(extentBlockCount.width) * extentBlockCount.height
                              * extentBlockCount.depth * uploadBytes;
      D3D9BufferSlice slice = AllocStagingBuffer(dirtySize);
      if (unlikely(slice.mapPtr == nullptr)) {
        UnmapTextures();
        return D3DERR_OUTOFVIDEOMEMORY;
      }
      hs.addBytes(dirtySize);
      const void* srcData = reinterpret_cast<const uint8_t*>(mapPtr) + copySrcOffset;
      if (unlikely(convert)) {
        D3D9BumpFormat::Get(convertFormat.FormatType).Expand(
          slice.mapPtr, srcData, alignedExtent, pitch, pitch * srcTexLevelExtentBlockCount.height);
      } else {
        util::packImageData(
          slice.mapPtr, srcData, extentBlockCount, formatInfo->elementSize,
          pitch, pitch * srcTexLevelExtentBlockCount.height);
      }

      MtlFormat packedDSFormat = GetPackedDepthStencilFormat(pDestTexture->Desc()->Format);

      EmitStagingCs(stats::StagingUse::Texture, dirtySize, [
        cSrcSlice       = slice.slice,
        cDstImage       = image,
        cDstLayers      = dstLayers,
        cDstLevelExtent = alignedExtent,
        cOffset         = alignedDestOffset,
        cPackedDSFormat = packedDSFormat
      ] (MtlContext* ctx) {
        ctx->copyBufferToTexture(
          cDstImage,  cDstLayers,
          cOffset, cDstLevelExtent,
          cSrcSlice.buffer(), cSrcSlice.offset(),
          0, 0, cPackedDSFormat);
      });

      TrackTextureMappingBufferSequenceNumber(pSrcTexture, SrcSubresource);
    }
    MarkTextureWritten(pDestTexture);
    UnmapTextures();
    ConsiderFlush(GpuFlushType::ImplicitWeakHint, stats::FlushOrigin::Texture);
    return D3D_OK;
  }


  HRESULT D3D9DeviceEx::EmitGenerateMips(
    D3D9CommonTexture* pResource) {
    if (pResource->IsManaged()) {
      HRESULT hr = UploadManagedTexture(pResource);
      if (unlikely(FAILED(hr)))
        return hr;
    }

    EmitCs<CsFamily::Resource>([
      cImageView = pResource->GetSampleView(false),
      cFilter    = pResource->GetMipFilter()
    ] (MtlContext* ctx) {
      ctx->generateMipmaps(cImageView, DecodeFilter(cFilter));
    });
    return D3D_OK;
  }


  HRESULT D3D9DeviceEx::LockBuffer(
          D3D9CommonBuffer*       pResource,
          UINT                    OffsetToLock,
          UINT                    SizeToLock,
          void**                  ppbData,
          DWORD                   Flags) {
    D3D9DeviceLock lock = LockDevice();
    hitch::Scope hs(m_hitch, hitch::BufLock);

    if (unlikely(ppbData == nullptr))
      return D3DERR_INVALIDCALL;

    if (unlikely(!m_d3d9Options.allowDiscard))
      Flags &= ~D3DLOCK_DISCARD;

    auto& desc = *pResource->Desc();

    if (unlikely((Flags & (D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE | D3DLOCK_READONLY)) != D3DLOCK_DISCARD))
      Flags &= ~D3DLOCK_DISCARD;

    if (desc.Pool != D3DPOOL_DEFAULT || CanOnlySWVP())
      Flags &= ~(D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE);

    if (desc.Usage & D3DUSAGE_DYNAMIC)
      Flags &= ~D3DLOCK_DONOTWAIT;

    if (unlikely(m_deviceLostState != D3D9DeviceLostState::Ok))
      Flags &= ~D3DLOCK_DISCARD;

    if (unlikely(CanOnlySWVP() && !pResource->NeedsReadback()))
      Flags |= D3DLOCK_NOOVERWRITE;

    if ((Flags & D3DLOCK_READONLY) && !IsPoolManaged(desc.Pool))
      Flags &= ~D3DLOCK_READONLY;

    // In-place lock of a DIRECT buffer whose uses are tracked
    // (d3d9_buffer_tracking.h): free if its backing was never used, and a
    // WRITEONLY buffer that keeps getting rewritten in place goes back to
    // BUFFER mode. Decided before the dirty range update: demotion resets it.
    bool inPlaceFree = false;
    if (pResource->TracksUses() && !(Flags & (D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE))) {
      const bool canDemote = pResource->GetLockCount() == 0u && !pResource->NeedsReadback();
      switch (pResource->Tracker().onInPlaceLock(pResource->IsDemotable(),
                m_d3d9Options.writeOnlyDemoteLocks, canDemote)) {
        case D3D9DirectBufferTracker::LockAction::NoWait:
          inPlaceFree = !pResource->NeedsReadback();
          break;
        case D3D9DirectBufferTracker::LockAction::Demote:
          pResource->DemoteToBufferMode();
          if (pResource->GetMapMode() == D3D9_COMMON_BUFFER_MAP_MODE_BUFFER) {
            m_dxvkDevice->frontendStats().writeOnlyDemoted.fetch_add(1u, std::memory_order_relaxed);
            if (unlikely(hitch::g_enabled))
              m_lockWaits.demoted++;
          }
          break;
        case D3D9DirectBufferTracker::LockAction::Wait:
          break;
      }
    }

    const bool respectUserBounds = !(Flags & D3DLOCK_DISCARD) &&
                                    SizeToLock != 0 &&
                                    !m_d3d9Options.ignoreDefaultBufferLockRange;

    uint32_t offset = respectUserBounds ? OffsetToLock : 0;
    uint32_t size   = respectUserBounds ? std::min(SizeToLock, desc.Size - offset) : desc.Size;
    D3D9Range lockRange = D3D9Range(offset, offset + size);

    bool updateDirtyRange = (desc.Pool == D3DPOOL_DEFAULT || !(Flags & D3DLOCK_NO_DIRTY_UPDATE)) && !(Flags & D3DLOCK_READONLY);
    auto markDirty = [&] {
      if (!updateDirtyRange)
        return;

      pResource->DirtyRange().Conjoin(lockRange);
      MarkBufferNeedsUpload(pResource);
    };

    const bool directMapping = pResource->GetMapMode() == D3D9_COMMON_BUFFER_MAP_MODE_DIRECT;
    const bool needsReadback = pResource->NeedsReadback();

    uint8_t* data = nullptr;

    if ((Flags & D3DLOCK_DISCARD) && (directMapping || needsReadback)) {

      const stats::StagingUse use = needsReadback
        ? stats::StagingUse::DiscardReadback : stats::StagingUse::Discard;
      ThrottleAllocation(use);

      Rc<MtlBuffer> mappingBuffer = pResource->GetBuffer<D3D9_COMMON_BUFFER_TYPE_MAPPING>();
      auto bufferSlice = pResource->DiscardMapSlice();
      // The buffer keeps its backing and its state, so the app can go on drawing from it.
      if (unlikely(bufferSlice == nullptr)) {
        *ppbData = nullptr;
        return D3DERR_OUTOFVIDEOMEMORY;
      }

      markDirty();
      data = reinterpret_cast<uint8_t*>(bufferSlice->mapPtr);

      if (unlikely(hitch::g_enabled))
        m_stagingStats.counts.noteBacking(bufferSlice->recycled);

      // The whole old backing, which the rename below retires: charged once the throttle has
      // flushed, because the submission that retires it is the one that records the rename.
      m_discardMemoryCounter += desc.Size;

      EmitStagingCs(use, SizeToLock ? std::min(SizeToLock, desc.Size) : desc.Size, [
        cBuffer      = std::move(mappingBuffer),
        cBufferSlice = std::move(bufferSlice)
      ] (MtlContext* ctx) mutable {
        Rc<MtlAllocation> oldSlice =
          cBuffer->assignStorage(std::move(cBufferSlice));
        ctx->invalidateBuffer(cBuffer, std::move(oldSlice));
      });

      pResource->SetNeedsReadback(false);
    }
    else {

      markDirty();
      data = reinterpret_cast<uint8_t*>(pResource->GetMappedSlice()->mapPtr);

      const bool readOnly = Flags & D3DLOCK_READONLY;
      const bool noOverwrite = Flags & D3DLOCK_NOOVERWRITE;
      const bool directMapping = pResource->GetMapMode() == D3D9_COMMON_BUFFER_MAP_MODE_DIRECT;

      const bool skipWait = (!needsReadback && (readOnly || !directMapping)) || noOverwrite || inPlaceFree;

      if (!skipWait) {
        const Rc<MtlBuffer> mappingBuffer = pResource->GetBuffer<D3D9_COMMON_BUFFER_TYPE_MAPPING>();
        const uint64_t seq = pResource->GetMappingBufferSequenceNumber();
        const stats::LockWait what = desc.Pool == D3DPOOL_DEFAULT
          && (desc.Usage & (D3DUSAGE_WRITEONLY | D3DUSAGE_DYNAMIC)) == D3DUSAGE_WRITEONLY
          ? stats::LockWait::StaticBuffer : stats::LockWait::Buffer;
        hs.addAux();

        if (likely(!m_memStats)) {
          if (!WaitForResource(*mappingBuffer, seq, Flags, what))
            return D3DERR_WASSTILLDRAWING;
        } else {
          // Count only locks that really waited: the CS thread had not run the
          // last use yet, or the GPU still had the backing.
          auto& stats = m_dxvkDevice->frontendStats();
          const bool csBehind = D3D9DirectBufferTracker::needsCsSync(seq, m_csThread.lastSequenceNumber());
          const uint64_t gpuWaits = stats.resourceGpuWaits.load(std::memory_order_relaxed);
          const auto t0 = high_resolution_clock::now();
          if (!WaitForResource(*mappingBuffer, seq, Flags, what))
            return D3DERR_WASSTILLDRAWING;

          if (csBehind || stats.resourceGpuWaits.load(std::memory_order_relaxed) != gpuWaits) {
            stats.bufferLockWaits.fetch_add(1u, std::memory_order_relaxed);
            stats.bufferLockWaitUs.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
              high_resolution_clock::now() - t0).count()), std::memory_order_relaxed);
          } else {
            stats.bufferLockFree.fetch_add(1u, std::memory_order_relaxed);
          }
        }

        pResource->SetNeedsReadback(false);
      } else if (unlikely(m_memStats) && inPlaceFree) {
        m_dxvkDevice->frontendStats().bufferLockFree.fetch_add(1u, std::memory_order_relaxed);
      }
    }

    data += OffsetToLock;
    *ppbData = reinterpret_cast<void*>(data);

    DWORD oldFlags = pResource->GetMapFlags();

    if (!(Flags & D3DLOCK_READONLY))
      oldFlags &= ~D3DLOCK_READONLY;

    pResource->SetMapFlags(Flags | oldFlags);
    pResource->IncrementLockCount();

    UnmapTextures();

    return D3D_OK;
  }


  HRESULT D3D9DeviceEx::FlushBuffer(
        D3D9CommonBuffer*       pResource,
        stats::StagingUse       Use) {
    ThrottleAllocation(Use);

    auto dstBuffer = pResource->GetBufferSlice<D3D9_COMMON_BUFFER_TYPE_REAL>();
    auto srcSlice = pResource->GetMappedSlice();

    D3D9Range& range = pResource->DirtyRange();

    if (unlikely(srcSlice == nullptr || srcSlice->mapPtr == nullptr))
      return D3DERR_OUTOFVIDEOMEMORY;

    D3D9BufferSlice slice = AllocStagingBuffer(range.max - range.min);
    if (unlikely(slice.mapPtr == nullptr)) {
      Logger::err("D3D9DeviceEx::FlushBuffer: staging allocation failed (address space?)");
      return D3DERR_OUTOFVIDEOMEMORY;
    }
    void* srcData = reinterpret_cast<uint8_t*>(srcSlice->mapPtr) + range.min;
    memcpy(slice.mapPtr, srcData, range.max - range.min);

    // Nothing writes the staging slice after the memcpy above: the copy may run before the open pass.
    const D3D9_BUFFER_DESC* desc = pResource->Desc();
    const uint8_t copyClass = uint8_t(rstats::CopyImmutable
      | (IsPoolManaged(desc->Pool) ? rstats::CopyManaged : 0u)
      | (desc->Type == D3DRTYPE_VERTEXBUFFER ? rstats::CopyVertex : 0u)
      | (desc->Type == D3DRTYPE_INDEXBUFFER ? rstats::CopyIndex : 0u)
      | (pResource->TakeFirstUpload() ? rstats::CopyFirst : 0u)
      | (range.min == 0u && range.max == desc->Size ? rstats::CopyFull : 0u));

    // The range is in the slice, not beside it: a larger command would fill CS chunks, and flush, earlier.
    EmitStagingCs(Use, range.max - range.min, [
      cDstSlice  = dstBuffer.subSlice(range.min, range.max - range.min),
      cSrcSlice  = slice.slice,
      cCopyClass = copyClass
    ] (MtlContext* ctx) {
      ctx->copyBuffer(
        cDstSlice.buffer(),
        cDstSlice.offset(),
        cSrcSlice.buffer(),
        cSrcSlice.offset(),
        cDstSlice.length(),
        cCopyClass);
    });

    pResource->DirtyRange().Clear();
    pResource->SetUploadPending(false);
    TrackBufferMappingBufferSequenceNumber(pResource);

    UnmapTextures();
    ConsiderFlush(GpuFlushType::ImplicitWeakHint, stats::FlushOrigin::Buffer);
    return D3D_OK;
  }


  HRESULT D3D9DeviceEx::UnlockBuffer(
        D3D9CommonBuffer*       pResource) {
    D3D9DeviceLock lock = LockDevice();
    hitch::Scope hs(m_hitch, hitch::BufLock);
    hs.noCount();

    if (pResource->DecrementLockCount() != 0)
      return D3D_OK;

    if (pResource->GetMapMode() != D3D9_COMMON_BUFFER_MAP_MODE_BUFFER)
      return D3D_OK;

    if (pResource->DirtyRange().IsDegenerate())
      return D3D_OK;

    pResource->SetMapFlags(0);

    if (pResource->Desc()->Pool != D3DPOOL_DEFAULT || m_d3d9Options.forceDrawTimeBufferUpload)
      return D3D_OK;

    HRESULT hr = FlushBuffer(pResource, stats::StagingUse::BufferUnlock);
    pResource->SetUploadPending(FAILED(hr));
    if (unlikely(FAILED(hr)))
      MarkBufferNeedsUpload(pResource);

    return hr;
  }


  void D3D9DeviceEx::MarkBufferNeedsUpload(
        D3D9CommonBuffer*       pResource) {
    for (uint32_t i : bit::BitMask(static_cast<uint32_t>(m_vbSlotTracking.bound))) {
      auto commonBuffer = GetCommonBuffer(m_state.vertexBuffers[i].vertexBuffer);
      if (commonBuffer == pResource)
        m_vbSlotTracking.needsUpload |= 1 << i;
    }
  }


  HRESULT D3D9DeviceEx::UploadPerDrawData(
          UINT&                   FirstVertexIndex,
          UINT                    NumVertices,
          UINT&                   FirstIndex,
          UINT                    NumIndices,
          INT&                    BaseVertexIndex,
          bool*                   pDynamicVBOs,
          bool*                   pDynamicIBO,
          fan::Source*            pFan
  ) {
    const uint32_t usedBuffersMask = (m_state.vertexDecl != nullptr ? m_state.vertexDecl->GetStreamMask() : ~0u) & static_cast<uint32_t>(m_vbSlotTracking.bound);
    bool dynamicSysmemVBOs = usedBuffersMask == m_vbSlotTracking.uploadPerDraw;

    D3D9CommonBuffer* ibo = GetCommonBuffer(m_state.indices);
    // A fan's draw reads its list, never the bound indices.
    bool dynamicSysmemIBO = NumIndices != 0 && pFan == nullptr && ibo != nullptr && (ibo->DoPerDrawUpload() || CanOnlySWVP());

    *pDynamicVBOs = dynamicSysmemVBOs;

    if (unlikely(pDynamicIBO))
      *pDynamicIBO = dynamicSysmemIBO;

    if (likely(!dynamicSysmemVBOs && !dynamicSysmemIBO))
      return D3D_OK;

    uint32_t vertexBuffersToUpload;
    if (likely(dynamicSysmemVBOs))
      vertexBuffersToUpload = m_vbSlotTracking.uploadPerDraw & usedBuffersMask;
    else
      vertexBuffersToUpload = 0;


    struct VBOCopy {
      uint32_t srcOffset;
      uint32_t dstOffset;
      uint32_t copyBufferLength;
      uint32_t copyElementCount;
      uint32_t copyElementSize;
      uint32_t copyElementStride;
    };
    uint32_t totalUpBufferSize = 0;
    std::array<VBOCopy, caps::MaxStreams> vboCopies = {};

    for (uint32_t i : bit::BitMask(vertexBuffersToUpload)) {
      auto* vbo = GetCommonBuffer(m_state.vertexBuffers[i].vertexBuffer);
      if (likely(vbo == nullptr)) {
        continue;
      }

      if (unlikely(vbo->NeedsReadback())) {
        // MAPPING, not STAGING: a DIRECT buffer has no staging buffer.
        WaitForResource(*vbo->GetBuffer<D3D9_COMMON_BUFFER_TYPE_MAPPING>(), vbo->GetMappingBufferSequenceNumber(),
                        D3DLOCK_READONLY, stats::LockWait::Readback);
      }

      const uint32_t vertexSize = m_state.vertexDecl->GetSize(i);
      const uint32_t vertexStride = m_state.vertexBuffers[i].stride;
      const uint32_t srcStride = vertexStride;
      const uint32_t dstStride = std::min(vertexStride, vertexSize);

      uint32_t elementCount = NumVertices;
      if (m_state.streamFreq[i] & D3DSTREAMSOURCE_INSTANCEDATA) {
        elementCount = GetInstanceCount();
      }
      const uint32_t vboOffset = m_state.vertexBuffers[i].offset;
      const uint32_t vertexOffset = (FirstVertexIndex + BaseVertexIndex) * srcStride;
      const uint32_t vertexBufferSize = vbo->Desc()->Size;
      const uint32_t srcOffset = vboOffset + vertexOffset;

      if (unlikely(srcOffset > vertexBufferSize)) {
        vboCopies[i].copyBufferLength = 0;
      } else if (unlikely(uint64_t(srcOffset) + uint64_t(elementCount) * srcStride > vertexBufferSize)) {
        uint32_t boundVertexBufferRange = vertexBufferSize - srcOffset;  // from the first vertex (#56)
        elementCount = boundVertexBufferRange / srcStride;
        vboCopies[i].copyBufferLength = elementCount * dstStride;
        vboCopies[i].copyBufferLength += std::min(dstStride, boundVertexBufferRange % srcStride);
      } else {
        vboCopies[i].copyBufferLength = elementCount * dstStride;
      }

      vboCopies[i].copyElementCount = elementCount;
      vboCopies[i].copyElementStride = srcStride;
      vboCopies[i].copyElementSize = dstStride;
      vboCopies[i].srcOffset = srcOffset;
      vboCopies[i].dstOffset = totalUpBufferSize;
      totalUpBufferSize += vboCopies[i].copyBufferLength;
    }

    uint32_t iboUPBufferSize = 0;
    uint32_t iboUPBufferOffset = 0;
    if (dynamicSysmemIBO) {
      auto* ibo = GetCommonBuffer(m_state.indices);
      if (likely(ibo != nullptr)) {
        uint32_t indexStride = ibo->Desc()->Format == D3D9Format::INDEX16 ? 2 : 4;
        uint32_t offset = indexStride * FirstIndex;
        uint32_t indexBufferSize = ibo->Desc()->Size;
        if (offset < indexBufferSize) {
          iboUPBufferSize = std::min(NumIndices * indexStride, indexBufferSize - offset);
          iboUPBufferOffset = totalUpBufferSize;
          totalUpBufferSize += iboUPBufferSize;
        }
      }
    }

    if (unlikely(totalUpBufferSize == 0)) {
      *pDynamicVBOs = false;
      if (pDynamicIBO)
        *pDynamicIBO = false;

      return D3D_OK;
    }

    MtlDeviceSize upBufferSize = totalUpBufferSize;
    MtlDeviceSize fanOffset = 0;
    if (unlikely(pFan != nullptr)) {
      fanOffset = align(upBufferSize, CACHE_LINE_SIZE);
      upBufferSize = fanOffset + pFan->listSize();
    }

    auto upSlice = AllocUPBuffer(upBufferSize);
    if (unlikely(upSlice.mapPtr == nullptr))
      return D3DERR_OUTOFVIDEOMEMORY;

    if (dynamicSysmemVBOs) {
      for (uint32_t i : bit::BitMask(vertexBuffersToUpload)) {
        const VBOCopy& copy = vboCopies[i];

        if (likely(copy.copyBufferLength != 0)) {
          const auto* vbo = GetCommonBuffer(m_state.vertexBuffers[i].vertexBuffer);
          uint8_t* data = reinterpret_cast<uint8_t*>(upSlice.mapPtr) + copy.dstOffset;
          const uint8_t* src = reinterpret_cast<uint8_t*>(vbo->GetMappedSlice()->mapPtr) + copy.srcOffset;

          if (likely(copy.copyElementStride == copy.copyElementSize)) {
            std::memcpy(data, src, copy.copyBufferLength);
          } else {
            for (uint32_t j = 0; j < copy.copyElementCount; j++) {
              std::memcpy(data + j * copy.copyElementSize, src + j * copy.copyElementStride, copy.copyElementSize);
            }
            if (unlikely(copy.copyBufferLength > copy.copyElementCount * copy.copyElementSize)) {
              std::memcpy(
                data + copy.copyElementCount * copy.copyElementSize,
                src + copy.copyElementCount * copy.copyElementStride,
                copy.copyBufferLength - copy.copyElementCount * copy.copyElementSize);
            }
          }
        }

        auto vboSlice = upSlice.slice.subSlice(copy.dstOffset, copy.copyBufferLength);
        EmitCs<CsFamily::Geometry>([
          cStream      = i,
          cBufferSlice = std::move(vboSlice),
          cStride      = copy.copyElementSize
        ](MtlContext* ctx) mutable {
          ctx->bindVertexBuffer(cStream, std::move(cBufferSlice), cStride);
        });
        m_dirty.set(D3D9DeviceDirtyFlag::VertexBuffers);
      }

      if (NumIndices != 0) {
        BaseVertexIndex = -FirstVertexIndex;
      } else {
        FirstVertexIndex = 0;
      }
    }

    if (dynamicSysmemIBO) {
      if (unlikely(iboUPBufferSize == 0)) {
        EmitCs<CsFamily::Geometry>([](MtlContext* ctx) {
          ctx->bindIndexBuffer(MtlBufferSlice(), MtlIndexType::Uint32);
        });
        m_dirty.set(D3D9DeviceDirtyFlag::IndexBuffer);
      } else {
        auto* ibo = GetCommonBuffer(m_state.indices);
        uint32_t indexStride = ibo->Desc()->Format == D3D9Format::INDEX16 ? 2 : 4;
        MtlIndexType indexType = DecodeIndexType(ibo->Desc()->Format);
        uint32_t offset = indexStride * FirstIndex;
        uint8_t* data = reinterpret_cast<uint8_t*>(upSlice.mapPtr) + iboUPBufferOffset;
        uint8_t* src = reinterpret_cast<uint8_t*>(ibo->GetMappedSlice()->mapPtr) + offset;
        std::memcpy(data, src, iboUPBufferSize);

        auto iboSlice = upSlice.slice.subSlice(iboUPBufferOffset, iboUPBufferSize);
        EmitCs<CsFamily::Geometry>([
          cBufferSlice = std::move(iboSlice),
          cIndexType = indexType
        ](MtlContext* ctx) mutable {
          ctx->bindIndexBuffer(std::move(cBufferSlice), cIndexType);
        });
        m_dirty.set(D3D9DeviceDirtyFlag::IndexBuffer);
      }

      FirstIndex = 0;
    }

    if (unlikely(pFan != nullptr))
      BindFanList(*pFan, upSlice.slice.subSlice(fanOffset, pFan->listSize()),
        reinterpret_cast<uint8_t*>(upSlice.mapPtr) + fanOffset);

    return D3D_OK;
  }


  fan::Source D3D9DeviceEx::GetIndexedFan(
          UINT                    StartIndex,
          UINT                    PrimitiveCount) const {
    fan::Source fan = { };

    D3D9CommonBuffer* ibo = GetCommonBuffer(m_state.indices);
    if (unlikely(ibo == nullptr))
      return fan;

    // The CPU copy holds what the app wrote by now; index buffers have no GPU writes.
    const Rc<MtlAllocation> mapped = ibo->GetMappedSlice();
    if (unlikely(mapped == nullptr || mapped->mapPtr == nullptr))
      return fan;

    fan.indexSize = ibo->Desc()->Format == D3D9Format::INDEX16 ? 2u : 4u;
    const uint64_t offset = uint64_t(StartIndex) * fan.indexSize;
    const uint64_t size   = ibo->Desc()->Size;
    fan.count = fan::triangles(PrimitiveCount,
      offset < size ? (size - offset) / fan.indexSize : 0u);
    if (likely(fan.count))
      fan.src = reinterpret_cast<const uint8_t*>(mapped->mapPtr) + offset;
    return fan;
  }


  void D3D9DeviceEx::BindFanList(
          fan::Source&            Fan,
          MtlBufferSlice&&        Slice,
          void*                   pMapped) {
    fan::expand(pMapped, Fan.src, Fan.count, Fan.indexSize);

    EmitCs<CsFamily::Geometry>([
      cBufferSlice = std::move(Slice),
      cIndexType   = Fan.indexSize == 2u ? MtlIndexType::Uint16 : MtlIndexType::Uint32
    ](MtlContext* ctx) mutable {
      ctx->bindIndexBuffer(std::move(cBufferSlice), cIndexType);
    });
    m_dirty.set(D3D9DeviceDirtyFlag::IndexBuffer);
    Fan.bound = true;
  }


  HRESULT D3D9DeviceEx::BindIndexedFanAsList(
          fan::Source&            Fan) {
    if (Fan.bound)
      return D3D_OK;

    auto upSlice = AllocUPBuffer(Fan.listSize());
    if (unlikely(upSlice.mapPtr == nullptr))
      return D3DERR_OUTOFVIDEOMEMORY;

    BindFanList(Fan, std::move(upSlice.slice), upSlice.mapPtr);
    return D3D_OK;
  }


  const D3D9ConstantBufferCopy* D3D9DeviceEx::GetOrCreateConstantLayout(
          D3D9ConstantBufferLayout  FloatLayout,
          D3D9ConstantBufferLayout  IntLayout,
          D3D9ConstantBufferLayout  BoolLayout) {
    std::lock_guard lock(m_constantLayoutMutex);

    auto entry = m_constantLayouts.emplace(
      std::move(FloatLayout),
      std::move(IntLayout),
      std::move(BoolLayout));

    return &(*entry.first);
  }


  void D3D9DeviceEx::InjectCsChunk(
          DxvkCsChunkRef&&            Chunk,
          bool                        Synchronize) {
    if (unlikely(hitch::g_enabled))
      Chunk->noteDispatch(CsDispatch::Inject);
    m_csThread.injectChunk(DxvkCsQueue::HighPriority, std::move(Chunk), Synchronize);
  }


  void D3D9DeviceEx::EmitCsChunk(DxvkCsChunkRef&& chunk, CsDispatch Reason) {
    m_initializer->FlushCsChunk();

    m_csDataType = D3D9CmdType::None;
    m_csData = nullptr;

    for (auto& cbv : m_constantBuffers)
      cbv.ResetStreamCommand();

    if (unlikely(hitch::g_enabled))
      chunk->noteDispatch(Reason);

    m_csSeqNum = m_csThread.dispatchChunk(std::move(chunk));
  }


  void D3D9DeviceEx::ConsiderFlush(GpuFlushType FlushType, stats::FlushOrigin Origin, bool AllowDefer) {
    uint64_t chunkId = GetCurrentSequenceNumber();
    uint64_t submissionId = m_submissionFence->value();

    GpuFlushDecision decision;
    const bool held  = m_flushPacer.hold(FlushType, Origin);
    const bool flush = !held && m_flushTracker.considerFlush(FlushType, chunkId, submissionId, 0u,
      unlikely(hitch::g_enabled) ? &decision : nullptr);

    if (unlikely(hitch::g_enabled)) {
      if (held)
        decision = m_flushTracker.describe(GpuFlushVerdict::Held, chunkId, submissionId);
      m_flushCounts.noteHint(Origin, decision);
    }

    if (flush)
      ExecuteFlush(Origin, false, AllowDefer);
    else if (unlikely(hitch::g_enabled))
      m_flushCounts.noteRefused(Origin, FlushType > GetMaxFlushType());
  }


  bool D3D9DeviceEx::SynchronizeCsThread(uint64_t SequenceNumber) {
    D3D9DeviceLock lock = LockDevice();

    if (SequenceNumber > m_csSeqNum)
      FlushCsChunk(CsDispatch::Sync);

    // D9MT_PROFILE: only syncs that wait count. The CS thread waits for SequenceNumber or, for
    // SynchronizeAll, for everything dispatched (m_csSeqNum, after the flush above).
    if (unlikely(hitch::g_enabled) && SequenceNumber > m_csThread.lastSequenceNumber()) {
      const bool behind = std::min(SequenceNumber, m_csSeqNum) > m_csThread.lastSequenceNumber();
      hitch::Scope hs(m_hitch, hitch::CsSync);
      m_csThread.synchronize(SequenceNumber);
      return behind;
    }

    m_csThread.synchronize(SequenceNumber);
    return false;
  }


  void D3D9DeviceEx::HitchFrameEnd() {
    hitch::Profiler::CompileTotals compile;
    compile.shaders   = compile_stats::g_shaders.totalN.load(std::memory_order_relaxed);
    compile.shadersNs = compile_stats::g_shaders.totalNs.load(std::memory_order_relaxed);
    compile.psos      = compile_stats::g_psos.totalN.load(std::memory_order_relaxed);
    compile.psosNs    = compile_stats::g_psos.totalNs.load(std::memory_order_relaxed);
    compile.waits     = compile_stats::g_wait.totalN.load(std::memory_order_relaxed);
    compile.waitsNs   = compile_stats::g_wait.totalNs.load(std::memory_order_relaxed);
    compile.skipped   = compile_stats::g_skips.totalN.load(std::memory_order_relaxed);
    compile.budgetHits = compile_stats::g_budgetHits.totalN.load(std::memory_order_relaxed);

    const uint64_t dispatched = m_csSeqNum;
    const uint64_t executed   = m_csThread.lastSequenceNumber();

    const uint64_t nowNs = hitch::nowNs();
    uint64_t frame = 0u;
    hitch::FrameStats stats, every;
    if (m_hitch.endFrame(nowNs, compile,
          dispatched > executed ? dispatched - executed : 0u, m_hitchMs, frame, stats, &every)) {
      // the wall clock and the presenter's state: a hitch at a Space switch (the window left the
      // screen) tells itself apart from one on screen
      uint64_t vis = ~0ull;
      bool stalled = false;
      if (m_mostRecentlyUsedSwapchain == nullptr || !m_mostRecentlyUsedSwapchain->PresenterState(&vis, &stalled))
        vis = ~0ull;
      Logger::warn(hitch::formatHitch(frame, stats) + hitch::stampSuffix(wallClockStamp(), vis, stalled));
    }

    // PACE: the device's blocked time, from any thread (these don't nest in each other, nor in the
    // DXVK limiter's sleep, which the window adds)
    const double waitMs = every.cat[hitch::Latency].ms + every.cat[hitch::CsSync].ms
                        + every.cat[hitch::GpuWait].ms + every.cat[hitch::Throttle].ms
                        + every.cat[hitch::BgSleep].ms + every.cat[hitch::CapSleep].ms;
    if (m_paceWindow.frameEnd(nowNs, every.dtMs, every.inMs, waitMs, m_limiterStats.take())) {
      // GetThreadTimes on the Present thread (100 ns units; process-wide on Wine for macOS)
      FILETIME created, exited, kernel, user;
      uint64_t cpuNs = 0u;
      if (GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) {
        auto ft = [] (const FILETIME& f) { return (uint64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
        cpuNs = (ft(kernel) + ft(user)) * 100u;
      }
      const double paceT = m_paceWindow.seconds(nowNs);
      Logger::warn(m_paceWindow.take(nowNs, cpuNs) + hitch::stampSuffix(wallClockStamp()));
      // SCREEN: when this second's frames reached the screen (d3d9_screen.h)
      if (m_mostRecentlyUsedSwapchain != nullptr)
        m_mostRecentlyUsedSwapchain->LogProfileScreen(paceT);
    }

    if (m_statsWindow.addFrame(nowNs)) {
      stats::CompileTotals ct;
      ct.shaders = compile.shaders;
      ct.psos    = compile.psos;
      ct.waits   = compile.waits;
      ct.waitsNs = compile.waitsNs;
      stats::Extra extra;
      extra.allocBytes = m_dxvkDevice->allocatedBytes();
      extra.att = !m_dxvkDevice->memoryProfile().attachmentOpt ? "off"
                : (d9mtdbg::flags() & d9mtdbg::NoAttachOpt) ? "live-off" : "on";
      const rstats::Snapshot rs = m_dxvkDevice->renderStats().snapshot();
      // Present has released the device lock by now; the flush, constant and lock-wait counts are
      // written under it.
      stats::FlushCounts fc;
      stats::ConstCounts cc;
      stats::LockWaitCounts lw;
      { D3D9DeviceLock lock = m_multithread.AcquireLock();
        extra.frontend = m_statsWindow.frontend;
        fc = m_flushCounts;
        cc = m_constCounts;
        cc.wraps = GetConstantBuffer(CbvIndex::VSStaticConstants).GetWrapCount()
                 + GetConstantBuffer(CbvIndex::VSDynamicConstants).GetWrapCount()
                 + GetConstantBuffer(CbvIndex::PSStaticConstants).GetWrapCount()
                 + GetConstantBuffer(CbvIndex::SpecData).GetWrapCount();
        lw = m_lockWaits;
      }
      const double t = m_statsWindow.seconds(nowNs);
      auto lines = m_statsWindow.take(nowNs, rs, ct, extra, fc, cc, lw);
      Logger::warn(lines.stats + hitch::stampSuffix(wallClockStamp()));
      Logger::warn(lines.elig);
      for (const std::string& line : lines.causes)
        Logger::warn(line);
      std::string restores = m_restoreWindow.take(t, rs.v[rstats::Frames],
        m_dxvkDevice->restoreLog().snapshot());
      if (!restores.empty())
        Logger::warn(restores);
      // ProfXfer adds under the device lock: take the window under it too (#194).
      std::string xfers = m_xferStats.take(t, [this] { return m_multithread.AcquireLock(); });
      if (!xfers.empty())
        Logger::warn(xfers);
      std::string staging = m_stagingStats.take(t, [this] { return m_multithread.AcquireLock(); }, [this] {
        const auto& frontend = m_dxvkDevice->frontendStats();
        stats::StagingTotals now;
        now.recorded            = m_stagingMemoryRecorded;
        now.completed           = m_stagingBufferFence->value();
        now.submitted           = m_submissionId;
        now.completedSubmission = m_submissionFence->value();
        now.blocksReused        = frontend.stagingReused.load(std::memory_order_relaxed);
        now.blocksNew           = frontend.stagingNew.load(std::memory_order_relaxed);
        return now;
      });
      if (!staging.empty())
        Logger::warn(staging);
    }
  }


  void D3D9DeviceEx::DiscardAutoDepthStencilAtPresent() {
    if (m_autoDepthStencil == nullptr)
      return;

    D3D9CommonTexture* tex = m_autoDepthStencil->GetCommonTexture();
    const bool discard = tex->Desc()->Discard;

    if (!m_discardLogged) {
      m_discardLogged = true;
      Logger::warn(str::format("D9MT: auto depth-stencil discard at Present ",
        discard ? "on (D3DPRESENTFLAG_DISCARD_DEPTHSTENCIL)"
        : m_dsGuard.enabled() ? "off (flag not set); the app profile's discardDepthAtPresent watches the frames"
        : "off (flag not set)"));
    }

    if (discard) {
      EmitCs<CsFamily::Target>([cImage = tex->GetImage()] (MtlContext* ctx) {
        ctx->discardImage(cImage);
      });
    }
    DiscardAutoDepthStencilGuarded("Present", discard);
  }


  void D3D9DeviceEx::NoteDsUse(DsDiscardGuard::Use use, const DsUse& how) {
    if (m_dsGuard.noteUse(use, how) && m_autoDepthStencil != nullptr) {
      EmitCs<CsFamily::Target>([cImage = m_autoDepthStencil->GetCommonTexture()->GetImage()] (MtlContext* ctx) {
        ctx->keepDepthStencil(cImage);
      });
    }
  }


  void D3D9DeviceEx::DiscardAutoDepthStencilGuarded(const char* where, bool discarded) {
    if (m_autoDepthStencil == nullptr || !m_dsGuard.enabled())
      return;
    m_dsWindows++;
    switch (m_dsGuard.windowEnd(AutoDsBound())) {
      case DsDiscardGuard::AtPresent::Keep:
        return;
      case DsDiscardGuard::AtPresent::FellBack:
        Logger::warn(str::format("D9MT: discardDepthAtPresent off for this session: the window ending at ", where,
          " (discard point ", m_dsWindows, ") used the auto depth-stencil before a full clear of it: ",
          dsUseText(m_dsGuard.firstUse(), m_autoDepthStencil->GetCommonTexture()->Desc()->Width,
            m_autoDepthStencil->GetCommonTexture()->Desc()->Height, AutoDsSamples())));
        return;
      case DsDiscardGuard::AtPresent::Discard:
        if (!m_dsDiscardLogged) {
          m_dsDiscardLogged = true;
          Logger::warn(str::format("D9MT: discardDepthAtPresent: the auto depth-stencil is discarded at ",
            dsGuardEndsAtEndScene(m_d3d9Options.frameFlushPacing, AutoDsSamples()) ? "EndScene and Present" : "Present",
            " from ", where, " (discard point ", m_dsWindows, "; ", DsDiscardGuard::kFramesBeforeDiscard,
            " windows began with a full clear of it)"));
        }
        break;
    }
    if (discarded)
      return;
    EmitCs<CsFamily::Target>([cImage = m_autoDepthStencil->GetCommonTexture()->GetImage()] (MtlContext* ctx) {
      ctx->discardImage(cImage);
    });
  }


  void D3D9DeviceEx::SetupFPU() {

#if defined(_MSC_VER)

    _clearfp();

    _controlfp(_MCW_EM, _MCW_EM);

#ifndef _WIN64
    _controlfp(_PC_24, _MCW_PC);
#endif

    _controlfp(_RC_NEAR, _MCW_RC);
#elif (defined(__GNUC__) || defined(__MINGW32__)) && (defined(__i386__) || (defined(__x86_64__) && !defined(__arm64ec__)) || defined(__ia64))

    uint16_t control;

    __asm__ __volatile__("fnstcw %0" : "=m" (*&control));

    control &= 0xF0C0;

    control |= 0x003F;

    __asm__ __volatile__("fldcw %0" : : "m" (*&control));
#else
    Logger::warn("D3D9DeviceEx::SetupFPU: not supported on this arch.");
#endif
  }


  int64_t D3D9DeviceEx::DetermineInitialTextureMemory() {
    const MtlDeviceInfo& adapterInfo = m_dxvkDevice->deviceInfo();
    MtlDeviceSize availableTextureMemory = adapterInfo.maxBufferLength != 0u
      ? adapterInfo.maxBufferLength
      : (MtlDeviceSize(4096) * 1024 * 1024);

    constexpr MtlDeviceSize Megabytes = 1024 * 1024;
    constexpr MtlDeviceSize ReservedMemory = 8 * Megabytes;

    // An explicit d3d9.maxAvailableMemory (app profile or dxvk.conf) wins over the memory profile.
    const MtlDeviceSize maxMemoryMB = m_d3d9Options.maxAvailableMemory >= 0
      ? MtlDeviceSize(m_d3d9Options.maxAvailableMemory)
      : MtlDeviceSize(m_dxvkDevice->memoryProfile().reportedVramMB);
    MtlDeviceSize maxMemory = (maxMemoryMB * Megabytes) - 1;
    availableTextureMemory = std::min(availableTextureMemory, maxMemory) - ReservedMemory;

    return int64_t(availableTextureMemory);
  }


  void D3D9DeviceEx::CreateConstantBuffers() {
    for (uint32_t i = 0u; i < m_constantBuffers.size(); i++)
      m_constantBuffers[i] = D3D9ConstantBuffer(this, D3D9ShaderResourceMapping::CbvIndex(i));
  }


  template<D3D9ShaderType ShaderType>
  bool D3D9DeviceEx::UpdateShaderConstants() {
    auto& constants = m_consts[uint32_t(ShaderType)];

    if (!constants.dirty)
      return true;

    auto shader = ShaderType == D3D9ShaderType::VertexShader
      ? GetCommonShader(m_state.vertexShader)
      : GetCommonShader(m_state.pixelShader);

    const auto* layout = shader->GetConstantLayout();

    uint32_t dynamicFloatCount = 0u;

    if (ShaderType == D3D9ShaderType::VertexShader)
      dynamicFloatCount = layout->getLayout(D3D9ConstantType::Float).computeConstantCount(constants.changedFloatCount);

    bool isDynamicallyIndexed = ShaderType == D3D9ShaderType::VertexShader
      && layout->getLayout(D3D9ConstantType::Float).isDynamicallyIndexed();

    auto dataSize = layout->getAllocationSizes(dynamicFloatCount);

    if (ShaderType == D3D9ShaderType::PixelShader)
      dataSize.boolBufferSize = 0u;

    auto staticSize = dataSize.boolBufferSize + dataSize.intBufferSize;
    auto dynamicSize = dataSize.floatBufferSize;

    if (!isDynamicallyIndexed) {
      staticSize += dynamicSize;
      dynamicSize = 0u;
    }

    if (staticSize) {
      D3D9ConstantBufferCopyArgs copyArgs = {};
      copyArgs.flushNan = m_d3d9Options.d3d9FloatEmulation == D3D9FloatEmulation::Enabled;

      auto& buffer = GetConstantBuffer(ShaderType == D3D9ShaderType::VertexShader
        ? CbvIndex::VSStaticConstants
        : CbvIndex::PSStaticConstants);
      const auto staticBytes = staticSize;
      staticSize = align(staticSize, buffer.GetAlignment());
      if (unlikely(hitch::g_enabled))
        m_constCounts.noteUpload(uint32_t(ShaderType), staticBytes, staticSize);

      auto staticData = buffer.Alloc(staticSize);
      if (unlikely(staticData == nullptr))
        return false;

      auto staticOffset = 0u;

      if (!dynamicSize) {
        copyArgs.floatBuffer = reinterpret_cast<char*>(staticData) + staticOffset;
        copyArgs.floatBufferSize = dataSize.floatBufferSize;
        staticOffset += dataSize.floatBufferSize;
      }

      copyArgs.intBuffer = reinterpret_cast<char*>(staticData) + staticOffset;
      copyArgs.intBufferSize = dataSize.intBufferSize;
      staticOffset += dataSize.intBufferSize;

      copyArgs.boolBuffer = reinterpret_cast<char*>(staticData) + staticOffset;
      copyArgs.boolBufferSize = staticSize - staticOffset;

      if (ShaderType == D3D9ShaderType::VertexShader) {
        copyArgs.constFloatApi = m_state.vsConsts->fConsts;
        copyArgs.constIntApi = m_state.vsConsts->iConsts;
        copyArgs.constBoolApi = m_state.vsConsts->bConsts;
      } else {
        copyArgs.constFloatApi = m_state.psConsts->fConsts;
        copyArgs.constIntApi = m_state.psConsts->iConsts;
      }

      layout->copyConstantData(copyArgs);
    }

    if (dynamicSize) {
      D3D9ConstantBufferCopyArgs copyArgs = {};
      copyArgs.floatConstantCount = dynamicFloatCount;
      copyArgs.flushNan = m_d3d9Options.d3d9FloatEmulation == D3D9FloatEmulation::Enabled;

      const auto dynamicBytes = dynamicSize;
      dynamicSize += sizeof(Vector4);

      auto& buffer = GetConstantBuffer(CbvIndex::VSDynamicConstants);
      dynamicSize = align(dynamicSize, buffer.GetAlignment());
      if (unlikely(hitch::g_enabled))
        m_constCounts.noteUpload(uint32_t(ShaderType), dynamicBytes, dynamicSize);

      copyArgs.floatBuffer = buffer.Alloc(dynamicSize);
      if (unlikely(copyArgs.floatBuffer == nullptr))
        return false;

      copyArgs.floatBufferSize = dynamicSize;
      copyArgs.constFloatApi = m_state.vsConsts->fConsts;

      layout->copyConstantData(copyArgs);

      if (m_pushData.vs.floatCount != dynamicFloatCount) {
        m_pushData.vs.floatCount = dynamicFloatCount;
        m_dirty.set(D3D9DeviceDirtyFlag::PushDataVs);
      }
    }

    constants.dirty = false;
    return true;
  }


  bool D3D9DeviceEx::UpdateClipPlanes() {
    auto dst = GetConstantBuffer(CbvIndex::VSClipPlanes).AllocTyped<D3D9ClipPlane>(caps::MaxClipPlanes);
    if (unlikely(dst == nullptr))
      return false;

    m_dirty.clr(D3D9DeviceDirtyFlag::ClipPlanes);

    uint32_t clipPlaneCount = 0u;
    for (uint32_t i = 0; i < caps::MaxClipPlanes; i++) {
      D3D9ClipPlane clipPlane = (m_state.renderStates[D3DRS_CLIPPLANEENABLE] & (1 << i))
                             && !(m_dbg.flags & d9mtdbg::NoClipPlanes)
        ? m_state.clipPlanes[i]
        : D3D9ClipPlane();

      if (clipPlane != D3D9ClipPlane())
        dst[clipPlaneCount++] = clipPlane;
    }

    for (uint32_t i = clipPlaneCount; i < caps::MaxClipPlanes; i++)
      dst[i] = D3D9ClipPlane();

    if (m_specData.setClipPlaneCount(clipPlaneCount))
      m_dirty.set(D3D9DeviceDirtyFlag::SpecializationEntries);
    return true;
  }


  void D3D9DeviceEx::ExecuteFlush(stats::FlushOrigin Origin, bool Synchronize9On12, bool Deferrable) {
    D3D9DeviceLock lock = LockDevice();

    if (unlikely(hitch::g_enabled))
      m_flushCounts.noteFlushed(Origin);

    m_flushPacer.noteFlush(Origin);

    // Not the allocated total: a flush can come between a charge and its command (EmitStagingCs).
    m_stagingMemorySignaled = m_stagingMemoryRecorded;

    uint64_t submissionId = ++m_submissionId;

    EmitCs<CsFamily::Control, false>([
      cSubmissionFence  = m_submissionFence,
      cSubmissionId     = submissionId,
      cSubmissionStatus = Synchronize9On12 ? &m_submitStatus : nullptr,
      cStagingBufferFence = m_stagingBufferFence,
      cStagingBufferAllocated = m_stagingMemorySignaled,
      cDeferrable = Deferrable && !Synchronize9On12,
      cOrigin     = stats::submitCause(Origin)
    ] (MtlContext* ctx) {
      ctx->signal(cSubmissionFence, cSubmissionId);
      ctx->signal(cStagingBufferFence, cStagingBufferAllocated);
      ctx->flushCommandList(nullptr, cSubmissionStatus, cDeferrable, cOrigin);
    });

    FlushCsChunk(Origin == stats::FlushOrigin::Present ? CsDispatch::Present : CsDispatch::Flush);

    m_flushSeqNum = m_csSeqNum;
    m_flushTracker.notifyFlush(m_flushSeqNum, submissionId);
    m_flushDeferPending.store(Deferrable && !Synchronize9On12, std::memory_order_release);

    (void) Synchronize9On12;

    m_initializer->NotifyContextFlush();
  }


  void D3D9DeviceEx::Flush(stats::FlushOrigin Origin) {
    D3D9DeviceLock lock = LockDevice();
    ExecuteFlush(Origin, false);
  }


  void D3D9DeviceEx::FlushAndSync9On12() {
    D3D9DeviceLock lock = LockDevice();
    ExecuteFlush(stats::FlushOrigin::Other, true);
  }


  void D3D9DeviceEx::BeginFrame(Rc<MtlLatencyTracker> LatencyTracker, uint64_t FrameId) {
    D3D9DeviceLock lock = LockDevice();

    EmitCs<CsFamily::Control, false>([
      cTracker = std::move(LatencyTracker),
      cFrameId = FrameId
    ] (MtlContext* ctx) {
      if (cTracker && cTracker->needsAutoMarkers())
        ctx->beginLatencyTracking(cTracker, cFrameId);
    });
  }


  void D3D9DeviceEx::EndFrame(Rc<MtlLatencyTracker> LatencyTracker) {
    D3D9DeviceLock lock = LockDevice();

    EmitCs<CsFamily::Control, false>([
      cTracker = std::move(LatencyTracker)
    ] (MtlContext* ctx) {
      ctx->endFrame();

      if (cTracker && cTracker->needsAutoMarkers())
        ctx->endLatencyTracking(cTracker);
    });
  }


  template <uint32_t Index>
  inline void D3D9DeviceEx::UpdateAnyColorWrites() {
    UpdateActiveHazardsRT(std::numeric_limits<uint32_t>::max());

    if (Index == 0 && m_state.depthStencil != nullptr)
      m_dirty.set(D3D9DeviceDirtyFlag::Framebuffer);
  }


  inline void D3D9DeviceEx::UpdateTextureBitmasks(uint32_t index, DWORD combinedUsage) {
    const uint32_t bit = 1 << index;

    m_textureSlotTracking.rtUsage                &= ~bit;
    m_textureSlotTracking.dsUsage                &= ~bit;
    m_textureSlotTracking.bound                  &= ~bit;
    m_textureSlotTracking.needsUpload            &= ~bit;
    m_textureSlotTracking.needsMipGen            &= ~bit;

    auto tex = GetCommonTexture(m_state.textures[index]);

    if (likely(IsPSSampler(index))) {
      const uint32_t textureType = tex != nullptr
        ? uint32_t(tex->GetType() - D3DRTYPE_TEXTURE)
        : 0;
      const uint32_t offset = index * 2;
      const uint32_t textureBitMask = 0b11u       << offset;
      const uint32_t textureBits    = textureType << offset;

      m_textureSlotTracking.textureType &= ~textureBitMask;
      m_textureSlotTracking.textureType |=  textureBits;
    }

    if (likely(tex != nullptr)) {
      m_textureSlotTracking.bound |= bit;

      if (unlikely(tex->IsRenderTarget()))
        m_textureSlotTracking.rtUsage |= bit;

      if (unlikely(tex->IsDepthStencil()))
        m_textureSlotTracking.dsUsage |= bit;

      if (unlikely(tex->NeedsAnyUpload()))
        m_textureSlotTracking.needsUpload |= bit;

      if (unlikely(tex->NeedsMipGen()))
        m_textureSlotTracking.needsMipGen |= bit;

      const bool oldDepth = m_textureSlotTracking.depth & bit;
      const bool newDepth = tex->IsShadow();

      if (oldDepth != newDepth) {
        m_textureSlotTracking.depth ^= bit;
        m_textureSlotTracking.samplerStateDirty |= bit;
      }

      m_textureSlotTracking.drefClamp &= ~bit;
      m_textureSlotTracking.drefClamp |= uint32_t(tex->IsUpgradedToD32f()) << index;

      if (unlikely(m_textureSlotTracking.fetch4SamplerState & bit))
        UpdateActiveFetch4(index);
    } else {
      if (unlikely(m_textureSlotTracking.fetch4 & bit))
        UpdateActiveFetch4(index);
    }

    if (unlikely(combinedUsage & D3DUSAGE_RENDERTARGET)) {
      UpdateActiveHazardsRT(bit);
    } else {
      m_textureSlotTracking.hazardRT             &= ~bit;
      m_textureSlotTracking.unresolvableHazardRT &= ~bit;
    }

    if (unlikely(combinedUsage & D3DUSAGE_DEPTHSTENCIL)) {
      UpdateActiveHazardsDS(bit);
    } else {
      m_textureSlotTracking.hazardDS             &= ~bit;
      m_textureSlotTracking.unresolvableHazardDS &= ~bit;
    }
  }


  inline void D3D9DeviceEx::UpdateActiveHazardsRT(uint32_t texMask) {
    uint32_t oldHazardMask             = m_textureSlotTracking.hazardRT;
    uint32_t oldUnresolvableHazardMask = m_textureSlotTracking.unresolvableHazardRT;
    m_textureSlotTracking.hazardRT             &= ~texMask;
    m_textureSlotTracking.unresolvableHazardRT &= ~texMask;

    auto psMasks = PSShaderMasks();
    uint32_t rtMask = m_rtSlotTracking.canBeSampled;
    texMask &= m_textureSlotTracking.rtUsage;

    for (uint32_t rtIdx : bit::BitMask(rtMask)) {
      bool anyColorWrite = m_state.renderStates[ColorWriteIndex(rtIdx)] != 0;
      bool shaderWritesToRt = (psMasks.rtMask & (1 << rtIdx)) != 0;
      for (uint32_t samplerIdx : bit::BitMask(texMask)) {
        D3D9Surface* rtSurf = m_state.renderTargets[rtIdx].ptr();

        IDirect3DBaseTexture9* rtBase  = rtSurf->GetBaseTexture();
        IDirect3DBaseTexture9* texBase = m_state.textures[samplerIdx];

        if (likely(rtSurf->GetMipLevel() != 0 || rtBase != texBase))
          continue;

        const bool sampledInShader = !!(psMasks.samplerMask & (1 << samplerIdx));
        const bool wasHazard = !!(oldHazardMask & (1 << samplerIdx));

        if (unlikely(!sampledInShader && ((anyColorWrite && shaderWritesToRt) || !wasHazard)))
          continue;

        m_textureSlotTracking.hazardRT |= 1 << samplerIdx;

        if (unlikely(!sampledInShader))
          continue;

        if (likely(!anyColorWrite || !shaderWritesToRt))
          continue;

        m_textureSlotTracking.unresolvableHazardRT |= 1 << samplerIdx;
      }
    }

    if (unlikely(m_textureSlotTracking.hazardRT != oldHazardMask
      || m_textureSlotTracking.unresolvableHazardRT != oldUnresolvableHazardMask)) {
      m_dirty.set(D3D9DeviceDirtyFlag::Framebuffer);
    }
  }


  inline void D3D9DeviceEx::UpdateActiveHazardsDS(uint32_t texMask) {
    uint32_t oldHazardMask             = m_textureSlotTracking.hazardDS;
    uint32_t oldUnresolvableHazardMask = m_textureSlotTracking.unresolvableHazardDS;
    m_textureSlotTracking.hazardDS             &= ~texMask;
    m_textureSlotTracking.unresolvableHazardDS &= ~texMask;

    if (m_state.depthStencil == nullptr ||
        m_state.depthStencil->GetBaseTexture() == nullptr)
      return;

    auto psMasks = PSShaderMasks();
    texMask &= m_textureSlotTracking.dsUsage;

    const bool depthWrite = m_state.renderStates[D3DRS_ZENABLE] && m_state.renderStates[D3DRS_ZWRITEENABLE];

    for (uint32_t samplerIdx : bit::BitMask(texMask)) {
      IDirect3DBaseTexture9* dsBase  = m_state.depthStencil->GetBaseTexture();
      IDirect3DBaseTexture9* texBase = m_state.textures[samplerIdx];

      if (likely(dsBase != texBase))
        continue;

      const bool sampledInShader = !!(psMasks.samplerMask & (1 << samplerIdx));
      const bool wasHazard = !!(oldHazardMask & (1 << samplerIdx));

      if (unlikely(!sampledInShader && (depthWrite || !wasHazard)))
        continue;

      m_textureSlotTracking.hazardDS |= 1 << samplerIdx;

      if (unlikely(!sampledInShader))
        continue;

      if (unlikely(!depthWrite))
        continue;

      m_textureSlotTracking.unresolvableHazardDS |= 1 << samplerIdx;
    }

    if (unlikely(m_textureSlotTracking.hazardDS != oldHazardMask
      || m_textureSlotTracking.unresolvableHazardDS != oldUnresolvableHazardMask)) {
      m_dirty.set(D3D9DeviceDirtyFlag::Framebuffer);
    }
  }


  void D3D9DeviceEx::EmitFeedbackLoopBarriers() {
    struct {
      uint8_t RT : 1;
      uint8_t DS : 1;
    } hazardState;
    hazardState.RT = m_textureSlotTracking.unresolvableHazardRT != 0;
    hazardState.DS = m_textureSlotTracking.unresolvableHazardDS != 0;

    EmitCs<CsFamily::Target>([
      cHazardState = hazardState
    ](MtlContext* ctx) {
      MtlStageMask   srcStages = 0u;
      MtlBarrierScope srcScope = 0u;

      if (cHazardState.RT != 0) {
        srcStages |= MtlStageFragment;
        srcScope  |= MtlScopeRenderTgt;
      }
      if (cHazardState.DS != 0) {
        srcStages |= MtlStageFragment;
        srcScope  |= MtlScopeRenderTgt;
      }

      ctx->emitGraphicsBarrier(
        srcStages, srcScope,
        MtlStageFragment, MtlScopeTextures);
    });

    for (uint32_t samplerIdx : bit::BitMask(m_textureSlotTracking.unresolvableHazardRT | m_textureSlotTracking.unresolvableHazardDS)) {
      auto tex = GetCommonTexture(m_state.textures[samplerIdx]);

      if (unlikely(!tex->MarkTransitionedToHazardLayout())) {
        EmitCs<CsFamily::Target>([
          cImage  = tex->GetImage()
        ] (MtlContext* ctx) mutable {
          MtlTextureUsage usage = MtlTextureUsageRenderTarget | MtlTextureUsageShaderRead;
          ctx->ensureTextureUsage(std::move(cImage), usage);
        });

        m_dirty.set(D3D9DeviceDirtyFlag::Framebuffer);
      }
    }
  }


  void D3D9DeviceEx::UpdateActiveFetch4(uint32_t stateSampler) {
    auto& state = m_state.samplerStates;

    const uint32_t samplerBit = 1u << stateSampler;

    auto texture = GetCommonTexture(m_state.textures[stateSampler]);
    const bool textureSupportsFetch4 = texture != nullptr && texture->SupportsFetch4();

    const bool fetch4Enabled = m_textureSlotTracking.fetch4SamplerState & samplerBit;
    const bool pointSampled  = state[stateSampler][D3DSAMP_MAGFILTER] == D3DTEXF_POINT;
    const bool shouldFetch4  = fetch4Enabled && textureSupportsFetch4 && pointSampled;

    if (unlikely(shouldFetch4 != !!(m_textureSlotTracking.fetch4 & samplerBit))) {
      if (shouldFetch4)
        m_textureSlotTracking.fetch4 |= samplerBit;
      else
        m_textureSlotTracking.fetch4 &= ~samplerBit;
    }
  }


  HRESULT D3D9DeviceEx::UploadManagedTexture(D3D9CommonTexture* pResource) {
    for (uint32_t subresource = 0; subresource < pResource->CountSubresources(); subresource++) {
      if (!pResource->NeedsUpload(subresource))
        continue;

      HRESULT hr = this->FlushImage(pResource, subresource);
      if (unlikely(FAILED(hr)))
        return hr;

      pResource->SetNeedsUpload(subresource, false);
    }

    // A DEFAULT texture gets here with an upload its Unlock left pending: a Lock still open on
    // another subresource needs the box.
    if (likely(pResource->IsManaged() || !pResource->IsAnySubresourceLocked()))
      pResource->ClearDirtyBoxes();
    pResource->ClearNeedsUpload();
    return D3D_OK;
  }


  HRESULT D3D9DeviceEx::UploadManagedTextures(uint32_t mask) {
    for (uint32_t texIdx : bit::BitMask(mask)) {
      HRESULT hr = UploadManagedTexture(GetCommonTexture(m_state.textures[texIdx]));
      if (unlikely(FAILED(hr)))
        return hr;
    }

    m_textureSlotTracking.needsUpload &= ~mask;
    return D3D_OK;
  }


  HRESULT D3D9DeviceEx::GenerateTextureMips(uint32_t mask) {
    for (uint32_t texIdx : bit::BitMask(mask)) {
      auto texInfo = GetCommonTexture(m_state.textures[texIdx]);

      if (likely(texInfo->NeedsMipGen())) {
        HRESULT hr = this->EmitGenerateMips(texInfo);
        if (unlikely(FAILED(hr)))
          return hr;

        if (likely(!IsTextureBoundAsAttachment(texInfo))) {
          texInfo->SetNeedsMipGen(false);
        }
      }
    }

    m_textureSlotTracking.needsMipGen &= ~mask;
    return D3D_OK;
  }


  void D3D9DeviceEx::MarkTextureMipsDirty(D3D9CommonTexture* pResource) {
    pResource->SetNeedsMipGen(true);

    for (uint32_t i : bit::BitMask(m_textureSlotTracking.bound)) {
      auto texInfo = GetCommonTexture(m_state.textures[i]);

      if (texInfo == pResource) {
        m_textureSlotTracking.needsMipGen |= 1 << i;
        break;
      }
    }
  }


  void D3D9DeviceEx::MarkTextureMipsUnDirty(D3D9CommonTexture* pResource) {
    if (likely(!IsTextureBoundAsAttachment(pResource))) {
      pResource->SetNeedsMipGen(false);

      for (uint32_t i : bit::BitMask(m_textureSlotTracking.bound)) {
        auto texInfo = GetCommonTexture(m_state.textures[i]);

        if (unlikely(texInfo == pResource)) {
          m_textureSlotTracking.needsMipGen &= ~(1 << i);
        }
      }
    }
  }


  void D3D9DeviceEx::MarkTextureNeedsUpload(D3D9CommonTexture* pResource, UINT Subresource) {
    pResource->SetNeedsUpload(Subresource, true);

    for (uint32_t i : bit::BitMask(m_textureSlotTracking.bound)) {
      auto texInfo = GetCommonTexture(m_state.textures[i]);

      if (texInfo == pResource)
        m_textureSlotTracking.needsUpload |= 1 << i;
    }
  }


  void D3D9DeviceEx::MarkTextureUploaded(D3D9CommonTexture* pResource) {
    for (uint32_t i : bit::BitMask(m_textureSlotTracking.bound)) {
      auto texInfo = GetCommonTexture(m_state.textures[i]);

      if (texInfo == pResource)
        m_textureSlotTracking.needsUpload &= ~(1 << i);
    }
  }


  void D3D9DeviceEx::UpdatePointMode(bool pointList) {
    if (likely(!pointList)) {
      bool dirty = false;
      dirty |= m_specData.setPointSprite(false);
      dirty |= m_specData.setPointScale(false);

      if (unlikely(dirty)) {
        m_dirty.set(D3D9DeviceDirtyFlag::SpecializationEntries,
                    D3D9DeviceDirtyFlag::PointScale);
      }
    } else {
      auto& rs = m_state.renderStates;

      bool scale = rs[D3DRS_POINTSCALEENABLE] && !UseProgrammableVS();
      bool sprite = rs[D3DRS_POINTSPRITEENABLE];

      if (scale && m_dirty.test(D3D9DeviceDirtyFlag::PointScale)) {
        m_dirty.clr(D3D9DeviceDirtyFlag::PointScale);
        m_dirty.set(D3D9DeviceDirtyFlag::PushDataFfvs);

        float scale = 1.0f / float(m_state.viewport.Height * m_state.viewport.Height);
        m_pushData.ffvs.pointScaleA = scale * bit::cast<float>(rs[D3DRS_POINTSCALE_A]);
        m_pushData.ffvs.pointScaleB = scale * bit::cast<float>(rs[D3DRS_POINTSCALE_B]);
        m_pushData.ffvs.pointScaleC = scale * bit::cast<float>(rs[D3DRS_POINTSCALE_C]);
      }

      bool dirty = false;
      dirty |= m_specData.setPointScale(scale);
      dirty |= m_specData.setPointSprite(sprite);

      if (dirty)
        m_dirty.set(D3D9DeviceDirtyFlag::SpecializationEntries);
    }
  }


  void D3D9DeviceEx::UpdateFog() {
    m_dirty.clr(D3D9DeviceDirtyFlag::Fog);

    auto& rs = m_state.renderStates;

    bool fogEnabled = bool(rs[D3DRS_FOGENABLE]);
    bool fogUseZ = false;

    if (fogEnabled && !UseProgrammableVS()) {
      if (!m_state.vertexDecl || !m_state.vertexDecl->TestFlag(D3D9VertexDeclFlag::HasPositionT)) {
        auto [wNear, wFar] = ComputeWNearFar();
        fogUseZ = wNear == 1.0f && wFar == 1.0f;
      }
    }

    if (m_specData.setFogMode(fogEnabled, fogUseZ,
        D3DFOGMODE(rs[D3DRS_FOGVERTEXMODE]),
        D3DFOGMODE(rs[D3DRS_FOGTABLEMODE])))
      m_dirty.set(D3D9DeviceDirtyFlag::SpecializationEntries);

    if (fogEnabled) {
      uint32_t fogColor = rs[D3DRS_FOGCOLOR];
      float fogDensity = bit::cast<float>(rs[D3DRS_FOGDENSITY]);
      float fogEnd   = bit::cast<float>(rs[D3DRS_FOGEND]);
      float fogStart = bit::cast<float>(rs[D3DRS_FOGSTART]);

      m_pushData.shared.fogColor[0] = uint8_t(fogColor >>  0u);
      m_pushData.shared.fogColor[1] = uint8_t(fogColor >>  8u);
      m_pushData.shared.fogColor[2] = uint8_t(fogColor >> 16u);
      m_pushData.shared.fogDensity = fogDensity;
      m_pushData.shared.fogDistanceEnd = fogEnd;
      m_pushData.shared.fogDistanceScale = (fogEnd != fogStart) ? 1.0f / (fogEnd - fogStart) : std::numeric_limits<float>::max();

      m_dirty.set(D3D9DeviceDirtyFlag::PushDataShared);
    }
  }


  std::pair<float, float> D3D9DeviceEx::ComputeWNearFar() const {
    const auto& m = m_state.transforms[GetTransformIndex(D3DTS_PROJECTION)];

    if (m[2][2] == 0.0f || m[2][2] == m[2][3])
      return std::make_pair(1.0f, 1.0f);

    float wNear = m[3][3] - m[3][2] / m[2][2] * m[2][3];
    float wFar = (m[3][3] - m[3][2]) / (m[2][2] - m[2][3]) * m[2][3] + m[3][3];

    return std::make_pair(wNear, wFar);
  }


  template<typename T>
  void D3D9DeviceEx::UpdatePushDataBlock(const T& Block) {
    EmitCs<CsFamily::Constants>([cBlock = Block] (MtlContext* ctx) {
      ctx->pushData(T::Stages, T::Offset, sizeof(T), &cBlock);
    });
  }


  void D3D9DeviceEx::UpdatePushData() {
    if (m_dirty.test(D3D9DeviceDirtyFlag::PushDataShared))
      UpdatePushDataBlock(m_pushData.shared);
    if (m_dirty.test(D3D9DeviceDirtyFlag::PushDataVs))
      UpdatePushDataBlock(m_pushData.vs);
    if (m_dirty.test(D3D9DeviceDirtyFlag::PushDataFfvs))
      UpdatePushDataBlock(m_pushData.ffvs);
    if (m_dirty.test(D3D9DeviceDirtyFlag::PushDataVsDepthBias))
      UpdatePushDataBlock(m_pushData.vsDepthBias);
    if (m_dirty.test(D3D9DeviceDirtyFlag::PushDataFfps))
      UpdatePushDataBlock(m_pushData.ffps);

    m_dirty.clr(D3D9DeviceDirtyFlag::PushDataShared,
                D3D9DeviceDirtyFlag::PushDataVs,
                D3D9DeviceDirtyFlag::PushDataFfvs,
                D3D9DeviceDirtyFlag::PushDataVsDepthBias,
                D3D9DeviceDirtyFlag::PushDataFfps);
  }


  void D3D9DeviceEx::ReleaseSceneScale() {
    m_scene = {};
    m_nativeBB = nullptr;
    m_sceneBB = nullptr;
    m_sceneDS = nullptr;
  }


  void D3D9DeviceEx::ResetSceneScale() {
    auto* bb = m_implicitSwapchain->GetBackBuffer(0);
    if (!bb)
      return;
    auto* tex = bb->GetCommonTexture();
    if (!tex->GetImage() || tex->GetImage()->format != MtlFormat::BGRA8Unorm)
      return;
    m_scene.reset(bb->GetSurfaceExtent(), tex->GetImage()->info().sampleCount, m_d3d9Options.sceneScale);
    if (m_scene.msaaBlocked && !std::exchange(m_sceneMsaaLogged, true))
      Logger::warn("D9MT_SCENE_SCALE needs a single-sample backbuffer: MSAA disables scene scaling");
    if (!m_scene.active())
      return;

    auto allocate = [this](D3D9Surface* surface, Com<D3D9Surface, false>& shadow) {
      auto desc = *surface->GetCommonTexture()->Desc();
      desc.IsBackBuffer = false;
      desc.IsLockable = false;
      desc.ImageUsage &= ~MtlTextureUsageShaderWrite;
      desc.sceneExtent = m_scene.scaled;
      shadow = new D3D9Surface(this, &desc, IsExtended(), nullptr, nullptr);
      m_losableResourceCounter++;
      m_initializer->InitTexture(shadow->GetCommonTexture());
    };
    try {
      allocate(bb, m_sceneBB);
      if (m_autoDepthStencil)
        allocate(m_autoDepthStencil.ptr(), m_sceneDS);
      m_nativeBB = bb;
    } catch (const DxvkError& e) {
      Logger::warn(str::format("Scene scaling disabled: ", e.message()));
      ReleaseSceneScale();
    }
  }


  D3D9Surface* D3D9DeviceEx::SceneSurface(D3D9Surface* surface) const {
    if (unlikely(m_scene.inScene())) {
      if (surface == m_nativeBB)
        return m_sceneBB.ptr();
      if (surface == m_autoDepthStencil.ptr())
        return m_sceneDS.ptr();
    }
    return surface;
  }


  void D3D9DeviceEx::FinishSceneScale(const char* trigger, bool present) {
    if (!m_scene.finish(present))
      return;

    const bool discardSceneDs = m_sceneDS != nullptr
      && (m_sceneDS->GetCommonTexture()->Desc()->Discard || m_dsGuard.discarding());
    EmitCs<CsFamily::Resource>([src = m_sceneBB->GetCommonTexture()->GetSampleView(false),
            dst = m_nativeBB->GetRenderTargetView(false),
            sceneDs = discardSceneDs ? m_sceneDS->GetCommonTexture()->GetImage() : Rc<MtlTexture>(),
            scale = m_d3d9Options.sceneScale, trigger] (MtlContext* ctx) {
      if (sceneDs != nullptr)
        ctx->discardImage(sceneDs);
      ctx->upscaleTexture(src, dst, scale, trigger);
    });
    m_dirty.set(D3D9DeviceDirtyFlag::Framebuffer);
    m_dirty.set(D3D9DeviceDirtyFlag::ViewportScissor);
  }


  void D3D9DeviceEx::BindFramebuffer() {
    m_dirty.clr(D3D9DeviceDirtyFlag::Framebuffer);

    MtlRenderTargets attachments;

    bool srgb = m_state.renderStates[D3DRS_SRGBWRITEENABLE];

    const auto& psMasks = PSShaderMasks();

    uint32_t sampleCount = 1u;
    MtlExtent2D renderArea = { 0u, 0u };
    const D3D9CommonTexture* rt0 = GetCommonTexture(SceneSurface(m_state.renderTargets[0].ptr()));
    if (likely(rt0 != nullptr && !rt0->IsNull())) {
      const MtlImageInfo& rt0Info = rt0->GetImage()->info();
      sampleCount = rt0Info.sampleCount;
      renderArea = { rt0Info.extent.width, rt0Info.extent.height };
    }

    if (m_state.depthStencil != nullptr) {
      auto* depth = SceneSurface(m_state.depthStencil.ptr());
      const D3D9CommonTexture* ds = depth->GetCommonTexture();
      const MtlImageInfo& dsInfo = ds->GetImage()->info();

      uint32_t boundRTCount = 0;
      for (uint32_t i = 0; i < m_state.renderTargets.size(); i++) {
        if (m_state.renderTargets[i] == nullptr)
          continue;

        boundRTCount++;
      }

      const bool rt0WrittenTo = (psMasks.rtMask & 1u) != 0
          && m_state.renderStates[D3DRS_COLORWRITEENABLE] != 0;

      const bool noRT0Bound = rt0 == nullptr || rt0->IsNull();
      const bool ignoreRT0 = boundRTCount == 1
          && renderArea.width == 1
          && renderArea.height == 1
          && !rt0WrittenTo;

      const bool mismatch = dsInfo.extent.width < renderArea.width
        || dsInfo.extent.height < renderArea.height
        || dsInfo.sampleCount != sampleCount;
      const bool bindDS = !mismatch || noRT0Bound || ignoreRT0;

      if (likely(bindDS)) {
        if (unlikely(noRT0Bound || ignoreRT0)) {
          renderArea = { dsInfo.extent.width, dsInfo.extent.height };
          sampleCount = dsInfo.sampleCount;
        }

        bool readOnly = m_textureSlotTracking.hazardDS != 0;
        readOnly &= !m_state.renderStates[D3DRS_ZENABLE]
          || !m_state.renderStates[D3DRS_ZWRITEENABLE];

        readOnly &= !m_state.depthStencil->GetCommonTexture()->HasBeenTransitionedToHazardLayout();

        attachments.depthStencil = depth->GetDepthStencilView(!readOnly);
        m_state.depthStencil->GetCommonTexture()->DropPendingUpload(m_state.depthStencil->GetSubresource());
      }
    }

    for (uint32_t i = 0u; i < m_state.renderTargets.size(); i++) {
      if (!HasRenderTargetBound(i))
        continue;

      auto* color = SceneSurface(m_state.renderTargets[i].ptr());
      const D3D9CommonTexture* rt = color->GetCommonTexture();
      const MtlImageInfo& rtInfo = rt->GetImage()->info();
      if (unlikely(rtInfo.extent.width != renderArea.width
          || rtInfo.extent.height != renderArea.height
          || rtInfo.sampleCount != sampleCount))
        continue;

      bool hasHazard = false;
      for (uint32_t samplerIdx : bit::BitMask(m_textureSlotTracking.hazardRT)) {
        D3D9Surface* rtSurf = m_state.renderTargets[i].ptr();

        IDirect3DBaseTexture9* rtBase  = rtSurf->GetBaseTexture();
        IDirect3DBaseTexture9* texBase = m_state.textures[samplerIdx];

        if (likely(rtSurf->GetMipLevel() == 0 && rtBase == texBase)) {
          hasHazard = true;
          break;
        }
      }

      const uint32_t rtBit = 1u << i;
      const bool writtenTo = (psMasks.rtMask & rtBit) != 0
          && m_state.renderStates[ColorWriteIndex(i)] != 0;

      if (hasHazard && !writtenTo)
        continue;

      attachments.color[i] = color->GetRenderTargetView(srgb);
      m_state.renderTargets[i]->GetCommonTexture()->DropPendingUpload(m_state.renderTargets[i]->GetSubresource());
    }

    MtlAspectMask feedbackLoopAspects = 0u;

    if (m_textureSlotTracking.unresolvableHazardRT != 0)
      feedbackLoopAspects |= MtlAspectColor;
    if (m_textureSlotTracking.unresolvableHazardDS != 0)
      feedbackLoopAspects |= MtlAspectDepth;

    EmitCs<CsFamily::Target>([
      cAttachments         = std::move(attachments),
      cFeedbackLoopAspects = feedbackLoopAspects
    ] (MtlContext* ctx) mutable {
      ctx->bindRenderTargets(std::move(cAttachments), cFeedbackLoopAspects);
    });
  }


  void D3D9DeviceEx::BindViewportAndScissor() {
    m_dirty.clr(D3D9DeviceDirtyFlag::ViewportScissor);

    const D3DVIEWPORT9& vp = m_state.viewport;

    constexpr float cf = 0.5f;

    float zBias;
    if (vp.MinZ >= 0.5f) {
      zBias = 0.0f;
    } else {
      zBias = 0.001f;
    }

    MtlViewport state = { };
    state.originX = float(vp.X) + cf;
    state.originY = float(vp.Y) + cf;
    state.width   = float(vp.Width);
    state.height  = float(vp.Height);
    state.znear   = std::clamp(vp.MinZ,                            0.0f, 1.0f);
    state.zfar    = std::clamp(std::max(vp.MaxZ, vp.MinZ + zBias), 0.0f, 1.0f);

    bool enableScissorTest = m_state.renderStates[D3DRS_SCISSORTESTENABLE]
      && !(m_dbg.flags & d9mtdbg::NoScissor);

    if (enableScissorTest) {
      RECT sr = m_state.scissorRect;

      MtlOffset2D srPosA;
      srPosA.x = std::max<int32_t>(0, sr.left);
      srPosA.x = std::max<int32_t>(vp.X, srPosA.x);
      srPosA.y = std::max<int32_t>(0, sr.top);
      srPosA.y = std::max<int32_t>(vp.Y, srPosA.y);

      MtlOffset2D srPosB;
      srPosB.x = std::max<int32_t>(srPosA.x, sr.right);
      srPosB.x = std::min<int32_t>(vp.X + vp.Width, srPosB.x);
      srPosB.y = std::max<int32_t>(srPosA.y, sr.bottom);
      srPosB.y = std::min<int32_t>(vp.Y + vp.Height, srPosB.y);

      MtlExtent2D srSize;
      srSize.width  = uint32_t(std::max<int32_t>(0, srPosB.x - srPosA.x));
      srSize.height = uint32_t(std::max<int32_t>(0, srPosB.y - srPosA.y));

      state.scissor = MtlRect{ uint32_t(srPosA.x), uint32_t(srPosA.y), srSize.width, srSize.height };
      // The backend widens a 0-sized Metal scissor to the full target, so an
      // empty D3D9 scissor has to drop the draw instead.
      state.scissorEmpty = (srSize.width == 0u || srSize.height == 0u) ? 1u : 0u;
    }
    else {
      state.scissor = MtlRect{ uint32_t(vp.X), uint32_t(vp.Y), vp.Width, vp.Height };
    }

    if (unlikely(m_d3d9Options.sceneScale)) {
      auto* rt = SceneSurface(m_state.renderTargets[0].ptr());
      if (rt && rt->GetCommonTexture()->Desc()->isSceneScaled())
        backend::fx::scaleViewport(state, rt->GetSurfaceExtent(), rt->GetCommonTexture()->Desc()->sceneExtent);
    }

    EmitCs<CsFamily::State>([
      cViewport = state
    ] (MtlContext* ctx) {
      ctx->setViewports(1, &cViewport);
    });
  }


  void D3D9DeviceEx::UpdateAlphaToCoverangeAndAlphaTest() {
    if (likely(!m_isD3D8Compatible)) {
      bool alphaToCoverageEnabled = true;

      const bool isAMDATOCEnabled = m_state.renderStates[D3DRS_POINTSIZE]      == uint32_t(D3D9Format::A2M1);
      const bool isNVATOCEnabled  = m_state.renderStates[D3DRS_ADAPTIVETESS_Y] == uint32_t(D3D9Format::ATOC)
                                      && m_state.renderStates[D3DRS_ALPHATESTENABLE] != 0;
      const bool isAMD = m_adapter->GetVendorId() == uint32_t(MtlGpuVendor::Amd);
      alphaToCoverageEnabled &= (isAMD && isAMDATOCEnabled) || (!isAMD && isNVATOCEnabled);

      const D3D9CommonTexture* rt0 = GetCommonTexture(m_state.renderTargets[0].ptr());
      const bool isMultisampled = rt0 != nullptr && (
        rt0->Desc()->MultiSample >= D3DMULTISAMPLE_2_SAMPLES
        || (rt0->Desc()->MultiSample == D3DMULTISAMPLE_NONMASKABLE && rt0->Desc()->MultisampleQuality > 0)
      );
      alphaToCoverageEnabled &= isMultisampled;

      if (m_atocEnabled != alphaToCoverageEnabled) {
        m_dirty.set(D3D9DeviceDirtyFlag::MultiSampleState);
        m_atocEnabled = alphaToCoverageEnabled;
      }
    }

    bool alphaTestEnabled = m_state.renderStates[D3DRS_ALPHATESTENABLE] && !m_atocEnabled;
    if (m_alphaTestEnabled != alphaTestEnabled) {
      m_dirty.set(D3D9DeviceDirtyFlag::AlphaTestState);
      m_alphaTestEnabled = alphaTestEnabled;
    }
  }


  void D3D9DeviceEx::BindMultiSampleState() {
    m_dirty.clr(D3D9DeviceDirtyFlag::MultiSampleState);

    MtlMultisampleState msState = { };
    msState.setSampleMask(m_validSampleMask
      ? uint16_t(m_state.renderStates[D3DRS_MULTISAMPLEMASK])
      : uint16_t(0xffffu));
    msState.setAlphaToCoverage(m_atocEnabled);

    EmitCs<CsFamily::State>([
      cState = msState
    ] (MtlContext* ctx) {
      ctx->setMultisampleState(cState);
    });
  }


  void D3D9DeviceEx::BindBlendState() {
    m_dirty.clr(D3D9DeviceDirtyFlag::BlendState);

    auto& state = m_state.renderStates;

    MtlBlendMode mode = { };
    mode.setBlendEnable(state[D3DRS_ALPHABLENDENABLE]);

    D3D9BlendState color = { };

    color.Src = D3DBLEND(state[D3DRS_SRCBLEND]);
    color.Dst = D3DBLEND(state[D3DRS_DESTBLEND]);
    color.Op  = D3DBLENDOP(state[D3DRS_BLENDOP]);
    FixupBlendState(color);

    D3D9BlendState alpha = color;

    if (state[D3DRS_SEPARATEALPHABLENDENABLE]) {
      alpha.Src = D3DBLEND(state[D3DRS_SRCBLENDALPHA]);
      alpha.Dst = D3DBLEND(state[D3DRS_DESTBLENDALPHA]);
      alpha.Op  = D3DBLENDOP(state[D3DRS_BLENDOPALPHA]);
      FixupBlendState(alpha);
    }

    mode.setColorOp(DecodeBlendFactor(color.Src, false),
                    DecodeBlendFactor(color.Dst, false),
                    DecodeBlendOp(color.Op));

    mode.setAlphaOp(DecodeBlendFactor(alpha.Src, true),
                    DecodeBlendFactor(alpha.Dst, true),
                    DecodeBlendOp(alpha.Op));

    uint16_t writeMasks = 0;

    for (uint32_t i = 0; i < 4; i++)
      writeMasks |= (state[ColorWriteIndex(i)] & 0xfu) << (4u * i);

    EmitCs<CsFamily::State>([
      cMode       = mode,
      cWriteMasks = writeMasks,
      cAlphaMasks = m_rtSlotTracking.hasAlphaSwizzle
    ](MtlContext* ctx) {
      for (uint32_t i = 0; i < 4; i++) {
        MtlBlendMode mode = cMode;
        mode.setWriteMask(cWriteMasks >> (4u * i));

        if (cAlphaMasks & (1 << i)) {
          auto NormalizeFactor = [] (MtlBlendFactor Factor) {
            if (Factor == MtlBlendFactor::DestAlpha)
              return MtlBlendFactor::One;
            else if (Factor == MtlBlendFactor::OneMinusDestAlpha)
              return MtlBlendFactor::Zero;
            return Factor;
          };

          mode.setColorOp(NormalizeFactor(mode.colorSrcFactor()),
                          NormalizeFactor(mode.colorDstFactor()), mode.colorBlendOp());
          mode.setAlphaOp(NormalizeFactor(mode.alphaSrcFactor()),
                          NormalizeFactor(mode.alphaDstFactor()), mode.alphaBlendOp());
        }

        mode.normalize();

        ctx->setBlendMode(i, mode);
      }
    });
  }


  void D3D9DeviceEx::BindBlendFactor() {
    MtlColor4 blendConstants;
    DecodeD3DCOLOR(
      D3DCOLOR(m_state.renderStates[D3DRS_BLENDFACTOR]),
      reinterpret_cast<float*>(&blendConstants));

    EmitCs<CsFamily::State>([
      cBlendConstants = blendConstants
    ](MtlContext* ctx) {
      ctx->setBlendColor(cBlendConstants);
    });
  }


  void D3D9DeviceEx::BindDepthStencilState() {
    m_dirty.clr(D3D9DeviceDirtyFlag::DepthStencilState);

    auto& rs = m_state.renderStates;

    bool stencil            = rs[D3DRS_STENCILENABLE];
    bool twoSidedStencil    = stencil && rs[D3DRS_TWOSIDEDSTENCILMODE];

    MtlDepthStencilState state = { };
    state.setDepthTest(rs[D3DRS_ZENABLE]);
    state.setDepthWrite(rs[D3DRS_ZWRITEENABLE]);
    state.setStencilTest(stencil);
    state.setDepthCompareOp(DecodeCompareOp(D3DCMPFUNC(rs[D3DRS_ZFUNC])));

    // Debug: blended draws pass the depth test (and don't write depth).
    if (unlikely(m_dbg.flags & d9mtdbg::NoZTestBlended) && rs[D3DRS_ALPHABLENDENABLE]) {
      state.setDepthCompareOp(MtlCompareFunction::Always);
      state.setDepthWrite(false);
    }

    MtlStencilState frontOp = { };

    if (stencil) {
      frontOp.setFailOp(DecodeStencilOp(D3DSTENCILOP(rs[D3DRS_STENCILFAIL])));
      frontOp.setPassOp(DecodeStencilOp(D3DSTENCILOP(rs[D3DRS_STENCILPASS])));
      frontOp.setDepthFailOp(DecodeStencilOp(D3DSTENCILOP(rs[D3DRS_STENCILZFAIL])));
      frontOp.setCompareOp(DecodeCompareOp(D3DCMPFUNC(rs[D3DRS_STENCILFUNC])));
      frontOp.setCompareMask(rs[D3DRS_STENCILMASK]);
      frontOp.setWriteMask(rs[D3DRS_STENCILWRITEMASK]);
    }

    MtlStencilState backOp = frontOp;

    if (twoSidedStencil) {
      backOp.setFailOp(DecodeStencilOp(D3DSTENCILOP(rs[D3DRS_CCW_STENCILFAIL])));
      backOp.setPassOp(DecodeStencilOp(D3DSTENCILOP(rs[D3DRS_CCW_STENCILPASS])));
      backOp.setDepthFailOp(DecodeStencilOp(D3DSTENCILOP(rs[D3DRS_CCW_STENCILZFAIL])));
      backOp.setCompareOp(DecodeCompareOp(D3DCMPFUNC(rs[D3DRS_CCW_STENCILFUNC])));
      backOp.setCompareMask(rs[D3DRS_STENCILMASK]);
      backOp.setWriteMask(rs[D3DRS_STENCILWRITEMASK]);
    }

    state.setStencilOpFront(frontOp);
    state.setStencilOpBack(backOp);

    EmitCs<CsFamily::State>([
      cState = state
    ] (MtlContext* ctx) mutable {
      cState.normalize();

      ctx->setDepthStencilState(cState);
    });
  }


  void D3D9DeviceEx::BindRasterizerState() {
    m_dirty.clr(D3D9DeviceDirtyFlag::RasterizerState);

    auto& rs = m_state.renderStates;

    MtlRasterizerState state = { };
    state.setCullMode(DecodeCullMode(D3DCULL(
      (m_dbg.flags & d9mtdbg::CullNone) ? DWORD(D3DCULL_NONE) : rs[D3DRS_CULLMODE])));
    state.setDepthClip(!(m_dbg.flags & d9mtdbg::DepthClamp));
    state.setFrontFace(MtlWinding::Clockwise);
    state.setPolygonMode(DecodeFillMode(D3DFILLMODE(rs[D3DRS_FILLMODE])));
    state.setFlatShading(m_state.renderStates[D3DRS_SHADEMODE] == D3DSHADE_FLAT);
    state.setSampleCount(m_state.renderStates[D3DRS_MULTISAMPLEANTIALIAS]
      ? uint32_t(0u)
      : uint32_t(1u));

    EmitCs<CsFamily::State>([
      cState  = state
    ](MtlContext* ctx) {
      ctx->setRasterizerState(cState);
    });
  }


  uint8_t D3D9DeviceEx::DepthBiasDrawBits(D3DPRIMITIVETYPE PrimitiveType) {
    uint8_t bits = 0u;

    if (m_depthBiasFloatDs)
      bits |= DepthBiasFloatDs;

    if (UseProgrammableVS())
      bits |= DepthBiasProgrammableVs;

    if (PrimitiveType == D3DPT_TRIANGLELIST
     || PrimitiveType == D3DPT_TRIANGLESTRIP
     || PrimitiveType == D3DPT_TRIANGLEFAN)
      bits |= DepthBiasTriangles;

    if (!UseProgrammablePS() || !GetCommonShader(m_state.pixelShader)->WritesDepth())
      bits |= DepthBiasNoPsDepth;

    return bits;
  }


  void D3D9DeviceEx::BindDepthBias() {
    m_dirty.clr(D3D9DeviceDirtyFlag::DepthBias);

    auto& rs = m_state.renderStates;

    float apiDepthBias         = bit::cast<float>(rs[D3DRS_DEPTHBIAS]);
    float depthBias            = apiDepthBias * m_depthBiasScale;
    float slopeScaledDepthBias = bit::cast<float>(rs[D3DRS_SLOPESCALEDEPTHBIAS]);
    float vsDepthBias          = 0.0f;

    if (unlikely(m_dbg.flags & d9mtdbg::NoDepthBias))
      apiDepthBias = depthBias = slopeScaledDepthBias = 0.0f;

    // D3D9's DEPTHBIAS is absolute (depth-buffer units). On Depth32Float,
    // Metal's constant unit scales with z's exponent, so the hardware gives
    // DEPTHBIAS * 2^(e+1): right only for z in [0.5,1) (#163). With the
    // switch on, a float depth-stencil, a programmable VS, a triangle draw
    // and a PS that doesn't write depth, a hooked VS adds the constant in
    // clip space instead (z += k * w, k = DEPTHBIAS / the Metal viewport's
    // depth range), with the original near/far planes as clip distances and
    // the depth clip mode at clamp (the backend: it also keeps the hardware
    // constant for an unhooked VS, so the hardware value is always sent).
    // Not with the depth_clamp debug flag (it keeps its meaning), a zero or
    // non-finite range, |k| > 2^-6 (the arithmetic bound of the shader's
    // domain) or a subnormal k (canonicalised to 0: the hardware path).
    // docs/configuration.md, D9MT_DEPTH_BIAS_VS.
    const bool eligible = D3D9DepthBiasVsEnabled()
      && m_depthBiasDrawBits == DepthBiasAllBits
      && !(m_dbg.flags & d9mtdbg::DepthClamp)
      && apiDepthBias != 0.0f;

    if (eligible) {
      const D3DVIEWPORT9& vp = m_state.viewport;
      // exactly as BindViewportAndScissor sets the Metal viewport
      const float zBias = vp.MinZ >= 0.5f ? 0.0f : 0.001f;
      const float znear = std::clamp(vp.MinZ,                            0.0f, 1.0f);
      const float zfar  = std::clamp(std::max(vp.MaxZ, vp.MinZ + zBias), 0.0f, 1.0f);
      const float range = zfar - znear;

      if (range > 0.0f && std::isfinite(range)) {
        const float k = apiDepthBias / range;

        if (std::isfinite(k) && std::abs(k) <= 1.0f / 64.0f
         && std::abs(k) >= std::numeric_limits<float>::min())
          vsDepthBias = k;
      }
    }

    if (m_pushData.vsDepthBias.depthBias != vsDepthBias) {
      m_pushData.vsDepthBias.depthBias = vsDepthBias;
      m_dirty.set(D3D9DeviceDirtyFlag::PushDataVsDepthBias);
    }

    MtlDepthBias biases;
    biases.constantFactor = depthBias;
    biases.slopeFactor    = slopeScaledDepthBias;
    biases.clamp          = 0.0f;
    biases.vsConstant     = vsDepthBias;

    EmitCs<CsFamily::State>([
      cBiases = biases
    ](MtlContext* ctx) {
      ctx->setDepthBias(cBiases);
    });
  }


  uint32_t D3D9DeviceEx::GetAlphaTestPrecision(D3D9Surface* rt) {
    if (unlikely(!rt))
      return 0;

    D3D9Format format = rt->GetCommonTexture()->Desc()->Format;

    switch (format) {
      case D3D9Format::A2B10G10R10:
      case D3D9Format::A2R10G10B10:
      case D3D9Format::A2W10V10U10:
      case D3D9Format::A2B10G10R10_XR_BIAS:
        return 0x2;

      case D3D9Format::R16F:
      case D3D9Format::G16R16F:
      case D3D9Format::A16B16G16R16F:
        return 0x7;

      case D3D9Format::G16R16:
      case D3D9Format::A16B16G16R16:
      case D3D9Format::V16U16:
      case D3D9Format::L16:
      case D3D9Format::Q16W16V16U16:
        return 0x8;

      case D3D9Format::R32F:
      case D3D9Format::G32R32F:
      case D3D9Format::A32B32G32R32F:
        return 0xF;

      default:
        return 0x0;
    }
  }


  void D3D9DeviceEx::BindAlphaTestState() {
    m_dirty.clr(D3D9DeviceDirtyFlag::AlphaTestState);

    auto& rs = m_state.renderStates;

    MtlCompareFunction alphaOp = MtlCompareFunction::Always;

    if (m_alphaTestEnabled)
      alphaOp = DecodeCompareOp(D3DCMPFUNC(rs[D3DRS_ALPHAFUNC]));

    if (m_specData.setAlphaCompareOp(alphaOp))
      m_dirty.set(D3D9DeviceDirtyFlag::SpecializationEntries);
  }


  void D3D9DeviceEx::BindDepthStencilReference() {
    auto& rs = m_state.renderStates;

    uint32_t ref = uint32_t(rs[D3DRS_STENCILREF]) & 0xff;

    EmitCs<CsFamily::State>([cRef = ref] (MtlContext* ctx) {
      ctx->setStencilReference(cRef);
    });
  }


  void D3D9DeviceEx::BindSampler(DWORD Sampler) {
    m_samplerBindCount++;

    const D3D9CommonTexture* tex = GetCommonTexture(m_state.textures[Sampler]);
    const bool srgb = m_state.samplerStates[Sampler][D3DSAMP_SRGBTEXTURE] & 0x1;

    Rc<MtlTextureView> imageView;

    if (tex && SamplerUsesBorderColor(Sampler))
      imageView = tex->GetSampleView(srgb);

    EmitCs<CsFamily::Texture>([this,
      cSlot       = Sampler,
      cState      = D3D9SamplerInfo(m_state.samplerStates[Sampler]),
      cIsCube     = tex && tex->IsCube(),
      cIsMultiMip = tex && (tex->Desc()->MipLevels > 1u),
      cIsDepth    = bool(m_textureSlotTracking.depth & (1u << Sampler)),
      cView       = std::move(imageView),
      cBindId     = m_samplerBindCount
    ] (MtlContext* ctx) {
      MtlSamplerKey key = { };

      key.minFilter = DecodeFilter(cState.minFilter);
      key.magFilter = DecodeFilter(cState.magFilter);
      key.mipMode   = MtlSamplerMipMode(DecodeMipFilter(cState.mipFilter));

      if (cIsCube) {
        key.addressU = key.addressV = key.addressW = MtlSamplerAddressMode::ClampToEdge;
      } else {
        key.addressU = DecodeAddressMode(cState.addressU);
        key.addressV = DecodeAddressMode(cState.addressV);
        key.addressW = DecodeAddressMode(cState.addressW);
      }

      key.compareEnable = cIsDepth;
      key.compareOp     = cIsDepth ? MtlCompareFunction::LessEqual : MtlCompareFunction::Never;

      if (cState.mipFilter) {
        uint32_t anisotropy = cState.maxAnisotropy;

        if (cState.minFilter != D3DTEXF_ANISOTROPIC || !cIsMultiMip)
          anisotropy = 0u;

        if (m_d3d9Options.samplerAnisotropy != -1 && cIsMultiMip && cState.minFilter > D3DTEXF_POINT)
          anisotropy = m_d3d9Options.samplerAnisotropy;

        key.maxAnisotropy = std::max(anisotropy, 1u);

        float lodBias = cState.mipLodBias;
        lodBias += m_d3d9Options.samplerLodBias;

        if (m_d3d9Options.clampNegativeLodBias)
          lodBias = std::max(lodBias, 0.0f);

        key.mipLodBias = lodBias;
        key.minLod     = float(cState.maxMipLevel);
        key.maxLod     = 16.0f;
      }


      auto [stage, slot] = D3D9ShaderResourceMapping::getTextureSlotInfo(cSlot);
      ctx->bindSampler(stage, slot, m_dxvkDevice->createSampler(key));

      (void) cBindId;
    });
  }


  // A texture nothing has written yet: the null texture (zero) until
  // MarkTextureWritten. Not in pixel slots 8-15, whose null is a cube
  // (MtlContextImpl::nullTextureId). Out of line: BindTexture stays as it was.
  static __attribute__((noinline, cold)) Rc<MtlTextureView> UnwrittenSampleView(
          DWORD              Sampler,
    const D3D9CommonTexture* pTexture,
          bool               Srgb) {
    if (!IsVSSampler(Sampler) && Sampler >= 8u)
      return pTexture->GetSampleView(Srgb);

    static std::atomic<uint32_t> s_logged = { 0u };
    if (s_logged.load(std::memory_order_relaxed) < 8u
     && s_logged.fetch_add(1u, std::memory_order_relaxed) < 8u)
      Logger::info(str::format("D9MT-UNWRITTEN sampler ", Sampler, " ",
        pTexture->Desc()->Width, "x", pTexture->Desc()->Height, " format ", pTexture->Desc()->Format,
        ": bound as null until its first write"));
    return nullptr;
  }


  void D3D9DeviceEx::BindTexture(DWORD StateSampler) {
    bool srgb = m_state.samplerStates[StateSampler][D3DSAMP_SRGBTEXTURE] & 0x1;
    D3D9CommonTexture* commonTex = GetCommonTexture(m_state.textures[StateSampler]);

    EmitCs<CsFamily::Texture>([
      cSlot       = StateSampler,
      cImageView  = likely(!commonTex->IsUnwritten())
        ? commonTex->GetSampleView(srgb)
        : UnwrittenSampleView(StateSampler, commonTex, srgb)
    ](MtlContext* ctx) mutable {
      auto [stage, slot] = D3D9ShaderResourceMapping::getTextureSlotInfo(cSlot);
      ctx->bindTexture(stage, slot, std::move(cImageView));
    });
  }


  void D3D9DeviceEx::UnbindTextures(uint32_t mask) {
    EmitCs<CsFamily::Texture>([cMask = mask] (MtlContext* ctx) {
      for (uint32_t i : bit::BitMask(cMask)) {
        auto [stage, slot] = D3D9ShaderResourceMapping::getTextureSlotInfo(i);
        ctx->bindTexture(stage, slot, nullptr);
      }
    });
  }


  void D3D9DeviceEx::UndirtySamplers(uint32_t mask) {
    EnsureSamplerLimit();

    for (uint32_t i : bit::BitMask(mask))
      BindSampler(i);

    m_textureSlotTracking.samplerStateDirty &= ~mask;
  }


  void D3D9DeviceEx::UndirtyTextures(uint32_t usedMask) {
    const uint32_t activeMask   = usedMask & m_textureSlotTracking.bound;
    const uint32_t inactiveMask = usedMask & ~m_textureSlotTracking.bound;

    for (uint32_t i : bit::BitMask(activeMask))
      BindTexture(i);

    if (inactiveMask)
      UnbindTextures(inactiveMask);

    m_textureSlotTracking.textureDirty &= ~usedMask;
  }

  void D3D9DeviceEx::MarkTextureBindingDirty(IDirect3DBaseTexture9* texture) {
    D3D9DeviceLock lock = LockDevice();

    for (uint32_t i : bit::BitMask(m_textureSlotTracking.bound)) {
      if (m_state.textures[i] == texture)
        m_textureSlotTracking.textureDirty |= 1u << i;
    }
  }


  void D3D9DeviceEx::MarkTextureWritten(D3D9CommonTexture* pResource) {
    if (likely(!pResource->MarkWritten()))
      return;

    // Its first write: the slots that bound it as null bind its view again.
    for (uint32_t i : bit::BitMask(m_textureSlotTracking.bound)) {
      if (GetCommonTexture(m_state.textures[i]) == pResource)
        m_textureSlotTracking.textureDirty |= 1u << i;
    }
  }


  bool D3D9DeviceEx::SamplerUsesBorderColor(DWORD Sampler) const {
    const auto& sampler = m_state.samplerStates[Sampler];

    return sampler[D3DSAMP_ADDRESSU] == D3DTADDRESS_BORDER
        || sampler[D3DSAMP_ADDRESSV] == D3DTADDRESS_BORDER
        || sampler[D3DSAMP_ADDRESSW] == D3DTADDRESS_BORDER;
  }


  D3D9DrawInfo D3D9DeviceEx::GenerateDrawInfo(
          D3DPRIMITIVETYPE PrimitiveType,
          UINT             PrimitiveCount,
          UINT             InstanceCount) {
    D3D9DrawInfo drawInfo;
    drawInfo.vertexCount = GetVertexCount(PrimitiveType, PrimitiveCount);
    drawInfo.instanceCount = (m_iaState.streamsInstanced & m_iaState.streamsUsed)
      ? InstanceCount
      : 1u;
    return drawInfo;
  }


  uint32_t D3D9DeviceEx::GetInstanceCount() const {
    uint32_t instanceCount = std::max(m_state.streamFreq[0] & 0x7FFFFFu, 1u);
    return m_vbSlotTracking.instanced ? instanceCount : 1u;
  }


  bool D3D9DeviceEx::EffectiveFlatShading(D3DPRIMITIVETYPE PrimitiveType, bool Indexed) {
    if (likely(m_state.renderStates[D3DRS_SHADEMODE] != D3DSHADE_FLAT))
      return false;

    static std::atomic<bool> s_logged = { false };
    if (unlikely(!s_logged.load(std::memory_order_relaxed)) && !s_logged.exchange(true))
      Logger::info("d9mt: D3DSHADE_FLAT draw (first in session)");

    switch (PrimitiveType) {
      case D3DPT_TRIANGLELIST:
      case D3DPT_TRIANGLESTRIP:
      case D3DPT_LINELIST:
      case D3DPT_LINESTRIP:
        return true;
      // Triangle fans stay Gouraud: D3D9 takes fan triangle t's flat values
      // from vertex t+1, Metal from the first vertex of the expanded
      // (0, t+1, t+2), the hub. Non-indexed fans join the list with the fan
      // index rotation (t+1, t+2, 0) (#170); indexed fans would need it in their
      // expansion (d3d9_fan_indices.h).
      case D3DPT_TRIANGLEFAN:
      default:
        return false;
    }
  }


  HRESULT D3D9DeviceEx::PrepareDraw(D3DPRIMITIVETYPE PrimitiveType, bool UploadVBOs, bool UploadIBO, bool Indexed) {
    if (unlikely(hitch::g_enabled)) {
      ProfApi(rstore::Api::Draw);
      if (PrimitiveType != D3DPT_FORCE_DWORD)
        m_statsWindow.frontend.noteDraw(m_state.vertexDecl->GetStreamMask(), UploadVBOs,
          m_dirty.test(D3D9DeviceDirtyFlag::VertexBuffers), m_vbSlotTracking.uploadPerDraw);
    }
    if (unlikely(m_scene.inScene()) && PrimitiveType != D3DPT_FORCE_DWORD
     && m_state.renderTargets[0].ptr() == m_nativeBB) {
      bool depth = m_state.renderStates[D3DRS_ZENABLE] != FALSE;
      float bias = bit::cast<float>(m_state.samplerStates[0][D3DSAMP_MIPMAPLODBIAS]);
      if (m_scene.drawBackbuffer(depth, bias))
        FinishSceneScale(depth ? "bias" : "z-off");
    }
    // discardDepthAtPresent: a draw with the implicit depth-stencil bound uses it (false in every frame
    // once its first use is known, and always without the field)
    if (unlikely(m_dsGuard.watching()) && AutoDsBound())
      NoteDsUse(DsUse::Kind::Draw);
    if (unlikely(!UseProgrammablePS()) && m_dirty.test(D3D9DeviceDirtyFlag::FFPixelShader))
      UpdateFixedFunctionPS();

    if (unlikely(m_textureSlotTracking.unresolvableHazardRT != 0 || m_textureSlotTracking.unresolvableHazardDS != 0))
      EmitFeedbackLoopBarriers();

    if (likely(UploadVBOs)) {
      const uint32_t usedBuffersMask = m_state.vertexDecl != nullptr ? m_state.vertexDecl->GetStreamMask() : ~0u;
      const uint32_t buffersToUpload = m_vbSlotTracking.needsUpload & usedBuffersMask;
      for (uint32_t bufferIdx : bit::BitMask(buffersToUpload)) {
        auto* vbo = GetCommonBuffer(m_state.vertexBuffers[bufferIdx].vertexBuffer);
        if (likely(vbo != nullptr && vbo->NeedsUpload())) {
          HRESULT hr = FlushBuffer(vbo, stats::StagingUse::BufferDraw);
          if (unlikely(FAILED(hr)))
            return hr;
        }
      }
      m_vbSlotTracking.needsUpload &= ~buffersToUpload;
    }

    const uint32_t usedSamplerMask = PSShaderMasks().samplerMask | VSShaderMasks().samplerMask;
    const uint32_t usedTextureMask = m_textureSlotTracking.bound & usedSamplerMask;

    const uint32_t texturesToUpload = m_textureSlotTracking.needsUpload & usedTextureMask;
    if (unlikely(texturesToUpload != 0)) {
      HRESULT hr = UploadManagedTextures(texturesToUpload);
      if (unlikely(FAILED(hr)))
        return hr;
    }

    const uint32_t texturesToGen = m_textureSlotTracking.needsMipGen & usedTextureMask;
    if (unlikely(texturesToGen != 0)) {
      HRESULT hr = GenerateTextureMips(texturesToGen);
      if (unlikely(FAILED(hr)))
        return hr;
    }

    auto* ibo = GetCommonBuffer(m_state.indices);
    if (unlikely(UploadIBO && ibo != nullptr && ibo->NeedsUpload())) {
      HRESULT hr = FlushBuffer(ibo, stats::StagingUse::BufferDraw);
      if (unlikely(FAILED(hr)))
        return hr;
    }

    if (unlikely(m_dirty.test(D3D9DeviceDirtyFlag::Fog)))
      UpdateFog();

    if (unlikely(m_dirty.test(D3D9DeviceDirtyFlag::Framebuffer)))
      BindFramebuffer();

    if (unlikely(m_dirty.test(D3D9DeviceDirtyFlag::ViewportScissor)))
      BindViewportAndScissor();

    const uint32_t activeDirtySamplers = m_textureSlotTracking.samplerStateDirty & usedTextureMask;
    if (unlikely(activeDirtySamplers))
      UndirtySamplers(activeDirtySamplers);

    const uint32_t usedDirtyTextures = m_textureSlotTracking.textureDirty & usedSamplerMask;
    if (likely(usedDirtyTextures))
      UndirtyTextures(usedDirtyTextures);

    // no_ztest_blended keys the depth state on ALPHABLENDENABLE.
    if (unlikely(m_dbg.flags & d9mtdbg::NoZTestBlended)
     && m_dirty.test(D3D9DeviceDirtyFlag::BlendState))
      m_dirty.set(D3D9DeviceDirtyFlag::DepthStencilState);

    if (unlikely(m_dirty.test(D3D9DeviceDirtyFlag::BlendState)))
      BindBlendState();

    if (unlikely(m_dirty.test(D3D9DeviceDirtyFlag::DepthStencilState)))
      BindDepthStencilState();

    if (unlikely(m_dirty.test(D3D9DeviceDirtyFlag::RasterizerState)))
      BindRasterizerState();

    // The VS depth-bias path's per-draw conditions (DS kind, VS kind,
    // topology, PS depth writes), compared on every draw while it's on.
    if (unlikely(D3D9DepthBiasVsEnabled())) {
      const uint8_t bits = DepthBiasDrawBits(PrimitiveType);

      if (bits != m_depthBiasDrawBits) {
        m_depthBiasDrawBits = bits;
        m_dirty.set(D3D9DeviceDirtyFlag::DepthBias);
      }
    }

    if (unlikely(m_dirty.test(D3D9DeviceDirtyFlag::DepthBias)))
      BindDepthBias();

    if (unlikely(m_dirty.test(D3D9DeviceDirtyFlag::MultiSampleState)))
      BindMultiSampleState();

    if (unlikely(m_dirty.test(D3D9DeviceDirtyFlag::AlphaTestState)))
      BindAlphaTestState();

    // A failed constant upload keeps its dirty state, so the next draw tries it again.
    if (unlikely(m_dirty.test(D3D9DeviceDirtyFlag::ClipPlanes)) && unlikely(!UpdateClipPlanes()))
      return D3DERR_OUTOFVIDEOMEMORY;

    UpdatePointMode(PrimitiveType == D3DPT_POINTLIST);

    if (likely(UseProgrammableVS())) {
      if (unlikely(!UpdateShaderConstants<D3D9ShaderType::VertexShader>()))
        return D3DERR_OUTOFVIDEOMEMORY;

      if (likely(!CanSWVP())) {
        uint32_t boolConstants = m_state.vsConsts->bConsts[0]
          & m_consts[uint32_t(D3D9ShaderType::VertexShader)].shaderConstantsInfo.boolMask;

        if (unlikely(m_dbg.flags & d9mtdbg::BoolsOff))
          boolConstants = 0u;

        if (m_specData.setVsBoolConstants(boolConstants))
          m_dirty.set(D3D9DeviceDirtyFlag::SpecializationEntries);
      }
    } else if (unlikely(!UpdateFixedFunctionVS())) {
      return D3DERR_OUTOFVIDEOMEMORY;
    }

    if (unlikely(m_dirty.test(D3D9DeviceDirtyFlag::InputLayout)))
      BindInputLayout();

    if (likely(UseProgrammablePS())) {
      if (unlikely(!UpdateShaderConstants<D3D9ShaderType::PixelShader>()))
        return D3DERR_OUTOFVIDEOMEMORY;

      uint32_t boolConstants = m_state.psConsts->bConsts[0]
        & m_consts[uint32_t(D3D9ShaderType::PixelShader)].shaderConstantsInfo.boolMask;

      if (unlikely(m_dbg.flags & d9mtdbg::BoolsOff))
        boolConstants = 0u;

      if (m_specData.setPsBoolConstants(boolConstants))
        m_dirty.set(D3D9DeviceDirtyFlag::SpecializationEntries);
    }

    const bool drawFlat = EffectiveFlatShading(PrimitiveType, Indexed);
    BindProgrammablePixelShaderLinkage(drawFlat);

    uint32_t nullOrUnusedMask = ~usedSamplerMask | ~usedTextureMask;
    uint32_t depthTextureMask = m_textureSlotTracking.depth;
    uint32_t drefClampMask = m_textureSlotTracking.drefClamp;
    uint32_t fetch4TextureMask = UseProgrammablePS() ? m_textureSlotTracking.fetch4 : 0u;

    bool specDirty = false;
    specDirty |= m_specData.setSamplerProjectionMask(m_textureSlotTracking.projected & usedTextureMask);
    specDirty |= m_specData.setPsSamplers(m_textureSlotTracking.textureType,
      nullOrUnusedMask, fetch4TextureMask, depthTextureMask, drefClampMask);
    specDirty |= m_specData.setVsSamplers(nullOrUnusedMask, depthTextureMask, drefClampMask);

    if (specDirty)
      m_dirty.set(D3D9DeviceDirtyFlag::SpecializationEntries);

    if (unlikely(m_dirty.test(D3D9DeviceDirtyFlag::SharedPixelShaderData))) {
      auto data = GetConstantBuffer(CbvIndex::PSShared).AllocTyped<D3D9SharedPS>(1u);
      if (unlikely(data == nullptr))
        return D3DERR_OUTOFVIDEOMEMORY;

      m_dirty.clr(D3D9DeviceDirtyFlag::SharedPixelShaderData);

      for (uint32_t i = 0; i < caps::TextureStageCount; i++) {
        data->Stages[i].Constant = m_state.textureStages[i][DXVK_TSS_CONSTANT];
        data->Stages[i].Padding = 0u;

        data->Stages[i].BumpEnvMat[0][0] = bit::cast<float>(m_state.textureStages[i][DXVK_TSS_BUMPENVMAT00]);
        data->Stages[i].BumpEnvMat[1][0] = bit::cast<float>(m_state.textureStages[i][DXVK_TSS_BUMPENVMAT01]);
        data->Stages[i].BumpEnvMat[0][1] = bit::cast<float>(m_state.textureStages[i][DXVK_TSS_BUMPENVMAT10]);
        data->Stages[i].BumpEnvMat[1][1] = bit::cast<float>(m_state.textureStages[i][DXVK_TSS_BUMPENVMAT11]);

        data->Stages[i].BumpEnvLScale    = bit::cast<float>(m_state.textureStages[i][DXVK_TSS_BUMPENVLSCALE]);
        data->Stages[i].BumpEnvLOffset   = bit::cast<float>(m_state.textureStages[i][DXVK_TSS_BUMPENVLOFFSET]);
      }
    }

    if (unlikely(m_dirty.test(D3D9DeviceDirtyFlag::DepthBounds))) {
      m_dirty.clr(D3D9DeviceDirtyFlag::DepthBounds);

      MtlDepthBounds db = { };
      db.minDepth = 0.0f;
      db.maxDepth = 1.0f;

      if (m_nvdbEnabled) {
        db.minDepth = std::clamp(bit::cast<float>(m_state.renderStates[D3DRS_ADAPTIVETESS_Z]), 0.0f, 1.0f);
        db.maxDepth = std::clamp(bit::cast<float>(m_state.renderStates[D3DRS_ADAPTIVETESS_W]), 0.0f, 1.0f);

        if (db.maxDepth < db.minDepth) {
          db.minDepth = 0.0f;
          db.maxDepth = 1.0f;
        }
      }

      EmitCs<CsFamily::State>([
        cDepthBounds = db
      ] (MtlContext* ctx) {
        ctx->setDepthBounds(cDepthBounds);
      });
    }

    if (m_dirty.test(D3D9DeviceDirtyFlag::SpecializationEntries) && unlikely(!BindSpecConstants()))
      return D3DERR_OUTOFVIDEOMEMORY;

    if (unlikely(m_dirty.test(D3D9DeviceDirtyFlag::VertexBuffers) && UploadVBOs)) {
      for (uint32_t i = 0; i < caps::MaxStreams; i++) {
        const D3D9VBO& vbo = m_state.vertexBuffers[i];
        BindVertexBuffer(i, vbo.vertexBuffer.ptr(),
          vbo.offset, vbo.length, vbo.stride);
      }
      m_dirty.clr(D3D9DeviceDirtyFlag::VertexBuffers);
    }

    if (unlikely(m_dirty.test(D3D9DeviceDirtyFlag::IndexBuffer) && UploadIBO)) {
      BindIndices();
      m_dirty.clr(D3D9DeviceDirtyFlag::IndexBuffer);
    }

    if (m_dirty.any(D3D9DeviceDirtyFlag::PushDataShared,
                    D3D9DeviceDirtyFlag::PushDataVs,
                    D3D9DeviceDirtyFlag::PushDataFfvs,
                    D3D9DeviceDirtyFlag::PushDataVsDepthBias,
                    D3D9DeviceDirtyFlag::PushDataFfps))
      UpdatePushData();

    ApplyPrimitiveType(PrimitiveType);
    return D3D_OK;
  }


  void D3D9DeviceEx::EnsureSamplerLimit() {
  }


  template <D3D9ShaderType ShaderStage>
  void D3D9DeviceEx::BindShader(
  const D3D9CommonShader*                 pShaderModule) {
    if (ShaderStage == D3D9ShaderType::PixelShader)
      m_boundPs = nullptr;

    auto shader = pShaderModule->GetShader();


    EmitCs<CsFamily::Shader>([
      cShader = std::move(shader)
    ] (MtlContext* ctx) mutable {
      constexpr MtlShaderStage stage = ShaderStage == D3D9ShaderType::VertexShader
        ? MtlShaderStage::Vertex : MtlShaderStage::Fragment;
      ctx->bindShader(stage, std::move(cShader));
    });
  }


  template <D3D9ShaderType ShaderStage>
  void D3D9DeviceEx::BindFFUbershader() {
    constexpr MtlShaderStage Stage = ShaderStage == D3D9ShaderType::VertexShader
      ? MtlShaderStage::Vertex
      : MtlShaderStage::Fragment;

    if (ShaderStage == D3D9ShaderType::PixelShader) {
      m_boundPs = nullptr;
      m_boundFfFsFlat = false;
    }

    EmitCs<CsFamily::Shader>([
      cShader = m_ffModules.GetShader<ShaderStage>()
    ](MtlContext* ctx) mutable {
      ctx->bindShader(Stage, std::move(cShader));
    });
  }


  void D3D9DeviceEx::BindProgrammablePixelShaderLinkage(bool Flat) {
    // Programmable pixel shaders are bound here, at draw time, linked against
    // the programmable VS (or standalone under fixed-function VS). Binding
    // never blocks: the function is a future the CS thread waits on (or, with
    // D9MT_ASYNC_SKIP or a spent wait budget, skips draws for) only if it is
    // still compiling.
    if (!UseProgrammablePS()) {
      // The fixed-function FS: its flat variant for a draw whose effective
      // flat is set (BindFFUbershader binds the Gouraud one).
      if (unlikely(m_boundFfFsFlat != Flat)) {
        m_boundFfFsFlat = Flat;
        EmitCs<CsFamily::Shader>([
          cShader = m_ffModules.GetPixelShader(Flat)
        ] (MtlContext* ctx) mutable {
          ctx->bindShader(MtlShaderStage::Fragment, std::move(cShader));
        });
      }
      return;
    }

    const D3D9CommonShader* ps = GetCommonShader(m_state.pixelShader);
    const D3D9CommonShader* vs = UseProgrammableVS()
      ? GetCommonShader(m_state.vertexShader) : nullptr;

    const void* psProgram = ps->GetProgram();
    const void* vsProgram = vs != nullptr ? vs->GetProgram() : nullptr;
    // D3DSHADE_FLAT changes only colour inputs: a PS that reads none keeps
    // its Gouraud function.
    const bool  psFlat    = Flat && ps->ReadsColorInput();

    if (m_boundPs == psProgram && m_boundPsPrev == vsProgram && m_boundPsFlat == psFlat)
      return;

    m_boundPs     = psProgram;
    m_boundPsPrev = vsProgram;
    m_boundPsFlat = psFlat;

    EmitCs<CsFamily::Shader>([
      cShader = ps->GetShaderForLinkage(vs, psFlat)
    ] (MtlContext* ctx) mutable {
      ctx->bindShader(MtlShaderStage::Fragment, std::move(cShader));
    });
  }


  void D3D9DeviceEx::BindInputLayout() {
    m_dirty.clr(D3D9DeviceDirtyFlag::InputLayout);

    if (likely(m_state.vertexDecl)) {
      std::array<uint32_t, caps::MaxStreams> streamFreq;

      for (uint32_t i = 0; i < caps::MaxStreams; i++)
        streamFreq[i] = m_state.streamFreq[i];

      const auto& vertexElements = m_state.vertexDecl->GetElements();

      const D3D9InputSignature& inputSignature = UseProgrammableVS()
        ? GetCommonShader(m_state.vertexShader)->GetInputSignature()
        : GetFixedFunctionIsgn();

      auto elementCount = vertexElements.size();
      auto elementBlock = EmitCsCmd<CsFamily::Geometry, D3DVERTEXELEMENT9>(D3D9CmdType::None, elementCount, [
        &cIaState         = m_iaState,
        cInputSignature   = inputSignature,
        cStreamsInstanced = m_vbSlotTracking.instanced,
        cStreamFreq       = streamFreq
      ] (MtlContext* ctx, const D3DVERTEXELEMENT9* elements, uint32_t elementCount) {
        uint32_t attrCount = cInputSignature.size();

        std::array<uint8_t, caps::InputRegisterCount * 2u> attrMap;
        std::fill(attrMap.begin(), attrMap.end(), 0xffu);

        for (uint32_t i = 0u; i < elementCount; i++) {
          dxbc_spv::sm3::Semantic elementSemantic = {};
          elementSemantic.usage = dxbc_spv::sm3::SemanticUsage(elements[i].Usage);
          elementSemantic.index = elements[i].UsageIndex;

          if (elementSemantic.usage == dxbc_spv::sm3::SemanticUsage::ePositionT)
            elementSemantic.usage = dxbc_spv::sm3::SemanticUsage::ePosition;

          uint32_t index = cInputSignature.find(elementSemantic);

          if (index < attrCount)
            attrMap[index] = uint8_t(i);
        }

        std::array<MtlVertexAttr,   caps::InputRegisterCount * 2u> attrList = {};
        std::array<MtlVertexLayout, caps::MaxStreams + 1u> bindList = {};
        std::array<uint16_t,        caps::MaxStreams + 1u> vertexSizes = {};

        uint32_t bindMask = 0;

        for (uint32_t i = 0; i < attrCount; i++) {
          MtlVertexAttr attrib = {};
          attrib.location = i;

          if (likely(attrMap[i] < elementCount)) {
            const auto& element = elements[attrMap[i]];
            attrib.binding = uint32_t(element.Stream);
            attrib.format = DecodeDecltype(D3DDECLTYPE(element.Type));
            attrib.offset = element.Offset;
          } else {
            attrib.binding = NullStreamIdx;
            attrib.format = MtlFormat::RGBA32Float;
            attrib.offset = 0;
          }

          attrList[i] = attrib;

          vertexSizes[attrib.binding] = std::max(vertexSizes[attrib.binding],
            uint16_t(attrib.offset + lookupFormatInfo(attrib.format)->elementSize));

          bindMask |= 1u << attrib.binding;
        }

        uint32_t bindCount = 0u;

        for (auto i : bit::BitMask(bindMask)) {
          MtlVertexLayout binding = { };
          binding.binding = i;
          binding.stride  = vertexSizes[i];

          if (likely(i < NullStreamIdx)) {
            uint32_t instanceData = cStreamFreq[binding.binding % caps::MaxStreams];

            if (instanceData & D3DSTREAMSOURCE_INSTANCEDATA) {
              binding.divisor = instanceData & 0x7fffffu;
              binding.perInstance = true;
            } else {
              binding.divisor = 0u;
              binding.perInstance = false;
            }
          } else {
            binding.divisor = 0u;
            binding.perInstance = true;
          }

          bindList[bindCount++] = binding;
        }

        ctx->setVertexLayout(
          attrCount, attrList.data(),
          bindCount, bindList.data());

        cIaState.streamsInstanced = cStreamsInstanced;
        cIaState.streamsUsed = bindMask;
      });

      for (uint32_t i = 0u; i < elementCount; i++)
        new (elementBlock->at(i)) D3DVERTEXELEMENT9(vertexElements[i]);
    } else {
      EmitCs<CsFamily::Geometry>([&cIaState = m_iaState] (MtlContext* ctx) {
        cIaState.streamsUsed = 0;
        ctx->setVertexLayout(0, nullptr, 0, nullptr);
      });
    }
  }


  void D3D9DeviceEx::BindVertexBuffer(
        UINT                              Slot,
        D3D9VertexBuffer*                 pBuffer,
        UINT                              Offset,
        UINT                              Length,
        UINT                              Stride) {
    if (likely(pBuffer)) {
      Offset = std::min(Offset, Length);

      EmitCs<CsFamily::Geometry>([
        cSlotId       = Slot,
        cBuffer       = pBuffer->GetCommonBuffer()->GetBuffer<D3D9_COMMON_BUFFER_TYPE_REAL>(),
        cOffset       = Offset,
        cLength       = Length - Offset,
        cStride       = Stride
      ] (MtlContext* ctx) mutable {
        MtlBufferSlice slice(std::move(cBuffer), cOffset, cLength);
        ctx->bindVertexBuffer(cSlotId, std::move(slice), cStride);
      });
    } else {
      EmitCs<CsFamily::Geometry>([cSlotId = Slot] (MtlContext* ctx) mutable {
        ctx->bindVertexBuffer(cSlotId, MtlBufferSlice(), 0);
      });
    }
  }


  void D3D9DeviceEx::BindVertexBufferRange(
          UINT                              Slot,
          UINT                              Offset,
          UINT                              Length,
          UINT                              Stride) {
    Offset = std::min(Offset, Length);

    EmitCs<CsFamily::Geometry>([
      cSlotId       = Slot,
      cOffset       = Offset,
      cLength       = Length - Offset,
      cStride       = Stride
    ] (MtlContext* ctx) {
      ctx->bindVertexBufferRange(cSlotId, cOffset, cLength, cStride);
    });
  }


  void D3D9DeviceEx::BindIndices() {
    if (likely(m_state.indices)) {
      D3D9CommonBuffer* buffer = m_state.indices->GetCommonBuffer();
      MtlIndexType indexType = DecodeIndexType(buffer->Desc()->Format);

      EmitCs<CsFamily::Geometry>([
        cBufferSlice = buffer->GetBufferSlice<D3D9_COMMON_BUFFER_TYPE_REAL>(),
        cIndexType   = indexType
      ](MtlContext* ctx) mutable {
        ctx->bindIndexBuffer(std::move(cBufferSlice), cIndexType);
      });
    } else {
      EmitCs<CsFamily::Geometry>([] (MtlContext* ctx) {
        ctx->bindIndexBuffer(MtlBufferSlice(), MtlIndexType::Uint32);
      });
    }
  }


  void D3D9DeviceEx::Begin(D3D9Query* pQuery) {
    D3D9DeviceLock lock = LockDevice();

    EmitCs<CsFamily::Control>([cQuery = Com<D3D9Query, false>(pQuery)](MtlContext* ctx) {
      cQuery->Begin(ctx);
    });
  }


  void D3D9DeviceEx::End(D3D9Query* pQuery) {
    D3D9DeviceLock lock = LockDevice();

    EmitCs<CsFamily::Control>([cQuery = Com<D3D9Query, false>(pQuery)](MtlContext* ctx) {
      cQuery->End(ctx);
    });

    pQuery->NotifyEnd();
    if (unlikely(pQuery->IsEvent())) {
      pQuery->IsStalling()
        ? ExecuteFlush(stats::FlushOrigin::Query, false)
        : ConsiderFlush(GpuFlushType::ImplicitStrongHint, stats::FlushOrigin::Query);
    } else if (pQuery->IsStalling()) {
      ConsiderFlush(GpuFlushType::ImplicitWeakHint, stats::FlushOrigin::Query);
    }
  }


  void D3D9DeviceEx::SetVertexBoolBitfield(uint32_t idx, uint32_t mask, uint32_t bits) {
    m_state.vsConsts->bConsts[idx] &= ~mask;
    m_state.vsConsts->bConsts[idx] |= bits & mask;

    m_consts[uint32_t(D3D9ShaderType::VertexShader)].dirty |= CanSWVP();
  }


  void D3D9DeviceEx::SetPixelBoolBitfield(uint32_t idx, uint32_t mask, uint32_t bits) {
    m_state.psConsts->bConsts[idx] &= ~mask;
    m_state.psConsts->bConsts[idx] |= bits & mask;
  }


  void D3D9DeviceEx::InitStateCache() {
    MtlStateCacheBackend* backend = m_dxvkDevice->stateCacheBackend();

    if (backend == nullptr)
      return;

    if (!m_d3d9Options.stateCache) {
      Logger::info("STATECACHE off (d9mt.stateCache = False)");
      return;
    }

    MtlStateCacheConfig config;
    config.keySignature = m_dxvkDevice->psoKeySignature();

    std::string reason;
    if (!MtlStateCache::resolveConfig(config, reason)) {
      Logger::info(str::format("STATECACHE ", reason));
      return;
    }

    if (config.shaderStore) {
      // What CreateShaderModule hashes after the bytecode.
      static_assert(sizeof(m_shaderOptions) <= statecache::MaxShaderOptionBytes);
      const uint8_t* options = reinterpret_cast<const uint8_t*>(&m_shaderOptions);
      config.shaderOptions.assign(options, options + sizeof(m_shaderOptions));
    }

    m_stateCache = new MtlStateCache(backend, config);
    m_dxvkDevice->setStateCache(m_stateCache);
    m_ffModules.AnnounceToStateCache(m_stateCache.ptr());
  }


  void D3D9DeviceEx::StartShaderStore() {
    if (m_stateCache == nullptr || !m_stateCache->storesShaders())
      return;

    // The module goes into the module set, which keeps it for the device's lifetime. The game's
    // own create call finds it there by the same key and gets the same program: nothing is
    // compiled twice, and its draws have the prewarmed pipelines' library handles. The factory
    // reads only members that don't change after the constructor, besides the module set (which
    // has its lock), and ~D3D9DeviceEx joins its thread before any of them goes.
    m_stateCache->setShaderFactory([this] (MtlShaderStage stage, const void* pCode, size_t size) {
      D3D9CommonShader module;
      size_t length = 0u;
      return SUCCEEDED(CreateShaderModule(&module, &length,
        stage == MtlShaderStage::Vertex ? D3D9ShaderType::VertexShader : D3D9ShaderType::PixelShader,
        static_cast<const DWORD*>(pCode), size));
    });
  }


  void D3D9DeviceEx::InitShaderOptions() {
    m_shaderOptions.d3d9FloatEmulation = m_d3d9Options.d3d9FloatEmulation;
    m_shaderOptions.isSWVP = CanSWVP();
    m_shaderOptions.forceSamplerTypeSpecConstants = m_d3d9Options.forceSamplerTypeSpecConstants;
  }


  HRESULT D3D9DeviceEx::CreateShaderModule(
          D3D9CommonShader*       pShaderModule,
          size_t*                 pBytecodeLength,
          D3D9ShaderType          ShaderType,
    const DWORD*                  pShaderBytecode,
          size_t                  KnownLength) {

    if (!pShaderBytecode)
      return D3DERR_INVALIDCALL;

    dxbc_spv::util::ByteReader reader(pShaderBytecode,
      KnownLength ? KnownLength : std::numeric_limits<size_t>::max());

    D3D9ShaderAnalysis analysis(reader, CanSWVP());

    if (!analysis) {
      Logger::err("CreateShaderModule: Shader analysis prepass failed");
      return D3DERR_INVALIDCALL;
    }

    auto info = analysis.GetShaderInfo();

    size_t bytecodeLength = analysis.GetLength();

    if (unlikely(KnownLength && bytecodeLength != KnownLength)) {
      Logger::err("CreateShaderModule: Bytecode does not have its stored length");
      return D3DERR_INVALIDCALL;
    }

    if (unlikely(ShaderType != D3D9ShaderType(info.getType()))) {
      Logger::err("CreateShaderModule: Bytecode does not match shader stage");
      return D3DERR_INVALIDCALL;
    }

    if (ShaderType == D3D9ShaderType::VertexShader) {
      const uint32_t shaderModelVS = IsD3D8Compatible() ? 1u : std::max(1u, m_d3d9Options.shaderModel);

      if (unlikely(info.getVersion().first > shaderModelVS
               || (info.getVersion().first == 1 && info.getVersion().second > 1)
               || (info.getVersion().first == 3 && info.getVersion().second != 0))) {
        Logger::err(str::format("CreateShaderModule: Unsupported VS version ", info.getVersion().first, ".", info.getVersion().second));
        return D3DERR_INVALIDCALL;
      }
    } else if (ShaderType == D3D9ShaderType::PixelShader) {
      const uint32_t shaderModelPS = IsD3D8Compatible() ? std::min(1u, m_d3d9Options.shaderModel) : m_d3d9Options.shaderModel;

      if (unlikely(info.getVersion().first > shaderModelPS
               || (info.getVersion().first == 1 && info.getVersion().second > 4)
               || (info.getVersion().first == 3 && info.getVersion().second != 0))) {
        Logger::err(str::format("CreateShaderModule: Unsupported PS version ", info.getVersion().first, ".", info.getVersion().second));
        return D3DERR_INVALIDCALL;
      }
    } else {
      Logger::err("CreateShaderModule: Unsupported shader stage");
      return D3DERR_INVALIDCALL;
    }

    const uint32_t floatConstantCount = analysis.GetImmediateConstants().floatCount;
    const uint32_t intConstantCount   = analysis.GetImmediateConstants().intCount;
    const uint32_t boolConstantCount  = analysis.GetImmediateConstants().boolCount;

    if (!CanSWVP() && ShaderType == D3D9ShaderType::VertexShader) {

      if (unlikely(floatConstantCount > caps::MaxFloatConstantsVS)) {
        std::array<Sha1Data, 2> chunks = {{
          { pShaderBytecode,  bytecodeLength },
          { &m_shaderOptions, sizeof(m_shaderOptions) },
        }};
        const std::string name = str::format("vs_",
          D3D9ShaderModuleKey(MtlShaderStage::Vertex, Sha1Hash::compute(chunks.size(), chunks.data())).hash());
        DebugWriteShaderAlways(name, pShaderBytecode, bytecodeLength);

        if (!m_d3d9Options.allowOutOfRangeVsDefs || analysis.ReadsApiFloatConstantBeyondHw()) {
          Logger::err(str::format("CreateShaderModule: Invalid VS float constant index ", floatConstantCount,
            " (", name, m_d3d9Options.allowOutOfRangeVsDefs ? ", reads API constants >= 256 or indexes relatively" : "", ")"));
          return D3DERR_INVALIDCALL;
        }

        Logger::warn(str::format("CreateShaderModule: accepting ", name, " with def c", floatConstantCount - 1u,
          " beyond MaxVertexShaderConst (d3d9.allowOutOfRangeVsDefs)"));
      }

      if (unlikely(intConstantCount > caps::MaxOtherConstants)) {
        Logger::err(str::format("CreateShaderModule: Invalid VS int constant index ", intConstantCount));
        return D3DERR_INVALIDCALL;
      }

      if (unlikely(boolConstantCount > caps::MaxOtherConstants)) {
        Logger::err(str::format("CreateShaderModule: Invalid VS bool constant index ", boolConstantCount));
        return D3DERR_INVALIDCALL;
      }

    } else if (ShaderType == D3D9ShaderType::PixelShader) {

      uint32_t majorVersion = analysis.GetShaderInfo().getVersion().first;
      uint32_t minorVersion = analysis.GetShaderInfo().getVersion().second;

      const bool isSM2XOrNewer = majorVersion == 3 || (majorVersion == 2 && minorVersion != 0);
      const uint32_t maxFloatConstantsPS = majorVersion == 3 ? caps::MaxSM3FloatConstantsPS :
                                           majorVersion == 2 ? caps::MaxSM2FloatConstantsPS :
                                           caps::MaxSM1FloatConstantsPS;

      if (unlikely(!CanSWVP() && floatConstantCount > maxFloatConstantsPS)) {
        Logger::err(str::format("CreateShaderModule: Invalid PS float constant index ", floatConstantCount));
        return D3DERR_INVALIDCALL;
      }

      if (unlikely(!isSM2XOrNewer && intConstantCount != 0u)) {
        Logger::err(str::format("CreateShaderModule: Invalid use of PS int constant: ", intConstantCount));
        return D3DERR_INVALIDCALL;
      }

      if (unlikely(isSM2XOrNewer && !CanSWVP() && intConstantCount > caps::MaxOtherConstants)) {
        Logger::err(str::format("CreateShaderModule: Invalid PS int constant index ", intConstantCount));
        return D3DERR_INVALIDCALL;
      }

      if (unlikely(!isSM2XOrNewer && boolConstantCount != 0u)) {
        Logger::err("CreateShaderModule: Invalid use of PS bool constant");
        return D3DERR_INVALIDCALL;
      }

      if (unlikely(isSM2XOrNewer && !CanSWVP() && boolConstantCount > caps::MaxOtherConstants)) {
        Logger::err(str::format("CreateShaderModule: Invalid PS bool constant index ", boolConstantCount));
        return D3DERR_INVALIDCALL;
      }
    }

    std::array<Sha1Data, 2> hashChunks = {{
      { pShaderBytecode,  bytecodeLength },
      { &m_shaderOptions, sizeof(m_shaderOptions) },
    }};
    Sha1Hash sha = Sha1Hash::compute(hashChunks.size(), hashChunks.data());

    MtlShaderStage stage = ShaderType == D3D9ShaderType::PixelShader
      ? MtlShaderStage::Fragment : MtlShaderStage::Vertex;
    D3D9ShaderModuleKey key(stage, sha);

    D3D9CommonShader commonShader = { };

    D3D9ShaderCreateInfo moduleInfo;
    moduleInfo.shaderOptions                  = m_shaderOptions;

    HRESULT hr = m_shaderModules->GetShaderModule(this,
      key, std::move(analysis), moduleInfo, pShaderBytecode, &commonShader);

    if (FAILED(hr))
      return hr;

    *pShaderModule   = std::move(commonShader);
    *pBytecodeLength = bytecodeLength;
    return D3D_OK;
  }


  template<D3D9ShaderType ShaderType, D3D9ConstantType ConstantType, typename T>
  HRESULT D3D9DeviceEx::SetShaderConstants(
          UINT  StartRegister,
    const T*    pConstantData,
          UINT  Count) {
    uint32_t maxRegCount = DetermineSoftwareRegCount<ShaderType, ConstantType>();

    if (unlikely(StartRegister > maxRegCount) || unlikely(Count > maxRegCount - StartRegister))
      return D3DERR_INVALIDCALL;

    if (unlikely(!Count))
      return D3D_OK;

    if (ShaderType == D3D9ShaderType::VertexShader && likely(!CanSWVP())) {
      maxRegCount = DetermineHardwareRegCount<ShaderType, ConstantType>();

      if (unlikely(StartRegister >= maxRegCount))
        return D3D_OK;

      Count = std::min(maxRegCount - StartRegister, Count);
    }

    if (unlikely(!pConstantData))
      return D3DERR_INVALIDCALL;

    if (unlikely(ShouldRecord())) {
      return m_recorder->SetShaderConstants<ShaderType, ConstantType, T>(
        StartRegister, pConstantData, Count);
    }

    auto update = [&] {
      return UpdateStateConstants<ShaderType, ConstantType, T>(&m_state, StartRegister, pConstantData, Count);
    };
    bool anyConstantDirty;
    if (unlikely(hitch::g_enabled)) {
      constexpr uint32_t stage = uint32_t(ShaderType);
      constexpr bool vs = ShaderType == D3D9ShaderType::VertexShader;
      if constexpr (ConstantType == D3D9ConstantType::Bool) {
        const auto* bits = vs ? m_state.vsConsts->bConsts : m_state.psConsts->bConsts;
        m_constCounts.noteBools(stage, bits, StartRegister, pConstantData, Count);
      } else if constexpr (ConstantType == D3D9ConstantType::Float) {
        const auto* old = vs ? m_state.vsConsts->fConsts : m_state.psConsts->fConsts;
        m_constCounts.noteVectors(stage, old + StartRegister, pConstantData, Count);
      } else {
        const auto* old = vs ? m_state.vsConsts->iConsts : m_state.psConsts->iConsts;
        m_constCounts.noteVectors(stage, old + StartRegister, pConstantData, Count);
      }
      anyConstantDirty = update();
      m_constCounts.noteWrite(stage, anyConstantDirty);
    } else {
      anyConstantDirty = update();
    }

    if (unlikely(!anyConstantDirty))
      return D3D_OK;

    D3D9ConstantSets& constSet = m_consts[uint32_t(ShaderType)];

    if (ConstantType == D3D9ConstantType::Float) {
      constSet.dirty |= StartRegister < constSet.shaderConstantsInfo.floatCount;

      if (ShaderType == D3D9ShaderType::VertexShader)
        constSet.changedFloatCount = std::max(constSet.changedFloatCount, StartRegister + Count);
    } else if (ConstantType == D3D9ConstantType::Int) {
      constSet.dirty |= StartRegister < constSet.shaderConstantsInfo.intCount;
    } else if (ConstantType == D3D9ConstantType::Bool && ShaderType == D3D9ShaderType::VertexShader) {
      constSet.dirty |= StartRegister < constSet.shaderConstantsInfo.boolCount && CanSWVP();
    }

    return D3D_OK;
  }


  bool D3D9DeviceEx::UpdateFixedFunctionVS() {
    bool hasPositionT    = m_state.vertexDecl != nullptr && m_state.vertexDecl->TestFlag(D3D9VertexDeclFlag::HasPositionT);
    bool hasBlendWeight  = m_state.vertexDecl != nullptr && m_state.vertexDecl->TestFlag(D3D9VertexDeclFlag::HasBlendWeight);
    bool hasBlendIndices = m_state.vertexDecl != nullptr && m_state.vertexDecl->TestFlag(D3D9VertexDeclFlag::HasBlendIndices);

    bool indexedVertexBlend = hasBlendIndices && m_state.renderStates[D3DRS_INDEXEDVERTEXBLENDENABLE];
    D3D9FF_VertexBlendMode vertexBlendMode = D3D9FF_VertexBlendMode_Disabled;

    if (m_state.renderStates[D3DRS_VERTEXBLEND] != D3DVBF_DISABLE && !hasPositionT) {
      vertexBlendMode = m_state.renderStates[D3DRS_VERTEXBLEND] == D3DVBF_TWEENING
        ? D3D9FF_VertexBlendMode_Tween
        : D3D9FF_VertexBlendMode_Normal;

      if (m_state.renderStates[D3DRS_VERTEXBLEND] != D3DVBF_0WEIGHTS) {
        if (!hasBlendWeight)
          vertexBlendMode = D3D9FF_VertexBlendMode_Disabled;
      }
      else if (!indexedVertexBlend)
        vertexBlendMode = D3D9FF_VertexBlendMode_Disabled;
    }

    if (hasPositionT && (m_dirty.test(D3D9DeviceDirtyFlag::FFViewport) || m_ffZTest != IsZTestEnabled())) {
      m_dirty.clr(D3D9DeviceDirtyFlag::FFViewport);
      m_dirty.set(D3D9DeviceDirtyFlag::FFVertexData);

      const auto& vp = m_state.viewport;

      m_ffZTest = IsZTestEnabled();

      m_viewportInfo.inverseExtent = Vector4(
         2.0f / float(vp.Width),
        -2.0f / float(vp.Height),
        m_ffZTest ? 1.0f : 0.0f,
        1.0f);

      m_viewportInfo.inverseOffset = Vector4(
        -float(vp.X), -float(vp.Y),
         0.0f,         0.0f);

      m_viewportInfo.inverseOffset = m_viewportInfo.inverseOffset * m_viewportInfo.inverseExtent;

      m_viewportInfo.inverseOffset = m_viewportInfo.inverseOffset + Vector4(-1.0f, 1.0f, 0.0f, 0.0f);
    }

    if (m_dirty.test(D3D9DeviceDirtyFlag::FFVertexData)) {
      auto WorldView    = m_state.transforms[GetTransformIndex(D3DTS_VIEW)] * m_state.transforms[GetTransformIndex(D3DTS_WORLD)];
      auto NormalMatrix = tryInverse(WorldView).value_or(Matrix4(1.0f));
      auto Projection   = m_state.transforms[GetTransformIndex(D3DTS_PROJECTION)];

      auto data = GetConstantBuffer(CbvIndex::VSFixedFunction).AllocTyped<D3D9FixedFunctionVS>(1u);
      if (unlikely(data == nullptr))
        return false;

      m_dirty.clr(D3D9DeviceDirtyFlag::FFVertexData);
      data->WorldView    = WorldView;
      data->NormalMatrix = NormalMatrix;
      data->InverseView  = transpose(inverse(m_state.transforms[GetTransformIndex(D3DTS_VIEW)]));
      data->Projection   = Projection;
      data->WorldViewProj = Projection * WorldView;

      for (uint32_t i = 0; i < data->TexcoordMatrices.size(); i++)
        data->TexcoordMatrices[i] = m_state.transforms[GetTransformIndex(D3DTS_TEXTURE0) + i];

      data->ViewportInfo = m_viewportInfo;

      uint32_t lightIdx = 0;

      for (auto& light : m_state.lights) {
        if (!light.isEnabled)
          continue;

        if (unlikely(!light.light.Type || light.light.Type > D3DLIGHT_DIRECTIONAL))
          continue;

        data->Lights[lightIdx++] = D3D9Light(light.light, m_state.transforms[GetTransformIndex(D3DTS_VIEW)]);

        if (lightIdx == caps::MaxEnabledLights)
          break;
      }

      data->Material = m_state.material;
      data->GlobalAmbient = m_state.renderStates[D3DRS_AMBIENT];
      data->TweenFactor = bit::cast<float>(m_state.renderStates[D3DRS_TWEENFACTOR]);

      bool vertexHasPositionT = m_state.vertexDecl != nullptr && m_state.vertexDecl->TestFlag(D3D9VertexDeclFlag::HasPositionT);
      data->VertexHasPositionT = vertexHasPositionT;
      data->VertexHasColor0    = m_state.vertexDecl != nullptr && m_state.vertexDecl->TestFlag(D3D9VertexDeclFlag::HasColor0);
      data->VertexHasColor1    = m_state.vertexDecl != nullptr && m_state.vertexDecl->TestFlag(D3D9VertexDeclFlag::HasColor1);
      data->VertexHasPointSize = m_state.vertexDecl != nullptr && m_state.vertexDecl->TestFlag(D3D9VertexDeclFlag::HasPointSize);
      data->VertexHasFog       = m_state.vertexDecl != nullptr && m_state.vertexDecl->TestFlag(D3D9VertexDeclFlag::HasFog);

      bool lighting    = m_state.renderStates[D3DRS_LIGHTING] != 0 && !vertexHasPositionT;
      bool colorVertex = m_state.renderStates[D3DRS_COLORVERTEX] != 0;
      uint32_t mask    = (lighting && colorVertex)
                       ? (data->VertexHasColor0 ? D3DMCS_COLOR1 : D3DMCS_MATERIAL)
                       | (data->VertexHasColor1 ? D3DMCS_COLOR2 : D3DMCS_MATERIAL)
                       : 0;

      data->UseLighting      = lighting;
      data->NormalizeNormals = m_state.renderStates[D3DRS_NORMALIZENORMALS];
      data->LocalViewer      = m_state.renderStates[D3DRS_LOCALVIEWER] && lighting;

      data->RangeFog         = m_state.renderStates[D3DRS_RANGEFOGENABLE];

      data->DiffuseSource    = m_state.renderStates[D3DRS_DIFFUSEMATERIALSOURCE]  & mask;
      data->AmbientSource    = m_state.renderStates[D3DRS_AMBIENTMATERIALSOURCE]  & mask;
      data->SpecularSource   = m_state.renderStates[D3DRS_SPECULARMATERIALSOURCE] & mask;
      data->EmissiveSource   = m_state.renderStates[D3DRS_EMISSIVEMATERIALSOURCE] & mask;

      uint32_t lightCount = lightIdx;
      data->LightCount       = lighting ? lightCount : 0;

      for (uint32_t i = 0; i < caps::MaxTextureBlendStages; i++) {
        uint32_t transformFlags = m_state.textureStages[i][DXVK_TSS_TEXTURETRANSFORMFLAGS] & ~(D3DTTFF_PROJECTED);
        uint32_t index          = m_state.textureStages[i][DXVK_TSS_TEXCOORDINDEX];
        uint32_t indexFlags     = (index & TCIMask) >> TCIOffset;

        transformFlags &= 0b111;
        index          &= 0b111;

        data->TexcoordTransformFlags[i]  = transformFlags;
        data->TexcoordFlags[i]   = indexFlags;
        data->TexcoordIndices[i] = index;
      }

      data->VertexTexcoordDeclMask = m_state.vertexDecl != nullptr ? m_state.vertexDecl->GetTexcoordMask() : 0;

      data->VertexBlendMode = uint8_t(vertexBlendMode);

      if (vertexBlendMode == D3D9FF_VertexBlendMode_Normal) {
        data->VertexBlendIndexed = indexedVertexBlend;
        data->VertexBlendCount   = m_state.renderStates[D3DRS_VERTEXBLEND] & 0xff;
      }

      data->VertexClipping = m_state.renderStates[D3DRS_CLIPPLANEENABLE] != 0;
    }

    if (m_dirty.test(D3D9DeviceDirtyFlag::FFVertexBlend) && vertexBlendMode == D3D9FF_VertexBlendMode_Normal) {
      uint32_t matrixCount = m_isSWVP && indexedVertexBlend
        ? D3D9MaxVertexBlendTransformsSw
        : D3D9MaxVertexBlendTransformsHw;

      auto data = GetConstantBuffer(CbvIndex::VSVertexBlendData).AllocTyped<Matrix4>(matrixCount);
      if (unlikely(data == nullptr))
        return false;

      m_dirty.clr(D3D9DeviceDirtyFlag::FFVertexBlend);

      for (uint32_t i = 0; i < matrixCount; i++) {
        data[i] = m_state.transforms[GetTransformIndex(D3DTS_VIEW)] *
          m_state.transforms[GetTransformIndex(D3DTS_WORLDMATRIX(i))];
      }
    }

    return true;
  }


  uint32_t D3D9DeviceEx::GetTextureStageArgMask(
          D3DTEXTUREOP          Op) {
    switch (Op) {
      case D3DTOP_DISABLE:
      case D3DTOP_BUMPENVMAP:
      case D3DTOP_BUMPENVMAPLUMINANCE:
        return 0b000u;

      case D3DTOP_SELECTARG1:
      case D3DTOP_PREMODULATE:
        return 0b010u;

      case D3DTOP_SELECTARG2:
        return 0b100u;

      case D3DTOP_MULTIPLYADD:
      case D3DTOP_LERP:
        return 0b111u;

      default:
        return 0b110u;
    }
  }


  D3D9TextureStageStateFlags D3D9DeviceEx::GetTextureStageStateFlags(
          D3DTEXTUREOP          Op,
          UINT                  Arg0,
          UINT                  Arg1,
          UINT                  Arg2,
          bool                  Premodulate) {
    uint32_t usedArgMask = GetTextureStageArgMask(Op);

    D3D9TextureStageStateFlags result = {};

    if (Op == D3DTOP_BLENDTEXTUREALPHA
     || Op == D3DTOP_BLENDTEXTUREALPHAPM
     || Op == D3DTOP_BUMPENVMAP
     || Op == D3DTOP_BUMPENVMAPLUMINANCE)
      result.set(D3D9TextureStageStateFlag::UsesTexture);

    if (Op == D3DTOP_BLENDCURRENTALPHA)
      result.set(D3D9TextureStageStateFlag::UsesCurrent);

    std::array<UINT, 3u> args = { Arg0, Arg1, Arg2 };

    for (uint32_t i = 0u; i < args.size(); i++) {
      if (usedArgMask & (1u << i)) {
        auto arg = args[i] & D3DTA_SELECTMASK;

        if (arg == D3DTA_TEXTURE)
          result.set(D3D9TextureStageStateFlag::UsesTexture);
        else if (arg == D3DTA_CURRENT)
          result.set(D3D9TextureStageStateFlag::UsesCurrent);
        else if (arg == D3DTA_TEMP)
          result.set(D3D9TextureStageStateFlag::UsesTemp);
      }
    }

    if (Premodulate && result.test(D3D9TextureStageStateFlag::UsesCurrent))
      result.set(D3D9TextureStageStateFlag::UsesTexture);

    return result;
  }


  void D3D9DeviceEx::UpdateFixedFunctionPS() {
    m_dirty.clr(D3D9DeviceDirtyFlag::FFPixelShader);

    bool dirty = false;

    uint32_t activeTextureStageCount = 0u;
    uint32_t preserveColorStageMask = 0u;

    for (uint32_t i = 0; i < caps::TextureStageCount; i++) {
      auto& data = m_state.textureStages[i];

      auto colorOp = D3DTEXTUREOP(data[DXVK_TSS_COLOROP]);
      auto alphaOp = D3DTEXTUREOP(data[DXVK_TSS_ALPHAOP]);

      if (colorOp == D3DTOP_DISABLE)
        break;

      if (!m_state.textures[i]) {
        uint32_t colorArgMask = GetTextureStageArgMask(colorOp);

        DWORD colorArg0 = ((colorArgMask & 0b001u) ? data[DXVK_TSS_COLORARG0] : D3DTA_CURRENT) & D3DTA_SELECTMASK;
        DWORD colorArg1 = ((colorArgMask & 0b010u) ? data[DXVK_TSS_COLORARG1] : D3DTA_CURRENT) & D3DTA_SELECTMASK;
        DWORD colorArg2 = ((colorArgMask & 0b100u) ? data[DXVK_TSS_COLORARG2] : D3DTA_CURRENT) & D3DTA_SELECTMASK;

        if (colorArg0 == D3DTA_TEXTURE || colorArg1 == D3DTA_TEXTURE || colorArg2 == D3DTA_TEXTURE)
          break;
      }

      if (colorOp == D3DTOP_BUMPENVMAP || colorOp == D3DTOP_BUMPENVMAPLUMINANCE)
        preserveColorStageMask |= 1u << i;

      // Dot product can be used as an alpha op, but consumes color. Might need
      // to preserve all previous color stages (DXVK 8d252af1).
      if (alphaOp == D3DTOP_DOTPRODUCT3)
        preserveColorStageMask |= (1u << i) - 1u;

      activeTextureStageCount += 1u;
    }

    bool hasColorRt = m_state.renderTargets[0u] && !m_state.renderTargets[0u]->IsNull();

    uint32_t currTextures = 0u;
    uint32_t tempTextures = 0u;
    uint32_t bumpTextures = 0u;

    bool premodulateColor = false;
    bool premodulateAlpha = false;

    for (uint32_t i = 0u; i < activeTextureStageCount; i++) {
      auto& data = m_state.textureStages[i];

      DWORD resultArg = data[DXVK_TSS_RESULTARG];
      bool resultIsTemp = resultArg == D3DTA_TEMP;

      D3DTEXTUREOP colorOp = D3DTEXTUREOP(data[DXVK_TSS_COLOROP]);
      D3DTEXTUREOP alphaOp = D3DTEXTUREOP(data[DXVK_TSS_ALPHAOP]);

      uint32_t colorArgMask = GetTextureStageArgMask(colorOp);
      uint32_t alphaArgMask = GetTextureStageArgMask(alphaOp);

      DWORD colorArg0 = (colorArgMask & 0b001u) ? data[DXVK_TSS_COLORARG0] : 0u;
      DWORD colorArg1 = (colorArgMask & 0b010u) ? data[DXVK_TSS_COLORARG1] : 0u;
      DWORD colorArg2 = (colorArgMask & 0b100u) ? data[DXVK_TSS_COLORARG2] : 0u;

      DWORD alphaArg0 = (alphaArgMask & 0b001u) ? data[DXVK_TSS_ALPHAARG0] : 0u;
      DWORD alphaArg1 = (alphaArgMask & 0b010u) ? data[DXVK_TSS_ALPHAARG1] : 0u;
      DWORD alphaArg2 = (alphaArgMask & 0b100u) ? data[DXVK_TSS_ALPHAARG2] : 0u;

      if (!i && resultIsTemp && colorOp != D3DTOP_DISABLE && alphaOp == D3DTOP_DISABLE) {
        alphaOp   = D3DTOP_SELECTARG1;
        alphaArg0 = 0u;
        alphaArg1 = D3DTA_DIFFUSE;
        alphaArg2 = 0u;
      }

      if (!hasColorRt && !(preserveColorStageMask & (1u << i))) {
        colorOp = D3DTOP_SELECTARG1;
        colorArg0 = 0u;
        colorArg1 = D3DTA_TFACTOR;
        colorArg2 = 0u;
      }

      if (i + 1u == activeTextureStageCount)
        resultArg = D3DTA_CURRENT;

      dirty |= m_specData.setTextureStage(i, colorOp, alphaOp, resultArg,
        colorArg0, colorArg1, colorArg2, alphaArg0, alphaArg1, alphaArg2);

      uint32_t stageTextures = std::exchange(bumpTextures, 0u);

      D3D9TextureStageStateFlags flags = {};
      flags.set(GetTextureStageStateFlags(colorOp, colorArg0, colorArg1, colorArg2, premodulateColor));
      flags.set(GetTextureStageStateFlags(alphaOp, alphaArg0, alphaArg1, alphaArg2, premodulateAlpha));

      if (flags.test(D3D9TextureStageStateFlag::UsesTexture))
        stageTextures |= 1u << i;
      if (flags.test(D3D9TextureStageStateFlag::UsesCurrent))
        stageTextures |= currTextures;
      if (flags.test(D3D9TextureStageStateFlag::UsesTemp))
        stageTextures |= tempTextures;

      auto& dstMask = resultIsTemp ? tempTextures : currTextures;

      if (colorOp == D3DTOP_BUMPENVMAP || colorOp == D3DTOP_BUMPENVMAPLUMINANCE) {
        bumpTextures = stageTextures;
        stageTextures |= dstMask;
      }

      dstMask = stageTextures;

      premodulateColor = colorOp == D3DTOP_PREMODULATE;
      premodulateAlpha = alphaOp == D3DTOP_PREMODULATE;
    }

    for (uint32_t i = activeTextureStageCount; i < caps::TextureStageCount; i++)
      dirty |= m_specData.disableTextureStage(i);

    if (dirty)
      m_dirty.set(D3D9DeviceDirtyFlag::SpecializationEntries);

    auto prevTextures = m_textureSlotTracking.ffpsTextures;

    if (prevTextures != currTextures) {
      m_textureSlotTracking.ffpsTextures = currTextures;

      UpdateActiveHazardsRT(prevTextures | currTextures);
      UpdateActiveHazardsDS(prevTextures | currTextures);
    }
  }


  bool D3D9DeviceEx::UseProgrammableVS() {
    return m_state.vertexShader != nullptr
      && m_state.vertexDecl != nullptr
      && !m_state.vertexDecl->TestFlag(D3D9VertexDeclFlag::HasPositionT);
  }


  bool D3D9DeviceEx::UseProgrammablePS() {
    return m_state.pixelShader != nullptr;
  }


  void D3D9DeviceEx::ApplyPrimitiveType(D3DPRIMITIVETYPE PrimType) {
    if (unlikely(PrimType == D3DPT_FORCE_DWORD))
      PrimType = D3DPT_POINTLIST;

    if (m_iaState.primitiveType != PrimType) {
      m_iaState.primitiveType = PrimType;

      EmitCs<CsFamily::Geometry>([
        cPrimType = PrimType
      ] (MtlContext* ctx) {
        auto iaState = DecodeInputAssemblyState(cPrimType);
        ctx->setPrimitiveTopology(iaState.topology);
      });
    }
  }


  void D3D9DeviceEx::ResolveZ() {
    ProfApi(rstore::Api::ResolveZ);
    D3D9Surface*           src = m_state.depthStencil.ptr();
    IDirect3DBaseTexture9* dst = m_state.textures[0];

    if (unlikely(!src || !dst))
      return;

    D3D9CommonTexture* srcTextureInfo = GetCommonTexture(src);
    D3D9CommonTexture* dstTextureInfo = GetCommonTexture(dst);

    // discardDepthAtPresent: a RESZ resolve reads the implicit depth-stencil
    if (unlikely(m_dsGuard.watching()) && src == m_autoDepthStencil.ptr())
      NoteDsUse(DsUse::Kind::Resz);

    if (unlikely(m_dbg.dumping))
      DebugEvent(str::format("RESZ ", DebugSurfaceDesc(srcTextureInfo), " -> ", DebugSurfaceDesc(dstTextureInfo)));

    const D3D9_COMMON_TEXTURE_DESC* srcDesc = srcTextureInfo->Desc();
    const D3D9_COMMON_TEXTURE_DESC* dstDesc = dstTextureInfo->Desc();

    uint32_t dstSampleCount;
    DecodeMultiSampleType(dstDesc->MultiSample, dstDesc->MultisampleQuality, &dstSampleCount);

    if (unlikely(dstSampleCount != 1u)) {
      Logger::warn("D3D9DeviceEx::ResolveZ: dstSampleCount != 1. Discarding.");
      return;
    }

    const D3D9_MTL_FORMAT_MAPPING srcFormatInfo = LookupFormat(srcDesc->Format);
    const D3D9_MTL_FORMAT_MAPPING dstFormatInfo = LookupFormat(dstDesc->Format);

    MtlSubresourceLayers dstSubresource =
      dstTextureInfo->GetSubresourceFromIndex(
        dstFormatInfo.Aspect, 0);

    MtlSubresourceLayers srcSubresource =
      srcTextureInfo->GetSubresourceFromIndex(
        srcFormatInfo.Aspect, src->GetSubresource());

    if ((dstSubresource.aspects & srcSubresource.aspects) != 0) {
      dstSubresource.aspects = dstSubresource.aspects & srcSubresource.aspects;
      srcSubresource.aspects = dstSubresource.aspects & srcSubresource.aspects;
    } else if (unlikely(dstSubresource.aspects != MtlAspectColor && srcSubresource.aspects != MtlAspectColor)) {
      Logger::err(str::format("D3D9DeviceEx::ResolveZ: Trying to blit from ",
        uint32_t(srcFormatInfo.FormatColor), " (aspect ", srcSubresource.aspects, ")", " to ",
        uint32_t(dstFormatInfo.FormatColor), " (aspect ", dstSubresource.aspects, ")"
      ));
      return;
    }

    const MtlSubresourceLayers dstSubresourceLayers = {
      dstSubresource.aspects,
      dstSubresource.mipLevel,
      dstSubresource.baseLayer, 1 };

    const MtlSubresourceLayers srcSubresourceLayers = {
      srcSubresource.aspects,
      srcSubresource.mipLevel,
      srcSubresource.baseLayer, 1 };

    uint32_t srcSampleCount;
    DecodeMultiSampleType(srcDesc->MultiSample, srcDesc->MultisampleQuality, &srcSampleCount);

    static bool s_reszLogged = false;
    if (unlikely(!s_reszLogged)) {
      s_reszLogged = true;
      Logger::warn(str::format("D3D9DeviceEx::ResolveZ: RESZ src=", srcDesc->Format, " samples=", srcSampleCount,
        " dst=", dstDesc->Format, (srcSampleCount == 1u ? " (copy)" : " (resolve)")));
    }

    if (srcSampleCount == 1u) {
      EmitCs<CsFamily::Resource>([
        cDstImage  = dstTextureInfo->GetImage(),
        cSrcImage  = srcTextureInfo->GetImage(),
        cDstLayers = dstSubresourceLayers,
        cSrcLayers = srcSubresourceLayers
      ] (MtlContext* ctx) {
        ctx->copyTexture(
          cDstImage, cDstLayers, MtlOrigin { 0, 0, 0 },
          cSrcImage, cSrcLayers, MtlOrigin { 0, 0, 0 },
          cDstImage->mipLevelExtent(cDstLayers.mipLevel));
      });
    } else if (MtlPfvImages::resolveViaImage(m_dxvkDevice->deviceInfo().pfvImages, true)
            && ResolveZViaImage(srcTextureInfo, dstTextureInfo, srcSubresourceLayers, dstSubresourceLayers)) {
      // resolved into the source's resolve image (no lossless compression) and copied
    } else {
      EmitCs<CsFamily::Resource>([
        cDstImage  = dstTextureInfo->GetImage(),
        cSrcImage  = srcTextureInfo->GetImage(),
        cDstSubres = dstSubresourceLayers,
        cSrcSubres = srcSubresourceLayers
      ] (MtlContext* ctx) {
        MtlResolveRegion region;
        region.srcSubresource = cSrcSubres;
        region.srcOffset      = MtlOrigin { 0, 0, 0 };
        region.dstSubresource = cDstSubres;
        region.dstOffset      = MtlOrigin { 0, 0, 0 };
        region.extent         = cDstImage->mipLevelExtent(cDstSubres.mipLevel);

        ctx->resolveTexture(cDstImage, cSrcImage, region, cSrcImage->info().format,
          MtlResolveMode::SampleZero, MtlResolveMode::SampleZero);
      });
    }

    dstTextureInfo->MarkAllNeedReadback();
    MarkTextureWritten(dstTextureInfo);
  }


  bool D3D9DeviceEx::ResolveZViaImage(
          D3D9CommonTexture*       pSrc,
          D3D9CommonTexture*       pDst,
    const MtlSubresourceLayers&    SrcSubresource,
    const MtlSubresourceLayers&    DstSubresource) {
    // Only what the direct resolve would write (MtlContextImpl::resolveDepthStencil): the same
    // format, a single-sampled destination with render-target usage, at least the source's size;
    // the source's whole area into its (0,0). Anything else goes to the direct resolve, which
    // skips it as before, so no mode writes a texture another mode leaves alone.
    const Rc<MtlTexture>& srcImage = pSrc->GetImage();
    const Rc<MtlTexture>& dstImage = pDst->GetImage();
    if (srcImage == nullptr || dstImage == nullptr || dstImage->info().sampleCount != 1u
     || !(dstImage->info().usage & MtlTextureUsageRenderTarget)
     || srcImage->info().format != dstImage->info().format)
      return false;
    const MtlExtent3D srcExtent = srcImage->mipLevelExtent(SrcSubresource.mipLevel);
    const MtlExtent3D dstExtent = dstImage->mipLevelExtent(DstSubresource.mipLevel);
    if (dstExtent.width < srcExtent.width || dstExtent.height < srcExtent.height)
      return false;
    Rc<MtlTexture> resolved = pSrc->GetResolveImage();
    if (resolved == nullptr)
      return false;

    MtlResolveRegion whole;
    whole.srcSubresource = SrcSubresource;
    whole.srcOffset      = MtlOrigin { 0, 0, 0 };
    whole.dstSubresource = SrcSubresource;
    whole.dstOffset      = MtlOrigin { 0, 0, 0 };
    whole.extent         = MtlSize { srcExtent.width, srcExtent.height, 1u };

    EmitCs<CsFamily::Resource>([
      cDstImage  = dstImage,
      cResolved  = std::move(resolved),
      cSrcImage  = srcImage,
      cDstSubres = DstSubresource,
      cWhole     = whole
    ] (MtlContext* ctx) {
      ctx->resolveTexture(cResolved, cSrcImage, cWhole, cSrcImage->info().format,
        MtlResolveMode::SampleZero, MtlResolveMode::SampleZero);
      ctx->copyTexture(
        cDstImage, cDstSubres, MtlOrigin { 0, 0, 0 },
        cResolved, cWhole.srcSubresource, MtlOrigin { 0, 0, 0 },
        cWhole.extent);
    });
    return true;
  }


  void D3D9DeviceEx::TransformImage(
          D3D9CommonTexture*       pResource,
    const MtlSubresourceRange*     pSubresources) {
    EmitCs<CsFamily::Resource>([
      cImage        = pResource->GetImage(),
      cSubresources = *pSubresources
    ] (MtlContext* ctx) {
      ctx->transformImage(cImage, cSubresources, MtlScopeTextures);
    });
  }


  void D3D9DeviceEx::ResetState(D3DPRESENT_PARAMETERS* pPresentationParameters) {
    SetDepthStencilSurface(nullptr);

    for (uint32_t i = 0; i < caps::MaxSimultaneousRenderTargets; i++)
      SetRenderTargetInternal(i, nullptr);

    auto& rs = m_state.renderStates;

    rs[D3DRS_SEPARATEALPHABLENDENABLE] = FALSE;
    rs[D3DRS_ALPHABLENDENABLE]         = FALSE;
    rs[D3DRS_BLENDOP]                  = D3DBLENDOP_ADD;
    rs[D3DRS_BLENDOPALPHA]             = D3DBLENDOP_ADD;
    rs[D3DRS_DESTBLEND]                = D3DBLEND_ZERO;
    rs[D3DRS_DESTBLENDALPHA]           = D3DBLEND_ZERO;
    rs[D3DRS_COLORWRITEENABLE]         = 0x0000000f;
    rs[D3DRS_COLORWRITEENABLE1]        = 0x0000000f;
    rs[D3DRS_COLORWRITEENABLE2]        = 0x0000000f;
    rs[D3DRS_COLORWRITEENABLE3]        = 0x0000000f;
    rs[D3DRS_SRCBLEND]                 = D3DBLEND_ONE;
    rs[D3DRS_SRCBLENDALPHA]            = D3DBLEND_ONE;
    BindBlendState();

    rs[D3DRS_BLENDFACTOR]              = 0xffffffff;
    BindBlendFactor();

    rs[D3DRS_ZENABLE]                  = pPresentationParameters->EnableAutoDepthStencil
                                       ? D3DZB_TRUE
                                       : D3DZB_FALSE;
    rs[D3DRS_ZFUNC]                    = D3DCMP_LESSEQUAL;
    rs[D3DRS_TWOSIDEDSTENCILMODE]      = FALSE;
    rs[D3DRS_ZWRITEENABLE]             = TRUE;
    rs[D3DRS_STENCILENABLE]            = FALSE;
    rs[D3DRS_STENCILFAIL]              = D3DSTENCILOP_KEEP;
    rs[D3DRS_STENCILZFAIL]             = D3DSTENCILOP_KEEP;
    rs[D3DRS_STENCILPASS]              = D3DSTENCILOP_KEEP;
    rs[D3DRS_STENCILFUNC]              = D3DCMP_ALWAYS;
    rs[D3DRS_CCW_STENCILFAIL]          = D3DSTENCILOP_KEEP;
    rs[D3DRS_CCW_STENCILZFAIL]         = D3DSTENCILOP_KEEP;
    rs[D3DRS_CCW_STENCILPASS]          = D3DSTENCILOP_KEEP;
    rs[D3DRS_CCW_STENCILFUNC]          = D3DCMP_ALWAYS;
    rs[D3DRS_STENCILMASK]              = 0xFFFFFFFF;
    rs[D3DRS_STENCILWRITEMASK]         = 0xFFFFFFFF;
    BindDepthStencilState();

    rs[D3DRS_STENCILREF] = 0;
    BindDepthStencilReference();

    rs[D3DRS_FILLMODE]            = D3DFILL_SOLID;
    rs[D3DRS_CULLMODE]            = D3DCULL_CCW;
    rs[D3DRS_DEPTHBIAS]           = bit::cast<DWORD>(0.0f);
    rs[D3DRS_SLOPESCALEDEPTHBIAS] = bit::cast<DWORD>(0.0f);
    BindRasterizerState();
    BindDepthBias();

    rs[D3DRS_SCISSORTESTENABLE]   = FALSE;

    rs[D3DRS_ALPHATESTENABLE]     = FALSE;
    rs[D3DRS_ALPHAFUNC]           = D3DCMP_ALWAYS;
    BindAlphaTestState();
    rs[D3DRS_ALPHAREF]            = 0;
    m_pushData.shared.alphaRef    = rs[D3DRS_ALPHAREF];

    rs[D3DRS_MULTISAMPLEMASK]     = 0xffffffff;
    BindMultiSampleState();

    rs[D3DRS_TEXTUREFACTOR]       = 0xffffffff;
    m_pushData.ffps.textureFactor = rs[D3DRS_TEXTUREFACTOR];

    rs[D3DRS_DIFFUSEMATERIALSOURCE]  = D3DMCS_COLOR1;
    rs[D3DRS_SPECULARMATERIALSOURCE] = D3DMCS_COLOR2;
    rs[D3DRS_AMBIENTMATERIALSOURCE]  = D3DMCS_MATERIAL;
    rs[D3DRS_EMISSIVEMATERIALSOURCE] = D3DMCS_MATERIAL;
    rs[D3DRS_LIGHTING]               = TRUE;
    rs[D3DRS_COLORVERTEX]            = TRUE;
    rs[D3DRS_LOCALVIEWER]            = TRUE;
    rs[D3DRS_RANGEFOGENABLE]         = FALSE;
    rs[D3DRS_NORMALIZENORMALS]       = FALSE;
    m_dirty.set(D3D9DeviceDirtyFlag::FFVertexData);

    rs[D3DRS_SPECULARENABLE] = FALSE;

    rs[D3DRS_AMBIENT]                = 0;
    m_dirty.set(D3D9DeviceDirtyFlag::FFVertexData);

    rs[D3DRS_FOGENABLE]                  = FALSE;
    rs[D3DRS_FOGCOLOR]                   = 0;
    rs[D3DRS_FOGTABLEMODE]               = D3DFOG_NONE;
    rs[D3DRS_FOGSTART]                   = bit::cast<DWORD>(0.0f);
    rs[D3DRS_FOGEND]                     = bit::cast<DWORD>(1.0f);
    rs[D3DRS_FOGDENSITY]                 = bit::cast<DWORD>(1.0f);
    rs[D3DRS_FOGVERTEXMODE]              = D3DFOG_NONE;
    m_dirty.set(D3D9DeviceDirtyFlag::Fog);

    rs[D3DRS_CLIPPLANEENABLE] = 0;
    m_dirty.set(D3D9DeviceDirtyFlag::ClipPlanes);

    const float maxPointSize = m_dxvkDevice->deviceInfo().maxPointSize;

    rs[D3DRS_POINTSPRITEENABLE]          = FALSE;
    rs[D3DRS_POINTSCALEENABLE]           = FALSE;
    rs[D3DRS_POINTSCALE_A]               = bit::cast<DWORD>(1.0f);
    rs[D3DRS_POINTSCALE_B]               = bit::cast<DWORD>(0.0f);
    rs[D3DRS_POINTSCALE_C]               = bit::cast<DWORD>(0.0f);
    rs[D3DRS_POINTSIZE]                  = bit::cast<DWORD>(1.0f);
    rs[D3DRS_POINTSIZE_MIN]              = m_isD3D8Compatible ? bit::cast<DWORD>(0.0f) : bit::cast<DWORD>(1.0f);
    rs[D3DRS_POINTSIZE_MAX]              = bit::cast<DWORD>(maxPointSize);
    m_pushData.vs.pointSize = EncodePointSize(rs[D3DRS_POINTSIZE]);
    m_pushData.vs.pointSizeMin = EncodePointSize(rs[D3DRS_POINTSIZE_MIN]);
    m_pushData.vs.pointSizeMax = EncodePointSize(rs[D3DRS_POINTSIZE_MAX]);
    m_dirty.set(D3D9DeviceDirtyFlag::PointScale);
    UpdatePointMode(false);

    rs[D3DRS_SRGBWRITEENABLE]            = 0;

    rs[D3DRS_SHADEMODE]                  = D3DSHADE_GOURAUD;

    rs[D3DRS_VERTEXBLEND]                = D3DVBF_DISABLE;
    rs[D3DRS_INDEXEDVERTEXBLENDENABLE]   = FALSE;
    rs[D3DRS_TWEENFACTOR]                = bit::cast<DWORD>(0.0f);
    m_dirty.set(D3D9DeviceDirtyFlag::FFVertexBlend);

    rs[D3DRS_LASTPIXEL]                  = TRUE;
    rs[D3DRS_DITHERENABLE]               = FALSE;
    rs[D3DRS_WRAP0]                      = 0;
    rs[D3DRS_WRAP1]                      = 0;
    rs[D3DRS_WRAP2]                      = 0;
    rs[D3DRS_WRAP3]                      = 0;
    rs[D3DRS_WRAP4]                      = 0;
    rs[D3DRS_WRAP5]                      = 0;
    rs[D3DRS_WRAP6]                      = 0;
    rs[D3DRS_WRAP7]                      = 0;
    rs[D3DRS_CLIPPING]                   = TRUE;
    rs[D3DRS_MULTISAMPLEANTIALIAS]       = TRUE;
    rs[D3DRS_PATCHEDGESTYLE]             = D3DPATCHEDGE_DISCRETE;
    rs[D3DRS_DEBUGMONITORTOKEN]          = D3DDMT_ENABLE;
    rs[D3DRS_POSITIONDEGREE]             = D3DDEGREE_CUBIC;
    rs[D3DRS_NORMALDEGREE]               = D3DDEGREE_LINEAR;
    rs[D3DRS_ANTIALIASEDLINEENABLE]      = FALSE;
    rs[D3DRS_MINTESSELLATIONLEVEL]       = bit::cast<DWORD>(1.0f);
    rs[D3DRS_MAXTESSELLATIONLEVEL]       = bit::cast<DWORD>(1.0f);
    rs[D3DRS_ADAPTIVETESS_X]             = bit::cast<DWORD>(0.0f);
    rs[D3DRS_ADAPTIVETESS_Y]             = bit::cast<DWORD>(0.0f);
    rs[D3DRS_ADAPTIVETESS_Z]             = bit::cast<DWORD>(1.0f);
    rs[D3DRS_ADAPTIVETESS_W]             = bit::cast<DWORD>(0.0f);
    rs[D3DRS_ENABLEADAPTIVETESSELLATION] = FALSE;
    rs[D3DRS_WRAP8]                      = 0;
    rs[D3DRS_WRAP9]                      = 0;
    rs[D3DRS_WRAP10]                     = 0;
    rs[D3DRS_WRAP11]                     = 0;
    rs[D3DRS_WRAP12]                     = 0;
    rs[D3DRS_WRAP13]                     = 0;
    rs[D3DRS_WRAP14]                     = 0;
    rs[D3DRS_WRAP15]                     = 0;

    for (uint32_t i = 0; i < caps::TextureStageCount; i++) {
      auto& stage = m_state.textureStages[i];

      stage[DXVK_TSS_COLOROP]               = i == 0 ? D3DTOP_MODULATE : D3DTOP_DISABLE;
      stage[DXVK_TSS_COLORARG1]             = D3DTA_TEXTURE;
      stage[DXVK_TSS_COLORARG2]             = D3DTA_CURRENT;
      stage[DXVK_TSS_ALPHAOP]               = i == 0 ? D3DTOP_SELECTARG1 : D3DTOP_DISABLE;
      stage[DXVK_TSS_ALPHAARG1]             = D3DTA_TEXTURE;
      stage[DXVK_TSS_ALPHAARG2]             = D3DTA_CURRENT;
      stage[DXVK_TSS_BUMPENVMAT00]          = bit::cast<DWORD>(0.0f);
      stage[DXVK_TSS_BUMPENVMAT01]          = bit::cast<DWORD>(0.0f);
      stage[DXVK_TSS_BUMPENVMAT10]          = bit::cast<DWORD>(0.0f);
      stage[DXVK_TSS_BUMPENVMAT11]          = bit::cast<DWORD>(0.0f);
      stage[DXVK_TSS_TEXCOORDINDEX]         = i;
      stage[DXVK_TSS_BUMPENVLSCALE]         = bit::cast<DWORD>(0.0f);
      stage[DXVK_TSS_BUMPENVLOFFSET]        = bit::cast<DWORD>(0.0f);
      stage[DXVK_TSS_TEXTURETRANSFORMFLAGS] = D3DTTFF_DISABLE;
      stage[DXVK_TSS_COLORARG0]             = D3DTA_CURRENT;
      stage[DXVK_TSS_ALPHAARG0]             = D3DTA_CURRENT;
      stage[DXVK_TSS_RESULTARG]             = D3DTA_CURRENT;
      stage[DXVK_TSS_CONSTANT]              = 0x00000000;
    }

    m_textureSlotTracking.projected = 0;

    m_dirty.set(D3D9DeviceDirtyFlag::SharedPixelShaderData);
    m_dirty.set(D3D9DeviceDirtyFlag::FFPixelShader);

    for (uint32_t i = 0; i < caps::MaxStreams; i++)
      m_state.streamFreq[i] = 1;

    for (uint32_t i = 0; i < m_state.textures->size(); i++) {
      SetStateTexture(i, nullptr);
    }

    EmitCs<CsFamily::Texture>([
      cSize = m_state.textures->size()
    ] (MtlContext* ctx) {
      for (uint32_t i = 0; i < cSize; i++) {
        if (i == caps::MaxTexturesPS)
          continue;

        auto [stage, slot] = D3D9ShaderResourceMapping::getTextureSlotInfo(i);
        ctx->bindTexture(stage, slot, nullptr);
      }
    });

    m_textureSlotTracking.textureDirty = 0;
    m_textureSlotTracking.depth = 0;

    auto& ss = m_state.samplerStates.get();
    for (uint32_t i = 0; i < ss.size(); i++) {
      auto& state = ss[i];
      state[D3DSAMP_ADDRESSU]      = D3DTADDRESS_WRAP;
      state[D3DSAMP_ADDRESSV]      = D3DTADDRESS_WRAP;
      state[D3DSAMP_ADDRESSW]      = D3DTADDRESS_WRAP;
      state[D3DSAMP_BORDERCOLOR]   = 0x00000000;
      state[D3DSAMP_MAGFILTER]     = D3DTEXF_POINT;
      state[D3DSAMP_MINFILTER]     = D3DTEXF_POINT;
      state[D3DSAMP_MIPFILTER]     = D3DTEXF_NONE;
      state[D3DSAMP_MIPMAPLODBIAS] = bit::cast<DWORD>(0.0f);
      state[D3DSAMP_MAXMIPLEVEL]   = 0;
      state[D3DSAMP_MAXANISOTROPY] = 1;
      state[D3DSAMP_SRGBTEXTURE]   = 0;
      state[D3DSAMP_ELEMENTINDEX]  = 0;
      state[D3DSAMP_DMAPOFFSET]    = 0;

      if (i != caps::MaxTexturesPS)
        BindSampler(i);
    }

    m_textureSlotTracking.samplerStateDirty = 0;

    for (uint32_t i = 0; i < caps::MaxClipPlanes; i++) {
      float plane[4] = { 0, 0, 0, 0 };
      SetClipPlane(i, plane);
    }

    m_dirty.set(D3D9DeviceDirtyFlag::InputLayout);

    UpdateAnyColorWrites<0>();
    UpdateAnyColorWrites<1>();
    UpdateAnyColorWrites<2>();
    UpdateAnyColorWrites<3>();

    SetIndices(nullptr);
    for (uint32_t i = 0; i < caps::MaxStreams; i++) {
      SetStreamSource(i, nullptr, 0, 0);
    }

    if (m_isD3D8Compatible)
      m_state.nPatchSegments = 1.0f;

    m_alphaTestEnabled = false;
    m_atocEnabled      = false;
    m_nvdbEnabled      = false;

    m_dirty.set(D3D9DeviceDirtyFlag::PushDataShared,
                D3D9DeviceDirtyFlag::PushDataVs,
                D3D9DeviceDirtyFlag::PushDataFfvs,
                D3D9DeviceDirtyFlag::PushDataFfps);

    // Only rewritten vertex shaders declare the depth-bias push block
    // (D9MT_DEPTH_BIAS_VS=1): off, nothing reads it and it's never uploaded.
    if (D3D9DepthBiasVsEnabled())
      m_dirty.set(D3D9DeviceDirtyFlag::PushDataVsDepthBias);
  }


  HRESULT D3D9DeviceEx::ResetSwapChain(D3DPRESENT_PARAMETERS* pPresentationParameters, D3DDISPLAYMODEEX* pFullscreenDisplayMode) {
    fatal::breadcrumb("ResetSwapChain");
    D3D9Format backBufferFmt = EnumerateFormat(pPresentationParameters->BackBufferFormat);
    bool unlockedFormats = m_parent->HasFormatsUnlocked();

    Logger::info(str::format(
      "D3D9DeviceEx::ResetSwapChain:\n",
      "  Requested Presentation Parameters\n",
      "    - Width:              ", pPresentationParameters->BackBufferWidth, "\n",
      "    - Height:             ", pPresentationParameters->BackBufferHeight, "\n",
      "    - Format:             ", backBufferFmt, "\n"
      "    - Auto Depth Stencil: ", pPresentationParameters->EnableAutoDepthStencil ? "true" : "false", "\n",
      "                ^ Format: ", EnumerateFormat(pPresentationParameters->AutoDepthStencilFormat), "\n",
      "    - Windowed:           ", pPresentationParameters->Windowed ? "true" : "false", "\n",
      "    - Swap effect:        ", pPresentationParameters->SwapEffect, "\n"));

    if (likely(m_deviceType != D3DDEVTYPE_NULLREF) &&
        unlikely(!pPresentationParameters->Windowed &&
                 (pPresentationParameters->BackBufferWidth  == 0
               || pPresentationParameters->BackBufferHeight == 0))) {
      return D3DERR_INVALIDCALL;
    }

    if (backBufferFmt != D3D9Format::Unknown && !unlockedFormats) {
      if (!IsSupportedBackBufferFormat(backBufferFmt)) {
        Logger::err(str::format("D3D9DeviceEx::ResetSwapChain: Unsupported backbuffer format: ",
          EnumerateFormat(pPresentationParameters->BackBufferFormat)));
        return D3DERR_INVALIDCALL;
      }
    }

    if (m_implicitSwapchain != nullptr) {
      HRESULT hr = m_implicitSwapchain->Reset(pPresentationParameters, pFullscreenDisplayMode);
      if (FAILED(hr))
        return hr;
    }
    else {
      m_implicitSwapchain = new D3D9SwapChainEx(this, pPresentationParameters, pFullscreenDisplayMode, true);
      m_mostRecentlyUsedSwapchain = m_implicitSwapchain.ptr();
    }

    m_dsGuard.reset();   // a reset: count the windows again (also when it keeps no implicit depth-stencil)
    if (pPresentationParameters->EnableAutoDepthStencil) {
      D3D9_COMMON_TEXTURE_DESC desc;
      desc.Width              = pPresentationParameters->BackBufferWidth;
      desc.Height             = pPresentationParameters->BackBufferHeight;
      desc.Depth              = 1;
      desc.ArraySize          = 1;
      desc.MipLevels          = 1;
      desc.Usage              = D3DUSAGE_DEPTHSTENCIL;
      desc.Format             = EnumerateFormat(pPresentationParameters->AutoDepthStencilFormat);
      desc.Pool               = D3DPOOL_DEFAULT;
      desc.Discard            = (pPresentationParameters->Flags & D3DPRESENTFLAG_DISCARD_DEPTHSTENCIL) != 0;
      desc.MultiSample        = pPresentationParameters->MultiSampleType;
      desc.MultisampleQuality = pPresentationParameters->MultiSampleQuality;
      desc.IsBackBuffer       = FALSE;
      desc.IsAttachmentOnly   = TRUE;
      desc.IsLockable         = IsLockableDepthStencilFormat(desc.Format);

      if (FAILED(D3D9CommonTexture::NormalizeTextureProperties(this, D3DRTYPE_SURFACE, &desc)))
        return D3DERR_NOTAVAILABLE;

      m_autoDepthStencil = new D3D9Surface(this, &desc, IsExtended(), nullptr, nullptr);
      m_initializer->InitTexture(m_autoDepthStencil->GetCommonTexture());
      SetDepthStencilSurface(m_autoDepthStencil.ptr());
      m_losableResourceCounter++;
    } else {
      // no implicit depth-stencil after this reset: the old one is the app's surface now (as Reset's
      // non-Ex path drops it), so neither the flag's discard nor discardDepthAtPresent applies to it
      m_autoDepthStencil = nullptr;
    }

    if (unlikely(m_d3d9Options.sceneScale))
      ResetSceneScale();

    if (!IsExtended()) {
      SetRenderTarget(0, m_implicitSwapchain->GetBackBuffer(0));
    } else {
      const float MinZ = m_state.viewport.MinZ;
      const float MaxZ = m_state.viewport.MaxZ;

      SetRenderTarget(0, m_implicitSwapchain->GetBackBuffer(0));

      m_state.viewport.MinZ = MinZ;
      m_state.viewport.MaxZ = MaxZ;
    }

    BindViewportAndScissor();

    return D3D_OK;
  }


  HRESULT D3D9DeviceEx::InitialReset(D3DPRESENT_PARAMETERS* pPresentationParameters, D3DDISPLAYMODEEX* pFullscreenDisplayMode) {
    ResetState(pPresentationParameters);

    HRESULT hr = ResetSwapChain(pPresentationParameters, pFullscreenDisplayMode);
    if (FAILED(hr))
      return hr;

    ExecuteFlush(stats::FlushOrigin::Other, false);
    SynchronizeCsThread(DxvkCsThread::SynchronizeAll);

    // D9MT_RT_SAMPLE (util_rt_sample.h): a sampler of this thread, the render thread. Here, the
    // last step of a creation that succeeds: a device whose creation fails is never released, so
    // it must not leave one running. Unset: one environment read, nothing else
    m_rtSample = rtsample::startFromEnv([] (const char* line) { Logger::warn(line); });
    return D3D_OK;
  }


  void D3D9DeviceEx::TrackDirectBufferUses(bool Indexed) {
    const uint32_t vbMask = m_vbSlotTracking.directTracked;
    D3D9CommonBuffer* ibo = Indexed ? GetCommonBuffer(m_state.indices) : nullptr;
    const bool ibTracked = ibo != nullptr && ibo->TracksUses();

    if (likely(!vbMask && !ibTracked))
      return;

    // After the draw's emit: the current chunk holds it, so this is its number.
    const uint64_t seq = GetCurrentSequenceNumber();
    for (uint32_t i : bit::BitMask(vbMask)) {
      D3D9CommonBuffer* vbo = GetCommonBuffer(m_state.vertexBuffers[i].vertexBuffer);
      if (vbo != nullptr && vbo->TracksUses())
        vbo->Tracker().onUse(seq);
    }

    if (ibTracked)
      ibo->Tracker().onUse(seq);
  }


  void D3D9DeviceEx::TrackBufferMappingBufferSequenceNumber(
        D3D9CommonBuffer* pResource) {
    uint64_t sequenceNumber = GetCurrentSequenceNumber();
    pResource->TrackMappingBufferSequenceNumber(sequenceNumber);
  }


  void D3D9DeviceEx::TrackTextureMappingBufferSequenceNumber(
      D3D9CommonTexture* pResource,
      UINT Subresource) {
    uint64_t sequenceNumber = GetCurrentSequenceNumber();
    pResource->TrackMappingBufferSequenceNumber(Subresource, sequenceNumber);
  }


  uint64_t D3D9DeviceEx::GetCurrentSequenceNumber() {
    return m_csChunk->empty() ? m_csSeqNum : m_csSeqNum + 1;
  }


  void* D3D9DeviceEx::MapTexture(D3D9CommonTexture* pTexture, UINT Subresource) {
    void *ptr = pTexture->GetData(Subresource);

#ifdef DXVK_USE_UNMAPPABLE_MEMORY
    if (likely(pTexture->GetMapMode() == D3D9_COMMON_TEXTURE_MAP_MODE_UNMAPPABLE)) {
      m_mappedTextures.insert(pTexture);
    }
#endif

    return ptr;
  }


  void D3D9DeviceEx::TouchMappedTexture(D3D9CommonTexture* pTexture) {
#ifdef DXVK_USE_UNMAPPABLE_MEMORY
    if (pTexture->GetMapMode() != D3D9_COMMON_TEXTURE_MAP_MODE_UNMAPPABLE)
      return;

    D3D9DeviceLock lock = LockDevice();
    m_mappedTextures.touch(pTexture);
#endif
  }


  void D3D9DeviceEx::RemoveMappedTexture(D3D9CommonTexture* pTexture) {
#ifdef DXVK_USE_UNMAPPABLE_MEMORY
    if (pTexture->GetMapMode() != D3D9_COMMON_TEXTURE_MAP_MODE_UNMAPPABLE)
      return;

    D3D9DeviceLock lock = LockDevice();
    m_mappedTextures.remove(pTexture);
#endif
  }


  void D3D9DeviceEx::UnmapTextures() {

#ifdef DXVK_USE_UNMAPPABLE_MEMORY
    uint32_t mappedMemory = m_memoryAllocator.getStats().memoryMapped;

    if (likely(mappedMemory < uint32_t(m_d3d9Options.textureMemory)))
      return;

    uint32_t threshold = (m_d3d9Options.textureMemory / 4) * 3;

    auto iter = m_mappedTextures.leastRecentlyUsedIter();
    while (m_memoryAllocator.getStats().memoryMapped >= threshold && iter != m_mappedTextures.leastRecentlyUsedEndIter()) {
      if (unlikely((*iter)->IsAnySubresourceLocked() != 0)) {
        iter++;
        continue;
      }
      (*iter)->UnmapData();

      iter = m_mappedTextures.remove(iter);
    }
#endif
  }


  void D3D9DeviceEx::NotifyFullscreen(HWND window, bool fullscreen) {
    D3D9DeviceLock lock = LockDevice();

    if (fullscreen) {
      if (unlikely(window != m_fullscreenWindow && m_fullscreenWindow != NULL)) {
        Logger::warn("Multiple fullscreen windows detected.");
      }
      m_fullscreenWindow = window;
    } else {
      if (unlikely(m_fullscreenWindow != window)) {
        Logger::warn("Window was not fullscreen in the first place.");
      } else {
        m_fullscreenWindow = 0;
      }
    }
  }


  void D3D9DeviceEx::NotifyWindowActivated(HWND window, bool activated) {
    D3D9DeviceLock lock = LockDevice();

    if (likely(!m_d3d9Options.deviceLossOnFocusLoss || IsExtended()))
      return;

    if (activated && m_deviceLostState == D3D9DeviceLostState::Lost) {
      Logger::info("Device not reset");
      m_deviceLostState = D3D9DeviceLostState::NotReset;
    } else if (!activated && m_deviceLostState != D3D9DeviceLostState::Lost && m_fullscreenWindow == window) {
      Logger::info("Device lost");
      m_deviceLostState = D3D9DeviceLostState::Lost;
      m_fullscreenWindow = NULL;
    }
  }


  bool D3D9DeviceEx::BindSpecConstants() {
    auto& buffer = GetConstantBuffer(CbvIndex::SpecData);
    auto specCbv = buffer.AllocTyped<D3D9SpecData>(1u);
    if (unlikely(specCbv == nullptr))
      return false;

    m_dirty.clr(D3D9DeviceDirtyFlag::SpecializationEntries);
    *specCbv = m_specData;
    if (unlikely(hitch::g_enabled))
      m_constCounts.noteSpecUpload(align(sizeof(D3D9SpecData), buffer.GetAlignment()));
    return true;
  }


  GpuFlushType D3D9DeviceEx::GetMaxFlushType() const {
    /* The app profile's flushCap (flushCapStrong; swtor: on): upstream's cap
     * on tiling GPUs. Weak hints (a full CS chunk, SetDepthStencilSurface, the DONOTWAIT poll, ...)
     * then no longer submit, except through GpuFlushTracker's estimated-cost escape
     * (docs/g1-early-commit.md §7). */
    if (m_d3d9Options.reproducibleCommandStream)
      return GpuFlushType::ExplicitFlush;
    else if (m_d3d9Options.flushCapStrong)
      return GpuFlushType::ImplicitStrongHint;
    else
      return GpuFlushType::ImplicitWeakHint;
  }


  bool D3D9DeviceEx::ValidateSharedTexture(
    HANDLE                          handle,
    D3DRESOURCETYPE                 type,
    const D3D9_COMMON_TEXTURE_DESC& textureDesc) const {
    if (!(reinterpret_cast<uintptr_t>(handle) & 0xc0000000)) {
      Logger::warn(str::format("D3D9DeviceEx::ValidateSharedTexture: not a D3DKMT handle: ", handle));
      return false;
    }

    union d3dkmt_desc desc;

    D3DKMT_QUERYRESOURCEINFO query = { };
    query.hDevice = 0u ;
    query.hGlobalShare = reinterpret_cast<uintptr_t>(handle);
    query.pPrivateRuntimeData = &desc;
    query.PrivateRuntimeDataSize = sizeof(desc);

    if (D3DKMTQueryResourceInfo(&query)) {
      Logger::warn(str::format("D3D9DeviceEx::ValidateSharedTexture: Failed to query resource: ", handle));
    } else if (query.PrivateRuntimeDataSize < sizeof(desc.dxgi) || query.PrivateRuntimeDataSize > sizeof(desc)) {
      Logger::warn(str::format("D3D9DeviceEx::ValidateSharedTexture: Unexpected size: ", query.PrivateRuntimeDataSize));
    } else {
      D3DDDI_OPENALLOCATIONINFO2 alloc = { };
      D3DKMT_OPENRESOURCE open = { };
      open.hDevice = 0u ;
      open.hGlobalShare = reinterpret_cast<uintptr_t>(handle);
      open.NumAllocations = 1;
      open.pOpenAllocationInfo2 = &alloc;
      open.pPrivateRuntimeData = &desc;
      open.PrivateRuntimeDataSize = query.PrivateRuntimeDataSize;

      if (D3DKMTOpenResource2(&open)) {
        Logger::warn(str::format("D3D9DeviceEx::ValidateSharedTexture: Failed to open resource: ", handle));
      } else {
        D3DKMT_DESTROYALLOCATION destroy = { };
        destroy.hDevice = 0u ;
        destroy.hResource = open.hResource;
        D3DKMTDestroyAllocation(&destroy);

        if (desc.dxgi.size != sizeof(desc.d3d9) || desc.dxgi.version != 1) {
          Logger::warn(str::format("D3D9DeviceEx::ValidateSharedTexture: Invalid size: ",
                                   desc.dxgi.size, " or version: ", desc.dxgi.version));
          return false;
        }
        if (desc.d3d9.type != type) {
          Logger::warn(str::format("D3D9DeviceEx::ValidateSharedTexture: Invalid type: ", desc.d3d9.type));
          return false;
        }
        if (desc.d3d9.dxgi.width != textureDesc.Width || desc.d3d9.dxgi.height != textureDesc.Height) {
          Logger::warn(str::format("D3D9DeviceEx::ValidateSharedTexture: Invalid dimensions: ", desc.d3d9.dxgi.width, "x", desc.d3d9.dxgi.height));
          return false;
        }
        if (desc.d3d9.format != static_cast<D3DFORMAT>(textureDesc.Format)) {
          Logger::warn(str::format("D3D9DeviceEx::ValidateSharedTexture: Invalid format: ", desc.d3d9.format));
          return false;
        }
        if (textureDesc.Usage & ~desc.d3d9.usage) {
          Logger::warn(str::format("D3D9DeviceEx::ValidateSharedTexture: Invalid usage: ", desc.d3d9.usage));
          return false;
        }
        if (type == D3DRTYPE_TEXTURE && desc.d3d9.texture.levels != textureDesc.MipLevels) {
          Logger::warn(str::format("D3D9DeviceEx::ValidateSharedTexture: Invalid mip levels: ", desc.d3d9.texture.levels));
          return false;
        }

        Logger::debug(str::format("Found D3D9 desc: ", desc.d3d9.type));
        Logger::debug(str::format("  dxgi.width: ", desc.d3d9.dxgi.width));
        Logger::debug(str::format("  dxgi.height: ", desc.d3d9.dxgi.height));
        Logger::debug(str::format("  format: ", desc.d3d9.format));
        Logger::debug(str::format("  usage: ", desc.d3d9.usage));
        if (desc.d3d9.type == D3DRTYPE_TEXTURE) {
          Logger::debug(str::format("  texture.width: ", desc.d3d9.texture.width));
          Logger::debug(str::format("  texture.height: ", desc.d3d9.texture.height));
          Logger::debug(str::format("  texture.depth: ", desc.d3d9.texture.depth));
          Logger::debug(str::format("  texture.levels: ", desc.d3d9.texture.levels));
        } else if (desc.d3d9.type == D3DRTYPE_SURFACE) {
          Logger::debug(str::format("  surface.width: ", desc.d3d9.surface.width));
          Logger::debug(str::format("  surface.height: ", desc.d3d9.surface.height));
        }
        return true;
      }
    }

    return true;
  }


  bool D3D9DeviceEx::ValidateSharedBuffer(
      HANDLE                        handle,
      const dxvk::D3D9_BUFFER_DESC& bufferDesc) const {
    if (!(reinterpret_cast<uintptr_t>(handle) & 0xc0000000)) {
      Logger::warn(str::format("D3D9DeviceEx::ValidateSharedBuffer: not a D3DKMT handle: ", handle));
      return false;
    }

    union d3dkmt_desc desc;

    D3DKMT_QUERYRESOURCEINFO query = { };
    query.hDevice = 0u ;
    query.hGlobalShare = reinterpret_cast<uintptr_t>(handle);
    query.pPrivateRuntimeData = &desc;
    query.PrivateRuntimeDataSize = sizeof(desc);

    if (D3DKMTQueryResourceInfo(&query)) {
      Logger::warn(str::format("D3D9DeviceEx::ValidateSharedBuffer: Failed to query resource: ", handle));
    } else if (query.PrivateRuntimeDataSize < sizeof(desc.dxgi) || query.PrivateRuntimeDataSize > sizeof(desc)) {
      Logger::warn(str::format("D3D9DeviceEx::ValidateSharedBuffer: Unexpected size: ", query.PrivateRuntimeDataSize));
    } else {
      D3DDDI_OPENALLOCATIONINFO2 alloc = { };
      D3DKMT_OPENRESOURCE open = { };
      open.hDevice = 0u ;
      open.hGlobalShare = reinterpret_cast<uintptr_t>(handle);
      open.NumAllocations = 1;
      open.pOpenAllocationInfo2 = &alloc;
      open.pPrivateRuntimeData = &desc;
      open.PrivateRuntimeDataSize = query.PrivateRuntimeDataSize;

      if (D3DKMTOpenResource2(&open)) {
        Logger::warn(str::format("D3D9DeviceEx::ValidateSharedBuffer: Failed to open resource: ", handle));
      } else {
        D3DKMT_DESTROYALLOCATION destroy = { };
        destroy.hDevice = 0u ;
        destroy.hResource = open.hResource;
        D3DKMTDestroyAllocation(&destroy);

        if (desc.dxgi.size != sizeof(desc.d3d9) || desc.dxgi.version != 1) {
          Logger::warn(str::format("D3D9DeviceEx::ValidateSharedBuffer: Invalid size: ",
                                   desc.dxgi.size, " or version: ", desc.dxgi.version));
          return false;
        }
        if (desc.d3d9.type != bufferDesc.Type) {
          Logger::warn(str::format("D3D9DeviceEx::ValidateSharedBuffer: Invalid type: ", desc.d3d9.type));
          return false;
        }
        if (desc.d3d9.dxgi.width != bufferDesc.Size || desc.d3d9.buffer.width != bufferDesc.Size) {
          Logger::warn(str::format("D3D9DeviceEx::ValidateSharedBuffer: Invalid dimensions: ", desc.d3d9.dxgi.width, "x", desc.d3d9.dxgi.height));
          return false;
        }
        if (desc.d3d9.buffer.format != static_cast<UINT>(bufferDesc.Format)) {
          Logger::warn(str::format("D3D9DeviceEx::ValidateSharedBuffer: Invalid format: ", desc.d3d9.format));
          return false;
        }
        if (bufferDesc.Usage & ~desc.d3d9.usage) {
          Logger::warn(str::format("D3D9DeviceEx::ValidateSharedBuffer: Invalid usage: ", desc.d3d9.usage));
          return false;
        }

        Logger::debug(str::format("Found D3D9 desc: ", desc.d3d9.type));
        Logger::debug(str::format("  dxgi.width: ", desc.d3d9.buffer.width));
        Logger::debug(str::format("  format: ", desc.d3d9.buffer.format));
        Logger::debug(str::format("  usage: ", desc.d3d9.usage));
        return true;
      }
    }

    return true;
  }

}
