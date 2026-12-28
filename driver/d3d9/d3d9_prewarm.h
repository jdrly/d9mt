#pragma once

#include "d3d9_device.h"
#include "d3d9_prewarm_control.h"

namespace dxvk {

  /// Keeps the device alive.
  class D3D9PrewarmControl final : public ComObject<ID9MTPrewarmControl> {

  public:

    D3D9PrewarmControl(
            D3D9DeviceEx*         pDevice,
            Rc<MtlStateCache>     stateCache,
      const D9MTPrewarmInfo&      info);

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) final;
    HRESULT STDMETHODCALLTYPE GetInfo(D9MTPrewarmInfo* pInfo) final;
    HRESULT STDMETHODCALLTYPE GetRequiredShaders(UINT* pCount, D9MTPrewarmShader* pShaders) final;
    HRESULT STDMETHODCALLTYPE Seal() final;
    HRESULT STDMETHODCALLTYPE Cancel() final;
    HRESULT STDMETHODCALLTYPE GetProgress(D9MTPrewarmProgress* pProgress) final;
    HRESULT STDMETHODCALLTYPE Flush(DWORD* pFlushed) final;

  private:

    Com<D3D9DeviceEx>       m_device;
    Rc<MtlStateCache>       m_stateCache;
    const D9MTPrewarmInfo   m_info;

  };

}
