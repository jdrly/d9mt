#pragma once

#include <array>
#include <cstdint>

#include "../../bridge/winemetal.h"

namespace dxvk::backend::fx {

  inline bool enabled(const char* value) {
    return value && value[0] == '1' && !value[1];
  }

  inline bool eligible(uint32_t w, uint32_t h, uint32_t width, uint32_t height) {
    return w && h && w < width && h < height
        && uint64_t(w) * height == uint64_t(h) * width;
  }

  template<typename Format>
  bool copyAllowed(bool framebufferOnly, Format src, Format dst) {
    return !framebufferOnly && src == dst;
  }

  using Key = std::array<uint32_t, 4>;

  template<typename Ref>
  struct Pool {
    Key key = {};
    std::array<Ref, 3> slots = {};
    bool unsupported = false;
    bool blocked = false;

    Ref fail(WMTFXStatus status) {
      unsupported = status == WMTFXUnsupported;
      blocked = true;
      return {};
    }

    template<typename Create>
    Ref acquire(Key requested, uint64_t completed, Create create) {
      if (unsupported)
        return {};
      if (key != requested) {
        key = requested;
        slots = {};
        blocked = false;
      }
      if (blocked)
        return {};
      for (auto& slot : slots) {
        if (!slot) {
          slot = create(slots.front());
          blocked = !slot;
          return slot;
        }
        if (slot->serial <= completed)
          return slot;
      }
      blocked = true;
      return {};
    }
  };

  template<typename Batch, typename Texture, typename Ref>
  void record(Batch& batch, const Texture& input, const Texture& drawable,
              const Ref& slot, uint64_t serial) {
    slot->serial = serial;
    batch.push_back(input);
    batch.push_back(drawable);
    batch.push_back(slot);
  }

}
