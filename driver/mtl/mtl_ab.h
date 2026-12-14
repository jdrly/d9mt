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

  template<typename Bindings>
  void invalidateLayout(Bindings& b) {
    b.abFnId = 0u;
    b.abGpuAddress = 0u;
  }

  enum class Refresh { Full, Update, Keep };

  template<typename Bindings>
  Refresh refresh(const Bindings& b, uint64_t fnId, size_t words, uint32_t mask, uint64_t serial,
                  bool currentChunk = true) {
    if (!currentChunk || !fnId || b.abFnId != fnId || !b.abGpuAddress || !serial || b.abSerial != serial
     || b.abShadowWords.size() != words || mask == Unknown || (b.dirtyCbvs >> b.cbvs.size()))
      return Refresh::Full;
    if (b.dirtyTextures || b.dirtySamplers || (b.dirtyCbvs & mask))
      return Refresh::Update;
    return Refresh::Keep;
  }

  template<bool Compare, typename Resolve>
  bool updateWords(uint64_t* shadow, uint32_t words, const Resolve& resolve) {
    bool changed = !Compare;
    for (uint32_t i = 0u; i < words; i++) {
      uint64_t value;
      if (!resolve(i, value))
        continue;
      if constexpr (Compare)
        changed |= shadow[i] != value;
      shadow[i] = value;
    }
    return changed;
  }

}
