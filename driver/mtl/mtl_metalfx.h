#pragma once

#include "mtl_types.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <numeric>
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

  // The part of a w x h image inside a rectangle; the whole image if none is
  inline MtlRect clampRect(int32_t left, int32_t top, int32_t right, int32_t bottom,
                           uint32_t w, uint32_t h) {
    left   = std::max(left, 0);
    top    = std::max(top, 0);
    right  = int32_t(std::min(int64_t(right), int64_t(w)));
    bottom = int32_t(std::min(int64_t(bottom), int64_t(h)));
    if (left >= right || top >= bottom)
      return { 0, 0, w, h };
    return { uint32_t(left), uint32_t(top), uint32_t(right - left), uint32_t(bottom - top) };
  }

  inline void blitBoxes(MtlRect fit, MtlRect source,
                        MtlOffset3D dst[2], MtlOffset3D src[2]) {
    dst[0] = { int32_t(fit.x), int32_t(fit.y), 0 };
    dst[1] = { int32_t(fit.x + fit.width), int32_t(fit.y + fit.height), 1 };
    src[0] = { int32_t(source.x), int32_t(source.y), 0 };
    src[1] = { int32_t(source.x + source.width), int32_t(source.y + source.height), 1 };
  }

  inline float parseSceneScale(const char* value) {
    if (!value)
      return 0;
    char* end;
    const float scale = std::strtof(value, &end);
    return !*end && scale >= 0.5f && scale <= 0.9f ? scale : 0;
  }

  inline MtlExtent2D computeSceneScaleDims(uint32_t w, uint32_t h, float scale) {
    if (w < 1280 || h < 720 || !(scale >= 0.5f && scale <= 0.9f))
      return {};
    auto even = [scale](uint32_t n) {
      const uint32_t rounded = 2u * uint32_t(double(n) * scale / 2 + 0.5);
      const uint32_t minEven = 2u * ((n + 3u) / 4u);
      return std::max(rounded, minEven);
    };
    const uint32_t g = std::gcd(w, h), rw = w / g, rh = h / g;
    if (rw <= 64 && rh <= 64) {
      const auto minPairs = std::max((319 + rw) / rw, (179 + rh) / rh);
      const auto factor = std::max(2 * minPairs, even(g));
      return {rw * factor, rh * factor};
    }
    return {std::clamp(even(w), 640u, w - 2), std::clamp(even(h), 360u, h - 2)};
  }

  inline bool sceneEligible(uint32_t w, uint32_t h, uint32_t width, uint32_t height) {
    return w < width && h < height && width <= 2ull * w && height <= 2ull * h;
  }

  enum class SceneScalePhase { Idle, Scene3D, PostComposite, NativeUI };

  struct SceneScale {
    MtlExtent2D native, scaled;
    SceneScalePhase phase = SceneScalePhase::Idle;
    bool msaaBlocked = false;

    void reset(MtlExtent2D size, uint32_t samples, float scale) {
      native = size;
      scaled = computeSceneScaleDims(size.width, size.height, scale);
      msaaBlocked = samples > 1 && scaled.width;
      if (msaaBlocked)
        scaled = {};
      phase = SceneScalePhase::Idle;
    }

    bool active() const { return scaled.width != 0; }
    bool mirrorClear() const { return active() && phase == SceneScalePhase::Idle; }
    bool inScene() const {
      return phase == SceneScalePhase::Scene3D || phase == SceneScalePhase::PostComposite;
    }

    bool bindScaled() {
      if (!active() || phase != SceneScalePhase::Idle)
        return false;
      phase = SceneScalePhase::Scene3D;
      return true;
    }

    bool drawBackbuffer(bool depth, float bias) {
      if (phase == SceneScalePhase::Scene3D) {
        phase = SceneScalePhase::PostComposite;
        return false;
      }
      return phase == SceneScalePhase::PostComposite && (!depth || bias <= -0.5f);
    }

    bool clearStencil() const { return phase == SceneScalePhase::PostComposite; }

    bool finish(bool present = false) {
      const bool upscale = inScene();
      if (present)
        phase = SceneScalePhase::Idle;
      else if (upscale)
        phase = SceneScalePhase::NativeUI;
      return upscale;
    }
  };

  inline uint32_t scaleEdge(uint64_t edge, uint32_t size, uint32_t scaled) {
    return edge >= size ? scaled : uint32_t((edge * scaled + size / 2) / size);
  }

  inline MtlRect scaleRect(MtlRect rect, MtlExtent2D size, MtlExtent2D scaled) {
    const auto x = scaleEdge(rect.x, size.width, scaled.width);
    const auto y = scaleEdge(rect.y, size.height, scaled.height);
    return {x, y,
      scaleEdge(uint64_t(rect.x) + rect.width, size.width, scaled.width) - x,
      scaleEdge(uint64_t(rect.y) + rect.height, size.height, scaled.height) - y};
  }

  inline void scaleViewport(MtlViewport& vp, MtlExtent2D size, MtlExtent2D scaled) {
    const float sx = float(scaled.width) / size.width, sy = float(scaled.height) / size.height;
    vp.originX *= sx;
    vp.originY *= sy;
    vp.width *= sx;
    vp.height *= sy;
    vp.scissor = scaleRect(vp.scissor, size, scaled);
    vp.scissorEmpty = !vp.scissor.width || !vp.scissor.height;
  }

  inline bool eligible(uint32_t w, uint32_t h, uint32_t width, uint32_t height) {
    return sceneEligible(w, h, width, height)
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
    std::array<Ref, 4> slots = {};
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
