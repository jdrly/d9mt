#include "winemetal.h"
#include <array>
#include <cassert>
#include <vector>

extern "C" {
  extern unsigned table_calls, release_calls;
  extern bool reject;
  void check_bounds();
}

using Write = std::array<uint64_t, 4>;
static std::vector<Write> writes;
void MTL4ArgumentTable_setAddress(obj_handle_t t, uint64_t v, uint64_t i) { writes.push_back({t, 0, i, v}); }
void MTL4ArgumentTable_setTexture(obj_handle_t t, uint64_t v, uint64_t i) { writes.push_back({t, 1, i, v}); }
void MTL4ArgumentTable_setSamplerState(obj_handle_t t, uint64_t v, uint64_t i) { writes.push_back({t, 2, i, v}); }

struct MtlShaderFunction {
  static constexpr uint8_t NoTextureDim = 255;
  std::array<uint8_t, 16> textureDim;
};
#include "null_kind_extract.h"

struct WmtArgTable {
  uint64_t value;
  uint64_t handle() const { return value; }
};
struct MtlContextImpl : NullKindContext {
#include "pair.h"
  bool bulkNullTable = false;
  MtlContextImpl *m_device = this;
  const auto& appProfile() const { return *this; }
  uint64_t m_nullAddress = UINT64_MAX, m_nullSamplerId = 7;
  void initNullBindings(ArgTablePair&) const;
};
#include "init.h"

static void compareTables(bool sparse) {
  MtlContextImpl ctx;
  MtlContextImpl::ArgTablePair a;
  a.table = { WmtArgTable{1}, WmtArgTable{UINT64_MAX} };
  if (sparse) {
    ctx.m_nullAddress = ctx.m_nullSamplerId = ctx.m_nullCubeId = 0;
    a.table[0].value = 0;
    a.shadow[1].textureId.fill(42);
    a.shadow[1].bufferGpuAddress.fill(43);
    a.shadow[1].samplerId.fill(44);
  }
  auto b = a;
  writes.clear();
  ctx.initNullBindings(a);
  auto expected = writes;
  assert(expected.size() == (sparse ? 16 : 142));
  writes.clear();
  table_calls = 0;
  ctx.bulkNullTable = true;
  ctx.initNullBindings(b);
  assert(table_calls == (sparse ? 1 : 2) && writes == expected);
  for (unsigned i = 0; i < 2; i++) {
    assert(a.shadow[i].bufferGpuAddress == b.shadow[i].bufferGpuAddress);
    assert(a.shadow[i].textureId == b.shadow[i].textureId);
    assert(a.shadow[i].samplerId == b.shadow[i].samplerId);
  }
}

static std::vector<uint64_t> events;
void NSObject_release(obj_handle_t h) { if (h) events.push_back(h); }
struct MtlBufferImpl {
  void recycleStorage(int) { events.push_back(1); }
  void signal(uint64_t v) { events.push_back(v); }
  void reset() { events.push_back(3); }
};
struct Ref {
  MtlBufferImpl *p;
  MtlBufferImpl *ptr() { return p; }
  void operator=(std::nullptr_t) { p = nullptr; }
};
struct RetireBatch {
  bool releaseArray;
  std::vector<std::pair<Ref, int>> recycles;
  std::vector<obj_handle_t> objects, keepAlive;
  std::vector<std::pair<MtlBufferImpl*, uint64_t>> signals;
  MtlBufferImpl initCmdbuf, cmdbuf;
  void run();
};
#include "run.h"

int main() {
  check_bounds();
  compareTables(false);
  compareTables(true);
  reject = true;
  compareTables(false);
  reject = false;
  for (bool bulk : {false, true}) {
    RetireBatch b;
    b.releaseArray = bulk;
    MtlBufferImpl buffer;
    for (unsigned n : {0, 1, 4096, 8195}) {
      b.recycles.push_back({{&buffer}, 0});
      b.signals.push_back({&buffer, 2});
      std::vector<uint64_t> expected = {1};
      for (unsigned i = 0; i < n; i++) {
        uint64_t h = i == 4096 ? 0 : UINT64_MAX - i;
        b.objects.push_back(h);
        if (h) expected.push_back(h);
      }
      expected.insert(expected.end(), {2, 3, 3});
      events.clear();
      release_calls = 0;
      b.run();
      assert(events == expected && release_calls == (bulk ? (n + 4095) / 4096 : 0));
      assert(b.objects.empty() && b.recycles.empty() && b.signals.empty());
    }
  }
  reject = true;
  events.clear();
  uint64_t object = 5;
  NSObject_releaseArray(&object, 1);
  assert(events.empty());
}
