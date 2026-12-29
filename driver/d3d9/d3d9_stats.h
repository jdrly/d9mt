#pragma once

// D9MT_PROFILE: one warn-level STATS line per second (app thread, after each
// Present), for test sessions and scripts/session-report.sh in SWTOR on Mac:
//
//   STATS t=63 fps=59.9 ms=16.7/18.0/21.4 slow33=0 slow50=0 | rp=31.4 skip=2.1
//     cb=13.0 draws=1520 | ld=12.1 clr=9.0 ldDc=4.0 st=15.2 stDc=6.0 rsv=0.0
//     restore=0.0 savedMiB=231.4 attMs=1.3 clrFold=6.0 clrPass=1.0 | sh=0 pso=0 wait=0/0.0ms
//     | allocMiB=5210 att=on | split=8.0 splitSubmit=6.0 splitXfer=0.0 splitClear=2.0 splitMiB=420.1
//     carried=0.0 carryRefused=0.0 carryCap=0.0 | flushChunk=3.0/21.0 flushRt=1.0/4.0
//     flushDs=0.0/1.0 flushEndScene=1.0/0.0 flushTex=0.0/2.0 flushBuf=0.0/5.0 flushThrottle=0.0/0.0
//     flushWait=0.0/0.0 flushQuery=0.0/0.0 flushPresent=1.0/0.0 flushOther=0.0/0.0 flushCapped=0.0
//     | constVs=3100.0/2900.0 constPs=1500.0/1400.0 upVs=1500.0 upVsKiB=270.0 upVsPadKiB=6.0
//     upPs=1500.0 upPsKiB=94.0 upPsPadKiB=12.0 upSpec=400.0 upSpecKiB=100.0 upWrap=0.40
//     | lockCs=0/0.00ms lockGpu=0/0.00ms lockStatic=0
//     demoted=0 readWait=0/0.00ms
//     | gpuMs=7.12/8.40/9.01 gpuSamples=59 gpuFrames=3721/3780 gpuMiss=1
//
// and an ELIG line with the front end's eligibility counts, ending in the split bytes and clear
// paths (splitMiBSubmit to dsDrop below).
//
//   t           seconds since the first Present
//   fps         Presents per second over the window
//   ms          Present-to-Present frame time: average / 99th percentile / max
//   slow33/50   frames of the window that took longer than 33.4 / 50 ms
//   rp ... savedMiB   per-frame averages from the render thread:
//     rp        render encoders (draw passes, clears, blits, resolves, restores)
//     skip      draw/clear passes that needed no encoder at all
//     cb        command buffers committed
//     draws     draws encoded
//     ld/clr/ldDc   attachment loads: Load / Clear / DontCare
//     st/stDc   attachment stores: Store / DontCare
//     rsv       MSAA resolves folded into the rendering pass's store
//     restore   skipped stores that had to be redone because something read them
//     savedMiB  estimated attachment traffic avoided vs. Load/Store everywhere
//     attMs     render-thread CPU time in the attachment optimization (pass decisions,
//               state tracking, restores), ms per second: its cost, apart from
//               the compile waits below (cold shader/PSO caches)
//     clrFold   clears folded into the load action of the target's next pass
//     clrPass   clears that needed a pass of their own
//   sh/pso      shaders / pipelines compiled in the window
//   wait        render-thread waits for compiles: count / total ms
//   allocMiB    Metal's currentAllocatedSize
//   att         attachment optimization: on, off (startup) or live-off (no_attach_opt)
//   split       per frame, passes that reopen exactly the attachments the
//               previous pass closed and load them: the store and the load a
//               single pass wouldn't have needed (docs/gpu-4k.md). Not
//               counted across Present. splitSubmit / splitXfer / splitClear:
//               of those, with a command buffer submit (DXVK's flush rule,
//               queries, waits), else a copy/blit/resolve, else a clear in
//               between; the rest ended on a view change (read-only depth,
//               sRGB), a vertex fence, an image init or a folded resolve. splitMiB: the bytes they load.
//   carried     per frame, deferrable flushes that kept the open pass (G1,
//               docs/g1-early-commit.md; the work before it is committed, if any);
//               carryRefused: ... that the backlog gate refused (the GPU had caught up);
//               carryCap: ... that ended it after the per-serial cap. cb= includes the
//               prefix commits of carried flushes.
//   flush<Origin>=flushed/refused   per Present (app thread, d9mt #127): the front end's
//               flush requests by why it asked (FlushOrigin below). Chunk: a CS chunk filled
//               up; Rt: SetRenderTarget; Ds: SetDepthStencilSurface; EndScene; Tex: a texture
//               upload (unlock, managed at draw, UpdateSurface, UpdateTexture); Buf: a buffer
//               upload (unlock, managed at draw); Throttle: the staging memory throttle; Wait:
//               WaitForResource (a DONOTWAIT poll or a blocking wait); Query: a query's End or
//               GetData; Present; Other: reset, creation, destruction, the debug query sync.
//               flushed: requests that flushed (forced, or accepted by GpuFlushTracker; a
//               deferrable one may then be carried, see carried=). refused: requests the
//               tracker turned down (too few CS chunks since the last flush for the request's
//               type and the submissions still pending), or that the app profile's
//               frameFlushPacing held back.
//   flushCapped of the refused, those above the flush cap (the app profile's flushCap,
//               d3d9.reproducibleCommandStream), which never flush.
//   constVs/Ps=writes/changed   per Present (d9mt #127): SetVertex/PixelShaderConstantF/I/B
//               calls the device applied (not recorded into a state block), and those that
//               changed a value (the others change nothing and upload nothing).
//   upVs/Ps     constant uploads at draw per Present, into the stage's static and dynamically
//               indexed constant buffers (each counts); upVs/PsKiB: the bytes they took;
//               upVs/PsPadKiB: of those, padding (alignment, the dynamic buffer's spare vec4).
//               Each upload's bytes are aligned to 256, or to 16 with the app profile's
//               constUploadAlign16.
//   upSpec      spec data uploads per Present (alpha test, fog, sampler and bool state: one
//               80-byte block both stages read; aligned as above); upSpecKiB: the bytes they took
//   upWrap      per Present, allocations that found the rest of their 1 MiB ring too small and
//               renamed it, over the static, dynamic and pixel shader constant rings and the
//               spec data's
//   splitMiBSubmit/Xfer/Clear/Other   per frame (#80): splitMiB by the reason the split's
//               previous pass ended, as split= is classified (splitSubmit, splitXfer,
//               splitClear, else Other, the rest). The four add up to
//               splitMiB (each rounded on its own).
//   clrOpen     per frame (#127): full-surface clears (D3D9 Clear, ColorFill) that ended an open
//               pass (any pass, the target's or not); the clear then folds or gets its own pass
//   clrPending  ... clears folded into a pending pass that got a pass of their own because
//               nothing drew there before it was flushed (counted in clrPass too)
//   clrViewFull ... color clears through the part-surface path (clearImageView) whose rect covers
//               the whole mip level: a pass of their own, never folded into the next one
//   clrRect     ... part-surface color clears (D3D9 Clear with rects or a smaller viewport, a
//               part-surface ColorFill): a scissored draw
//   clrRectDs   ... part-surface depth/stencil clears: a draw
//   clrRectDsIn ... of them drawn inside the open pass, which goes on (#129, inpassClear); the
//               rest end the pass and get a pass of their own
//   visitKept   per frame: visits to other targets that drew nothing (and only cleared them,
//               or not even that) across which the open pass stayed open
//               (keepPassOverClearVisit). A restore later in the same pass can still end it
//   dsDrop      per frame: passes that left their depth-stencil out because none of their draws
//               used it (dropUnusedDepthAttachment): no load, no store
//   lockCs=n/ms   the window's totals, not per frame: buffer Locks that found the CS thread
//               behind the buffer's last use (the GPU no longer had it) and synced it, and the
//               time of those Locks' waits
//   lockGpu     ... buffer Locks that found the GPU still had the buffer after the flush and
//               the CS sync, then waited on it. Both are what the Lock found when it checked: if
//               the CS thread or the GPU finishes just after, that part returns at once. The time
//               is the whole WaitForResource call's (the CS sync's included)
//   lockStatic  of lockCs and lockGpu, the Locks of static buffers (DEFAULT pool, WRITEONLY
//               without DYNAMIC). A Lock that needs no wait doesn't count. A buffer on the
//               staging path (BUFFER mode: writes go to a CPU copy that Unlock uploads,
//               flushBuf=) waits at Lock only for a pending readback
//   demoted     static buffers that went from direct mapping to the staging path
//               (d9mt.writeOnlyDemoteLocks)
//   readWait    readbacks that found the CS thread or the GPU not done (texture locks,
//               UpdateTexture sources, a buffer copied at draw), and the time
//               The first line's lock fields also hold what came before the first Present.
//
//   gpuMs       GPU time per frame, from MTL4CommitFeedback: median / 95th percentile / max of the
//               frames whose time arrived in this window (n/a without one), which are a few frames
//               behind those of ms=. Commits that overlap count once, and the gaps between them don't
//               count. A frame is what the render thread commits up to and including a present.
//               Every frame counts once, in gpuSamples or in one of the last four, which are left out
//               when zero to keep the line under Wine's length limit
//   gpuSamples  the frames gpuMs is of
//   gpuFrames   the first and last of them, by frame number (from 1, one more at each present the
//               render thread ran, shown or skipped)
//   gpuMiss     frames without a time: feedback more than eight frames late, or no valid timestamps
//   gpuOver     ... with more than 64 commits
//   gpuErr      ... with a commit that failed (D9MT-GPU-ERROR)
//   gpuGap      frames left out of gpuMs because they aren't one presented frame's work: the first
//               one, a skipped present, the first present after a minimized window, another window or
//               a reset
//
// After STATS and ELIG, the CAUSE line, with the same t=: the window's exact totals, not per frame
// (frames= is the render thread's frame count, the divisor of STATS' per-frame fields). Fields
// that are zero are left out; a line that would get too long goes on in another CAUSE line of the
// same t=, with other fields.
//
//   CAUSE t=63 frames=60 | subRt=120/60/0/0 subEndScene=60/60/60/3981312000 xferBuf=300/60/0/0
//     mixXfer=0/0/60/1990656000 shapeDsRectTexOpen=60 rejectDisabled=60
//
//   <cause>=seen/closed/splits/bytes   how often it happened; the passes with an encoder it ended;
//               the splits (split=) whose only cause it was between the two passes; the bytes those
//               load (splitMiB=)
//     sub...    command buffer submits, seen = serials advanced: Chunk ... Other as flush<Origin>=
//               above; Init: the initializer's flush; Drawable: Present's own submit after the
//               front end's, or that of a skipped present; Carried: a carried flush completing at
//               its pass's end (the pass itself ended for another cause)
//     xfer...   direct encodes: Buf and Tex uploads, Copy, Blit, Resolve, Readback, Mips, InitBuf,
//               Restore (restore=), Scale (MetalFX)
//     clr...    Color, Ds: full-surface clears; RectColor, RectDs: part-surface clears with a pass
//               of their own
//     initTex   a new attachment's first clear; clrView: clrViewFull=; foldResolve: a resolve
//               folded into the store of the pass it ends
//     none      a view or target change, a vertex fence, or the end of a clear's own pass
//     mix...    splits with several causes, by the first of submit, transfer, clear and the rest
//               that is among them. The splits and bytes of sub... and mixSubmit add up to
//               splitSubmit= and splitMiBSubmit=, those of xfer... and mixXfer to splitXfer=, those
//               of clr... (without clrView) and mixClear to splitClear=, and all of them to split=
//   carryPrefix command buffers committed before a carried pass, which advance no serial
//   shape<Color|Ds><Full|Rect>[Tex]<Open|Pend>   every clear: its aspect, the whole surface or a
//               rect, Tex: the image can be sampled, Open: a pass was open, else only pending
//               targets or none. shapeDsRect... add up to clrRectDs=
//   inpass[Tex]<Open|Pend>   of shapeDsRect..., those drawn inside the pass (clrRectDsIn=)
//   reject<Why> the others, by the first reason: Disabled (the app profile's inpassClear is off),
//               Sealed (by its depth-stencil resolve), Query (an active occlusion query), NoPass,
//               Feedback (a feedback loop), OtherTarget (not the pass's depth-stencil), Format,
//               View (sampled image, read-only view), Sampled (a draw of the pass sampled it),
//               Pipeline (none)
//   inpassThenSampled, rejectThenSampled   of both, those whose image a later draw samples before
//               the targets change or the frame ends
//
// After CAUSE, with the same t= and frames=, in seconds that had buffer copies, the COPY line: whether
// each could run before the open pass, instead of ending it. Exact totals, zero fields left out,
// long lines cut, as CAUSE's.
//
//   COPY t=63 frames=60 | independent=240/7864320/0/0 heldRead=60/1966080/60/3981312000
//     managed=300/9830400/60/3981312000 managedInd=240/7864320/0/0 hoisted=240/7864320
//
//   <field>=copies/bytes/splits/reload   the copies and the bytes they copy; the splits those copies
//               alone explain, and the bytes those load
//     independent the copy has no order to keep with the pass
//     held<Why>   the others, by the first reason (rstats::CopyVerdict): Visit, Clear, Closed, Sealed,
//               Encoder, Source, Read, Written, Query, Sync, Carry; Targets, of splits only. Copies
//               before one split: the first of them that was held. The copies add up to hoisted= and
//               xferBuf='s seen, the splits and reload to xferBuf='s splits and bytes
//     managed/poolOther, vb/ib/kindOther, first/update, full/partial, srcStaged/srcOther,
//     encoder/deferred   all of them again, by what the copy is (rstats::CopyClass); a split's: by the
//               first copy before it. Each group adds up to the same totals. <name>Ind: the
//               independent ones
//   mixSubmit, mixXfer=splits/reload/heldSplits/heldReload   the splits of CAUSE's fields of that name
//               that had a buffer copy among their causes: all copies independent, then one or more
//               held. In no other field here
//   hoisted=copies/bytes   of independent, those that ran before the open pass, which went on: no seen,
//               closed or split of xferBuf=. The others end the pass: not a vertex or index copy, a range
//               outside its buffer, or no encoder for it
//
// Then, in the same form (exact totals, zero fields left out, long lines cut), CSPACK, CARRY and HINT:
// what fills the CS chunks, what became of each flush in the back end, and why each hint flushed.
//
//   CSPACK t=63 frames=60 | draw=90000/5760000 constants=180000/11520000 state=60000/3840000
//     full=1260/40320 flush=60/480000 present=120/960000
//
//   <family>=commands/bytes   (rstats::CsFamily) the commands the CS thread was about to run, and their
//               bytes in the chunks, with the alignment before them and the data appended to them (a draw
//               appended to an open draw command adds bytes only). other: debug labels and
//               D9MT_PROFILE's own API tags
//   <dispatch>=chunks/unused bytes   (rstats::CsDispatch) full: the next command didn't fit; flush, sync
//               (a wait for the CS thread), present; inject: the high-priority queue
//   All families' bytes and all dispatches' unused bytes add up to 16384 per chunk. The families add up
//   to PROF's csCmds and csKiB, the dispatches to csChunks and csInject (over PROF's own window).
//
//   CARRY t=63 frames=60 | endSceneCarried=60/58 chunkFrameDone=40/40 presentNotDeferrable=60/60
//
//   <origin><outcome>=flushes/with a prefix   the origins of CAUSE's sub..., the outcomes of
//               rstats::CarryOutcome; a prefix is work recorded before the open pass. Carried add up to
//               carried=, their prefixes to CAUSE's carryPrefix, FrameDone to carryRefused= and Cap to
//               carryCap=. An origin's others, without NoCmdBuf, are its sub...='s seen; the back end's own
//               submits (subCarried, Present's drawable, teardown) are in sub... only
//
//   HINT t=63 presents=60 | chunkAcceptLowPending=60/0/360/60 chunkRefuseWeakDelta=300/0/900/300
//     rtAcceptStrong=60/0/240/60 presentForced=60/0/0/0
//
//   <origin><verdict>=requests/promoted/chunks/pending   the origins of flush<Origin>=, the verdicts of
//               GpuFlushVerdict. promoted: weak hints evaluated as the strong one refused before them;
//               chunks: CS chunks since the last flush, and pending: submissions not completed, both
//               summed over the requests (divide by them)
//   Accept... and Forced (no hint: the flush had to happen) add up to flush<Origin>='s flushed, Refuse...
//   to its refused, RefuseCap to flushCapped=
//
// When the second had restores, a RESTORE line follows with what they were
// for (mtl/mtl_restore_stats.h); RESTORE-SUMMARY when the device is destroyed.
//
// Off (D9MT_PROFILE unset): never called. Header-only and
// dependency-free so the window logic and the format can be unit-tested
// natively (test/native/stats_test.cpp).

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "d3d9_hitch.h"
#include "../util/util_flush.h"
#include "../util/util_likely.h"
#include "../mtl/mtl_render_stats.h"
#include "../mtl/mtl_restore_stats.h"

