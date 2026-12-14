#pragma once

// D9MT_PROFILE: backend totals for the once-a-second STATS line
// (d3d9/d3d9_stats.h). The render (CS) thread counts into a plain array and
// publishes it at each endFrame; the app thread takes snapshots and logs
// per-frame averages over the last second. Never reset.
//
// Header-only and dependency-free (test/native/stats_test.cpp).

#include <cstdint>
#include <cstring>
#include <iterator>
#include <mutex>

namespace dxvk::rstats {

  enum Counter : uint32_t {
    Frames = 0,      // endFrame calls on the render thread
    RenderPasses,    // render encoders created (draw passes, clears, blits, resolves, restores)
    PassesSkipped,   // draw/clear passes that needed no encoder (no draws, nothing to store)
    CmdBufs,         // command buffers committed
    Draws,           // draws encoded
    LoadLoad,        // attachment aspects of draw/clear passes: load action Load
    LoadClear,       //   ... Clear
    LoadDontCare,    //   ... DontCare
    StoreStore,      //   store action Store (with or without a folded MSAA resolve)
    StoreDontCare,   //   ... DontCare (with or without a folded MSAA resolve)
    ResolveFolded,   // MSAA color resolves done by the rendering pass's store action
    PresentFolded,
    PresentFallback,
    Restores,        // re-clears of skipped stores because something read the attachment
    BytesSaved,      // estimated attachment bytes not loaded/stored vs. Load/Store (signed, two's complement)
    AttNs,           // render-thread CPU time in the attachment optimization (pass decisions, state, restores), ns
    ClearsFolded,    // clears folded into the load action of the pass that renders to the target next
    ClearPasses,     // clears that needed a pass of their own (no pass of that target pending)
    Splits,          // passes that reopen exactly the attachments the previous pass closed and load them
    SplitsSubmit,    //   ... with a command buffer submit in between
    SplitsXfer,      //   ... else with a copy/blit/resolve encoder in between
    SplitsClear,     //   ... else with a clear in between (the rest: a view change or a vertex fence)
    SplitBytes,      // attachment bytes those passes load
    FlushesCarried,  // deferrable flushes that kept the open pass (G1, D9MT_EARLY_COMMIT)
    CarryRefused,    // deferrable flushes inside a pass the backlog gate refused (GPU caught up)
    CarryCapped,     // ... that ended the pass after the per-serial carry cap
    SplitBytesSubmit, // SplitBytes by the reason the split's previous pass ended (#80): a submit,
    SplitBytesXfer,   //   else a copy/blit/resolve, else a clear, else the rest (a view change or a
    SplitBytesClear,  //   vertex fence); the four add up to SplitBytes
    SplitBytesOther,
    // The clear paths (#127). A D3D9 Clear or ColorFill of the whole surface goes to
    // clearRenderTarget (folded into the target's next pass, or ClearPasses); of part of it, to
    // clearImageView.
    ClearsOpen,      // full-surface clears that ended an open pass (any pass, the target's or not)
    ClearsPending,   // clears folded into a pending pass that got a pass of their own, nothing drew there (of ClearPasses)
    ClearsViewFull,  // color clears through clearImageView whose rect covers the whole mip level: a pass of their own
    ClearsRect,      // part-surface color clears: a scissored draw
    ClearsRectDs,    // part-surface depth/stencil clears: a draw
    ClearsRectDsIn,  //   ... of them drawn inside the open pass, which goes on (#129, inpassClear)
    VisitsKept,      // passes kept open across a visit to other targets that only cleared them (keepPassOverClearVisit)
    DsDropped,       // passes that left their unused depth-stencil out (dropUnusedDepthAttachment)
    ShadowReordered, // drawing shadow visits reordered ahead of the open scene pass (reorderShadowVisits)
    ShadowRenames,   // lazy shadow-map backing renames performed at first draw
    // Per-frame fallbacks to normal D3D9 order under reorderShadowVisits, by reason:
    ShadowFbPool,          // shadow-map backing pool exhausted
    ShadowFbNotFresh,      // visit target not freshly cleared (cannot rename)
    ShadowFbTargetSampled, // scene pass sampled the visit's target without a fresh rename
    ShadowFbVisitSamples,  // visit samples a scene attachment or its own target
    ShadowFbVisitColor,    // visit writes a colour attachment or clears a scene-sampled colour target
    ShadowFbQuery,         // occlusion query active or begun
    ShadowFbTransfer,      // copy, blit, resolve, partial clear, lock, discard, or barrier mid-window
    ShadowFbRestore,       // attachment restore mid-window
    ShadowFbEarlyEnc,      // early encoder (4 MiB command chunk)
    ShadowFbOther,         // non-deferrable submit, Present, or switch to a third target mid-visit
    ShadowFbAllocation,
    DrawArgs,
    AbBuild,
    AbAvoidVs,
    AbAvoidPs,
    AbEqual,
    AbEqualBytes,
    NewPairs,
    Count
  };

  struct Snapshot {
    uint64_t v[Count] = { };
  };

  // One pass split (splitCheck), by the reason its previous pass ended, first match wins: a
  // command buffer submit in between, else a copy/blit/resolve encoder, else a clear, else the
  // rest (a view change or a vertex fence). Counts it and adds its load bytes to SplitBytes and
  // to the reason's bytes (#80).
  inline void countSplit(uint64_t (&rs)[Count], bool submitted, bool transferred, bool cleared, uint64_t loadBytes) {
    rs[Splits]++;
    rs[SplitBytes] += loadBytes;
    if (submitted) {
      rs[SplitsSubmit]++;
      rs[SplitBytesSubmit] += loadBytes;
    } else if (transferred) {
      rs[SplitsXfer]++;
      rs[SplitBytesXfer] += loadBytes;
    } else if (cleared) {
      rs[SplitsClear]++;
      rs[SplitBytesClear] += loadBytes;
    } else {
      rs[SplitBytesOther] += loadBytes;
    }
  }

  inline void countDrawArgs(bool enabled, uint64_t (&rs)[Count], uint32_t count) {
    if (enabled)
      rs[DrawArgs] += count;
  }

  template<typename Words>
  void countAbBuild(bool enabled, uint64_t (&rs)[Count], uint32_t stage, bool reusable, const Words& words,
                    uint32_t cbvs, uint32_t textures, uint32_t samplers, bool upload = true) {
    if (!enabled)
      return;
    if (upload) {
      rs[AbBuild]++;
    } else {
      rs[AbEqual]++;
      rs[AbEqualBytes] += std::size(words) * sizeof(uint64_t);
    }
    if (!reusable || !(cbvs | textures | samplers))
      return;

    for (const auto& word : words) {
      using Kind = decltype(word.kind);
      uint32_t mask;
      switch (word.kind) {
        case Kind::Cbv:     mask = cbvs; break;
        case Kind::Texture: mask = textures; break;
        case Kind::Sampler: mask = samplers; break;
        default: return;
      }
      if (word.reg >= 32u || (mask & (1u << word.reg)))
        return;
    }
    rs[stage ? AbAvoidPs : AbAvoidVs]++;
  }

  class Totals {

  public:

    void publish(const uint64_t (&local)[Count]) {
      std::lock_guard<std::mutex> lock(m_mutex);
      std::memcpy(m_snapshot.v, local, sizeof(local));
    }

    Snapshot snapshot() const {
      std::lock_guard<std::mutex> lock(m_mutex);
      return m_snapshot;
    }

  private:

    mutable std::mutex m_mutex;
    Snapshot m_snapshot;

  };

}
