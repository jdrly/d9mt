// Native unit test of the argument tables a pass takes over from a completed one. Metal gives a released
// texture's resource ID to a new texture, and a table stays on the texture an ID named when it was set. The
// driver's own table pairs, their shadow and a draw's binds (test/native/arg_table_recycle_extract.py cuts them
// out) run against a model of both. Every draw must find the textures it bound in its tables, in long random
// sequences too, also while another thread completes the serials and frees the textures. And:
//  - a texture with the resource ID of the one the pair held before is set, in every slot of both stages;
//  - a texture that is still in its slot isn't set again in the same pass;
//  - the null textures, samplers and buffer addresses a pair holds aren't sent again.
//   scripts/run-native-tests.sh
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <thread>
#include <utility>
#include <vector>

#include "../../bridge/winemetal.h"
#include "../../driver/backend/mtl_texture_kind.h"
#include "../../driver/mtl/mtl_types.h"
#include "../../driver/util/util_bit.h"
#include "../../driver/util/util_likely.h"

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { if (g_fail++ < 8) std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

// Metal's textures. A released one's resource ID goes to the next new one.
struct Texture { uint64_t id; };
using TextureRef = std::shared_ptr<const Texture>;
static struct {
  std::mutex mutex;
  std::map<uint64_t, TextureRef> live;
  std::vector<uint64_t> freeIds;

  TextureRef create() {
    std::lock_guard<std::mutex> lock(mutex);
    uint64_t id = 0x1000u + live.size();
    if (!freeIds.empty()) {
      id = freeIds.back();
      freeIds.pop_back();
    }
    return live[id] = std::make_shared<Texture>(Texture { id });
  }
  void release(uint64_t id) {
    std::lock_guard<std::mutex> lock(mutex);
    live.erase(id);
    freeIds.push_back(id);
  }
  TextureRef find(uint64_t id) {
    std::lock_guard<std::mutex> lock(mutex);
    const auto t = live.find(id);
    return t != live.end() ? t->second : nullptr;
  }
} g_metal;

// An argument table: it looks a resource ID up when it is set and stays on that texture.
struct Table {
  std::array<TextureRef, 24> textures;
  std::array<uint64_t, 16> samplers = { };
  std::array<uint64_t, 31> addresses = { };
};
static Table& tableOf(obj_handle_t table) { return *reinterpret_cast<Table*>(uintptr_t(table)); }

extern "C" obj_handle_t MTLDevice_newArgumentTable(obj_handle_t, const WMTArgTableInfo*) { return obj_handle_t(uintptr_t(new Table())); }
extern "C" void MTL4ArgumentTable_setAddress(obj_handle_t t, uint64_t address, uint64_t i) { tableOf(t).addresses.at(i) = address; }
extern "C" void MTL4ArgumentTable_setTexture(obj_handle_t t, uint64_t id, uint64_t i) { tableOf(t).textures.at(i) = g_metal.find(id); }
extern "C" void MTL4ArgumentTable_setSamplerState(obj_handle_t t, uint64_t id, uint64_t i) { tableOf(t).samplers.at(i) = id; }

namespace dxvk::backend {

  namespace prof {
    enum Zone { FlushResources };
    enum Counter { CntArgRotate, CntAbRebuild };
    struct Scope { explicit Scope(Zone) { } };
    static void bump(Counter) { }
    static constexpr bool g_profEnabled = false;
    static int abCause(bool, bool, uint32_t, uint32_t, uint32_t) { return 0; }
    static void countAbFlush(uint32_t, int) { }
    static void countTableFlush(uint32_t, uint32_t) { }
  }
  namespace rstats { template<typename... T> static void countAbBuild(const T&...) { } }
  namespace lifetime {
    enum class Use { Sampled };
    static void noteUse(obj_handle_t, uint64_t, Use) { }
  }

  enum : uint32_t { DirtyPso = 1u, DirtyVertexBuffers = 2u, DirtyResources = 8u, DirtyPush = 16u, DirtyEverything = ~0u };

  template<typename T> struct Rc : std::shared_ptr<T> {
    using std::shared_ptr<T>::shared_ptr;
    T* ptr() const { return this->get(); }
  };

  struct WmtArgTable {
    std::shared_ptr<Table> table;
    static WmtArgTable adopt(obj_handle_t h) { return { std::shared_ptr<Table>(&tableOf(h)) }; }
    obj_handle_t handle() const { return obj_handle_t(uintptr_t(table.get())); }
  };

  // The tracker: what complete() does is the pump thread's work, the releases after the event.
  struct Submissions {
    std::atomic<uint64_t> event { 0u }, cache { 0u };
    uint64_t recording = 1u;
    std::mutex mutex;
    std::condition_variable cond;
    std::vector<std::pair<uint64_t, uint64_t>> retired;   // serial, resource ID

    uint64_t completedSerialCached() const { return cache; }
    uint64_t completedSerial() { return cache = event.load(); }
    void retire(uint64_t id) {
      std::lock_guard<std::mutex> lock(mutex);
      retired.push_back({ recording, id });
    }
    void complete(uint64_t serial) {
      std::lock_guard<std::mutex> lock(mutex);
      event = std::max(event.load(), serial);
      for (size_t i = 0u; i < retired.size(); ) {
        if (retired[i].first > serial) { i++; continue; }
        g_metal.release(retired[i].second);
        retired.erase(retired.begin() + ptrdiff_t(i));
      }
      cond.notify_all();
    }
  };

  struct MtlAllocation { };
  struct MtlBuffer {
    Rc<MtlAllocation> backing;
    const Rc<MtlAllocation>& storage() const { return backing; }
  };
  struct MtlBufferSlice {
    Rc<MtlBuffer> m_buffer;
    bool defined() const { return m_buffer != nullptr; }
    const Rc<MtlBuffer>& buffer() const { return m_buffer; }
    const Rc<MtlAllocation>& storage() const { return m_buffer->storage(); }
    uint64_t gpuAddress(uint64_t) const { return 0u; }
  };
  struct MtlTexture {
    struct { MtlTextureUsage usage = 0u; } desc;
    const auto& info() const { return desc; }
  };
  struct MtlTextureView {
    Submissions* subs;
    uint8_t kind;
    TextureRef texture = g_metal.create();
    uint64_t gpuResourceId = texture->id;
    Rc<MtlTexture> image = { };
    struct { obj_handle_t tex = 0u; } view = { };
    ~MtlTextureView() { subs->retire(gpuResourceId); }   // as the driver's, through retireAfter(nextSerial())
  };
  using MtlTextureViewImpl = MtlTextureView;
  struct MtlSamplerState { uint64_t gpuResourceId; };
  using MtlSamplerStateImpl = MtlSamplerState;

  struct MtlShaderFunction {
    enum class AbWordKind : uint8_t { Cbv, Texture, Sampler };
    struct AbWord { AbWordKind kind; uint8_t reg, dim; };
    static constexpr uint8_t NoTextureDim = 0xffu;
    std::vector<AbWord> abWords = { };
    std::array<int8_t, 8> cbvSlotMap = { };
    std::array<uint8_t, 16> textureDim = { };   // 2D in every slot
    obj_handle_t library = 0u;
    bool ffStageTextures = false;
  };
  static void noteTextureKindMismatch(const MtlShaderFunction&, uint32_t, uint8_t, const MtlTextureView&) { }

  struct Sent { uint32_t textures = 0u, samplers = 0u, addresses = 0u; };

  // The recorded table commands. encode() is the bridge's encodeCommands.
  struct Chunk {
    struct Cmd { uint16_t type; alignas(8) uint8_t bytes[64]; };
    std::vector<std::unique_ptr<Cmd>> cmds;
    template<typename T> T* append(uint16_t type) {
      static_assert(sizeof(T) <= sizeof(Cmd::bytes));
      cmds.emplace_back(new Cmd { type, { } });
      return new (cmds.back()->bytes) T();
    }
    Sent encode() {
      Sent sent;
      for (const auto& c : cmds) {
        const auto* a = reinterpret_cast<const wmtcmd_mtl4_table_setaddress*>(c->bytes);
        const auto* r = reinterpret_cast<const wmtcmd_mtl4_table_setresource*>(c->bytes);
        switch (c->type) {
          case WMTMtl4RenderCommandTableSetAddress: sent.addresses++; MTL4ArgumentTable_setAddress(a->table, a->gpu_address, a->index); break;
          case WMTMtl4RenderCommandTableSetTexture: sent.textures++; MTL4ArgumentTable_setTexture(r->table, r->gpu_resource_id, r->index); break;
          case WMTMtl4RenderCommandTableSetSamplerState: sent.samplers++; MTL4ArgumentTable_setSamplerState(r->table, r->gpu_resource_id, r->index); break;
          default: CHECK(!"a command that isn't a table's");
        }
      }
      cmds.clear();
      return sent;
    }
  };

  struct MtlContextImpl {
#include "members.inc"

    struct RingSlice { void* cpuPtr; uint64_t gpuAddress; };
    struct Device {
      Submissions subs;
      std::array<uint8_t, 4096> upload;
      Submissions& submissions() { return subs; }
      Device& uploadRing() { return *this; }
      RingSlice allocate(uint64_t, uint64_t) { return { upload.data(), 0x300u }; }
      obj_handle_t wmtDevice() const { return 1u; }
    } device, *m_device = &device;
    uint64_t& m_currentSerial = device.subs.recording;

    const std::array<TextureRef, 3> null { g_metal.create(), g_metal.create(), g_metal.create() };
    const uint64_t m_nullAddress = 0x100u, m_null2DId = null[0]->id, m_nullCubeId = null[1]->id, m_null3DId = null[2]->id, m_nullSamplerId = 0x5au;
    std::array<StageBindings, 2> m_bindings;
    Rc<MtlShaderFunction> m_vs { new MtlShaderFunction() }, m_fs { new MtlShaderFunction() };
    std::vector<ArgTablePair> m_argTables;
    uint32_t m_argTableCursor = 0u, m_currentArgTable = 0u, m_dirty = DirtyEverything, m_dirtyVertexStreams = 0u;
    bool m_argTablesBound = false, m_drawLimitsDirty = false, m_inpassClear = false;
    struct { struct { Rc<MtlTextureView> depthStencil; } targets; bool active = true, dsSampled = false; } m_pass;
    uint64_t s_diagCbvStale = 0u;
    int m_rs = 0;
    Chunk m_cmdChunk;
    uint32_t reused = 0u;

    ~MtlContextImpl() {
      m_bindings = { };
      device.subs.complete(m_currentSerial);
      for (const TextureRef& t : null)
        g_metal.release(t->id);
    }

    ArgTablePair createArgumentTablePair() const;
    void initNullBindings(ArgTablePair& pair) const;
    void selectArgumentTablesForPass();
    void forgetTextures(ArgTablePair& pair) const;
    void appendTableAddress(ArgTableShadow& shadow, obj_handle_t table, uint64_t gpuAddress, uint32_t index, uint32_t stride = 0u);
    void appendTableTexture(ArgTableShadow& shadow, obj_handle_t table, uint64_t gpuResourceId, uint32_t index);
    void appendTableSampler(ArgTableShadow& shadow, obj_handle_t table, uint64_t gpuResourceId, uint32_t index);
    void flushResources();
    void flushVertexBuffers() { }
    void bindArgumentTables() { }
    static void noteBufferRead(const Rc<MtlAllocation>&) { }

    Rc<MtlTextureView> texture(uint8_t kind = texkind::k2D) { return Rc<MtlTextureView>(new MtlTextureView { &device.subs, kind }); }
    void bind(uint32_t stage, uint32_t slot, const Rc<MtlTextureView>& view) {
      m_bindings[stage].textures[slot] = view;
      m_bindings[stage].dirtyTextures |= 1u << slot;
      m_dirty |= DirtyResources;
    }
    void setFs(const Rc<MtlShaderFunction>& fn) {
      m_fs = fn;
      m_dirty |= DirtyPso;
    }

    // prepareDraw's order. Returns what it sent to the tables.
    Sent draw() {
      {
#include "draw.inc"
      }
      m_dirty = 0u;
      forEachSlot([this] (uint32_t, uint32_t, const TextureRef& held, const TextureRef& want) {
        reused += held != want && held->id == want->id;
      });
      const Sent sent = m_cmdChunk.encode();
      forEachSlot([] (uint32_t stage, uint32_t slot, const TextureRef& held, const TextureRef& want) {
        if (held != want && g_fail++ < 8)
          std::printf("FAIL a draw's %s slot %u holds %s texture: resource ID 0x%llx\n", stage ? "fragment" : "vertex", slot,
            g_metal.find(held->id) != held ? "a released" : "another", (unsigned long long) held->id);
      });
      return sent;
    }
    // Every slot a shader reads, with the texture in the table and the one bound there (else the slot's null texture).
    template<typename F> void forEachSlot(F f) const {
      for (uint32_t stage = 0u; stage < 2u; stage++) {
        const MtlShaderFunction& fn = stage ? *m_fs : *m_vs;
        if (!fn.abWords.empty())
          continue;   // it reads an argument buffer
        const Table& table = tableOf(m_argTables[m_currentArgTable].table[stage].handle());
        for (uint32_t slot = 0u; slot < (fn.ffStageTextures ? 24u : 16u); slot++) {
          const uint32_t kind = fn.ffStageTextures ? slot / 8u : fn.textureDim[slot];
          const auto& view = m_bindings[stage].textures[fn.ffStageTextures ? slot % 8u : slot];
          f(stage, slot, table.textures[slot], view != nullptr && view->kind == kind ? view->texture : null[kind]);
        }
      }
    }
    void endPass() { m_argTablesBound = false; }
    void submit() {
      endPass();
      m_currentSerial++;
    }
    void complete() { device.subs.complete(m_currentSerial - 1u); }
  };

#include "methods.inc"

}

using namespace dxvk::backend;
using Context = MtlContextImpl;

static Rc<MtlShaderFunction> shader(obj_handle_t library, bool fixedFunction) {
  Rc<MtlShaderFunction> fn(new MtlShaderFunction());
  fn->library = library;
  fn->ffStageTextures = fixedFunction;
  for (uint32_t i = 0u; i < 16u; i++)
    fn->textureDim[i] = fixedFunction ? MtlShaderFunction::NoTextureDim : uint8_t(i % 3u);
  return fn;
}

// A pass's texture is released, its serial completes, and a later pass takes the pair over with a new texture
// that got the same resource ID: in every slot of a vertex, a pixel and the fixed-function pixel shader.
static void testReusedId() {
  for (uint32_t test = 0u; test < 4u * (16u + 16u + 24u); test++) {
    const bool cached = test & 1u;   // the completed serial: cached already, or only in the event
    const bool second = test & 2u;   // another pass in between, on a pair of its own
    const uint32_t n = test / 4u, stage = n < 16u ? 0u : 1u;
    const bool fixedFunction = n >= 32u;
    const uint32_t slot = fixedFunction ? n % 8u : n % 16u;
    const uint8_t kind = uint8_t(fixedFunction ? (n - 32u) / 8u : stage ? slot % 3u : 0u);
    Context c;
    if (stage)
      c.setFs(shader(1u, fixedFunction));
    c.bind(stage, slot, c.texture(kind));
    c.draw();
    c.bind(stage, slot, nullptr);
    c.submit();
    if (second) {
      c.draw();
      c.submit();
    }
    c.complete();
    if (cached)
      c.device.subs.completedSerial();
    c.bind(stage, slot, c.texture(kind));
    CHECK(c.draw().textures == 1u);
    CHECK(c.m_argTables.size() == (second ? 2u : 1u) && c.m_currentArgTable == 0u && c.reused == 1u);
  }
}

static void testSamePass() {
  for (uint32_t stage = 0u; stage < 2u; stage++) {
    Context c;
    const uint8_t kind = stage ? texkind::kCube : texkind::k2D;
    const auto a = c.texture(kind), b = c.texture(kind);
    for (uint32_t pass = 0u; pass < 3u; pass++) {
      c.setFs(shader(1u, pass % 2u));
      c.bind(stage, 1u, a);
      c.draw();
      c.setFs(shader(1u + pass, pass % 2u));   // a new one from the second pass on: every slot is looked at again
      c.bind(stage, 1u, b);
      c.bind(stage, 1u, a);
      const Sent sent = c.draw();
      CHECK(!sent.textures && !sent.samplers);
      c.bind(stage, 1u, b);
      CHECK(c.draw().textures == 1u);
      c.bind(stage, 1u, a);
      CHECK(c.draw().textures == 1u);
      c.submit();
      c.complete();
    }
    CHECK(c.m_argTables.size() == 1u);
  }
}

static void testKept() {
  for (bool fixedFunction : { false, true }) {
    Context c;
    c.setFs(shader(1u, fixedFunction));
    c.bind(1u, 0u, c.texture());
    c.m_bindings[1].samplers[2] = Rc<MtlSamplerState>(new MtlSamplerState { 0x77u });
    for (uint32_t pass = 0u; pass < 3u; pass++) {
      const Sent sent = c.draw();
      CHECK(!pass || (sent.textures == 1u && !sent.samplers && !sent.addresses));   // the texture itself
      CHECK(tableOf(c.m_argTables[0].table[1].handle()).samplers[2] == 0x77u);
      c.submit();
      c.complete();
    }
    CHECK(c.m_argTables.size() == 1u);
  }
}

static void testRandom(bool threaded) {
  Context c;
  Submissions& subs = c.device.subs;
  bool stop = false;
  uint64_t submitted = 0u;
  std::thread gpu;
  if (threaded) {
    gpu = std::thread([&] {
      for (uint64_t serial = 1u; ; serial++) {
        {
          std::unique_lock<std::mutex> lock(subs.mutex);
          subs.cond.wait(lock, [&] { return stop || submitted >= serial; });
          if (submitted < serial)
            return;
        }
        subs.complete(serial);
      }
    });
  }
  const Rc<MtlShaderFunction> shaders[] = { shader(1u, false), shader(2u, false), shader(3u, true), shader(4u, false) };
  shaders[3]->abWords = { { MtlShaderFunction::AbWordKind::Texture, 0u, 0u } };
  std::mt19937 rng(5u);
  for (uint32_t i = 0u; i < 40000u; i++) {
    const uint32_t stage = rng() % 4u ? 1u : 0u, slot = rng() % 8u;
    switch (rng() % 8u) {
      case 0u: c.setFs(shaders[rng() % 4u]); break;
      case 1u: c.bind(stage, slot, nullptr); break;
      case 2u: c.endPass(); break;
      case 3u: {
        c.submit();
        const uint64_t last = c.m_currentSerial - 1u;
        if (!threaded) {
          if (rng() % 3u)
            subs.complete(last - rng() % std::min<uint64_t>(last, 3u));
          break;
        }
        std::unique_lock<std::mutex> lock(subs.mutex);
        submitted = last;
        subs.cond.notify_all();
        subs.cond.wait(lock, [&] { return last - subs.event <= 3u; });
      } break;
      default: c.bind(stage, slot, c.texture(uint8_t(rng() % 3u))); break;
    }
    c.draw();
  }
  if (threaded) {
    {
      std::lock_guard<std::mutex> lock(subs.mutex);
      stop = true;
    }
    subs.cond.notify_all();
    gpu.join();
  } else {
    CHECK(c.reused > 100u);
  }
}

int main() {
  const struct { const char* what; void (*run)(); } tests[] = {
    { "a new texture with the resource ID a recycled pair held", testReusedId },
    { "a texture bound again in the same pass", testSamePass },
    { "null textures, samplers and addresses of a recycled pair", testKept },
    { "random sequences", [] { testRandom(false); } },
    { "random sequences against a completing thread", [] { testRandom(true); } },
  };
  for (const auto& t : tests) {
    const int before = g_fail;
    t.run();
    if (g_fail == before)
      std::printf("ok %s\n", t.what);
    else
      std::printf("FAIL %s: %d checks\n", t.what, g_fail - before);
  }
  return g_fail ? 1 : 0;
}