namespace dxvk::stats {

  using CompileTotals = hitch::Profiler::CompileTotals;

  template<typename Device, typename Note>
  auto lockAndCount(Device& device, Note note) {
    if (likely(!hitch::g_enabled))
      return device.LockDevice();
    auto lock = device.LockDeviceProfiled();
    note();
    return lock;
  }

  struct FrontendCounts {
    uint64_t drawCalls = 0u;
    uint64_t streamCalls = 0u;
    uint64_t streamBinds = 0u;
    uint64_t offsetOnly = 0u;
    uint64_t fusedCandidates = 0u;
    uint32_t pending = 0u;

    void noteStream(uint32_t slot, bool sameBuffer, bool bound, uint32_t oldOffset,
                    uint32_t offset, uint32_t oldStride, uint32_t stride) {
      streamCalls++;
      if (sameBuffer && (!bound || (oldOffset == offset && oldStride == stride)))
        return;

      const uint32_t bit = 1u << slot;
      pending &= ~bit;
      streamBinds += bound;
      if (sameBuffer && bound && oldStride == stride) {
        offsetOnly++;
        pending |= bit;
      }
    }

    void noteDraw(uint32_t usedStreams, bool uploadVbos, bool rebind, uint32_t perDraw) {
      if (!uploadVbos)
        usedStreams &= ~1u & ~perDraw;
      else if (rebind)
        usedStreams = 0u;
      for (uint32_t mask = pending & usedStreams; mask; mask &= mask - 1u)
        fusedCandidates++;
      pending = 0u;
    }
  };

