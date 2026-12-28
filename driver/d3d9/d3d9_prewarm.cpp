#include "d3d9_prewarm.h"

namespace dxvk {

  using statecache::PrewarmPhase;

  static_assert(uint32_t(PrewarmPhase::Open)      == D9MTPrewarmPhase_Open
             && uint32_t(PrewarmPhase::Running)   == D9MTPrewarmPhase_Running
             && uint32_t(PrewarmPhase::Done)      == D9MTPrewarmPhase_Done
             && uint32_t(PrewarmPhase::Cancelled) == D9MTPrewarmPhase_Cancelled);


  D3D9PrewarmControl::D3D9PrewarmControl(
          D3D9DeviceEx*         pDevice,
          Rc<MtlStateCache>     stateCache,
    const D9MTPrewarmInfo&      info)
  : m_device(pDevice), m_stateCache(std::move(stateCache)), m_info(info) {

  }


  HRESULT STDMETHODCALLTYPE D3D9PrewarmControl::QueryInterface(REFIID riid, void** ppvObject) {
    if (ppvObject == nullptr)
      return E_POINTER;

    if (riid == __uuidof(ID9MTPrewarmControl)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    return m_device->QueryInterface(riid, ppvObject);
  }


  HRESULT STDMETHODCALLTYPE D3D9PrewarmControl::GetInfo(D9MTPrewarmInfo* pInfo) {
    if (pInfo == nullptr)
      return D3DERR_INVALIDCALL;

    *pInfo = m_info;
    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9PrewarmControl::GetRequiredShaders(UINT* pCount, D9MTPrewarmShader* pShaders) {
    if (pCount == nullptr)
      return D3DERR_INVALIDCALL;

    const std::vector<statecache::ShaderRef> needed = m_stateCache->neededShaders();
    const UINT capacity = *pCount;
    *pCount = UINT(needed.size());

    if (pShaders == nullptr)
      return D3D_OK;

    if (capacity < needed.size())
      return D3DERR_MOREDATA;

    for (size_t i = 0u; i < needed.size(); i++) {
      static_assert(sizeof(pShaders[i].Sha1) == sizeof(needed[i].sha));
      pShaders[i].Stage = needed[i].stage;
      std::memcpy(pShaders[i].Sha1, needed[i].sha, sizeof(needed[i].sha));
    }

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9PrewarmControl::Seal() {
    m_stateCache->seal();
    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9PrewarmControl::Cancel() {
    m_stateCache->cancel();
    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9PrewarmControl::GetProgress(D9MTPrewarmProgress* pProgress) {
    if (pProgress == nullptr)
      return D3DERR_INVALIDCALL;

    const statecache::PrewarmProgress p = m_stateCache->progress();
    pProgress->Phase       = UINT(p.phase);
    pProgress->Total       = p.total;
    pProgress->Completed   = p.completed;
    pProgress->Failed      = p.failed;
    pProgress->Skipped     = p.skipped;
    pProgress->Unavailable = p.unavailable;
    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9PrewarmControl::Flush(DWORD* pFlushed) {
    if (pFlushed == nullptr)
      return D3DERR_INVALIDCALL;

    *pFlushed = 0u;

    const PrewarmPhase phase = m_stateCache->progress().phase;
    if (phase != PrewarmPhase::Done && phase != PrewarmPhase::Cancelled)
      return D3DERR_INVALIDCALL;

    const MtlCacheFlush flushed = m_stateCache->flush();
    if (flushed.psoArchive)
      *pFlushed |= D9MTPrewarmFlush_PsoArchive;
    if (flushed.airCache)
      *pFlushed |= D9MTPrewarmFlush_AirCache;

    return flushed.psoArchive && flushed.airCache ? S_OK : S_FALSE;
  }

}
