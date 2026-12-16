#pragma once

#include "mtl_types.h"

#include <array>
#include <cstdint>

#include "../../bridge/winemetal.h"

namespace dxvk::backend::fx {

  inline bool enabled(const char* value) {
    return value && value[0] == '1' && !value[1];
  }

  inline MtlRect computeFitRect(uint32_t w, uint32_t h, uint32_t dw, uint32_t dh) {
    if (!w || !h || !dw || !dh)
      return {};
    const uint64_t across = uint64_t(dw) * h;
    const uint64_t down = uint64_t(dh) * w;
    if (across > down) {
      const auto width = down < h ? 1u : uint32_t(down / h);
      return { (dw - width) / 2, 0, width, dh };
    }
    const auto height = across < w ? 1u : uint32_t(across / w);
    return { 0, (dh - height) / 2, dw, height };
  }

  inline void blitBoxes(MtlRect fit, uint32_t w, uint32_t h,
                        MtlOffset3D dst[2], MtlOffset3D src[2]) {
    dst[0] = { int32_t(fit.x), int32_t(fit.y), 0 };
    dst[1] = { int32_t(fit.x + fit.width), int32_t(fit.y + fit.height), 1 };
    src[0] = {};
    src[1] = { int32_t(w), int32_t(h), 1 };
  }

  inline bool eligible(uint32_t w, uint32_t h, uint32_t width, uint32_t height) {
    return w && h && w < width && h < height
        && width <= 2ull * w && height <= 2ull * h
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
    WMTFXStatus failure = WMTFXSuccess;
    unsigned retry = 0;

    Ref fail(WMTFXStatus status) {
      unsupported = status == WMTFXUnsupported;
      failure = status;
      retry = 8;
      return {};
    }

    template<typename Create>
    Ref acquire(Key requested, uint64_t completed, Create create) {
      if (unsupported)
        return {};
      if (key != requested) {
        key = requested;
        slots = {};
        retry = 0;
      }
      for (auto& slot : slots) {
        if (slot && slot->serial <= completed)
          return slot;
        if (!slot) {
          if (retry) {
            --retry;
            return {};
          }
          slot = create(slots.front());
          return slot;
        }
      }
      failure = WMTFXPressure;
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
