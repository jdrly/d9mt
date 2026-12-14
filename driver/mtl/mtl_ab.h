#pragma once

#include <cstddef>
#include <cstdint>

namespace dxvk::ab {

  constexpr uint32_t Unknown = ~0u;

  template<typename Words>
  uint32_t cbvMask(const Words& words, size_t slots) {
    uint32_t mask = 0u;
    for (const auto& word : words) {
      using Kind = decltype(word.kind);
      switch (word.kind) {
        case Kind::Cbv:
          if (word.reg >= slots || word.reg >= 32u)
            return Unknown;
          mask |= 1u << word.reg;
          break;
        case Kind::Texture:
        case Kind::Sampler:
          if (word.reg >= 16u)
            return Unknown;
          break;
        default:
          return Unknown;
      }
    }
    return mask;
  }

  enum class Refresh { Full, Update, Keep };

  template<typename Bindings>
  Refresh refresh(const Bindings& b, uint64_t fnId, size_t words, uint32_t mask, uint64_t serial) {
    if (!fnId || b.abFnId != fnId || !b.abGpuAddress || !serial || b.abSerial != serial
     || b.abShadowWords.size() != words || mask == Unknown || (b.dirtyCbvs >> b.cbvs.size()))
      return Refresh::Full;
    if (b.dirtyTextures || b.dirtySamplers || (b.dirtyCbvs & mask))
      return Refresh::Update;
    return Refresh::Keep;
  }

}
