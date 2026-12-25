#include "d3d9_common_buffer.h"

#include <cstring>

#include "d3d9_device.h"
#include "d3d9_util.h"


namespace dxvk {

  // A GPU-only buffer has no CPU mapping.
  static bool HasBacking(const Rc<MtlBuffer>& buffer, bool cpuVisible) {
    return buffer != nullptr && buffer->handle
      && (!cpuVisible || buffer->mapPtr(0) != nullptr);
  }


  D3D9CommonBuffer::D3D9CommonBuffer(
          D3D9DeviceEx*      pDevice,
    const D3D9_BUFFER_DESC*  pDesc)
    : m_parent ( pDevice ), m_desc ( *pDesc ),
      m_mapMode(DetermineMapMode(pDevice->GetOptions())) {
    // Throwing here skips the destructor, which would take a DEFAULT buffer off the losable
    // counter it isn't on yet. The members release what was already created.
    const bool staged = m_mapMode == D3D9_COMMON_BUFFER_MAP_MODE_BUFFER;
    m_buffer = CreateBuffer();
    if (unlikely(!HasBacking(m_buffer, !staged)))
      throw D3D9BufferAllocationError(str::format("D3D9: No memory for a buffer of ", m_desc.Size, " bytes"));

    if (staged) {
      m_stagingBuffer = CreateStagingBuffer();
      if (unlikely(!HasBacking(m_stagingBuffer, true)))
        throw D3D9BufferAllocationError(str::format("D3D9: No memory for a staging buffer of ", m_desc.Size, " bytes"));
    }

    m_allocation = GetMapBuffer()->storage();

    if (m_desc.Pool != D3DPOOL_DEFAULT)
      m_dirtyRange = D3D9Range(0, m_desc.Size);

    const D3D9Options* options = m_parent->GetOptions();
    m_uploadAtDraw = options->forceDrawTimeBufferUpload;

    if (m_mapMode == D3D9_COMMON_BUFFER_MAP_MODE_DIRECT) {
      m_trackUses = options->trackDirectBufferUses;
      m_demotable = m_trackUses
        && options->writeOnlyDemoteLocks != 0u
        && (m_desc.Usage & (D3DUSAGE_WRITEONLY | D3DUSAGE_DYNAMIC)) == D3DUSAGE_WRITEONLY
        && !m_uploadAtDraw && !m_parent->CanOnlySWVP();
    }
  }


  void D3D9CommonBuffer::DemoteToBufferMode() {
    Rc<MtlBuffer> staging = CreateStagingBuffer();
    if (unlikely(staging == nullptr || staging->mapPtr(0) == nullptr || m_allocation == nullptr
              || m_allocation->mapPtr == nullptr)) {
      m_demotable = false;
      return;
    }

    // WRITEONLY memory may be write-combined: one slow read, once per buffer.
    // A later partial lock uploads only its range, so the rest must be current.
    std::memcpy(staging->mapPtr(0), m_allocation->mapPtr, m_desc.Size);

    m_stagingBuffer  = std::move(staging);
    m_realAllocation = std::move(m_allocation);
    m_allocation     = m_stagingBuffer->storage();
    m_mapMode        = D3D9_COMMON_BUFFER_MAP_MODE_BUFFER;
    m_demotable      = false;
    m_seq            = 0u;
    m_uploaded       = true;
    m_dirtyRange.Clear();
  }

  D3D9CommonBuffer::~D3D9CommonBuffer() {
    if (m_desc.Pool == D3DPOOL_DEFAULT)
      m_parent->DecrementLosableCounter();
  }


  HRESULT D3D9CommonBuffer::Lock(
          UINT   OffsetToLock,
          UINT   SizeToLock,
          void** ppbData,
          DWORD  Flags) {
    return m_parent->LockBuffer(
      this,
      OffsetToLock,
      SizeToLock,
      ppbData,
      Flags);
  }


  HRESULT D3D9CommonBuffer::Unlock() {
    return m_parent->UnlockBuffer(this);
  }