  struct Extra {
    FrontendCounts frontend;
    uint64_t    allocBytes = 0u;
    const char* att        = "on";
    rstats::GpuWindow gpu;
  };

  // Why the front end asked for a flush (a command buffer submit): the STATS flush<Origin>=
  // fields (d9mt #127).
  enum class FlushOrigin : uint32_t {
    ChunkFull = 0,  // a CS chunk filled up (EmitCs, a weak hint)
    RenderTarget,   // SetRenderTarget (strong for RT 0, weak otherwise)
    DepthStencil,   // SetDepthStencilSurface (weak)
    EndScene,       // EndScene (strong, deferrable)
    Texture,        // a texture upload: unlock, managed at draw, UpdateSurface, UpdateTexture (weak)
    Buffer,         // a buffer upload: unlock, or a managed buffer at draw (weak)
    Throttle,       // staging memory throttle (synchronization, or forced past the in-flight limit)
    Wait,           // WaitForResource: a D3DLOCK_DONOTWAIT poll (weak) or a blocking wait (forced)
    Query,          // a query's End (event) or GetData (synchronization, or forced)
    Present,        // Present (forced)
    Other,          // device reset, creation and destruction, the debug query sync (forced)
    Count
  };

  constexpr rstats::Cause submitCause(FlushOrigin origin) {
    return rstats::Cause(uint8_t(origin));
  }
  static_assert(submitCause(FlushOrigin::ChunkFull) == rstats::Cause::SubmitChunk
             && submitCause(FlushOrigin::RenderTarget) == rstats::Cause::SubmitRt
             && submitCause(FlushOrigin::DepthStencil) == rstats::Cause::SubmitDs
             && submitCause(FlushOrigin::EndScene) == rstats::Cause::SubmitEndScene
             && submitCause(FlushOrigin::Texture) == rstats::Cause::SubmitTexture
             && submitCause(FlushOrigin::Buffer) == rstats::Cause::SubmitBuffer
             && submitCause(FlushOrigin::Throttle) == rstats::Cause::SubmitThrottle
             && submitCause(FlushOrigin::Wait) == rstats::Cause::SubmitWait
             && submitCause(FlushOrigin::Query) == rstats::Cause::SubmitQuery
             && submitCause(FlushOrigin::Present) == rstats::Cause::SubmitPresent
             && submitCause(FlushOrigin::Other) == rstats::Cause::SubmitOther
             && uint32_t(FlushOrigin::Count) == uint32_t(rstats::Cause::SubmitInit));

