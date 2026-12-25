#pragma once

// D9MT_PROFILE: backend totals for the once-a-second STATS line
// (d3d9/d3d9_stats.h). The render (CS) thread counts into a plain array and
// publishes it at each endFrame; the app thread takes snapshots and logs
// per-frame averages over the last second. Never reset.
//
// Header-only and dependency-free (test/native/stats_test.cpp).

#include <cstddef>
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
  constexpr uint32_t kSubmitCauseCount = uint32_t(Cause::XferBuffer);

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

  // What a buffer copy is (the COPY line). The front end knows all but the last and passes it with the
  // copy; a copy without it is none of them.
  enum CopyClass : uint8_t {
    CopyManaged      = 1u,    // a managed buffer's upload
    CopyVertex       = 2u,    // into a vertex buffer
    CopyIndex        = 4u,    // into an index buffer
    CopyFirst        = 8u,    // the buffer's first upload, and no draw has read it
    CopyFull         = 16u,   // the whole buffer
    CopyImmutable    = 32u,   // from a staging slice nothing writes again before the GPU is done with it
    CopyMaterialized = 64u,   // the open pass has its encoder (the back end's)
  };
  // One value per class bit and side; each pair, and the three kinds, cover every copy.
  enum CopySide : uint32_t {
    SideManaged = 0, SidePoolOther, SideVb, SideIb, SideKindOther, SideFirst, SideUpdate, SideFull, SidePartial,
    SideImmutable, SideSrcOther, SideMaterialized, SideDeferred, CopySideCount
  };

  constexpr bool copyOnSide(uint32_t cls, uint32_t side) {
    switch (side) {
      case SideManaged:      return cls & CopyManaged;
      case SidePoolOther:    return !(cls & CopyManaged);
      case SideVb:           return cls & CopyVertex;
      case SideIb:           return cls & CopyIndex;
      case SideKindOther:    return !(cls & (CopyVertex | CopyIndex));
      case SideFirst:        return cls & CopyFirst;
      case SideUpdate:       return !(cls & CopyFirst);
      case SideFull:         return cls & CopyFull;
      case SidePartial:      return !(cls & CopyFull);
      case SideImmutable:    return cls & CopyImmutable;
      case SideSrcOther:     return !(cls & CopyImmutable);
      case SideMaterialized: return cls & CopyMaterialized;
      default:               return !(cls & CopyMaterialized);
    }
  }

  // Whether a buffer copy could have run before the open pass instead of ending it: the first that
  // holds. Query, Sync and Carry come last, so a copy they hold back had no other reason.
  enum class CopyVerdict : uint8_t {
    Independent = 0,
    Visit,         // a visit to other targets is pending over the open pass
    Clear,         // no pass open, but pending clears the copy gives a pass of their own
    Closed,        // no pass open: something else ended it, or none has begun
    Sealed,        // the pass has a folded resolve or an in-pass depth/stencil clear
    Materialized,  // the pass has its encoder
    Source,        // the source isn't a sealed staging slice, or a copy since the pass began wrote it
    Read,          // a draw of the pass reads the destination
    Written,       // no draw does, but an earlier copy of the pass wrote it
    Query,         // an occlusion query is active, or a query began or ended in the pass
    Sync,          // a fence, an event or a barrier was recorded in the pass
    Carry,         // a carried flush completes when the pass ends (G1)
    Targets,       // of splits only: the copies were independent, but the targets changed after them
    Count
  };

  // What a CS command is for (the CSPACK line): every call that records one names it.
  enum class CsFamily : uint8_t {
    Draw = 0,      // draws, and the arguments appended to an open draw command
    Geometry,      // vertex and index buffers, the vertex layout, the topology
    Constants,     // constant buffer ranges and their uploads, push data
    Shader,
    Texture,       // textures and samplers
    State,         // viewport, scissor, blend, depth-stencil, rasterizer, multisample
    Target,        // render targets, clears, discards, the barriers of a feedback loop
    Resource,      // uploads, copies, blits, resolves, mips, renames, initialization
    Control,       // flushes, queries, frame begin and end, Present
    Other,         // debug labels, and D9MT_PROFILE's own API tags
    Count
  };

  // Why a CS chunk went to the CS thread.
  enum class CsDispatch : uint8_t {
    Full = 0,      // the next command didn't fit
    Flush,         // a flush
    Sync,          // a wait for the CS thread
    Present,       // Present's flush, or its present command
    Inject,        // the high-priority queue: initialization, latency tracking
    Count
  };

  // One CS chunk's bytes and commands by family, kept in the chunk: its producer counts, then the CS
  // thread adds it to its totals. Alignment before a command and data appended to it count with it, so
  // the families add up to the chunk's used bytes.
  struct CsTally {
    uint16_t   bytes[uint32_t(CsFamily::Count)]    = { };
    uint16_t   commands[uint32_t(CsFamily::Count)] = { };
    uint16_t   used   = 0u;
    CsDispatch reason = CsDispatch::Inject;

    void note(CsFamily family, uint32_t count, size_t chunkBytes) {
      bytes[uint32_t(family)]    += uint16_t(chunkBytes - used);
      commands[uint32_t(family)] += uint16_t(count);
      used = uint16_t(chunkBytes);
    }
  };

  // What became of a flush that reached the back end (the CARRY line): the first that holds. All but
  // Carried submit.
  enum class CarryOutcome : uint32_t {
    Carried = 0,
    NotDeferrable,   // the flush has to submit
    NoCmdBuf,        // nothing to submit: advances no serial
    Off,             // early commit or the attachment optimization is off
    Visit,           // a visit to other targets is pending over the open pass
    NoPass,          // no pass open
    Encoder,         // the pass has its encoder
    Small,           // the pass's attachments are below kEarlyCommitMinBytes
    Cap,             // kMaxCarriesPerSerial reached
    FrameDone,       // the GPU has finished the earlier frame
    Count
  };

  enum CopyField : uint32_t { CopyCount = 0, CopyBytes, CopySplits, CopySplitBytes, CopyFields };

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
    // The COPY line: CopyField tables. By verdict: every copy, and the splits XferBuffer alone explains.
    CopyVerdicts,
    CopyMixed        = CopyVerdicts + uint32_t(CopyVerdict::Count) * CopyFields,  // [MixedSubmit, MixedXfer][independent, held back][splits, bytes]
    CopySides        = CopyMixed + 8u,                         // CopyVerdicts again, by [CopySide][all, independent]
    CopyEnd          = CopySides + CopySideCount * 2u * CopyFields,
    CsPacked         = CopyEnd,                                // [CsFamily][commands, bytes]
    CsDispatched     = CsPacked + uint32_t(CsFamily::Count) * 2u,         // [CsDispatch][chunks, unused bytes]
    CarryOutcomes    = CsDispatched + uint32_t(CsDispatch::Count) * 2u,   // [submit Cause][CarryOutcome][flushes, those with a prefix]
    Count            = CarryOutcomes + kSubmitCauseCount * uint32_t(CarryOutcome::Count) * 2u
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

  // The buffer copies between two passes: the first verdict that isn't Independent, and the class of
  // the first copy (the one that ended the pass, if a copy did).
  struct CopySpan {
    bool        any     = false;
    CopyVerdict verdict = CopyVerdict::Independent;
    uint8_t     cls     = 0u;
  };

  inline void addCopyFields(uint64_t (&rs)[Count], CopyVerdict verdict, uint32_t cls, CopyField field, uint64_t n, uint64_t bytes) {
    const auto add = [&] (uint32_t table) {
      rs[table + field]      += n;
      rs[table + field + 1u] += bytes;
    };
    add(CopyVerdicts + uint32_t(verdict) * CopyFields);
    for (uint32_t side = 0u; side < CopySideCount; side++) {
      if (!copyOnSide(cls, side))
        continue;
      add(CopySides + side * 2u * CopyFields);
      if (verdict == CopyVerdict::Independent)
        add(CopySides + (side * 2u + 1u) * CopyFields);
    }
  }

  // A split countSplit counts, by its copies: with XferBuffer as its only cause in the tables by
  // verdict, with other causes too in CopyMixed.
  inline void countCopySplit(uint64_t (&rs)[Count], uint32_t causes, const CopySpan& span, uint64_t loadBytes) {
    if (!span.any || !(causes & causeBit(Cause::XferBuffer)))
      return;
    if (causes == causeBit(Cause::XferBuffer)) {
      addCopyFields(rs, span.verdict, span.cls, CopySplits, 1u, loadBytes);
      return;
    }
    const uint32_t at = CopyMixed + (causes & kSubmitCauses ? 0u : 4u)
      + (span.verdict == CopyVerdict::Independent ? 0u : 2u);
    rs[at]++;
    rs[at + 1u] += loadBytes;
  }

  // The last pass that ended with an encoder in this frame, and what has happened since. A pass on
  // exactly its attachments that loads some of them is a split (countSplit).
  // It also numbers the passes as they would be if independent buffer copies ran before them: such a
  // copy leaves its pass open, and the pass that reopens its attachments is the same one. What an
  // earlier part of it read is then still in the way of a later copy, which the passes as they are
  // don't show.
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
      m_copies = CopySpan();
    }

    void reopened(uint64_t (&rs)[Count], const PassId& pass, uint32_t causes, uint64_t loadBytes,
                  const CopySpan& copies = CopySpan()) {
      if (m_valid && loadBytes && m_pass == pass) {
        countSplit(rs, causes, loadBytes);
        countCopySplit(rs, causes, copies, loadBytes);
      }
      m_valid = false;
    }

    // Whether the pass that closed last would still be open without the copies since.
    bool copiesOnly() const {
      return m_valid && m_causes == causeBit(Cause::XferBuffer) && m_copies.any
        && m_copies.verdict == CopyVerdict::Independent;
    }

    // A pass starts. Returns the copies before it, for reopened().
    CopySpan opened(const PassId& pass) {
      if (!(copiesOnly() && m_pass == pass)) {
        m_epoch++;
        m_queried = m_synced = false;
        m_chunkBytes = 0u;
      }
      return m_copies;
    }

    // The number of the pass, open or last: buffers keep it as the pass that last read or wrote them.
    uint64_t epoch() const { return m_epoch; }

    void queried() { m_queried = true; }
    void synced()  { m_synced = true; }
    bool wasQueried() const { return m_queried; }
    bool wasSynced()  const { return m_synced; }

    // Command bytes the pass recorded before the copies that split it.
    uint64_t chunkBytes() const { return m_chunkBytes; }

    // After note(XferBuffer): the copy ended the open pass, which had recorded chunkBytes.
    void copied(uint64_t (&rs)[Count], CopyVerdict verdict, uint32_t cls, uint64_t bytes, uint64_t chunkBytes) {
      addCopyFields(rs, verdict, cls, CopyCount, 1u, bytes);
      if (!m_copies.any)
        m_copies = { true, verdict, uint8_t(cls) };
      else if (m_copies.verdict == CopyVerdict::Independent)
        m_copies.verdict = verdict;
      m_chunkBytes += chunkBytes;
    }

    // Other targets are bound with no pass open: they would have ended the pass the copies kept.
    void retargeted() {
      if (m_copies.any && m_copies.verdict == CopyVerdict::Independent)
        m_copies.verdict = CopyVerdict::Targets;
    }

    // An open pass may still be the reopening one; its own end is then the frame's.
    void endFrame(bool passOpen) { m_valid = m_valid && passOpen; }

  private:

    bool     m_valid  = false;
    uint32_t m_causes = 0u;
    PassId   m_pass;
    CopySpan m_copies;
    uint64_t m_epoch      = 1u;
    uint64_t m_chunkBytes = 0u;
    bool     m_queried    = false;
    bool     m_synced     = false;

  };

  inline void countCsChunk(uint64_t (&rs)[Count], const CsTally& tally, size_t slack) {
    for (uint32_t i = 0u; i < uint32_t(CsFamily::Count); i++) {
      rs[CsPacked + i * 2u]      += tally.commands[i];
      rs[CsPacked + i * 2u + 1u] += tally.bytes[i];
    }
    const uint32_t at = CsDispatched + uint32_t(tally.reason) * 2u;
    rs[at]++;
    rs[at + 1u] += slack;
  }

  // prefix: the command buffer holds work recorded before the open pass.
  inline void countCarry(uint64_t (&rs)[Count], Cause origin, CarryOutcome outcome, bool prefix) {
    const uint32_t at = CarryOutcomes + (uint32_t(origin) * uint32_t(CarryOutcome::Count) + uint32_t(outcome)) * 2u;
    rs[at]++;
    rs[at + 1u] += prefix ? 1u : 0u;
    rs[FlushesCarried] += outcome == CarryOutcome::Carried   ? 1u : 0u;
    rs[CarryRefused]   += outcome == CarryOutcome::FrameDone ? 1u : 0u;
    rs[CarryCapped]    += outcome == CarryOutcome::Cap       ? 1u : 0u;
  }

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