  HRESULT D3D9CommonBuffer::ValidateBufferProperties(const D3D9_BUFFER_DESC* pDesc, const bool IsExtended) {
    if (unlikely(pDesc->Size == 0))
      return D3DERR_INVALIDCALL;

    if (unlikely(pDesc->Pool == D3DPOOL_SCRATCH
             || (pDesc->Pool == D3DPOOL_MANAGED && (IsExtended ||
                                                    pDesc->Usage & D3DUSAGE_DYNAMIC))))
      return D3DERR_INVALIDCALL;

    if (unlikely((pDesc->Usage & D3DUSAGE_AUTOGENMIPMAP)
              || (pDesc->Usage & D3DUSAGE_DEPTHSTENCIL)
              || (pDesc->Usage & D3DUSAGE_RENDERTARGET)))
      return D3DERR_INVALIDCALL;

    return D3D_OK;
  }


  void D3D9CommonBuffer::PreLoad() {
    if (IsPoolManaged(m_desc.Pool)) {
      auto lock = m_parent->LockDevice();

      if (NeedsUpload())
        m_parent->FlushBuffer(this, stats::StagingUse::BufferPreload);
    }
  }


  D3D9_COMMON_BUFFER_MAP_MODE D3D9CommonBuffer::DetermineMapMode(const D3D9Options* options) const {
    if (m_desc.Pool != D3DPOOL_DEFAULT)
      return D3D9_COMMON_BUFFER_MAP_MODE_BUFFER;

    // Upstream DXVK: DEFAULT + DYNAMIC behaves like a directly mapped buffer even
    // while unlocked (CSGO draws from locked VBs). DEFAULT + WRITEONLY only does
    // while it is locked, which is awkward to model, so it is mapped directly too.
    // That also saves the full-size CPU staging copy BUFFER mode keeps per buffer.
    const DWORD directUsage = D3DUSAGE_DYNAMIC
      | (options->writeOnlyDirectMapping ? DWORD(D3DUSAGE_WRITEONLY) : 0u);
    if (!(m_desc.Usage & directUsage))
      return D3D9_COMMON_BUFFER_MAP_MODE_BUFFER;

    if (!options->allowDirectBufferMapping)
      return D3D9_COMMON_BUFFER_MAP_MODE_BUFFER;

    return D3D9_COMMON_BUFFER_MAP_MODE_DIRECT;
  }


  Rc<MtlBuffer> D3D9CommonBuffer::CreateBuffer() const {
    MtlBufferCreateInfo info;
    info.size      = m_desc.Size;
    info.usage     = MtlUsage::None;
    info.cpuAccess = MtlCpuAccess::None;
    info.requireHostMemory = true;

    if (m_desc.Type == D3DRTYPE_VERTEXBUFFER) {
      info.usage = info.usage | MtlUsage::VertexBuffer;
    }
    else if (m_desc.Type == D3DRTYPE_INDEXBUFFER) {
      info.usage = info.usage | MtlUsage::IndexBuffer;
    }

    if (m_mapMode == D3D9_COMMON_BUFFER_MAP_MODE_DIRECT) {
      info.cpuAccess = MtlCpuAccess::Write;
      info.category  = MtlMemCategory::VbIbDirect;

      if ((m_desc.Usage & D3DUSAGE_WRITEONLY) == 0
        || DoPerDrawUpload()
        || m_parent->CanOnlySWVP()
        || m_parent->GetOptions()->cachedWriteOnlyBuffers) {
        // Uncached memory must be avoided here: SWVP-capable devices may read this buffer back.
        info.cpuAccess = MtlCpuAccess::Read;
      }
    }
    else {
      info.cpuAccess = MtlCpuAccess::None;
      info.category  = MtlMemCategory::VbIbGpu;
    }

    return m_parent->GetDXVKDevice()->createBuffer(info);
  }


  Rc<MtlBuffer> D3D9CommonBuffer::CreateStagingBuffer() const {
    MtlBufferCreateInfo info;
    info.size      = m_desc.Size;
    info.usage     = MtlUsage::Staging;
    info.cpuAccess = MtlCpuAccess::Write;
    info.category  = MtlMemCategory::VbIbStaging;
    info.requireHostMemory = true;

    if (!(m_desc.Usage & D3DUSAGE_WRITEONLY))
      info.cpuAccess = MtlCpuAccess::Read;

    return m_parent->GetDXVKDevice()->createBuffer(info);
  }

}