  // The front end's flush requests by origin: those that flushed (forced, or accepted by
  // GpuFlushTracker) and those the tracker refused; of the refused, those whose type is above
  // the cap (flushCap, d3d9.reproducibleCommandStream), which never flush. Counted by the
  // app thread under the device lock and copied under it for STATS; totals since the device was
  // created.
  struct FlushCounts {
    uint64_t flushed[uint32_t(FlushOrigin::Count)] = { };
    uint64_t refused[uint32_t(FlushOrigin::Count)] = { };
    uint64_t capped = 0u;

    // The hints among them by verdict (the HINT line); the rest of flushed was forced.
    struct Hint {
      uint64_t n = 0u, promoted = 0u, chunks = 0u, pending = 0u;
    };
    Hint hints[uint32_t(FlushOrigin::Count)][uint32_t(GpuFlushVerdict::Count)];

    void noteHint(FlushOrigin o, const GpuFlushDecision& d) {
      Hint& h = hints[uint32_t(o)][uint32_t(d.verdict)];
      h.n++;
      h.promoted += d.promoted ? 1u : 0u;
      h.chunks   += d.chunks;
      h.pending  += d.pending;
    }

    uint64_t chunkRetries() const {
      return flushed[uint32_t(FlushOrigin::ChunkFull)] + refused[uint32_t(FlushOrigin::ChunkFull)];
    }

    void noteFlushed(FlushOrigin o) {
      flushed[uint32_t(o)]++;
    }

    void noteRefused(FlushOrigin o, bool aboveCap) {
      refused[uint32_t(o)]++;
      capped += aboveCap ? 1u : 0u;
    }
  };

  // Shader constants per stage (0 vertex, 1 pixel; d9mt #127): the SetShaderConstantF/I/B calls
  // the device applied and those of them that changed a value; at draw, the uploads into the
  // constant buffers (a static and a dynamically indexed one count apart), the bytes they took
  // and the part of those that is padding (alignment, the dynamic buffer's spare vec4). Counted
  // and copied under the device lock, like FlushCounts.
  struct ConstCounts {
    uint64_t writes[2]      = { };
    uint64_t changed[2]     = { };
    uint64_t uploads[2]     = { };
    uint64_t uploadBytes[2] = { };
    uint64_t padBytes[2]    = { };
    uint64_t specUploads    = 0u;   // spec data (BindSpecConstants), both stages share it
    uint64_t specBytes      = 0u;
    uint64_t wraps          = 0u;   // ring wraps of the shader constant and spec data buffers

    uint64_t changedBytes[2] = { };

    template<typename T>
    void noteVectors(uint32_t stage, const void* previous, const T* values, uint32_t count) {
      const auto* old = static_cast<const unsigned char*>(previous);
      for (uint32_t i = 0; i < 4u * count; i++)
        if (std::memcmp(old + i * sizeof(T), values + i, sizeof(T)))
          changedBytes[stage] += sizeof(T);
    }

    // Whether any value changed: the update of BOOLs itself reports every write as a change.
    template<typename T>
    bool noteBools(uint32_t stage, const uint32_t* bits, uint32_t start, const T* values, uint32_t count) {
      bool any = false;
      for (uint32_t i = 0; i < count; i++) {
        const uint32_t reg = start + i;
        if (((bits[reg / 32u] >> (reg % 32u)) & 1u) != bool(values[i])) {
          changedBytes[stage] += sizeof(T);
          any = true;
        }
      }
      return any;
    }

    uint64_t copiedBytes(uint32_t stage) const {
      return uploadBytes[stage] - padBytes[stage];
    }

    void noteWrite(uint32_t stage, bool changedValue) {
      writes[stage]++;
      changed[stage] += changedValue ? 1u : 0u;
    }

    void noteUpload(uint32_t stage, uint64_t dataBytes, uint64_t allocatedBytes) {
      uploads[stage]++;
      uploadBytes[stage] += allocatedBytes;
      padBytes[stage]    += allocatedBytes - dataBytes;
    }

    void noteSpecUpload(uint64_t allocatedBytes) {
      specUploads++;
      specBytes += allocatedBytes;
    }
  };

  // What a WaitForResource call waited for: a buffer Lock (a static buffer, DEFAULT pool and
  // WRITEONLY without DYNAMIC, apart from the others) or a readback (a texture lock, an
  // UpdateTexture source, a buffer copied at draw).
  enum class LockWait : uint32_t { Buffer, StaticBuffer, Readback };

