#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace dxvk {

  struct GpuCostEstimate {
    static constexpr uint64_t Dispatch              = 4u;
    static constexpr uint64_t DispatchIndirect      = 5u;
    static constexpr uint64_t RenderPass            = 10u;
    static constexpr uint64_t Transfer              = 2u;

    static constexpr uint64_t MaxCostPerSubmission  = 1'500u;
  };


  enum class GpuFlushType : uint32_t {
    ExplicitFlush           = 0,
    ImplicitSynchronization = 1,
    ImplicitStrongHint      = 2,
    ImplicitWeakHint        = 3,

    None                    = ~0u
  };


  // Why a flush hint flushed or didn't (D9MT_PROFILE's HINT line).
  enum class GpuFlushVerdict : uint32_t {
    // accepted
    Explicit = 0,
    Strong,         // a strong hint (or a promoted weak one) with enough chunks
    LowPending,     // few submissions pending
    ChunkDelta,     // more pending, but enough chunks for them
    Cost,           // above the cap, by the estimated cost
    // refused
    NoChunk,        // nothing recorded since the last flush
    Cap,            // the type is above the cap
    Held,           // the front end's FlushPacer: never evaluated
    StrongDelta,    // too few chunks for a strong hint
    WeakDelta,      // too few chunks for a weak hint
    Backlog,        // too few chunks for the submissions pending
    Count
  };

  struct GpuFlushDecision {
    GpuFlushVerdict verdict  = GpuFlushVerdict::NoChunk;
    bool            promoted = false;   // a weak hint, evaluated as the strong one refused before it
    uint32_t        chunks   = 0u;      // since the last flush
    uint32_t        pending  = 0u;      // submissions

    bool accepted() const {
      return verdict <= GpuFlushVerdict::Cost;
    }
  };


  class GpuFlushTracker {

  public:

    GpuFlushTracker(GpuFlushType maxAllowed);

    GpuFlushType getPendingType() const {
      return m_lastMissedType;
    }

    bool considerFlush(
            GpuFlushType          flushType,
            uint64_t              chunkId,
            uint32_t              lastCompleteSubmissionId,
            uint64_t              estimatedCost,
            GpuFlushDecision*     decision = nullptr);

    GpuFlushDecision describe(
            GpuFlushVerdict       verdict,
            uint64_t              chunkId,
            uint32_t              lastCompleteSubmissionId) const;

    void notifyFlush(
            uint64_t              chunkId,
            uint64_t              submissionId);

  private:

    GpuFlushVerdict evaluate(
            GpuFlushType          flushType,
            uint64_t              chunkId,
            uint32_t              lastCompleteSubmissionId,
            uint64_t              estimatedCost);

    GpuFlushType  m_maxType               = GpuFlushType::ImplicitWeakHint;
    GpuFlushType  m_lastMissedType        = GpuFlushType::None;

    uint64_t      m_lastFlushChunkId      = 0ull;
    uint64_t      m_lastFlushSubmissionId = 0ull;

  };

}
