#pragma once

// D9MT_PROFILE: backend totals for the once-a-second STATS line
// (d3d9/d3d9_stats.h). The render (CS) thread counts into a plain array and
// publishes it at each endFrame; the app thread takes snapshots and logs
// per-frame averages over the last second. Never reset.
//
// Header-only and dependency-free (test/native/stats_test.cpp).

#include <cstdint>
#include <cstring>
#include <mutex>

namespace dxvk::rstats {

  // What ends a render pass, or happens between one pass's end and the next one's start: a one-byte
  // tag that flushes, direct encodes and clears carry. In the order of its classes, which are
  // SplitsSubmit, SplitsXfer, SplitsClear and the rest of Splits.
  enum class Cause : uint8_t {
    // a command buffer submit: the front end's flush origins, in stats::FlushOrigin's order
    SubmitChunk = 0, SubmitRt, SubmitDs, SubmitEndScene, SubmitTexture, SubmitBuffer,
    SubmitThrottle, SubmitWait, SubmitQuery, SubmitPresent, SubmitOther,
    SubmitInit,      // the initializer's flush
    SubmitDrawable,  // Present's own submit (the drawable's, or the one of a skipped present)
    SubmitCarried,   // a carried flush completing at its pass's end (G1)
    // a direct encode
    XferBuffer, XferTexture, XferCopy, XferBlit, XferResolve, XferReadback, XferMips,
    XferInitBuffer, XferRestore, XferScale,
    // a clear: full-surface (clearRenderTarget), or a rect of it (a draw of its own)
    ClearColor, ClearDs, ClearRectColor, ClearRectDs,
    // the rest
    InitImage,       // a new attachment's first clear
    ClearView,       // a color clear through clearImageView that covers the whole mip level
    FoldedResolve,   // a resolve folded into the store of the pass it ends
    None,            // a view or target change, a vertex fence, the end of a clear's own pass
    Count
  };

  constexpr uint32_t causeBit(Cause c) {
    return c < Cause::None ? 1u << uint32_t(c) : 0u;
  }
  static_assert(uint32_t(Cause::None) < 32u);

  constexpr uint32_t kSubmitCauses = causeBit(Cause::XferBuffer) - 1u;
  constexpr uint32_t kXferCauses   = (causeBit(Cause::ClearColor) - 1u) & ~kSubmitCauses;
  constexpr uint32_t kClearCauses  = (causeBit(Cause::InitImage) - 1u) & ~kSubmitCauses & ~kXferCauses;

  // Splits and their bytes by cause: one bucket per Cause, then one per class for the splits that
  // had several causes, of which one is of that class and none of an earlier one.
  enum MixedBucket : uint32_t { MixedSubmit = uint32_t(Cause::Count), MixedXfer, MixedClear, MixedOther, CauseBuckets };

  // Clears by shape: color or depth-stencil, full or a rect, the image sampled (its usage) or not,
  // a pass open or not (pending targets, or none).
  enum ClearShape : uint32_t { ShapeDs = 1u, ShapeRect = 2u, ShapeSampled = 4u, ShapeOpen = 8u, ClearShapeCount = 16u };

  // Why a part-surface depth/stencil clear wasn't drawn inside its pass (clearDepthStencilInPass),
  // the first that holds.
  enum class InpassReject : uint32_t {
    Disabled = 0,    // the app profile's inpassClear is off
    SealedResolve,   // the pass is sealed by its depth-stencil resolve
    Query,           // an occlusion query is active
    NoPass,          // no pass open or pending
    Feedback,        // the pass has a feedback loop
    OtherTarget,     // the image isn't the pass's depth-stencil
    Format,          // another format than the pass's view
    View,            // a sampled image bound through another view (read-only)
    Sampled,         // a draw of the pass has sampled the image
    Pipeline,        // no pipeline
    Count
  };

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
    DrawArgs,
    AbBuild,
    AbAvoidVs,
    AbAvoidPs,
    NewPairs,
    // The CAUSE line: tables indexed by Cause, MixedBucket, ClearShape and InpassReject.
    CauseSeen,       // how often it happened (submits: serials advanced)
    CauseClosed      = CauseSeen + uint32_t(Cause::Count),     // passes with an encoder it ended
    CauseSplits      = CauseClosed + uint32_t(Cause::Count),   // Splits
    CauseSplitBytes  = CauseSplits + CauseBuckets,             // SplitBytes
    CarryPrefixes    = CauseSplitBytes + CauseBuckets,         // command buffers a carried flush committed, no serial
    ClearShapes,
    ClearsInpass     = ClearShapes + ClearShapeCount,          // ClearsRectDsIn, by ShapeSampled and ShapeOpen
    InpassRejects    = ClearsInpass + 4u,                      // the rest of ClearsRectDs
    ClearsInSampled  = InpassRejects + uint32_t(InpassReject::Count),  // of ClearsRectDsIn, a later draw on the same targets samples the image
    ClearsOutSampled,                                          //   ... of the rest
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