  // The lock waits for STATS (lockCs= … readWait=): WaitForResource calls that found something to
  // wait for, by what for. A buffer lock waits in one of two ways: it syncs the CS thread up to the
  // buffer's last use (cs), or the GPU still has the buffer and it flushes, syncs and blocks
  // (gpu). Calls that found nothing to wait for don't count. Also the static buffers demoted to
  // staging (the memory profile's writeOnlyDemoteLocks). Counted and copied under the device
  // lock, like FlushCounts.
  struct LockWaitCounts {
    uint64_t cs = 0u, csNs = 0u;
    uint64_t gpu = 0u, gpuNs = 0u;
    uint64_t staticBuffer = 0u;   // of cs and gpu, the static buffers' locks
    uint64_t readback = 0u, readbackNs = 0u;
    uint64_t demoted = 0u;

    void noteWait(LockWait what, bool gpuBlocked, uint64_t ns) {
      if (what == LockWait::Readback) {
        readback++;
        readbackNs += ns;
        return;
      }
      (gpuBlocked ? gpu : cs)++;
      (gpuBlocked ? gpuNs : csNs) += ns;
      staticBuffer += what == LockWait::StaticBuffer ? 1u : 0u;
    }
  };

  // The CAUSE line of one window's render-thread counters: exact totals, only the fields that
  // aren't zero, cut into further lines of the same t= at kCauseLineMax (the log's line limit).
  constexpr size_t kCauseLineMax = 900u;

  // Fields after "<name> t=<t> frames=<frames> |", in as many lines as they need.
  class FieldLines {
  public:
    FieldLines(const char* name, double t, uint64_t frames, const char* unit = "frames") {
      char buf[128];
      std::snprintf(buf, sizeof(buf), "%s t=%.0f %s=%llu |", name, t, unit, (unsigned long long)frames);
      m_head = buf;
      lines.push_back(m_head);
    }
    void append(const char* field) {
      if (lines.back().size() + std::strlen(field) > kCauseLineMax)
        lines.push_back(m_head);
      lines.back() += field;
    }
    // " <name>=a/b/c/d", unless all are zero.
    void four(const char* name, const char* suffix, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
      if (!(a | b | c | d))
        return;
      char buf[128];
      std::snprintf(buf, sizeof(buf), " %s%s=%llu/%llu/%llu/%llu", name, suffix, (unsigned long long)a,
        (unsigned long long)b, (unsigned long long)c, (unsigned long long)d);
      append(buf);
    }
    // " <name>=a/b", unless both are zero.
    void two(const char* name, const char* suffix, uint64_t a, uint64_t b) {
      if (!(a | b))
        return;
      char buf[128];
      std::snprintf(buf, sizeof(buf), " %s%s=%llu/%llu", name, suffix, (unsigned long long)a, (unsigned long long)b);
      append(buf);
    }
    // The lines, or none without a field.
    std::vector<std::string> taken() const {
      return lines.back() == m_head ? std::vector<std::string>() : lines;
    }
    std::vector<std::string> lines;
  private:
    std::string m_head;
  };

  inline std::vector<std::string> causeLines(double t, const uint64_t (&d)[rstats::Count]) {
    static constexpr const char* kCauses[] = {
      "subChunk", "subRt", "subDs", "subEndScene", "subTex", "subBuf", "subThrottle", "subWait", "subQuery",
      "subPresent", "subOther", "subInit", "subDrawable", "subCarried",
      "xferBuf", "xferTex", "xferCopy", "xferBlit", "xferResolve", "xferReadback", "xferMips", "xferInitBuf",
      "xferRestore", "xferScale",
      "clrColor", "clrDs", "clrRectColor", "clrRectDs",
      "initTex", "clrView", "foldResolve", "none",
      "mixSubmit", "mixXfer", "mixClear", "mixOther"
    };
    static_assert(sizeof(kCauses) / sizeof(kCauses[0]) == rstats::CauseBuckets);
    static constexpr const char* kRejects[] = {
      "Disabled", "Sealed", "Query", "NoPass", "Feedback", "OtherTarget", "Format", "View", "Sampled", "Pipeline"
    };
    static_assert(sizeof(kRejects) / sizeof(kRejects[0]) == uint32_t(rstats::InpassReject::Count));

    FieldLines out("CAUSE", t, d[rstats::Frames]);
    auto value = [&] (const char* name, const char* suffix, uint64_t n) {
      if (!n)
        return;
      char buf[128];
      std::snprintf(buf, sizeof(buf), " %s%s=%llu", name, suffix, (unsigned long long)n);
      out.append(buf);
    };

    for (uint32_t i = 0u; i < rstats::CauseBuckets; i++) {
      const bool mixed = i >= uint32_t(rstats::Cause::Count);
      const uint64_t seen   = mixed ? 0u : d[rstats::CauseSeen + i];
      const uint64_t closed = mixed ? 0u : d[rstats::CauseClosed + i];
      out.four(kCauses[i], "", seen, closed, d[rstats::CauseSplits + i], d[rstats::CauseSplitBytes + i]);
    }
    value("carryPrefix", "", d[rstats::CarryPrefixes]);
    for (uint32_t i = 0u; i < rstats::ClearShapeCount; i++) {
      const std::string name = std::string(i & rstats::ShapeDs ? "shapeDs" : "shapeColor")
        + (i & rstats::ShapeRect ? "Rect" : "Full") + (i & rstats::ShapeSampled ? "Tex" : "");
      value(name.c_str(), i & rstats::ShapeOpen ? "Open" : "Pend", d[rstats::ClearShapes + i]);
    }
    for (uint32_t i = 0u; i < 4u; i++)
      value(i & 1u ? "inpassTex" : "inpass", i & 2u ? "Open" : "Pend", d[rstats::ClearsInpass + i]);
    for (uint32_t i = 0u; i < uint32_t(rstats::InpassReject::Count); i++)
      value("reject", kRejects[i], d[rstats::InpassRejects + i]);
    value("inpassThenSampled", "", d[rstats::ClearsInSampled]);
    value("rejectThenSampled", "", d[rstats::ClearsOutSampled]);
    return out.lines;
  }

