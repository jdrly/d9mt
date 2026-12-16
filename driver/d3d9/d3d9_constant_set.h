#pragma once

#include "d3d9_caps.h"
#include "d3d9_constant_buffer.h"
#include "d3d9_constant_copy.h"
#include "d3d9_constant_layout.h"

#include "../util/util_vector.h"

#include <bitset>
#include <cstdint>

namespace dxvk {

  // We make an assumption later based on the packing of this struct for copying.
  struct D3D9ShaderConstantsVSSoftware {
    Vector4i iConsts[caps::MaxOtherConstantsSoftware];
    Vector4  fConsts[caps::MaxFloatConstantsSoftware];
    uint32_t bConsts[caps::MaxOtherConstantsSoftware / 32];
  };

  struct D3D9ShaderConstantsVSHardware {
    Vector4i iConsts[caps::MaxOtherConstants];
    Vector4  fConsts[caps::MaxFloatConstantsVS];
    uint32_t bConsts[1];
  };

  struct D3D9ShaderConstantsPS {
    Vector4i iConsts[caps::MaxOtherConstants];
    Vector4  fConsts[caps::MaxSM3FloatConstantsPS];
    uint32_t bConsts[1];
  };

  class D3D9CsVsConstants {
    static constexpr uint32_t MaxDelta = 64;
    static constexpr size_t EntryBytes = sizeof(uint8_t) + sizeof(Vector4);
    static_assert(caps::MaxFloatConstantsVS == 256);

    std::bitset<caps::MaxFloatConstantsVS> m_dirty;
    uint8_t m_indices[MaxDelta];
    uint32_t m_count = 0;
    bool m_seeded = false;

    alignas(CACHE_LINE_SIZE) Vector4 m_mirror[caps::MaxFloatConstantsVS];
    static_assert(MaxDelta * EntryBytes < sizeof(m_mirror));

  public:

    void Track(const Vector4* api, uint32_t start, const float* values, uint32_t count) {
      if (!m_seeded)
        return;

      for (uint32_t i = 0; i < count && m_count <= MaxDelta; i++) {
        const auto reg = start + i;
        if (!m_dirty[reg] && std::memcmp(&api[reg], values + 4 * i, sizeof(Vector4))) {
          m_dirty.set(reg);
          if (m_count < MaxDelta)
            m_indices[m_count] = uint8_t(reg);
          m_count++;
        }
      }
    }

    void Invalidate() {
      m_seeded = false;
      m_count = 0;
      m_dirty.reset();
    }

    bool Overflowed() const {
      return m_count > MaxDelta;
    }

    bool CanDefer(const D3D9ConstantBufferSizes& sizes, const D3D9ConstantBufferLayout& floats, bool dma) const {
      if (dma || floats.isDynamicallyIndexed() || !sizes.floatBufferSize
       || sizes.intBufferSize || sizes.boolBufferSize || m_count > MaxDelta)
        return false;

      for (uint32_t i = 0; i < floats.getRangeCount(); i++) {
        const auto range = floats.getRange(i);
        if (!range.isShaderDefined && uint32_t(range.srcIndex) + range.count > caps::MaxFloatConstantsVS)
          return false;
      }
      return true;
    }

    size_t PayloadSize() const {
      return m_seeded ? m_count * EntryBytes : sizeof(m_mirror);
    }

    void Snapshot(uint8_t* dst, const Vector4* api) {
      if (!m_seeded) {
        std::memcpy(dst, api, sizeof(m_mirror));
        m_seeded = true;
      } else {
        for (uint32_t i = 0; i < m_count; i++, dst += EntryBytes) {
          dst[0] = m_indices[i];
          std::memcpy(dst + 1, &api[dst[0]], sizeof(Vector4));
        }
      }
      m_count = 0;
      m_dirty.reset();
    }

    void Replay(const uint8_t* src, size_t bytes, const D3D9ConstantBufferCopy* layout,
                uint32_t floatBytes, bool flushNan, void* dst, size_t size) {
      if (bytes == sizeof(m_mirror)) {
        std::memcpy(m_mirror, src, bytes);
      } else {
        for (; bytes; bytes -= EntryBytes, src += EntryBytes)
          std::memcpy(&m_mirror[src[0]], src + 1, sizeof(Vector4));
      }

      D3D9ConstantBufferCopyArgs args = {};
      args.flushNan = flushNan;
      args.constFloatApi = m_mirror;
      args.floatBuffer = dst;
      args.floatBufferSize = floatBytes;
      args.boolBuffer = static_cast<char*>(dst) + floatBytes;
      args.boolBufferSize = size - floatBytes;
      layout->copyConstantData(args);
    }
  };

  struct D3D9ConstantSets {
    D3D9ConstantLayout        layout;
    D3D9ShaderConstantsInfo   shaderConstantsInfo;
    bool                      dirty = true;
    uint32_t                  changedFloatCount = 0u;
    uint32_t                  changedIntCount   = 0u;
    uint32_t                  changedBoolCount  = 0u;
  };

}
