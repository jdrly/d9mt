#include "mtl_ring.h"

#include <windows.h>

#include <cstdlib>
#include <memory>

#include "../util/util_error.h"

namespace dxvk::backend {

UploadRing::UploadRing(obj_handle_t device, uint64_t chunkSize, MtlResidencyTracker* residency,
                       uint32_t keepIdle, bool legacy)
: m_device(device), m_chunkSize(chunkSize), m_residency(residency), m_keepIdle(keepIdle), m_legacy(legacy) {
  if (!acquireChunk(m_chunkSize))
    throw DxvkError("UploadRing: initial allocation failed");
}

UploadRing::~UploadRing() {
  for (auto& chunk : m_live)
    destroyChunk(chunk);
  for (auto& chunk : m_free)
    destroyChunk(chunk);
}

[[noreturn]] static void recordingFailed() {
  constexpr char message[] = "D9MT: upload ring allocation failed during recording, ending the game\n";
  DWORD written = 0;
  WriteFile(GetStdHandle(STD_ERROR_HANDLE), message, sizeof(message) - 1, &written, nullptr);
  TerminateProcess(GetCurrentProcess(), ERROR_NOT_ENOUGH_MEMORY);
  std::abort();
}

RingSlice UploadRing::allocate(uint64_t size, uint64_t align) {
  if (!size || !align || (align & (align - 1u)))
    recordingFailed();

  Chunk* cur = &m_live.front();
  const uint64_t padding = -cur->used & (align - 1u);
  const uint64_t remaining = cur->size - cur->used;
  if (padding > remaining || size > remaining - padding) {
    if (!acquireChunk(size))
      recordingFailed();

    cur = &m_live.front();
    // If the command buffer being recorded allocated from the outgoing
    // chunk, onSubmit() hasn't stamped that use yet: its old stamp (or 0
    // for a fresh chunk) must not let onComplete() retire it, e.g. from
    // endFrame(), which runs before the frame is submitted. Otherwise its
    // stamp already is the last submission that used it.
    if (m_live[1].pending)
      m_live[1].retireSerial = ~0ull;
  } else {
    cur->used += padding;
  }

  const uint64_t offset = cur->used;
  cur->used = offset + size;
  cur->pending = true;

  RingSlice slice;
  slice.buffer = cur->buffer.handle();
  slice.offset = offset;
  slice.cpuPtr = reinterpret_cast<char*>(cur->cpuPtr) + offset;
  slice.gpuAddress = cur->gpuAddress + offset;
  return slice;
}

void UploadRing::onSubmit(uint64_t submitSerial) {
  // Stamp only the chunks this command buffer allocated from: the bump
  // target and chunks that filled up while it was recorded (held at ~0).
  // Re-stamping every live chunk pushed the retirement of full chunks out
  // to the newest submission on every flush (10-13 per frame), so they only
  // retired when the GPU had caught up completely and the ring grew to GiBs
  // (DIAG MEM ringMiB=3004 after ~11 min, 2026-10-12 18:14 session).
  for (auto& chunk : m_live) {
    if (chunk.pending) {
      chunk.retireSerial = submitSerial;
      chunk.pending = false;
    }
  }
}

void UploadRing::onComplete(uint64_t completedSerial) {
  // Keep the bump target (front) live regardless of its stamp.
  for (size_t i = m_live.size(); i > 1u; i--) {
    Chunk& chunk = m_live[i - 1u];

    if (chunk.retireSerial <= completedSerial) {
      // An oversized chunk served one big allocation; don't keep it forever.
      if (chunk.size > m_chunkSize && !m_legacy) {
        destroyChunk(chunk);
      } else {
        chunk.freeSince = m_frame;
        m_free.push_back(std::move(chunk));
      }
      m_live.erase(m_live.begin() + (i - 1u));
    }
  }
}

void UploadRing::onFrame() {
  m_frame++;
  if (!m_keepIdle || m_free.size() <= m_keepIdle)
    return;
  // allocate() reuses from the back, so the front holds the longest-idle chunks.
  while (m_free.size() > m_keepIdle && m_free.front().freeSince + IdleFrames < m_frame) {
    destroyChunk(m_free.front());
    m_free.erase(m_free.begin());
  }
}

void UploadRing::destroyChunk(Chunk& chunk) {
  m_totalBytes -= chunk.size;
  // Already retired by the GPU: removal is due at the next serialRetired().
  if (m_residency)
    m_residency->allocDestroyed(chunk.buffer.detach(), chunk.cpuPtr, 0u, chunk.size);
  else {
    chunk.buffer.reset();
    VirtualFree(chunk.cpuPtr, 0, MEM_RELEASE);
  }
  chunk.cpuPtr = nullptr;
}

bool UploadRing::acquireChunk(uint64_t size) try {
  if (!size || size > SIZE_T(-1))
    return false;

  const size_t n = m_free.size();
  for (size_t k = 0u; k < n; k++) {
    const size_t i = m_legacy ? k : n - 1u - k;
    if (m_free[i].size >= size) {
      m_live.insert(m_live.begin(), std::move(m_free[i]));
      m_free.erase(m_free.begin() + i);
      m_live.front().used = 0u;
      return true;
    }
  }

  const uint64_t minSize = size > m_chunkSize ? size : m_chunkSize;
  if (minSize > UINT64_MAX - m_totalBytes)
    return false;

  // CPU-visible memory must live in our address space (32-bit process); unix-side pointers are unreachable here.
  // Fresh VirtualAlloc pages are zero already; the ring is write-before-read anyway.
  auto release = [](void* p) { VirtualFree(p, 0, MEM_RELEASE); };
  std::unique_ptr<void, decltype(release)> host(VirtualAlloc(nullptr, SIZE_T(minSize),
    MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE), release);
  if (!host && m_residency) {
    m_residency->drainAsyncReleases();
    host.reset(VirtualAlloc(nullptr, SIZE_T(minSize),
      MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
  }
  if (!host)
    return false;

  WMTBufferInfo info = {};
  info.length = minSize;
  info.options = WMTResourceOptions(
      WMTResourceStorageModeShared
    | WMTResourceCPUCacheModeWriteCombined
    | WMTResourceHazardTrackingModeUntracked);
  info.memory.set(host.get());

  obj_handle_t handle = MTLDevice_newBuffer(m_device, &info);

  Chunk chunk;
  chunk.buffer = WmtBuffer::adopt(handle);
  if (!handle || info.memory.get_accessible_or_null() != host.get()
      || !info.gpu_address || minSize - 1u > UINT64_MAX - info.gpu_address)
    return false;

  chunk.cpuPtr = host.get();
  chunk.gpuAddress = info.gpu_address;
  chunk.size = minSize;
  m_live.insert(m_live.begin(), std::move(chunk));
  host.release();
  m_totalBytes += minSize;

  if (m_residency)
    m_residency->allocCreated(handle, minSize);
  return true;
} catch (const std::bad_alloc&) {
  return false;
}

}