  // The COPY line of the same counters; none without a buffer copy.
  inline std::vector<std::string> copyLines(double t, const uint64_t (&d)[rstats::Count]) {
    static constexpr const char* kVerdicts[] = {
      "independent", "heldVisit", "heldClear", "heldClosed", "heldSealed", "heldEncoder", "heldSource",
      "heldRead", "heldWritten", "heldQuery", "heldSync", "heldCarry", "heldTargets"
    };
    static_assert(sizeof(kVerdicts) / sizeof(kVerdicts[0]) == uint32_t(rstats::CopyVerdict::Count));
    static constexpr const char* kSides[] = {
      "managed", "poolOther", "vb", "ib", "kindOther", "first", "update", "full", "partial",
      "srcStaged", "srcOther", "encoder", "deferred"
    };
    static_assert(sizeof(kSides) / sizeof(kSides[0]) == rstats::CopySideCount);

    bool any = false;
    for (uint32_t i = rstats::CopyVerdicts; i < rstats::CopyEnd; i++)
      any = any || d[i];
    if (!any)
      return { };

    FieldLines out("COPY", t, d[rstats::Frames]);
    const auto field = [&] (const char* name, const char* suffix, uint32_t at) {
      out.four(name, suffix, d[at], d[at + 1u], d[at + 2u], d[at + 3u]);
    };
    for (uint32_t i = 0u; i < uint32_t(rstats::CopyVerdict::Count); i++)
      field(kVerdicts[i], "", rstats::CopyVerdicts + i * rstats::CopyFields);
    for (uint32_t i = 0u; i < rstats::CopySideCount; i++) {
      field(kSides[i], "", rstats::CopySides + i * 2u * rstats::CopyFields);
      field(kSides[i], "Ind", rstats::CopySides + (i * 2u + 1u) * rstats::CopyFields);
    }
    out.two("hoisted", "", d[rstats::CopyHoisted], d[rstats::CopyHoisted + 1u]);
    field("mixSubmit", "", rstats::CopyMixed);
    field("mixXfer", "", rstats::CopyMixed + 4u);
    return out.lines;
  }

  // The CSPACK line of the same counters.
  inline std::vector<std::string> csPackLines(double t, const uint64_t (&d)[rstats::Count]) {
    static constexpr const char* kFamilies[] = {
      "draw", "geometry", "constants", "shader", "texture", "state", "target", "resource", "control", "other"
    };
    static_assert(sizeof(kFamilies) / sizeof(kFamilies[0]) == uint32_t(rstats::CsFamily::Count));
    static constexpr const char* kDispatches[] = { "full", "flush", "sync", "present", "inject" };
    static_assert(sizeof(kDispatches) / sizeof(kDispatches[0]) == uint32_t(rstats::CsDispatch::Count));

    FieldLines out("CSPACK", t, d[rstats::Frames]);
    for (uint32_t i = 0u; i < uint32_t(rstats::CsFamily::Count); i++)
      out.two(kFamilies[i], "", d[rstats::CsPacked + i * 2u], d[rstats::CsPacked + i * 2u + 1u]);
    for (uint32_t i = 0u; i < uint32_t(rstats::CsDispatch::Count); i++)
      out.two(kDispatches[i], "", d[rstats::CsDispatched + i * 2u], d[rstats::CsDispatched + i * 2u + 1u]);
    return out.taken();
  }

  // The CARRY line of the same counters.
  inline std::vector<std::string> carryLines(double t, const uint64_t (&d)[rstats::Count]) {
    static constexpr const char* kOrigins[] = {
      "chunk", "rt", "ds", "endScene", "tex", "buf", "throttle", "wait", "query", "present", "other",
      "init", "drawable", "carried"
    };
    static_assert(sizeof(kOrigins) / sizeof(kOrigins[0]) == rstats::kSubmitCauseCount);
    static constexpr const char* kOutcomes[] = {
      "Carried", "NotDeferrable", "NoCmdBuf", "Off", "Visit", "NoPass", "Encoder", "Small", "Cap", "FrameDone"
    };
    constexpr uint32_t outcomes = uint32_t(rstats::CarryOutcome::Count);
    static_assert(sizeof(kOutcomes) / sizeof(kOutcomes[0]) == outcomes);

    FieldLines out("CARRY", t, d[rstats::Frames]);
    for (uint32_t i = 0u; i < rstats::kSubmitCauseCount * outcomes; i++)
      out.two(kOrigins[i / outcomes], kOutcomes[i % outcomes], d[rstats::CarryOutcomes + i * 2u], d[rstats::CarryOutcomes + i * 2u + 1u]);
    return out.taken();
  }

  // The HINT line: the front end's flush requests between two copies of its counts.
  inline std::vector<std::string> hintLines(double t, uint64_t presents, const FlushCounts& now, const FlushCounts& last) {
    static constexpr const char* kOrigins[] = {
      "chunk", "rt", "ds", "endScene", "tex", "buf", "throttle", "wait", "query", "present", "other"
    };
    static_assert(sizeof(kOrigins) / sizeof(kOrigins[0]) == uint32_t(FlushOrigin::Count));
    static constexpr const char* kVerdicts[] = {
      "AcceptExplicit", "AcceptStrong", "AcceptLowPending", "AcceptChunkDelta",
      "RefuseNoChunk", "RefuseCap", "RefuseHeld", "RefuseStrongDelta", "RefuseWeakDelta", "RefuseBacklog"
    };
    static_assert(sizeof(kVerdicts) / sizeof(kVerdicts[0]) == uint32_t(GpuFlushVerdict::Count));

    FieldLines out("HINT", t, presents, "presents");
    for (uint32_t o = 0u; o < uint32_t(FlushOrigin::Count); o++) {
      uint64_t forced = now.flushed[o] - last.flushed[o];
      for (uint32_t v = 0u; v < uint32_t(GpuFlushVerdict::Count); v++) {
        const FlushCounts::Hint& a = now.hints[o][v];
        const FlushCounts::Hint& b = last.hints[o][v];
        out.four(kOrigins[o], kVerdicts[v], a.n - b.n, a.promoted - b.promoted, a.chunks - b.chunks, a.pending - b.pending);
        if (GpuFlushVerdict(v) <= GpuFlushVerdict::ChunkDelta)
          forced -= a.n - b.n;
      }
      out.four(kOrigins[o], "Forced", forced, 0u, 0u, 0u);
    }
    return out.taken();
  }

