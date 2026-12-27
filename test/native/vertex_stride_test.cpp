// Native unit test of the vertex strides the swtor app profile leaves to the bind (dynamicVertexStride).
// The driver's own vertex layout and buffer binds, PSO key and MRU, and argument table shadow
// (test/native/vertex_stride_extract.py cuts them out) run against a model of the argument table:
//  - draws that differ only in a per-vertex stride share one PSO and one state cache entry, and the
//    generic and swg app profiles keep one of each per stride;
//  - a new stride at the same address is a new bind, and every draw's slots are bound the way its
//    pipeline declares them, also when only the vertex layout changes between two draws;
//  - stride 0, unbound streams, instance data and strides below the vertex size keep the exact key;
//  - the entries survive the state cache file and its journal, and neither mode reads the other's
//    as its own;
//  - entries recorded with every stride in the key convert to the keys the swtor app profile's draws
//    make of the same states, and to no others;
//  - long random sequences build exactly the pipelines their states need.
//   scripts/run-native-tests.sh
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "../../bridge/winemetal.h"
#include "../../driver/backend/mtl_pso_gen.h"
#include "../../driver/backend/mtl_pso_key.h"
#include "../../driver/mtl/mtl_app_profile.h"
#include "../../driver/mtl/mtl_state_cache_core.h"
#include "../../driver/mtl/mtl_types.h"
#include "../../driver/util/util_bit.h"
#include "../../driver/util/util_likely.h"

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { if (g_fail++ < 20) std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

namespace dxvk {
  namespace str { template<typename... T> std::string format(const T&...) { return { }; } }
  struct Logger { static void warn(const std::string&) { } };
  namespace caps { constexpr uint32_t MaxStreams = 16u; }

  template<typename T> struct Rc : std::shared_ptr<T> {
    using std::shared_ptr<T>::shared_ptr;
    T* ptr() const { return this->get(); }
  };

#include "types.inc"

  enum D3DDECLTYPE {
    D3DDECLTYPE_FLOAT1, D3DDECLTYPE_FLOAT2, D3DDECLTYPE_FLOAT3, D3DDECLTYPE_FLOAT4, D3DDECLTYPE_D3DCOLOR,
    D3DDECLTYPE_UBYTE4, D3DDECLTYPE_SHORT2, D3DDECLTYPE_SHORT4, D3DDECLTYPE_UBYTE4N, D3DDECLTYPE_SHORT2N,
    D3DDECLTYPE_SHORT4N, D3DDECLTYPE_USHORT2N, D3DDECLTYPE_USHORT4N, D3DDECLTYPE_UDEC3, D3DDECLTYPE_DEC3N,
    D3DDECLTYPE_FLOAT16_2, D3DDECLTYPE_FLOAT16_4, D3DDECLTYPE_UNUSED,
  };
#include "decltype.inc"
}

namespace dxvk::backend {

  namespace prof {
    enum Zone { ResolvePso, FlushVertexBuffers };
    enum Counter { CntPsoKeyBuild };
    struct Scope { explicit Scope(Zone) { } };
    static void bump(Counter) { }
  }
  namespace compile_stats {
    static bool g_enabled = false;
    static struct { void add(uint64_t) { } } g_skips;
    static void waitOnRenderThread(const void*) { }
  }

  enum : uint32_t { DirtyPso = 1u, DirtyVertexBuffers = 2u, DirtyEverything = ~0u };

  struct MtlAllocation { uint64_t gpuAddress = 0u; };
  struct MtlBuffer {
    Rc<MtlAllocation> backing { new MtlAllocation() };
    const Rc<MtlAllocation>& storage() const { return backing; }
    void setTrackingSerial(uint64_t) { }
  };
  struct MtlBufferSlice {
    Rc<MtlBuffer> m_buffer;
    Rc<MtlAllocation> m_storage;
    uint64_t m_offset = 0u;
    MtlBufferSlice() = default;
    MtlBufferSlice(Rc<MtlBuffer> b, uint64_t offset, uint64_t) : m_buffer(b), m_storage(b->backing), m_offset(offset) { }
    MtlBufferSlice(Rc<MtlBuffer> b, Rc<MtlAllocation> s, uint64_t offset, uint64_t) : m_buffer(b), m_storage(s), m_offset(offset) { }
    bool defined() const { return m_buffer != nullptr; }
    const Rc<MtlBuffer>& buffer() const { return m_buffer; }
    const Rc<MtlAllocation>& storage() const { return m_storage; }
    uint64_t gpuAddress() const { return m_storage->gpuAddress + m_offset; }
  };

  struct MtlTextureView {
    struct Image { struct { uint32_t sampleCount = 1u; } desc; const auto& info() const { return desc; } };
    Rc<Image> image { new Image() };
    struct { MtlFormat format = MtlFormat::BGRA8Unorm; } key;
  };
  struct MtlRenderTargets {
    static constexpr uint32_t MaxColorTargets = 4u;
    std::array<Rc<MtlTextureView>, 4> color;
    Rc<MtlTextureView> depthStencil;
  };
  struct MtlShaderFunction {
    obj_handle_t library = 0u;
    const char* entryName = "main";
    struct { const void* ptr() const { return nullptr; } } task;
    bool ready() const { return true; }
  };
  static uint32_t shaderTextureSlots(const MtlShaderFunction&, uint32_t) { return 0u; }

  // Every pipeline a draw asked for, and the state cache entry it records.
  struct RenderPsoCache {
    struct Entry { RenderPsoKey key; };
    struct Hash { size_t operator()(const RenderPsoKey& k) const { return k.hash(); } };
    std::unordered_map<RenderPsoKey, std::unique_ptr<Entry>, Hash> psos;
    statecache::Database recorded;

    Entry* get(const RenderPsoKey& key, obj_handle_t, obj_handle_t, const char*, const char*,
               const MtlShaderFunction* vs, const MtlShaderFunction*) {
      auto& e = psos[key];
      if (e == nullptr) {
        e.reset(new Entry { key });
        statecache::Entry r;
        r.vsOrigin = r.psOrigin = uint8_t(statecache::Origin::D3D9);
        r.vsSha[0] = uint8_t(vs->library);
        std::memcpy(r.key, key.stateBytes(), sizeof(r.key));
        recorded.use(r, 1u);
      }
      return e.get();
    }
  };

  struct MtlContextImpl {
    static constexpr uint32_t kVertexBufferBaseIndex = 3u, kTableTextures = 1u;
    enum : uint32_t { PsoGenBlend = 1u, PsoGenLayout = 2u, PsoGenStride = 4u };

    struct Slot {
      uint64_t address = 0u;
      uint32_t stride = 0u;
    };
    struct Table {
      std::array<Slot, 31> slots;
      obj_handle_t handle() const { return obj_handle_t(uintptr_t(this)); }
    };

    // run() applies the recorded commands to their tables, as the bridge's encodeCommands does.
    struct Chunk {
      std::vector<std::unique_ptr<wmtcmd_mtl4_table_setaddress>> cmds;
      template<typename T> T* append(uint16_t) { cmds.emplace_back(new T()); return cmds.back().get(); }
      void run() {
        for (auto& c : cmds)
          reinterpret_cast<Table*>(uintptr_t(c->table))->slots.at(c->index) = { c->gpu_address, c->attribute_stride };
        cmds.clear();
      }
    } m_cmdChunk;

    std::vector<MtlVertexAttr>   m_vertexAttrs;
    std::vector<MtlVertexLayout> m_vertexLayouts;
    std::array<uint32_t, 16> m_perVertexSize = { };
    bool m_dynamicStride = false;

#include "members.inc"

    struct ArgTablePair {
      std::array<Table, 2> table;
      std::array<ArgTableShadow, 2> shadow;
    };

    std::array<VertexStream, 16> m_vertexStreams;
    std::vector<ArgTablePair> m_argTables = std::vector<ArgTablePair>(2u);
    uint32_t m_currentArgTable = 0u, m_dirtyVertexStreams = ~0u, m_dirty = DirtyEverything, m_psoGenDirty = 0u;
    uint64_t m_nullAddress = 0x100u, m_currentSerial = 1u;
    uint32_t s_diagVbStale = 0u;
    bool m_drawLimitsDirty = true, m_asyncSkip = false;
    struct { bool enabled() const { return false; } bool wait(const void*) { return true; } } m_waitBudget;
    Rc<MtlShaderFunction> m_vs { new MtlShaderFunction { 5u } }, m_fs { new MtlShaderFunction { 6u } };
    struct { MtlRenderTargets targets; std::array<uint32_t, 2> sampledSlots = { }; } m_pass;
    std::array<MtlBlendMode, 4> m_blend = { };
    MtlMultisampleState m_msaa = { };

    RenderPsoCache m_psoCache;
    PsoSnapshot m_psoMruKey[4] = { };
    struct EntryRef {
      RenderPsoCache::Entry* p = nullptr;
      RenderPsoCache::Entry* ptr() const { return p; }
      EntryRef& operator=(RenderPsoCache::Entry* e) { p = e; return *this; }
      bool operator!=(std::nullptr_t) const { return p != nullptr; }
    } m_psoMruPso[4];
    uint32_t m_psoMruCursor = 0u, m_layoutGen = 0u, m_strideGen = 0u, m_blendGen = 0u;
    PsoGenRing<std::array<MtlBlendMode, 4>, 8> m_blendGens;
    PsoGenRing<VertexLayoutState, 8>           m_layoutGens;
    PsoGenRing<std::array<uint32_t, 17>, 8>    m_strideGens;
    RenderPsoCache::Entry* bound = nullptr;
    uint32_t resolves = 0u;

    explicit MtlContextImpl(AppProfileId id) : m_dynamicStride(appProfileFor(id).dynamicVertexStride) {
      m_pass.targets.color[0] = Rc<MtlTextureView>(new MtlTextureView());
    }

    void boostPendingShaders() { }
    bool emitPso(RenderPsoCache::Entry* pso) { bound = pso; return true; }
    void setVertexLayout(uint32_t nAttr, const MtlVertexAttr* attrs, uint32_t nLayout, const MtlVertexLayout* layouts);
    void bindVertexBuffer(uint32_t binding, MtlBufferSlice&& slice, uint32_t stride);
    void bindVertexBufferRange(uint32_t binding, MtlDeviceSize offset, MtlDeviceSize length, uint32_t stride);
    bool resolvePso();
    void internPsoGens();
    void flushVertexBuffers();
    void appendTableAddress(ArgTableShadow& shadow, obj_handle_t table, uint64_t gpuAddress, uint32_t index, uint32_t stride = 0u);

    // prepareDraw's order. Returns the number of binds.
    size_t draw() {
      if (m_dirty & DirtyPso) {
        resolves++;
        CHECK(resolvePso());
      }
      if (m_dirty & DirtyVertexBuffers)
        flushVertexBuffers();
      m_dirty = 0u;
      const size_t binds = m_cmdChunk.cmds.size();
      m_cmdChunk.run();
      return binds;
    }
    // A new pass: all state again, on the other pair of tables.
    void newPass() {
      m_dirty = DirtyEverything;
      m_dirtyVertexStreams = ~0u;
      m_currentArgTable ^= 1u;
    }
    const std::array<Slot, 31>& slots() const { return m_argTables[m_currentArgTable].table[0].slots; }
  };

#include "methods.inc"

}

using namespace dxvk;
using namespace dxvk::backend;
using Context = MtlContextImpl;

struct Element {
  uint32_t stream, offset;
  bool instanced = false;
  uint32_t divisor = 0u;
  D3DDECLTYPE type = D3DDECLTYPE_FLOAT4;
};

// The layout BindInputLayout makes of the elements; stream 16 is the null stream.
static void layout(Context& c, const std::vector<Element>& elements) {
  std::vector<MtlVertexAttr> attrs;
  std::map<uint32_t, MtlVertexLayout> streams;
  std::array<uint16_t, 17> vertexSizes = { };
  for (const Element& e : elements) {
    const MtlVertexAttr attrib = { uint32_t(attrs.size()), e.stream, DecodeDecltype(e.type), e.offset };
    attrs.push_back(attrib);
#include "vertex_size.inc"
    MtlVertexLayout& l = streams[e.stream];
    l.binding = e.stream;
    l.stride = vertexSizes[e.stream];
    l.perInstance = e.instanced || e.stream == 16u;
    l.divisor = e.divisor;
  }
  std::vector<MtlVertexLayout> layouts;
  for (auto& s : streams)
    layouts.push_back(s.second);
  c.setVertexLayout(uint32_t(attrs.size()), attrs.data(), uint32_t(layouts.size()), layouts.data());
}

static Rc<MtlBuffer> buffer() {
  static uint64_t next = 0x10000u;
  Rc<MtlBuffer> b(new MtlBuffer());
  b->backing->gpuAddress = next += 0x10000u;
  return b;
}

static void bindStream(Context& c, uint32_t stream, const Rc<MtlBuffer>& b, uint32_t stride, uint64_t offset = 0u) {
  c.bindVertexBuffer(stream, b != nullptr ? MtlBufferSlice(b, offset, 4096u) : MtlBufferSlice(), stride);
}

// What the GPU would fetch is what D3D9 asks for: each stream's address, step and stride. A dynamic
// layout takes its stride from the slot, and a static one must find none there.
static bool fetchesRight(const Context& c) {
  PsoBufferLayout layouts[kPsoMaxBufferLayouts];
  psoBufferLayouts(c.bound->key, layouts);
  for (const MtlVertexLayout& l : c.m_vertexLayouts) {
    if (l.binding == 16u)
      continue;
    const auto& stream = c.m_vertexStreams[l.binding];
    const PsoBufferLayout& p = layouts[3u + l.binding];
    const Context::Slot& slot = c.slots()[3u + l.binding];
    if (slot.address != (stream.slice.defined() ? stream.slice.gpuAddress() : c.m_nullAddress))
      return false;
    const bool dynamic = p.stride == kPsoStrideDynamic;
    if (!dynamic && slot.stride)
      return false;
    const uint32_t step = psoStepFunction(stream.stride, l.perInstance, l.divisor);
    if (p.stepFunction != std::min(step, 2u) || (step > 1u && p.stepRate != step - 1u))
      return false;
    if ((dynamic ? slot.stride : p.stride) != (stream.stride ? stream.stride : l.stride))
      return false;
  }
  return psoStateValid(c.bound->key.stateBytes());
}

static void testShared() {
  for (AppProfileId id : { AppProfileId::Swtor, AppProfileId::Generic, AppProfileId::Swg }) {
    const bool shared = id == AppProfileId::Swtor;
    Context c(id);
    layout(c, { { 0u, 0u }, { 0u, 16u }, { 16u, 0u } });
    const auto b = buffer();
    std::set<const void*> psos;
    for (uint32_t stride : { 32u, 36u, 40u, 64u, 32u }) {
      const uint32_t before = c.resolves;
      bindStream(c, 0u, b, stride);
      const size_t binds = c.draw();
      // the same address: a bind for the new stride only
      CHECK(psos.empty() || binds == (shared ? 1u : 0u));
      CHECK(psos.empty() || c.resolves == before + (shared ? 0u : 1u));
      CHECK(c.slots()[3].stride == (shared ? stride : 0u));
      CHECK(fetchesRight(c));
      psos.insert(c.bound);
      CHECK(c.draw() == 0u);
      bindStream(c, 0u, b, stride);
      CHECK(c.draw() == 0u);   // nothing changed
    }
    CHECK(psos.size() == (shared ? 1u : 4u));
    CHECK(c.m_psoCache.psos.size() == psos.size() && c.m_psoCache.recorded.size() == psos.size());
    CHECK(c.bound->key.dynamicStrides == (shared ? 1u : 0u));

    // The control: a shadow without the stride would leave the old one in the table.
    if (shared) {
      bindStream(c, 0u, b, 48u);
      c.m_argTables[c.m_currentArgTable].shadow[0].bufferStride[3] = 48u;
      CHECK(c.draw() == 0u && !fetchesRight(c));
    }
  }
}

static void testRebinds() {
  Context c(AppProfileId::Swtor);
  layout(c, { { 0u, 0u }, { 1u, 0u } });
  const auto a = buffer(), b = buffer();
  bindStream(c, 0u, a, 16u);
  bindStream(c, 1u, b, 20u);
  c.draw();
  CHECK(fetchesRight(c));
  // another range of the same buffer, with and without a new stride
  c.bindVertexBufferRange(0u, 64u, 1024u, 16u);
  CHECK(c.draw() == 1u && fetchesRight(c));
  c.bindVertexBufferRange(0u, 64u, 1024u, 24u);
  CHECK(c.draw() == 1u && fetchesRight(c));
  // the other pair of tables, then the first one with what it still holds
  c.newPass();
  CHECK(c.draw() && fetchesRight(c));
  c.bindVertexBufferRange(0u, 64u, 1024u, 28u);
  CHECK(c.draw() == 1u && fetchesRight(c));
  c.newPass();
  CHECK(c.draw() == 1u && fetchesRight(c));
  // new storage
  a->backing = Rc<MtlAllocation>(new MtlAllocation { 0x5000u });
  bindStream(c, 0u, a, 28u, 64u);
  CHECK(c.draw() == 1u && fetchesRight(c));
  CHECK(c.m_psoCache.psos.size() == 1u);

  // Unbound, then bound again at the same address and stride.
  bindStream(c, 0u, nullptr, 0u);
  CHECK(c.draw() == 1u && fetchesRight(c));
  CHECK(c.slots()[3].address == c.m_nullAddress && !c.slots()[3].stride);
  CHECK(c.m_psoCache.psos.size() == 2u && c.bound->key.dynamicStrides == 2u);
  bindStream(c, 0u, a, 28u, 64u);
  CHECK(c.draw() == 1u && fetchesRight(c));
  CHECK(c.m_psoCache.psos.size() == 2u && c.bound->key.dynamicStrides == 3u);
}

static void testExact() {
  const auto b = buffer();
  // {instanced, divisor} by stride: which draws keep a pipeline of their own
  Context c(AppProfileId::Swtor);
  std::set<const void*> psos;
  uint32_t exact = 0u;
  auto draw = [&] (Element e, uint32_t stride) {
    layout(c, { e });
    bindStream(c, 0u, b, stride);
    c.draw();
    CHECK(fetchesRight(c));
    psos.insert(c.bound);
    return c.bound->key;
  };
  for (uint32_t stride : { 16u, 32u, 48u })
    CHECK(draw({ 0u, 0u }, stride).dynamicStrides == 1u);
  CHECK(psos.size() == 1u);

  for (uint32_t divisor : { 1u, 2u, 254u }) {
    for (uint32_t stride : { 16u, 32u }) {
      const RenderPsoKey k = draw({ 0u, 0u, true, divisor }, stride);
      CHECK(!k.dynamicStrides && k.layouts[0].stride == stride && k.layouts[0].stepFunction == divisor + 1u);
      CHECK(psos.size() == 1u + ++exact);
    }
  }
  RenderPsoKey k = draw({ 0u, 0u }, 0u);   // constant, at the declaration's stride
  CHECK(!k.dynamicStrides && k.layouts[0].stride == 16u && k.layouts[0].stepFunction == kPsoStepConstant);
  CHECK(psos.size() == 1u + ++exact);
  for (uint32_t stride : { 4u, 12u }) {    // vertices that overlap
    k = draw({ 0u, 0u }, stride);
    CHECK(!k.dynamicStrides && k.layouts[0].stride == stride && k.layouts[0].stepFunction == kPsoStepPerVertex);
    CHECK(psos.size() == 1u + ++exact);
  }

  // Only the layout changes, the stream stays bound: the slot follows the pipeline.
  draw({ 0u, 0u }, 32u);
  const void* dynamic = c.bound;
  layout(c, { { 0u, 0u, true, 1u } });
  CHECK(c.draw() == 1u && fetchesRight(c) && !c.slots()[3].stride);
  layout(c, { { 0u, 0u }, { 0u, 32u } });   // a vertex of 48 bytes at stride 32
  c.draw();
  CHECK(fetchesRight(c) && !c.slots()[3].stride);
  layout(c, { { 0u, 0u } });
  CHECK(c.draw() == 1u && fetchesRight(c) && c.slots()[3].stride == 32u && c.bound == dynamic);

  // What differs beside a dynamic stride still splits.
  const size_t n = c.m_psoCache.psos.size();
  c.m_blend[0].enable = true;
  c.m_psoGenDirty |= Context::PsoGenBlend;
  c.m_dirty |= DirtyPso;
  c.draw();
  CHECK(c.m_psoCache.psos.size() == n + 1u);
  c.m_msaa.alphaToCoverage = true;
  c.m_dirty |= DirtyPso;
  c.draw();
  CHECK(c.m_psoCache.psos.size() == n + 2u);
  c.m_pass.targets.color[0]->key.format = MtlFormat::RGBA16Float;
  c.m_dirty |= DirtyPso;
  c.draw();
  CHECK(c.m_psoCache.psos.size() == n + 3u);
  c.m_pass.targets.color[0]->image->desc.sampleCount = 4u;
  c.m_dirty |= DirtyPso;
  c.draw();
  CHECK(c.m_psoCache.psos.size() == n + 4u);
}

// The prewarm builds a recorded entry under the key a draw asks for: its bytes and the session's
// two library handles (MtlDeviceImpl::createPrewarmPso).
static RenderPsoKey prewarmKey(const statecache::Entry& e) {
  RenderPsoKey k = { };
  std::memcpy(reinterpret_cast<uint8_t*>(&k) + RenderPsoKey::StateOffset, e.key, sizeof(e.key));
  k.vsCookie = 5u;
  k.fsCookie = 6u;
  return k;
}

static void testStateCache() {
  const uint64_t fixed = RenderPsoKey::signature(false), dynamic = RenderPsoKey::signature(true);
  CHECK(fixed != dynamic);
  for (AppProfileId id : { AppProfileId::Swtor, AppProfileId::Generic }) {
    const bool on = id == AppProfileId::Swtor;
    const uint64_t own = on ? dynamic : fixed, other = on ? fixed : dynamic;
    Context c(id);
    layout(c, { { 0u, 0u }, { 1u, 0u, true, 1u } });
    const auto b = buffer();
    bindStream(c, 1u, b, 16u);
    for (uint32_t stride : { 16u, 20u, 24u, 0u }) {
      bindStream(c, 0u, b, stride);
      c.draw();
    }
    const auto& entries = c.m_psoCache.recorded.entries();
    CHECK(entries.size() == (on ? 2u : 4u));

    const auto file = statecache::serialize(entries, own, 1u);
    auto journal = statecache::journalHeader(own);
    statecache::appendRecords(journal, entries);
    std::vector<statecache::Entry> back;
    CHECK(statecache::parse(file.data(), file.size(), other, back).status == statecache::ParseStatus::KeyMismatch && back.empty());
    CHECK(statecache::parseJournal(journal.data(), journal.size(), other, back).status == statecache::ParseStatus::KeyMismatch && back.empty());
    CHECK(statecache::parseJournal(journal.data(), journal.size(), own, back).records == entries.size());
    CHECK(statecache::parse(file.data(), file.size(), own, back).status == statecache::ParseStatus::Ok && back.size() == entries.size());

    // The next session: every draw finds a prewarmed pipeline.
    std::set<std::string> prewarmed;
    for (const auto& e : back) {
      CHECK(psoStateValid(e.key));
      const RenderPsoKey k = prewarmKey(e);
      prewarmed.emplace(reinterpret_cast<const char*>(&k), sizeof(k));
    }
    CHECK(prewarmed.size() == c.m_psoCache.psos.size());
    for (const auto& p : c.m_psoCache.psos)
      CHECK(prewarmed.count(std::string(reinterpret_cast<const char*>(&p.first), sizeof(p.first))));
  }
}

// The state cache file one app profile's draws recorded, read under the swtor app profile.
static std::vector<statecache::Entry> migrated(const std::vector<statecache::Entry>& entries, uint32_t skipped = 0u) {
  const auto file = statecache::serialize(entries, RenderPsoKey::signature(false), 1u);
  statecache::StrideMigration m;
  m.from = RenderPsoKey::signature(false);
  std::vector<statecache::Entry> out;
  const auto r = statecache::parse(file.data(), file.size(), RenderPsoKey::signature(true), out, &m);
  CHECK(r.status == statecache::ParseStatus::Migrated && r.skipped == skipped && out.size() + skipped == entries.size());
  CHECK(m.ids.size() == entries.size());
  return out;
}

static std::set<std::string> keysOf(const std::vector<statecache::Entry>& entries) {
  std::set<std::string> keys;
  for (const auto& e : entries)
    keys.emplace(reinterpret_cast<const char*>(e.key), sizeof(e.key));
  return keys;
}

// The same draws under the generic and the swtor app profile: the first one's entries, converted,
// are the second one's.
static void testMigration() {
  CHECK(RenderPsoKey::signature(false) == 0xfe527ecd960909b5u && RenderPsoKey::signature(true) == 0x5c03de80f775bb40u);
  for (uint32_t t = D3DDECLTYPE_FLOAT1; t < D3DDECLTYPE_UNUSED; t++) {
    const MtlFormat f = DecodeDecltype(D3DDECLTYPE(t));
    CHECK(psoAttributeSize(uint32_t(attributeFormat(f))) == lookupFormatInfo(f)->elementSize);
  }

  std::mt19937 rng(11u);
  Context fixed(AppProfileId::Generic), dynamic(AppProfileId::Swtor);
  const auto b = buffer();
  uint32_t kept = 0u;
  for (uint32_t i = 0u; i < 20000u; i++) {
    std::vector<Element> decl;
    bool instanced[2] = { false, rng() % 3u == 0u };
    const uint32_t divisor = 1u + rng() % 3u;
    for (uint32_t n = 1u + rng() % 4u; n; n--) {
      const uint32_t s = rng() % 2u;
      decl.push_back({ s ? 15u : 0u, uint32_t(4u * (rng() % 4u)), instanced[s], divisor, D3DDECLTYPE(rng() % D3DDECLTYPE_UNUSED) });
    }
    if (rng() % 4u == 0u)
      decl.push_back({ 16u, 0u });
    const uint32_t strides[2] = { uint32_t(4u * (rng() % 10u)), uint32_t(4u * (rng() % 10u)) };
    for (Context* c : { &fixed, &dynamic }) {
      layout(*c, decl);
      bindStream(*c, 0u, b, strides[0]);
      bindStream(*c, 15u, b, strides[1]);
      c->draw();
    }
    kept += !dynamic.bound->key.dynamicStrides;
  }
  const auto& from = fixed.m_psoCache.recorded.entries();
  const auto want = keysOf(dynamic.m_psoCache.recorded.entries());
  CHECK(keysOf(migrated(from)) == want);
  CHECK(kept > 1000u && want.size() < from.size());
  std::printf("migration: %zu entries -> %zu\n", from.size(), want.size());

  // The boundary: a stride of exactly the vertex size converts, one byte less doesn't.
  auto one = [&] (const std::vector<Element>& decl, uint32_t stride) {
    Context c(AppProfileId::Generic);
    layout(c, decl);
    bindStream(c, 0u, b, stride);
    c.draw();
    RenderPsoKey k = { };
    std::memcpy(reinterpret_cast<uint8_t*>(&k) + RenderPsoKey::StateOffset,
      migrated(c.m_psoCache.recorded.entries()).at(0u).key, statecache::KeyBytes);
    return k;
  };
  const Element last = { 0u, 12u, false, 0u, D3DDECLTYPE_FLOAT3 };
  RenderPsoKey k = one({ { 0u, 0u, false, 0u, D3DDECLTYPE_FLOAT3 }, last }, 24u);
  CHECK(k.dynamicStrides == 1u && !k.layouts[0].stride);
  k = one({ last }, 23u);
  CHECK(!k.dynamicStrides && k.layouts[0].stride == 23u && k.layouts[0].stepFunction == kPsoStepPerVertex);
  // 20 attributes: the list may have been longer.
  k = one(std::vector<Element>(20u, last), 24u);
  CHECK(!k.dynamicStrides && k.layouts[0].stride == 24u);
  k = one(std::vector<Element>(19u, last), 24u);
  CHECK(k.dynamicStrides == 1u);

  // Entries no draw without the field can have made are left out.
  const statecache::Entry good = from[0];
  std::vector<statecache::Entry> bad(6u, good);
  auto edit = [] (statecache::Entry& e, auto f) {
    RenderPsoKey key = prewarmKey(e);
    f(key);
    std::memcpy(e.key, key.stateBytes(), sizeof(e.key));
  };
  bad[0].flags = 1u;
  bad[1].reserved[15] = 1u;
  edit(bad[2], [] (RenderPsoKey& r) { r.attrs[0].pad = 1u; });
  edit(bad[3], [] (RenderPsoKey& r) { r.attrs[0].offset = 0xffffu; });
  edit(bad[4], [] (RenderPsoKey& r) { r.sampleCount = 3u; });
  edit(bad[5], [] (RenderPsoKey& r) { r.dynamicStrides = 1u; });
  for (const auto& e : bad)
    CHECK(migrated({ e }, 1u).empty());
}

// Random draws: each fetches what D3D9 asks for, and there is one pipeline per distinct state, by a
// model of its own: a stream's stride counts unless it is per vertex and covers the vertex.
static void testReplay() {
  for (AppProfileId id : { AppProfileId::Swtor, AppProfileId::Generic }) {
    std::mt19937 rng(7u);
    Context c(id);
    const auto a = buffer(), b = buffer();
    static const uint32_t strides[] = { 0u, 4u, 12u, 16u, 20u, 24u, 32u, 36u, 48u, 64u, 508u };
    const std::vector<Element> decls[] = {
      { { 0u, 0u } },
      { { 0u, 0u }, { 0u, 16u }, { 16u, 0u } },
      { { 0u, 0u }, { 1u, 0u } },
      { { 0u, 0u }, { 1u, 0u, true, 1u } },
      { { 0u, 0u }, { 1u, 0u, true, 3u } },
      { { 1u, 0u, true, 1u }, { 0u, 0u }, { 15u, 0u } },
    };
    std::set<std::string> states, exact;
    layout(c, decls[0]);
    for (uint32_t i = 0u; i < 50000u; i++) {
      for (uint32_t n = rng() % 3u; n; n--) {
        const uint32_t stream = rng() % 3u == 2u ? 15u : rng() % 2u;
        const uint32_t stride = strides[rng() % std::size(strides)];
        switch (rng() % 8u) {
          case 0u: bindStream(c, stream, nullptr, 0u); break;
          case 1u: layout(c, decls[rng() % std::size(decls)]); break;
          case 2u: c.newPass(); break;
          case 3u: case 4u: c.bindVertexBufferRange(stream, 16u * (rng() % 2u), 1024u, stride); break;
          default: bindStream(c, stream, rng() % 2u ? a : b, stride, 16u * (rng() % 2u)); break;
        }
      }
      c.draw();
      if (!fetchesRight(c)) {
        CHECK(!"a draw fetches the wrong vertices");
        break;
      }
      std::string state, full;
      for (const MtlVertexAttr& attr : c.m_vertexAttrs)
        state += std::to_string(attr.binding) + ":" + std::to_string(attr.offset) + " ";
      full = state;
      for (const MtlVertexLayout& l : c.m_vertexLayouts) {
        if (l.binding == 16u)
          continue;
        const uint32_t stride = c.m_vertexStreams[l.binding].stride;
        const std::string own = !stride ? "constant "
          : std::to_string(stride) + (l.perInstance ? "/" + std::to_string(l.divisor) : "") + " ";
        full += own;
        state += !l.perInstance && stride >= l.stride ? "any " : own;
      }
      states.insert(state);
      exact.insert(full);
    }
    const auto& want = id == AppProfileId::Swtor ? states : exact;
    CHECK(c.m_psoCache.psos.size() == want.size() && c.m_psoCache.recorded.size() == want.size());
    CHECK(states.size() * 4u < exact.size());
    std::printf("%s: %zu pipelines, %zu with every stride in the key\n", appProfileName(id), c.m_psoCache.psos.size(), exact.size());
  }
}

int main() {
  testShared();
  testRebinds();
  testExact();
  testStateCache();
  testMigration();
  testReplay();
  if (g_fail)
    return 1;
  std::printf("ok\n");
  return 0;
}
