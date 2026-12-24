#pragma once

#include "d3d9_constant_copy.h"

#include "../util/util_vector.h"
#include "../util/util_small_vector.h"

#include <util/util_byte_stream.h>

#include <sm3/sm3_types.h>
#include <sm3/sm3_parser.h>

#include "../mtl/mtl_types.h"

#include <string>
#include <vector>

namespace dxvk {

/**
 * \brief Declared shader I/O, as dxbc-spirv's sm3 IoMap registers it
 *
 * Scratch state of the converter hazard scan (D3D9ShaderAnalysis::
 * GetConverterHazards): one entry per dcl and per register the converter
 * declares implicitly on first use, with the register and semantic
 * IoMap::dclIoVar sees.
 */
struct D3D9IoDclEntry {
  dxbc_spv::sm3::RegisterType registerType;
  uint32_t                    registerIndex;
  dxbc_spv::sm3::Semantic     semantic;
  uint8_t                     mask;
  bool                        isInput;
};

using D3D9IoDclList = small_vector<D3D9IoDclEntry, 16u>;

struct D3D9ImmediateConstantsData {
  small_vector<D3D9ImmediateFloatConstant, 16u> floats;
  small_vector<int16_t, 16u> ints;
};

struct D3D9ImmediateConstantsInfo {
  uint32_t floatCount = 0u;
  uint32_t intCount   = 0u;
  uint32_t boolCount  = 0u;
};

struct D3D9ShaderConstantsInfo {
  bool floatsAccessedDynamically = false;

  uint32_t floatCount = 0u;
  uint32_t intCount   = 0u;
  uint32_t boolCount  = 0u;

  uint32_t boolMask = 0u;
};

using D3D9RenderTargetMask = uint8_t;
using D3D9SamplerMask      = uint32_t;

struct D3D9PackedSemantic {
  D3D9PackedSemantic() = default;

  explicit D3D9PackedSemantic(uint8_t packed)
  : usage(packed), index(packed >> 4u) { }

  explicit D3D9PackedSemantic(dxbc_spv::sm3::Semantic semantic)
  : usage(uint8_t(semantic.usage))
  , index(uint8_t(semantic.index)) { }

  explicit operator dxbc_spv::sm3::Semantic() const {
    dxbc_spv::sm3::Semantic semantic = {};
    semantic.usage = dxbc_spv::sm3::SemanticUsage(usage);
    semantic.index = index;
    return semantic;
  }

  explicit operator uint8_t() const {
    return uint8_t(usage) | (uint8_t(index) << 4u);
  }

  uint8_t usage : 4u;
  uint8_t index : 4u;
};

class D3D9InputSignature {
  // last element doubles as the element count so the struct fits two SSE registers
  static constexpr size_t SizeIndex = 31u;
public:

  D3D9InputSignature() {
    for (size_t i = 0u; i < SizeIndex; i++)
      m_entries[i] = 0xffu;
  }

  uint32_t size() const {
    return m_entries[SizeIndex];
  }

  D3D9PackedSemantic getPacked(uint32_t index) const {
    return D3D9PackedSemantic(m_entries[index]);
  }

  dxbc_spv::sm3::Semantic get(uint32_t index) const {
    return dxbc_spv::sm3::Semantic(getPacked(index));
  }

  /** Appends a semantic; false if the list is full (SizeIndex entries;
   *  only packed declarations get there: 16 registers x 4 components). */
  bool add(dxbc_spv::sm3::Semantic semantic) {
    dxbc_spv_assert(semantic.index < 16u);

    if (m_entries[SizeIndex] >= SizeIndex)
      return false;

    auto index = m_entries[SizeIndex]++;
    m_entries[index] = uint8_t(D3D9PackedSemantic(semantic));
    return true;
  }

  uint32_t find(dxbc_spv::sm3::Semantic semantic) const {
    auto packed = uint8_t(D3D9PackedSemantic(semantic));

    #if defined(DXVK_ARCH_X86) && (defined(__GNUC__) || defined(__clang__) || defined(_MSC_VER))
    __m128i compareMask = _mm_set1_epi32(uint32_t(packed) * 0x01010101u);

    __m128i eq0 = _mm_cmpeq_epi8(compareMask, _mm_loadu_si128(reinterpret_cast<const __m128i*>(&m_entries[ 0u])));
    __m128i eq1 = _mm_cmpeq_epi8(compareMask, _mm_loadu_si128(reinterpret_cast<const __m128i*>(&m_entries[16u])));

    uint32_t bits0 = _mm_movemask_epi8(eq0);
    uint32_t bits1 = _mm_movemask_epi8(eq1);

    return bit::tzcnt(bits0 | (bits1 << 16u));
    #elif defined(DXVK_ARCH_ARM64)
    uint8x16_t compareMask = vdupq_n_u8(packed);

    // Four bits per byte; tzcnt of an empty mask is 64
    auto firstMatch = [compareMask] (const uint8_t* entries) {
      uint8x16_t eq = vceqq_u8(compareMask, vld1q_u8(entries));
      return bit::tzcnt(vget_lane_u64(vreinterpret_u64_u8(
        vshrn_n_u16(vreinterpretq_u16_u8(eq), 4)), 0)) / 4u;
    };

    uint32_t index = firstMatch(&m_entries[0u]);
    return index < 16u ? index : 16u + firstMatch(&m_entries[16u]);
    #else
    for (uint32_t i = 0u; i < SizeIndex; i++) {
      if (m_entries[i] == packed)
        return i;
    }

    return m_entries.size();
    #endif
  }

private:

  std::array<uint8_t, SizeIndex + 1u> m_entries = {};

};

class D3D9ShaderAnalysis {

public:

  D3D9ShaderAnalysis() = default;

  D3D9ShaderAnalysis(dxbc_spv::util::ByteReader code, bool isSWVP);

  D3D9ShaderAnalysis(const D3D9ShaderAnalysis& other) = default;
  D3D9ShaderAnalysis(D3D9ShaderAnalysis&& other) = default;

  D3D9ShaderAnalysis& operator = (const D3D9ShaderAnalysis& other) = default;
  D3D9ShaderAnalysis& operator = (D3D9ShaderAnalysis&& other) = default;

  dxbc_spv::sm3::ShaderInfo GetShaderInfo() const {
    return m_shaderInfo;
  }

  size_t GetLength() const {
    return m_length;
  }

  const D3D9ShaderConstantsInfo& GetConstantsInfo() const {
    return m_constants;
  }

  const D3D9ImmediateConstantsInfo& GetImmediateConstants() const {
    return m_immediateConstants;
  }

  D3D9RenderTargetMask GetRenderTargetMask() const {
    return m_usedRTs;
  }

  bool ReadsApiFloatConstantBeyondHw() const {
    return m_readsApiFloatBeyondHw;
  }

  const D3D9ConstantBufferCopy* GetConstantLayout() const {
    return m_constLayout;
  }

  D3D9SamplerMask GetSamplerMask() const {
    return m_usedSamplers;
  }

  MtlTextureViewType GetImageViewType(uint32_t index) const {
    return m_imageViewTypes[index];
  }

  bool IsSWVP() const {
    return m_isSWVP;
  }

  const D3D9InputSignature& GetInputSignature() const { return m_inputSignature; }

  uint32_t GetFlatShadingMask() const {
    return m_flatShadingMask;
  }

  /// A pixel shader that writes depth (oDepth, texdepth, texm3x2depth):
  /// its draws keep the hardware constant depth bias (#163).
  bool WritesDepth() const {
    return m_writesDepth;
  }

  /// Tests: a vertex shader declaring a TEXCOORD15 output, which
  /// D9MT_DEPTH_BIAS_TEST_UNHOOK=1 leaves without the depth-bias rewrite.
  bool HasDepthBiasTestMarker() const {
    return m_depthBiasTestMarker;
  }

  /**
   * \brief Patterns dxbc-spirv's sm3 converter mishandles
   *
   * Space-separated "kind:detail" items, empty for almost every shader:
   * - crs-partial-mask:<dst>  crs whose write mask isn't .x, .xy or .xyz
   * - setp-partial-mask:<dst> setp whose write mask isn't .x, .xy, .xyz or .xyzw
   * - packed-io:<what>        an I/O register or semantic declared twice
   *   (several semantics or masks in one register, a semantic on two
   *   registers or an undeclared input whose implicit semantic is taken)
   * dxbc-spirv's converter aborted on some (asserts are live) and built
   * wrong code for the rest, until patches/dxbc-spirv (GitHub issue #8).
   * Still reported, so logs show which games use them.
   */
  const std::string& GetConverterHazards() const {
    return m_converterHazards;
  }

  explicit operator bool() const {
    return m_length != 0u;
  }

private:

  using ConstantMask = small_vector<uint32_t, 64u>;

  bool RunAnalysis(dxbc_spv::sm3::Parser& parser);

  bool HandleInstruction(
    const dxbc_spv::sm3::Instruction&   op,
          ConstantMask&                 constMaskF,
          ConstantMask&                 constMaskI,
          D3D9ImmediateConstantsData&   shaderDefs,
          D3D9IoDclList&                ioDcls);

  void ScanConverterHazards(
    const dxbc_spv::sm3::Instruction&   op,
          D3D9IoDclList&                ioDcls);

  void AddIoDcl(
          D3D9IoDclList&                ioDcls,
          D3D9IoDclEntry                entry,
          bool                          isImplicit);

  void AddConverterHazard(const std::string& item);

  bool HandleDef(
    const dxbc_spv::sm3::Instruction&   op,
          D3D9ImmediateConstantsData&   shaderDefs);

  bool HandleTextureSample(const dxbc_spv::sm3::Instruction& op);

  bool HandleDcl(const dxbc_spv::sm3::Instruction& op);

  std::optional<uint32_t> FindLocationInFixedFunctionIO(dxbc_spv::sm3::Semantic semantic) const;

  bool m_isSWVP = false;

  uint32_t m_length = 0u;

  dxbc_spv::sm3::ShaderInfo m_shaderInfo;

  D3D9ShaderConstantsInfo m_constants;
  D3D9ImmediateConstantsInfo m_immediateConstants;
  const D3D9ConstantBufferCopy* m_constLayout;

  bool m_readsApiFloatBeyondHw = false;

  D3D9RenderTargetMask m_usedRTs = 0u;

  D3D9SamplerMask m_usedSamplers = 0u;

  std::array<MtlTextureViewType, 16u> m_imageViewTypes = {};

  uint32_t m_flatShadingMask = 0u;
  bool m_writesDepth = false;
  bool m_depthBiasTestMarker = false;

  D3D9InputSignature m_inputSignature = {};

  std::string m_converterHazards;

  static void setBit(ConstantMask& mask, uint32_t bit);

  static void clrBit(ConstantMask& mask, uint32_t bit);

};

}