  // STATS' gpu... fields.
  inline std::string gpuFields(rstats::GpuWindow gpu) {
    char ms[96] = "n/a", frames[48] = "n/a", buf[256];
    const size_t n = gpu.ms.size();
    if (n) {
      std::sort(gpu.ms.begin(), gpu.ms.end());
      const auto at = [&] (double q) { return double(gpu.ms[std::min(n - 1u, size_t(double(n) * q))]); };
      std::snprintf(ms, sizeof(ms), "%.2f/%.2f/%.2f", at(0.5), at(0.95), at(1.0));
      std::snprintf(frames, sizeof(frames), "%llu/%llu", (unsigned long long)gpu.first, (unsigned long long)gpu.last);
    }
    std::snprintf(buf, sizeof(buf), " | gpuMs=%s gpuSamples=%llu gpuFrames=%s", ms, (unsigned long long)n, frames);
    std::string fields = buf;
    const auto lost = [&] (const char* name, uint64_t count) {
      if (count)
        fields += std::string(" ") + name + "=" + std::to_string(count);
    };
    lost("gpuMiss", gpu.lost[uint32_t(rstats::GpuTime::Missing)]);
    lost("gpuOver", gpu.lost[uint32_t(rstats::GpuTime::Overflow)]);
    lost("gpuErr",  gpu.lost[uint32_t(rstats::GpuTime::Error)]);
    lost("gpuGap",  gpu.gaps);
    return fields;
  }

  class Window {

  public:

    FrontendCounts frontend;

    static constexpr uint64_t PeriodNs = 1000000000ull;

    // One Present. Returns true when a line is due (a second has passed).
    bool addFrame(uint64_t nowNs) {
      if (!m_startNs) {
        m_startNs = m_winStartNs = m_lastNs = nowNs;
        return false;
      }
      m_dts.push_back(float(double(nowNs - m_lastNs) * 1e-6));
      m_lastNs = nowNs;
      return nowNs - m_winStartNs >= PeriodNs;
    }

    // Seconds since the first Present (the STATS line's t).
    double seconds(uint64_t nowNs) const {
      return m_startNs ? double(nowNs - m_startNs) * 1e-9 : 0.0;
    }

    struct Lines {
      std::string stats;
      std::string elig;
      std::vector<std::string> causes;   // CAUSE, COPY, CSPACK, CARRY, HINT
    };

