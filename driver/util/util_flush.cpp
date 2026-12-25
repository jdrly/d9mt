#include <algorithm>

#include "util_flush.h"

namespace dxvk {

  GpuFlushTracker::GpuFlushTracker(GpuFlushType maxType)
  : m_maxType(maxType) {

  }

  bool GpuFlushTracker::considerFlush(
          GpuFlushType          flushType,
          uint64_t              chunkId,
          uint32_t              lastCompleteSubmissionId,
          uint64_t              estimatedCost,
          GpuFlushDecision*     decision) {
    const GpuFlushType missedType = m_lastMissedType;
    const GpuFlushVerdict verdict = evaluate(flushType, chunkId, lastCompleteSubmissionId, estimatedCost);

    if (decision) {
      *decision = describe(verdict, chunkId, lastCompleteSubmissionId);
      decision->promoted = missedType < flushType
        && (verdict == GpuFlushVerdict::Strong || verdict == GpuFlushVerdict::StrongDelta);
    }

    return verdict <= GpuFlushVerdict::Cost;
  }


  GpuFlushDecision GpuFlushTracker::describe(
          GpuFlushVerdict       verdict,
          uint64_t              chunkId,
          uint32_t              lastCompleteSubmissionId) const {
    GpuFlushDecision decision;
    decision.verdict = verdict;
    decision.chunks  = uint32_t(chunkId - m_lastFlushChunkId);
    decision.pending = uint32_t(m_lastFlushSubmissionId - lastCompleteSubmissionId);
    return decision;
  }


  GpuFlushVerdict GpuFlushTracker::evaluate(
          GpuFlushType          flushType,
          uint64_t              chunkId,
          uint32_t              lastCompleteSubmissionId,
          uint64_t              estimatedCost) {
    constexpr uint32_t minPendingSubmissions = 2;

    constexpr uint32_t minChunkCount =  3u;
    constexpr uint32_t maxChunkCount = 20u;

    uint32_t chunkCount = uint32_t(chunkId - m_lastFlushChunkId);

    if (!chunkCount)
      return flushType > m_maxType ? GpuFlushVerdict::Cap : GpuFlushVerdict::NoChunk;

    if (flushType > m_maxType) {
      return estimatedCost >= GpuCostEstimate::MaxCostPerSubmission
        ? GpuFlushVerdict::Cost : GpuFlushVerdict::Cap;
    }

    flushType = std::min(flushType, m_lastMissedType);

    if (flushType != GpuFlushType::ImplicitSynchronization)
      m_lastMissedType = flushType;

    switch (flushType) {
      case GpuFlushType::ExplicitFlush: {
        return GpuFlushVerdict::Explicit;
      }

      case GpuFlushType::ImplicitStrongHint: {
        return chunkCount >= minChunkCount
          ? GpuFlushVerdict::Strong : GpuFlushVerdict::StrongDelta;
      }

      case GpuFlushType::ImplicitWeakHint: {
        if (chunkCount < 2 * minChunkCount)
          return GpuFlushVerdict::WeakDelta;

      } [[fallthrough]];

      case GpuFlushType::ImplicitSynchronization: {
        uint32_t pendingSubmissions = uint32_t(m_lastFlushSubmissionId - lastCompleteSubmissionId);

        if (pendingSubmissions < minPendingSubmissions)
          return GpuFlushVerdict::LowPending;

        uint32_t threshold = std::min(maxChunkCount, pendingSubmissions * minChunkCount);
        return chunkCount >= threshold
          ? GpuFlushVerdict::ChunkDelta : GpuFlushVerdict::Backlog;
      }

      case GpuFlushType::None:
        break;
    }

    return GpuFlushVerdict::Cap;
  }


  void GpuFlushTracker::notifyFlush(
          uint64_t              chunkId,
          uint64_t              submissionId) {
    m_lastMissedType = GpuFlushType::None;

    m_lastFlushChunkId = chunkId;
    m_lastFlushSubmissionId = submissionId;
  }

}