  // The same split by its causes (a set of causeBit): the class's counters above, and one bucket.
  inline void countSplit(uint64_t (&rs)[Count], uint32_t causes, uint64_t loadBytes) {
    const bool submitted = causes & kSubmitCauses, transferred = causes & kXferCauses, cleared = causes & kClearCauses;
    countSplit(rs, submitted, transferred, cleared, loadBytes);
    uint32_t bucket = uint32_t(Cause::None);
    if (causes & (causes - 1u))
      bucket = submitted ? MixedSubmit : transferred ? MixedXfer : cleared ? MixedClear : MixedOther;
    else if (causes)
      bucket = uint32_t(__builtin_ctz(causes));
    rs[CauseSplits + bucket]++;
    rs[CauseSplitBytes + bucket] += loadBytes;
  }

  inline void countClosed(uint64_t (&rs)[Count], Cause cause) {
    rs[CauseClosed + uint32_t(cause)]++;
  }

  inline uint32_t clearShape(bool ds, bool rect, bool sampled, bool open) {
    return (ds ? ShapeDs : 0u) | (rect ? ShapeRect : 0u) | (sampled ? ShapeSampled : 0u) | (open ? ShapeOpen : 0u);
  }

  // The attachments of a pass: image and subresource (baseMip << 16 | baseLayer) of colour 0-3 and
  // the depth-stencil. Only compared.
  struct PassId {
    const void* img[5] = { };
    uint32_t    sub[5] = { };
    bool operator == (const PassId& o) const {
      return !std::memcmp(img, o.img, sizeof(img)) && !std::memcmp(sub, o.sub, sizeof(sub));
    }
  };

  // The last pass that ended with an encoder in this frame, and what has happened since. A pass on
  // exactly its attachments that loads some of them is a split (countSplit).
  class SplitWatch {

  public:

    void note(uint64_t (&rs)[Count], Cause cause) {
      rs[CauseSeen + uint32_t(cause)]++;
      add(causeBit(cause));
    }
    // Causes counted when they happened, which only now fall between two passes (a visit's clears).
    void add(uint32_t causes) { m_causes |= causes; }

    // For the pass that starts now: reopened() may come only when that pass ends.
    uint32_t causes() const { return m_causes; }

    void closed(uint64_t (&rs)[Count], Cause cause, const PassId& pass, bool frameEnd) {
      countClosed(rs, cause);
      m_valid  = !frameEnd;
      m_pass   = pass;
      m_causes = 0u;
    }

    void reopened(uint64_t (&rs)[Count], const PassId& pass, uint32_t causes, uint64_t loadBytes) {
      if (m_valid && loadBytes && m_pass == pass)
        countSplit(rs, causes, loadBytes);
      m_valid = false;
    }

    // An open pass may still be the reopening one; its own end is then the frame's.
    void endFrame(bool passOpen) { m_valid = m_valid && passOpen; }

  private:

    bool     m_valid  = false;
    uint32_t m_causes = 0u;
    PassId   m_pass;

  };

  inline void countDrawArgs(bool enabled, uint64_t (&rs)[Count], uint32_t count) {
    if (enabled)
      rs[DrawArgs] += count;
  }

  template<typename Words>
  void countAbBuild(bool enabled, uint64_t (&rs)[Count], uint32_t stage, bool reusable, const Words& words,
                    uint32_t cbvs, uint32_t textures, uint32_t samplers) {
    if (!enabled)
      return;
    rs[AbBuild]++;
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