    Lines take(uint64_t nowNs, const rstats::Snapshot& rs, const CompileTotals& ct, const Extra& extra,
               const FlushCounts& fc, const ConstCounts& cc, const LockWaitCounts& lw) {
      const double winS = double(nowNs - m_winStartNs) * 1e-9;
      const size_t n = m_dts.size();

      double sum = 0.0, mx = 0.0;
      uint32_t slow33 = 0u, slow50 = 0u;
      for (float dt : m_dts) {
        sum += dt;
        mx = std::max(mx, double(dt));
        slow33 += dt > 33.4f ? 1u : 0u;
        slow50 += dt > 50.0f ? 1u : 0u;
      }
      double p99 = 0.0;
      if (n) {
        std::vector<float> sorted = m_dts;
        const size_t k = std::min(n - 1u, size_t(double(n) * 0.99));
        std::nth_element(sorted.begin(), sorted.begin() + k, sorted.end());
        p99 = sorted[k];
      }

      // Render-thread counters: per frame of the render thread in this window.
      uint64_t d[rstats::Count];
      for (uint32_t i = 0u; i < rstats::Count; i++)
        d[i] = rs.v[i] - m_rs.v[i];
      const double rf = d[rstats::Frames] ? double(d[rstats::Frames]) : 1.0;
      auto pf = [&] (uint32_t c) { return double(d[c]) / rf; };
      const double savedMiB = double(int64_t(d[rstats::BytesSaved])) / rf / double(1u << 20);

      const double t = seconds(nowNs);
      char buf[640];
      std::snprintf(buf, sizeof(buf),
        "STATS t=%.0f fps=%.1f ms=%.1f/%.1f/%.1f slow33=%u slow50=%u"
        " | rp=%.1f skip=%.1f cb=%.1f draws=%.0f"
        " | ld=%.1f clr=%.1f ldDc=%.1f st=%.1f stDc=%.1f rsv=%.1f restore=%.1f savedMiB=%.1f"
        " attMs=%.2f clrFold=%.1f clrPass=%.1f"
        " | sh=%llu pso=%llu wait=%llu/%.1fms | allocMiB=%llu att=%s"
        " | split=%.1f splitSubmit=%.1f splitXfer=%.1f splitClear=%.1f splitMiB=%.1f carried=%.1f carryRefused=%.1f carryCap=%.1f",
        t, winS > 0.0 ? double(n) / winS : 0.0,
        n ? sum / double(n) : 0.0, p99, mx, slow33, slow50,
        pf(rstats::RenderPasses), pf(rstats::PassesSkipped), pf(rstats::CmdBufs), pf(rstats::Draws),
        pf(rstats::LoadLoad), pf(rstats::LoadClear), pf(rstats::LoadDontCare),
        pf(rstats::StoreStore), pf(rstats::StoreDontCare), pf(rstats::ResolveFolded),
        pf(rstats::Restores), savedMiB,
        winS > 0.0 ? double(d[rstats::AttNs]) * 1e-6 / winS : 0.0,
        pf(rstats::ClearsFolded), pf(rstats::ClearPasses),
        (unsigned long long)(ct.shaders - m_ct.shaders), (unsigned long long)(ct.psos - m_ct.psos),
        (unsigned long long)(ct.waits - m_ct.waits), double(ct.waitsNs - m_ct.waitsNs) * 1e-6,
        (unsigned long long)(extra.allocBytes >> 20), extra.att,
        pf(rstats::Splits), pf(rstats::SplitsSubmit), pf(rstats::SplitsXfer), pf(rstats::SplitsClear),
        double(d[rstats::SplitBytes]) / rf / double(1u << 20),
        pf(rstats::FlushesCarried), pf(rstats::CarryRefused), pf(rstats::CarryCapped));

      // Front-end flush requests per Present of the window: flushed/refused by origin.
      static constexpr const char* kOrigins[uint32_t(FlushOrigin::Count)] = {
        "Chunk", "Rt", "Ds", "EndScene", "Tex", "Buf", "Throttle", "Wait", "Query", "Present", "Other"
      };
      const double pn = n ? double(n) : 1.0;
      Lines lines { buf, {}, causeLines(t, d) };
      for (auto& more : { copyLines(t, d), csPackLines(t, d), carryLines(t, d), hintLines(t, n, fc, m_fc) })
        lines.causes.insert(lines.causes.end(), more.begin(), more.end());
      for (uint32_t i = 0u; i < uint32_t(FlushOrigin::Count); i++) {
        std::snprintf(buf, sizeof(buf), "%s flush%s=%.1f/%.1f", i ? "" : " |", kOrigins[i],
          double(fc.flushed[i] - m_fc.flushed[i]) / pn, double(fc.refused[i] - m_fc.refused[i]) / pn);
        lines.stats += buf;
      }
      std::snprintf(buf, sizeof(buf), " flushCapped=%.1f", double(fc.capped - m_fc.capped) / pn);
      lines.stats += buf;

      // Shader constants per Present: writes/changed, uploads, their KiB and padding KiB.
      static constexpr const char* kStages[2] = { "Vs", "Ps" };
      for (uint32_t s = 0u; s < 2u; s++) {
        std::snprintf(buf, sizeof(buf), "%s const%s=%.1f/%.1f", s ? "" : " |", kStages[s],
          double(cc.writes[s] - m_cc.writes[s]) / pn, double(cc.changed[s] - m_cc.changed[s]) / pn);
        lines.stats += buf;
      }
      for (uint32_t s = 0u; s < 2u; s++) {
        std::snprintf(buf, sizeof(buf), " up%s=%.1f up%sKiB=%.1f up%sPadKiB=%.1f",
          kStages[s], double(cc.uploads[s] - m_cc.uploads[s]) / pn,
          kStages[s], double(cc.uploadBytes[s] - m_cc.uploadBytes[s]) / 1024.0 / pn,
          kStages[s], double(cc.padBytes[s] - m_cc.padBytes[s]) / 1024.0 / pn);
        lines.stats += buf;
      }
      std::snprintf(buf, sizeof(buf), " upSpec=%.1f upSpecKiB=%.1f upWrap=%.2f",
        double(cc.specUploads - m_cc.specUploads) / pn,
        double(cc.specBytes - m_cc.specBytes) / 1024.0 / pn,
        double(cc.wraps - m_cc.wraps) / pn);
      lines.stats += buf;

      const auto& f = extra.frontend;
      std::snprintf(buf, sizeof(buf),
        "ELIG t=%.0f | drawCalls=%llu streamCalls=%llu streamBinds=%llu offsetOnly=%llu offsetToDraw=%llu chunkRetry=%llu"
        " changedVsB=%llu copiedVsB=%llu changedPsB=%llu copiedPsB=%llu"
        " drawArgs=%llu abBuild=%llu abAvoidVs=%llu abAvoidPs=%llu newPairs=%llu",
        t, (unsigned long long)(f.drawCalls - m_frontend.drawCalls),
        (unsigned long long)(f.streamCalls - m_frontend.streamCalls),
        (unsigned long long)(f.streamBinds - m_frontend.streamBinds),
        (unsigned long long)(f.offsetOnly - m_frontend.offsetOnly),
        (unsigned long long)(f.fusedCandidates - m_frontend.fusedCandidates),
        (unsigned long long)(fc.chunkRetries() - m_fc.chunkRetries()),
        (unsigned long long)(cc.changedBytes[0] - m_cc.changedBytes[0]),
        (unsigned long long)(cc.copiedBytes(0) - m_cc.copiedBytes(0)),
        (unsigned long long)(cc.changedBytes[1] - m_cc.changedBytes[1]),
        (unsigned long long)(cc.copiedBytes(1) - m_cc.copiedBytes(1)),
        (unsigned long long)d[rstats::DrawArgs], (unsigned long long)d[rstats::AbBuild],
        (unsigned long long)d[rstats::AbAvoidVs], (unsigned long long)d[rstats::AbAvoidPs],
        (unsigned long long)d[rstats::NewPairs]);
      lines.elig = buf;

      // Split bytes by reason and the clear paths (#80, #127), per render-thread frame.
      constexpr double MiB = 1.0 / double(1u << 20);
      std::snprintf(buf, sizeof(buf),
        " | splitMiBSubmit=%.1f splitMiBXfer=%.1f splitMiBClear=%.1f splitMiBOther=%.1f"
        " | clrOpen=%.1f clrPending=%.1f clrViewFull=%.1f clrRect=%.1f clrRectDs=%.1f clrRectDsIn=%.1f visitKept=%.1f dsDrop=%.1f"
        " clrHeld=%.1f clrHeldRun=%.1f clrHeldDrop=%.1f copyUnread=%.1f copyLate=%llu",
        double(d[rstats::SplitBytesSubmit]) / rf * MiB, double(d[rstats::SplitBytesXfer]) / rf * MiB,
        double(d[rstats::SplitBytesClear]) / rf * MiB, double(d[rstats::SplitBytesOther]) / rf * MiB,
        pf(rstats::ClearsOpen), pf(rstats::ClearsPending), pf(rstats::ClearsViewFull),
        pf(rstats::ClearsRect), pf(rstats::ClearsRectDs), pf(rstats::ClearsRectDsIn), pf(rstats::VisitsKept), pf(rstats::DsDropped),
        pf(rstats::ClearsHeld), pf(rstats::ClearsHeldRun), pf(rstats::ClearsHeldDropped), pf(rstats::CopiesUnread),
        (unsigned long long)d[rstats::CopiesLate]);
      lines.elig += buf;

      // Lock waits: the window's totals, not per frame (a few in a second are worth seeing).
      std::snprintf(buf, sizeof(buf),
        " | lockCs=%llu/%.2fms lockGpu=%llu/%.2fms lockStatic=%llu demoted=%llu readWait=%llu/%.2fms",
        (unsigned long long)(lw.cs - m_lw.cs), double(lw.csNs - m_lw.csNs) * 1e-6,
        (unsigned long long)(lw.gpu - m_lw.gpu), double(lw.gpuNs - m_lw.gpuNs) * 1e-6,
        (unsigned long long)(lw.staticBuffer - m_lw.staticBuffer),
        (unsigned long long)(lw.demoted - m_lw.demoted),
        (unsigned long long)(lw.readback - m_lw.readback), double(lw.readbackNs - m_lw.readbackNs) * 1e-6);
      lines.stats += buf;
      lines.stats += gpuFields(extra.gpu);

      m_frontend = f;
      m_rs = rs;
      m_ct = ct;
      m_fc = fc;
      m_cc = cc;
      m_lw = lw;
      m_winStartNs = nowNs;
      m_dts.clear();
      return lines;
    }

  private:

    uint64_t           m_startNs    = 0u;
    uint64_t           m_winStartNs = 0u;
    uint64_t           m_lastNs     = 0u;
    std::vector<float> m_dts;
    rstats::Snapshot   m_rs;
    CompileTotals      m_ct;
    FrontendCounts     m_frontend;
    FlushCounts        m_fc;
    ConstCounts        m_cc;
    LockWaitCounts     m_lw;

  };

}
