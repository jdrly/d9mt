#include <cassert>
#include <memory>

#include "dxvk_cs.h"

using namespace dxvk;

template<size_t Alignment>
struct alignas(Alignment) Check {
  std::shared_ptr<unsigned> calls;

  void operator()(MtlContext*) const {
    assert(reinterpret_cast<uintptr_t>(this) % Alignment == 0);
    ++*calls;
  }
};

int main() {
  DxvkCsChunk chunk;
  chunk.init(DxvkCsChunkFlag::SingleUse);
  auto calls = std::make_shared<unsigned>(0);

  for (unsigned count : { 1u, 2u, 3u }) {
    auto indexed = [count, &calls](MtlContext*, MtlDrawIndexedArgs* args, size_t n) {
      assert(n == count);
      for (unsigned i = 0; i < n; i++)
        assert(args[i].indexCount == i + 1);
      ++*calls;
    };
    auto block = chunk.pushCmd<MtlDrawIndexedArgs>(indexed, 1);
    assert(block);
    new (block->first()) MtlDrawIndexedArgs{1};
    for (unsigned i = 1; i < count; i++) {
      auto ptr = chunk.pushData(block, 1);
      assert(ptr && ptr == block->at(i));
      new (ptr) MtlDrawIndexedArgs{i + 1};
    }
    assert(chunk.push(Check<8>{calls}));
  }

  auto draw = [&calls](MtlContext*, MtlDrawArgs* args, size_t n) {
    assert(n == 1 && args->vertexCount == 7);
    ++*calls;
  };
  auto block = chunk.pushCmd<MtlDrawArgs>(draw, 1);
  assert(block);
  new (block->first()) MtlDrawArgs{7};
  assert(chunk.push(Check<64>{calls}));
  chunk.executeAll(nullptr);
  assert(chunk.empty() && *calls == 8 && calls.use_count() == 1);

  auto fill = [](MtlContext*, char*, size_t) { };
  constexpr size_t header = sizeof(DxvkCsDataCmd<decltype(fill), char>);
  constexpr size_t remaining = sizeof(DxvkCsDataCmd<decltype(draw), MtlDrawArgs>) + sizeof(MtlDrawArgs) - 1;
  auto bytes = chunk.pushCmd<char>(fill, DxvkCsChunkSize - header - remaining);
  assert(bytes);
  std::uninitialized_default_construct_n(static_cast<char*>(bytes->first()), bytes->count());
  const size_t before = chunk.byteCount();
  assert(!chunk.push(Check<64>{calls}));
  assert(chunk.byteCount() == before);
  assert(!chunk.pushCmd<MtlDrawArgs>(draw, 1));
  assert(chunk.byteCount() == before && chunk.commandCount() == 1);
  chunk.executeAll(nullptr);

  block = chunk.pushCmd<MtlDrawArgs>(draw, 1);
  assert(block);
  new (block->first()) MtlDrawArgs{7};
  chunk.executeAll(nullptr);
  assert(chunk.empty() && *calls == 9);
}
