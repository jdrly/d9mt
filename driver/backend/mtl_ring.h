#pragma once

// Chunks retire by GPU-completed submission serial, not immediately after
// use — a live chunk may still be read by an in-flight command buffer.
// A slice is only valid for the command buffer it was allocated in: a chunk
// retires once the last submission that allocated from it has completed, so
// callers must not keep ring addresses across submits.

#include <cstdint>
#include <vector>

#include "wmt_handle.h"
#include "mtl_residency.h"

namespace dxvk::backend {

struct RingSlice {
  uint64_t gpuAddress = 0u;
  void*    cpuPtr     = nullptr;
  obj_handle_t buffer = 0u;
  uint64_t offset     = 0u;
};

class UploadRing {

public:

  // keepIdle: idle chunks kept on the free list for good (0 = all of them).
  // legacy: FIFO reuse and oversized chunks kept forever (pre-profile policy).
  UploadRing(obj_handle_t device, uint64_t chunkSize, MtlResidencyTracker* residency,
             uint32_t keepIdle = 0u, bool legacy = false);

  ~UploadRing();

  RingSlice allocate(uint64_t size, uint64_t align);

  bool inCurrentChunk(uint64_t address) const {
    const auto& chunk = m_live.front();
    return chunk.pending && address - chunk.gpuAddress < chunk.used;
  }

  void onSubmit(uint64_t submitSerial);

  void onComplete(uint64_t completedSerial);

  // Once per frame: frees free-list chunks beyond keepIdle that sat unused for IdleFrames.
  void onFrame();

  uint64_t allocatedBytes() const { return m_totalBytes; }

  size_t liveChunks() const { return m_live.size(); }
  size_t freeChunks() const { return m_free.size(); }

private:

  struct Chunk {
    WmtBuffer buffer;
    void*     cpuPtr = nullptr;
    uint64_t  gpuAddress = 0u;
    uint64_t  size = 0u;
    uint64_t  used = 0u;
    uint64_t  retireSerial = 0u;  // last submission that used it; ~0 while 'pending' and rotated out
    bool      pending = false;     // allocated from by the command buffer being recorded
    uint64_t  freeSince = 0u;  // frame it went onto the free list
  };

  static constexpr uint64_t IdleFrames = 120u;

  obj_handle_t m_device;
  uint64_t m_chunkSize;
  MtlResidencyTracker* m_residency = nullptr;
  uint32_t m_keepIdle = 0u;
  bool     m_legacy = false;
  uint64_t m_totalBytes = 0u;
  uint64_t m_frame = 0u;

  std::vector<Chunk> m_live;
  std::vector<Chunk> m_free;

  bool acquireChunk(uint64_t size);

  void destroyChunk(Chunk& chunk);

};

}
