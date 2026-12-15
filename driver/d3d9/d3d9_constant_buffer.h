#pragma once

#include "../mtl/mtl_device.h"

#include "../util/util_math.h"

#include "d3d9_include.h"
#include "d3d9_shader.h"

namespace dxvk {

  class D3D9DeviceEx;

  class D3D9ConstantBuffer {
    static constexpr MtlDeviceSize ShaderConstSize = 1024ull << 10;
    static constexpr MtlDeviceSize MiscSize        = 1024ull << 10;
    // constUploadAlign16's alignment (DetermineAlignment)
    static constexpr MtlDeviceSize Align16         = 16ull;

    using Kind = D3D9ShaderResourceMapping::CbvIndex;
  public:

    struct StreamCommand {
      MtlDeviceSize offset = 0u;
      MtlDeviceSize size = 0u;
    };

    D3D9ConstantBuffer();

    D3D9ConstantBuffer(
            D3D9DeviceEx*         pDevice,
            Kind                  CbvType);

    ~D3D9ConstantBuffer();

    MtlDeviceSize GetAlignment() const {
      return m_align;
    }

    struct Reservation {
      Rc<MtlBuffer> buffer;
      Rc<MtlAllocation> slice;
      MtlDeviceSize offset;
      MtlDeviceSize size;
      bool initial;
      bool rename;

      void Bind(MtlContext* ctx);
    };

    bool UsesDma() const { return m_useDma; }

    Reservation ReserveVsConstants(MtlDeviceSize size);

    void* Alloc(MtlDeviceSize size);

    template<typename T>
    T* AllocTyped(size_t Count) {
      return reinterpret_cast<T*>(Alloc(Count * sizeof(T)));
    }

    void ResetStreamCommand() {
      m_streamCmd = nullptr;
    }

    // Allocations that didn't fit in the rest of the ring and renamed it (D9MT_PROFILE's upWrap=).
    // Written and read under the device lock.
    uint64_t GetWrapCount() const {
      return m_wraps;
    }

  private:

    D3D9DeviceEx*         m_device  = nullptr;

    Kind                  m_kind    = {};
    MtlDeviceSize         m_size    = 0ull;
    MtlUsage              m_usage   = MtlUsage::None;
    MtlStageMask          m_stages  = 0u;
    MtlDeviceSize         m_align   = 0ull;
    MtlCpuAccess          m_memType = MtlCpuAccess::None;
    MtlDeviceSize         m_offset  = 0ull;
    bool                  m_useDma  = false;
    uint64_t              m_wraps   = 0ull;

    Rc<MtlBuffer>        m_cpuBuffer = nullptr;
    Rc<MtlBuffer>        m_gpuBuffer = nullptr;

    Rc<MtlAllocation>    m_cpuSlice = nullptr;

    StreamCommand*        m_streamCmd = nullptr;

    Rc<MtlAllocation> CreateBuffer(bool bind = true);

    void SetupStreamCommand(
            MtlDeviceSize       Offset,
            MtlDeviceSize       Size,
            bool                Discard);

    static MtlDeviceSize DetermineSize(
            Kind                CbvType);

    static MtlUsage DetermineUsage(
            D3D9DeviceEx*       pDevice,
            Kind                CbvType,
            MtlDeviceSize       Size);

    static MtlStageMask DetermineStages(
            Kind                CbvType);

    static MtlDeviceSize DetermineAlignment(
            D3D9DeviceEx*       pDevice,
            Kind                CbvType);

    static MtlCpuAccess DetermineMemoryType(
            Kind                CbvType);

    static bool DetermineDmaUsage(
            D3D9DeviceEx*       pDevice,
            Kind                CbvType);

  };

}
