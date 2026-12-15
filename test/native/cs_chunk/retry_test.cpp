#include <cassert>
#include <memory>
#include <vector>
#include "d3d9_draw_range.h"
#include "mtl_types.h"

namespace dxvk {
  struct MtlContext {
    unsigned draws = 0, binds = 0, batches = 0;
    bool indexed, fixup, fused;

    void bindVertexBufferRange(unsigned slot, unsigned offset, unsigned length, unsigned stride) {
      assert(!draws && slot == 0 && offset == 16 && length == 48 && stride == 8);
      ++binds;
    }

    void draw(unsigned n, const MtlDrawArgs* args) {
      assert(!indexed && binds == fused);
      ++batches;
      for (unsigned i = 0; i < n; i++, draws++)
        assert(args[i].firstVertex == draws && args[i].instanceCount == 1);
    }

    void drawIndexed(unsigned n, const MtlDrawIndexedArgs* args) {
      assert(indexed && binds == fused);
      ++batches;
      for (unsigned i = 0; i < n; i++, draws++) {
        assert(args[i].firstIndex == draws && args[i].vertexOffset == -3);
        assert(args[i].instanceCount == (fixup ? 1 : draws + 2));
      }
    }
  };
}

#include "chunk.inc"
using namespace dxvk;

struct Device {
  struct { bool csRetryAppend; } m_d3d9Options;
  struct { unsigned streamsInstanced, streamsUsed; } m_iaState;
  struct { struct { unsigned stride = 8; } vertexBuffers[1]; } m_state;
  D3D9DrawBatch m_csBatch;
  DxvkCsDataBlock* m_csData = nullptr;
  DxvkCsChunkPool pool;
  DxvkCsChunkRef m_csChunk = AllocCsChunk();
  unsigned overflows = 0;

  DxvkCsChunkRef AllocCsChunk() {
    return {pool.allocChunk(DxvkCsChunkFlag::SingleUse), &pool};
  }

  void EmitCsChunk(DxvkCsChunkRef&& chunk) {
    ++overflows;
    assert(!m_csBatch.pending());
    m_csBatch.type = D3D9CmdType::None;
    m_csData = nullptr;
    chunk->executeAll(nullptr);
  }

  enum class GpuFlushType { ImplicitWeakHint };
  struct stats { enum class FlushOrigin { ChunkFull }; };
  void ConsiderFlush(GpuFlushType, stats::FlushOrigin, bool) { }
  template<bool> void MaterializeVertexRange() { assert(!m_csBatch.pending()); }
#include "push.inc"

  static constexpr int D3D_OK = 0;
  bool isFan = false;
  void TrackDirectBufferUses(bool) { }

  int record(MtlDrawArgs draw) {
#include "draw.inc"
    return D3D_OK;
  }

  int record(MtlDrawIndexedArgs draw) {
#include "indexed.inc"
    return D3D_OK;
  }
};

int main() {
  for (bool enabled : {false, true})
  for (bool indexed : {false, true})
  for (bool fused : {false, true})
  for (unsigned count : {2u, 3u, 4u}) {
    Device d;
    d.m_d3d9Options.csRetryAppend = enabled;
    d.m_iaState = {2, fused ? 3u : 1u};
    MtlContext ctx{0, 0, 0, indexed, !fused, fused};
    auto fill = [](MtlContext*, char*, size_t) { };
    auto bytes = d.m_csChunk->pushCmd<char>(fill, DxvkCsChunkSize - sizeof(DxvkCsDataCmd<decltype(fill), char>));
    assert(bytes);
    std::uninitialized_default_construct_n(static_cast<char*>(bytes->first()), bytes->count());

    if (fused) {
      d.m_csBatch.range = {16, 64};
      d.m_csBatch.type = D3D9CmdType::PendingRange;
    }
    for (unsigned i = 0; i < count; i++) {
      if (indexed)
        d.record(MtlDrawIndexedArgs{6, i + 2, i, -3});
      else
        d.record(MtlDrawArgs{3, 1, i});
    }
    assert(d.overflows == 1 && d.m_csChunk->commandCount() == (enabled ? 1 : 2));
    assert(d.m_csChunk->push([](MtlContext*) { }));
    d.m_csChunk->executeAll(&ctx);
    assert(ctx.draws == count && ctx.batches == (enabled ? 1 : 2));

    auto oversized = [](MtlContext*, MtlDrawArgs*, size_t) { };
    assert(!d.EmitCsCmd<MtlDrawArgs>(D3D9CmdType::Draw, DxvkCsChunkSize, std::move(oversized)));
    assert(d.m_csBatch.type == D3D9CmdType::None);
  }
}
