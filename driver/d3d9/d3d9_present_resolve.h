#pragma once

#include <memory>

#include "d3d9_stats.h"
#include "../mtl/mtl_resource.h"

namespace dxvk::present {

  template<typename Rect>
  bool fullExtent(const Rect& rect, const MtlExtent3D& extent) {
    return !rect.left && !rect.top && rect.right > 0 && rect.bottom > 0
        && uint32_t(rect.right) == extent.width && uint32_t(rect.bottom) == extent.height;
  }

  template<typename Rect>
  bool eligible(bool enabled, bool reset, bool hidden, bool partial,
                const Rect& srcRect, const Rect& dstRect,
                const Rc<MtlTexture>& dst, const Rc<MtlTexture>& src) {
    if (!enabled || reset || hidden || partial || !src || !dst)
      return false;
    const auto& s = src->info();
    const auto& d = dst->info();
    return s.sampleCount > 1u && d.sampleCount == 1u && s.format == d.format
        && s.numLayers == 1u && d.numLayers == 1u && s.extent.depth == 1u && d.extent.depth == 1u
        && s.extent == d.extent && fullExtent(srcRect, s.extent) && fullExtent(dstRect, d.extent);
  }

  template<typename Device, typename Tracker, typename Presenter, typename Emit>
  void finishFrame(Device* device, const Tracker& tracker, const std::shared_ptr<bool>& folded,
                   const Presenter& presenter, const Rc<MtlTexture>& dst,
                   const Rc<MtlTexture>& src, Emit emit) {
    device->DiscardAutoDepthStencilAtPresent();
    if (folded) {
      emit([folded, presenter, dst, src] (auto* ctx) {
        *folded = presenter->isVisible() && !presenter->isDrawableStalled()
               && ctx->tryFoldPresentResolve(dst, src);
      });
    }
    device->EndFrame(tracker);
    device->Flush(stats::FlushOrigin::Present);
  }

  template<typename Context>
  void resolveAfterFlush(Context* ctx, const std::shared_ptr<bool>& folded,
                         const Rc<MtlTexture>& dst, const Rc<MtlTexture>& src) {
    if (!dst || !src || (folded && *folded))
      return;
    MtlResolveRegion region = { };
    region.dstSubresource = { MtlAspectColor, 0u, 0u, 1u };
    region.srcSubresource = { MtlAspectColor, 0u, 0u, 1u };
    region.extent         = src->info().extent;
    region.present        = true;
    ctx->resolveTexture(dst, src, region,
      src->info().format, MtlResolveMode::Average, MtlResolveMode::SampleZero);
  }

}
