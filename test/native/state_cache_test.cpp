// Native (no Wine or GPU) tests of the pipeline state cache
// (driver/mtl/mtl_state_cache_core.* and mtl_state_cache.*, docs/state-cache.md):
//
//  - file format round trip, corrupt entries/header, truncation, garbage;
//  - format version older/newer, key signature change;
//  - the entry cap (file and database), merge and use() counters;
//  - the prewarm index: readiness on shader announcement, priority order,
//    stale entries, links only against D3D9 vertex shaders;
//  - a launch burst: what the draws wait for with the prewarm half done, each pipeline built once;
//  - the record ring (single producer/consumer, never allocates);
//  - the read-only seed (merge, cap, bad files, crash guard, never saved before a draw uses
//    it) and the prewarm workers' wake and pause rules;
//  - files, journals and guard markers from before dynamicVertexStride, converted;
//  - the shader store: format, damage, size cap, and shaders created and
//    prewarmed before the game creates them;
//  - offline prewarm: seal, accounting, cancel, and the player's files left as they are;
//  - the whole cache with a fake backend: record -> write -> load ->
//    announce -> prewarm -> registry hits, a corrupt file, a newer file,
//    concurrent announce/record/prewarm (run under ThreadSanitizer).
//
// Build and run, plain and TSan: scripts/test-state-cache.sh

#include <algorithm>
#include <atomic>
#include <cmath>
#include <unordered_set>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "mtl/mtl_state_cache.h"
#include "mtl/mtl_context.h"
#include "backend/mtl_pso_key.h"

static std::function<void(const std::string&)> captureInfo;

namespace dxvk {
  void Logger::trace(const std::string&) { }
  void Logger::debug(const std::string&) { }
  void Logger::info(const std::string& m) {
    if (captureInfo)
      captureInfo(m);
    if (std::getenv("SCT_VERBOSE"))
      std::fprintf(stderr, "info: %s\n", m.c_str());
  }
  void Logger::warn (const std::string& m) {
    if (captureInfo)
      captureInfo(m);
    std::fprintf(stderr, "warn: %s\n", m.c_str());
  }
  void Logger::err  (const std::string& m) { std::fprintf(stderr, "err: %s\n",  m.c_str()); }
}

using namespace dxvk;
using namespace dxvk::statecache;

static int g_failures = 0;

#define CHECK(cond) do { if (!(cond)) { g_failures++; \
  std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

constexpr uint64_t Sig = 0x1234567890abcdefull;

static Entry makeEntry(uint32_t id, uint8_t vsOrigin = 1u, uint8_t psOrigin = 1u, uint8_t linked = 1u) {
  Entry e;
  e.vsOrigin = vsOrigin;
  e.psOrigin = psOrigin;
  e.psLinked = linked;
  e.lastSession = 1u;
  e.sessionsUsed = 1u;
  e.firstUseMs = id;
  std::memcpy(e.vsSha, &id, sizeof(id));
  const uint32_t ps = id ^ 0x5a5a5a5au;
  std::memcpy(e.psSha, &ps, sizeof(ps));
  for (uint32_t i = 0u; i < KeyBytes; i++)
    e.key[i] = uint8_t(id * 31u + i);
  e.key[0] = uint8_t((id * 31u) % 200u);   // never the fake backend's "invalid" byte (0xee)
  return e;
}

static void testFormat() {
  std::vector<Entry> in;
  for (uint32_t i = 0u; i < 100u; i++)
    in.push_back(makeEntry(i));

  std::vector<uint8_t> file = serialize(in, Sig, 7u);
  CHECK(file.size() == HeaderSize + 100u * EntrySize);

  std::vector<Entry> out;
  ParseResult r = parse(file.data(), file.size(), Sig, out);
  CHECK(r.status == ParseStatus::Ok);
  CHECK(r.session == 7u && r.corrupt == 0u && r.truncated == 0u);
  CHECK(out.size() == 100u);
  for (size_t i = 0u; i < out.size() && i < in.size(); i++)
    CHECK(!std::memcmp(&out[i], &in[i], sizeof(Entry)));

  // Empty file / no file.
  r = parse(nullptr, 0u, Sig, out);
  CHECK(r.status == ParseStatus::Empty && out.empty());
}

static void testCorruption() {
  std::vector<Entry> in;
  for (uint32_t i = 0u; i < 10u; i++)
    in.push_back(makeEntry(i));
  const std::vector<uint8_t> good = serialize(in, Sig, 3u);
  std::vector<Entry> out;

  // One flipped byte inside entry 4's key: only that entry is lost.
  std::vector<uint8_t> f = good;
  f[HeaderSize + 4u * EntrySize + 100u] ^= 0x40u;
  ParseResult r = parse(f.data(), f.size(), Sig, out);
  CHECK(r.status == ParseStatus::Ok && r.corrupt == 1u && out.size() == 9u);

  // A flipped check word.
  f = good;
  f[HeaderSize + 7u * EntrySize] ^= 0x01u;
  r = parse(f.data(), f.size(), Sig, out);
  CHECK(r.status == ParseStatus::Ok && r.corrupt == 1u && out.size() == 9u);

  // Structurally invalid entry with a valid check (unknown origin).
  std::vector<Entry> bad = in;
  bad[2].vsOrigin = 9u;
  f = serialize(bad, Sig, 3u);
  r = parse(f.data(), f.size(), Sig, out);
  CHECK(r.status == ParseStatus::Ok && r.corrupt == 1u && out.size() == 9u);

  // Linked PS behind a fixed-function VS is invalid.
  bad = in;
  bad[3].vsOrigin = uint8_t(Origin::FixedFunction);
  f = serialize(bad, Sig, 3u);
  r = parse(f.data(), f.size(), Sig, out);
  CHECK(r.corrupt == 1u && out.size() == 9u);

  // Truncated in the middle of entry 6: entries 0..5 survive.
  f = good;
  f.resize(HeaderSize + 6u * EntrySize + 100u);
  r = parse(f.data(), f.size(), Sig, out);
  CHECK(r.status == ParseStatus::Ok && r.truncated == 1u && out.size() == 6u);

  // Truncated exactly at an entry boundary (fewer entries than the header says).
  f = good;
  f.resize(HeaderSize + 4u * EntrySize);
  r = parse(f.data(), f.size(), Sig, out);
  CHECK(r.status == ParseStatus::Ok && r.truncated == 1u && out.size() == 4u);

  // Header damage: entry count changed without fixing the check.
  f = good;
  f[20] ^= 0x01u;
  r = parse(f.data(), f.size(), Sig, out);
  CHECK(r.status == ParseStatus::BadHeader && out.empty());

  // Truncated header, wrong magic, random garbage.
  f = good;
  f.resize(40u);
  r = parse(f.data(), f.size(), Sig, out);
  CHECK(r.status == ParseStatus::BadHeader);

  f = good;
  f[0] = 'X';
  r = parse(f.data(), f.size(), Sig, out);
  CHECK(r.status == ParseStatus::BadHeader);

  std::mt19937 rng(42u);
  for (int i = 0; i < 200; i++) {
    std::vector<uint8_t> g(size_t(rng() % 3000u));
    for (auto& b : g)
      b = uint8_t(rng());
    r = parse(g.data(), g.size(), Sig, out);
    CHECK(r.status != ParseStatus::Ok || out.empty());
  }

  // Random single-byte damage anywhere never yields a damaged entry.
  for (int i = 0; i < 2000; i++) {
    f = good;
    const size_t at = rng() % f.size();
    f[at] ^= uint8_t(1u + rng() % 255u);
    r = parse(f.data(), f.size(), Sig, out);
    for (const Entry& e : out) {
      bool known = false;
      for (const Entry& g : in)
        known |= !std::memcmp(&e, &g, sizeof(Entry));
      CHECK(known);
    }
  }
}

static void testVersions() {
  std::vector<Entry> in = { makeEntry(1u), makeEntry(2u) };
  std::vector<uint8_t> f = serialize(in, Sig, 5u);
  std::vector<Entry> out;

  // Different key layout/mapping: entries dropped, session kept.
  ParseResult r = parse(f.data(), f.size(), Sig + 1u, out);
  CHECK(r.status == ParseStatus::KeyMismatch && out.empty() && r.session == 5u);

  // Newer format: neither read nor (by the cache) overwritten.
  std::vector<uint8_t> g = f;
  const uint32_t newer = FormatVersion + 1u;
  std::memcpy(g.data() + 8u, &newer, 4u);
  r = parse(g.data(), g.size(), Sig, out);
  CHECK(r.status == ParseStatus::NewerVersion && out.empty());

  // A newer format may change the header entirely: still recognized.
  g.resize(12u);
  r = parse(g.data(), g.size(), Sig, out);
  CHECK(r.status == ParseStatus::NewerVersion);

  // Older format: dropped (no converter for version 0).
  g = f;
  const uint32_t older = FormatVersion - 1u;
  std::memcpy(g.data() + 8u, &older, 4u);
  r = parse(g.data(), g.size(), Sig, out);
  CHECK(r.status == ParseStatus::OlderVersion && out.empty());
}

static void testDatabase() {
  Database db;
  Entry a = makeEntry(10u);
  a.firstUseMs = 500u;

  CHECK(db.use(a, 4u));           // new: session 4, used once
  CHECK(db.entries()[0].lastSession == 4u && db.entries()[0].sessionsUsed == 1u);

  Entry a2 = a;
  a2.firstUseMs = 300u;
  CHECK(!db.use(a2, 4u));         // same session: counted once, earlier first use kept
  CHECK(db.entries()[0].sessionsUsed == 1u && db.entries()[0].firstUseMs == 300u);

  a2.firstUseMs = 900u;
  CHECK(!db.use(a2, 5u));
  CHECK(db.entries()[0].sessionsUsed == 2u && db.entries()[0].lastSession == 5u
     && db.entries()[0].firstUseMs == 300u);

  // Counters are not identity: merge keeps one entry with max/min.
  Entry m = a;
  m.lastSession = 9u;
  m.sessionsUsed = 1u;
  m.firstUseMs = 100u;
  CHECK(!db.merge(m));
  CHECK(db.size() == 1u && db.entries()[0].lastSession == 9u
     && db.entries()[0].sessionsUsed == 2u && db.entries()[0].firstUseMs == 100u);

  // A different key byte, link flag or shader is a different entry.
  Entry b = a;
  b.key[KeyBytes - 1u] ^= 1u;
  CHECK(db.merge(b));
  Entry c = a;
  c.psLinked = 0u;
  CHECK(db.merge(c));
  Entry d = a;
  d.psSha[19] ^= 1u;
  CHECK(db.merge(d));
  CHECK(db.size() == 4u);

  CHECK(db.eraseUnlessUsedIn(c, c.lastSession + 1u) && db.size() == 3u && !db.eraseUnlessUsedIn(c, c.lastSession + 1u));

  // A failure doesn't erase what a draw used in this session.
  Entry u = makeEntry(99u);
  CHECK(db.use(u, 12u));
  CHECK(!db.eraseUnlessUsedIn(u, 12u) && db.size() == 4u);
  CHECK(db.eraseUnlessUsedIn(u, 13u) && db.size() == 3u);
  CHECK(!db.merge(b) && db.size() == 3u);   // index still right after erase
}

static void testCap() {
  // The database cap is generic; the cache passes its configured maximum.
  const uint32_t Cap = 4096u;
  Database db;
  for (uint32_t i = 0u; i < Cap + 1000u; i++) {
    Entry e = makeEntry(i);
    e.lastSession  = 1u + i / 300u;   // later entries are newer
    e.sessionsUsed = 1u + (i % 7u);
    db.merge(e);
  }

  CHECK(db.applyCap(Cap) == 1000u);
  CHECK(db.size() == Cap);

  // The 1000 oldest went: sessions 1 to 3, and the 100 of session 4 used in the fewest sessions.
  uint32_t minSession = ~0u, minUsed = ~0u;
  for (const Entry& e : db.entries()) {
    minSession = std::min(minSession, e.lastSession);
    if (e.lastSession == 4u)
      minUsed = std::min(minUsed, e.sessionsUsed);
  }
  CHECK(minSession == 4u && minUsed == 3u);

  // Lookups still work after the cap rebuilt the index.
  Entry newest = makeEntry(Cap + 999u);
  newest.lastSession = 1u + (Cap + 999u) / 300u;
  CHECK(!db.merge(newest));
  CHECK(db.size() == Cap);
  CHECK(db.applyCap(Cap) == 0u);
}

static ShaderRef ref(uint8_t stage, uint8_t origin, uint32_t id) {
  ShaderRef r;
  r.stage = stage;
  r.origin = origin;
  std::memcpy(r.sha, &id, sizeof(id));
  return r;
}

static void testIndex() {
  // e0: D3D9 VS 1 + linked D3D9 PS 2, first used at 900 ms
  // e1: D3D9 VS 1 + FF PS, first used at 100 ms
  // e2: FF VS + standalone D3D9 PS 2, first used at 500 ms
  // e3: D3D9 VS 3 only (no PS)
  // e4: stale (last used more than PrewarmSessions ago)
  auto mk = [] (uint8_t vo, uint32_t vid, uint8_t po, uint32_t pid, uint8_t linked, uint32_t ms) {
    Entry e = makeEntry(ms, vo, po, linked);
    std::memset(e.vsSha, 0, 20);
    std::memset(e.psSha, 0, 20);
    if (vo == 1u) std::memcpy(e.vsSha, &vid, 4);
    if (po == 1u) std::memcpy(e.psSha, &pid, 4);
    e.lastSession = PrewarmSessions + 50u;
    return e;
  };

  std::vector<Entry> entries = {
    mk(1, 1, 1, 2, 1, 900u),
    mk(1, 1, 2, 0, 0, 100u),
    mk(2, 0, 1, 2, 0, 500u),
    mk(1, 3, 0, 0, 0, 50u),
    mk(1, 1, 1, 2, 1, 10u),
  };
  entries[4].key[0] ^= 0xffu;
  entries[4].lastSession = 10u;

  PrewarmIndex idx;
  CHECK(idx.announce(ref(0, 2, 0)) == 0u);   // FF VS announced before the index exists
  idx.build(entries, PrewarmSessions + 51u);
  CHECK(idx.indexedCount() == 4u);           // the stale one is not prewarmed
  CHECK(idx.readyCount() == 0u);

  CHECK(idx.announce(ref(1, 1, 2)) == 1u);   // PS 2: e2 (FF VS + PS 2) is ready
  CHECK(idx.announce(ref(1, 1, 2)) == 0u);   // announced twice: nothing new
  CHECK(idx.announce(ref(1, 1, 99)) == 0u);  // unknown shader
  CHECK(idx.announce(ref(0, 1, 1)) == 1u);   // VS 1: e0 (VS 1 + PS 2) ready; e1 still needs the FF PS
  CHECK(idx.announce(ref(1, 2, 0)) == 1u);   // FF PS: e1
  CHECK(idx.announce(ref(0, 1, 3)) == 1u);   // VS 3: e3

  // Out in first-use order: e3 (50), e1 (100), e2 (500), e0 (900).
  Entry e;
  const uint32_t order[] = { 50u, 100u, 500u, 900u };
  for (uint32_t ms : order) {
    CHECK(idx.pop(e));
    CHECK(e.firstUseMs == ms);
  }
  CHECK(!idx.pop(e));

  // Rebuilding keeps what was announced: everything is ready at once.
  idx.build(entries, PrewarmSessions + 51u);
  CHECK(idx.readyCount() == 4u);

  // The last session's pipelines first, then older sessions', then a seed's no draw has used;
  // by first use within each.
  struct Use { uint32_t session, used, ms; };
  const Use expected[] = { { 9u, 1u, 100u }, { 9u, 2u, 90000u }, { 8u, 30u, 50u }, { 3u, 30u, 10u },
                           { 9u, 0u, 5u } };
  std::vector<Entry> mixed;
  for (uint32_t i : { 3u, 4u, 1u, 2u, 0u }) {
    mixed.push_back(makeEntry(i, uint8_t(Origin::FixedFunction), 0u, 0u));
    mixed.back().lastSession  = expected[i].session;
    mixed.back().sessionsUsed = expected[i].used;
    mixed.back().firstUseMs   = expected[i].ms;
  }
  PrewarmIndex byUse;
  for (const Entry& m : mixed)
    byUse.announce(vsRef(m));
  byUse.build(mixed, 10u);
  CHECK(byUse.readyCount() == 5u);
  for (const Use& u : expected)
    CHECK(byUse.pop(e) && e.lastSession == u.session && e.sessionsUsed == u.used && e.firstUseMs == u.ms);
}

static void testRing() {
  struct Item {
    std::shared_ptr<int> p;
    uint64_t seq = 0u;
  };

  // Full ring: push fails, nothing stored.
  {
    SpscRing<Item, 8u> ring;
    for (int i = 0; i < 8; i++)
      CHECK(ring.push({ std::make_shared<int>(i), uint64_t(i) }));
    CHECK(!ring.push({ nullptr, 99u }));
    Item it;
    for (uint64_t i = 0u; i < 8u; i++) {
      CHECK(ring.pop(it) && it.seq == i && it.p && *it.p == int(i));
    }
    CHECK(!ring.pop(it));
  }

  // Concurrent: every pushed item arrives once, in order; references are
  // released (use_count back to 1 at the end).
  auto shared = std::make_shared<int>(7);
  SpscRing<Item, 64u> ring;
  constexpr uint64_t N = 200000u;
  uint64_t dropped = 0u;

  std::thread producer([&] {
    for (uint64_t i = 0u; i < N; i++) {
      while (!ring.push({ shared, i }))
        std::this_thread::yield();
    }
  });

  uint64_t next = 0u;
  Item it;
  while (next < N) {
    if (!ring.pop(it)) {
      std::this_thread::yield();
      continue;
    }
    if (it.seq != next)
      dropped++;
    next = it.seq + 1u;
    it = Item();
  }
  producer.join();
  CHECK(!ring.pop(it));
  CHECK(dropped == 0u && next == N);
  CHECK(shared.use_count() == 1);
}

// ---------------------------------------------------------------------------
// The whole cache with a fake backend and fake shaders.

struct FakePso : public MtlCompileTask {
  bool     fail = false;
  bool     ok = false;
  bool     prewarmed = false;
  uint64_t ns = 0u;
  // Optional: the build blocks until *gate is true, and records whether
  // this file existed meanwhile (the crash-loop guard's marker).
  std::atomic<bool>* gate = nullptr;
  std::atomic<bool>* started = nullptr;
  std::string        watchFile;
  std::atomic<bool>  sawFile = { false };
  std::atomic<int>*      budget = nullptr;   // the build blocks until it gets one of these
  std::atomic<uint32_t>* runs = nullptr;     // counts builds, a draw's too
  void run() override {
    if (runs)
      runs->fetch_add(1u);
    if (started)
      started->store(true);
    while (budget && budget->fetch_sub(1) <= 0) {
      budget->fetch_add(1);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    while (gate && !gate->load())
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (!watchFile.empty())
      sawFile = access(watchFile.c_str(), F_OK) == 0;
    std::this_thread::sleep_for(std::chrono::microseconds(300));
    ok = !fail;
    ns = 300000u;
  }
};

struct FakeBackend : public MtlStateCacheBackend {
  std::mutex mutex;
  std::map<std::vector<uint8_t>, Rc<FakePso>> registry;
  std::atomic<uint32_t> urgent = { 0u };
  std::atomic<uint32_t> created = { 0u };
  uint8_t failKeyByte = 0xffu;     // key[0] value whose builds fail
  uint8_t invalidKeyByte = 0xeeu;  // key[0] value psoStateValid() rejects
  std::atomic<bool>* gate = nullptr;     // passed to prewarm builds
  std::atomic<bool>* started = nullptr;
  std::string watchFile;
  std::atomic<int>* budget = nullptr;
  std::atomic<uint32_t> runs = { 0u };
  Rc<FakePso> lastPrewarm;

  static std::vector<uint8_t> keyOf(const uint8_t* state, const MtlShaderFunction* vs, const MtlShaderFunction* fs) {
    std::vector<uint8_t> k(state, state + KeyBytes);
    const uint64_t c[2] = { uint64_t(vs->library), fs ? uint64_t(fs->library) : 0u };
    k.insert(k.end(), reinterpret_cast<const uint8_t*>(c), reinterpret_cast<const uint8_t*>(c) + sizeof(c));
    return k;
  }

  // What RenderPsoCache::get + Registry::adoptOrInsert do on a miss,
  // minus Metal: a failed prewarm build is replaced by a fresh one.
  Rc<FakePso> renderMiss(const uint8_t* state, const MtlShaderFunction* vs, const MtlShaderFunction* fs, MtlPsoUse& use) {
    Rc<FakePso> fresh = new FakePso();
    fresh->runs = &runs;
    std::lock_guard lock(mutex);
    auto r = registry.emplace(keyOf(state, vs, fs), fresh);
    Rc<FakePso>& e = r.first->second;
    if (!r.second && e->prewarmed && e->isDone() && !e->ok)
      e = fresh;
    use = !e->prewarmed ? MtlPsoUse::Miss : (e->isDone() ? MtlPsoUse::Hit : MtlPsoUse::Late);
    return e;
  }

  Rc<MtlCompileTask> createPrewarmPso(const uint8_t* state, const MtlShaderFunction* vs, const MtlShaderFunction* fs) override {
    if (!psoStateValid(state, nullptr))
      return nullptr;
    Rc<FakePso> e = new FakePso();
    e->fail = state[0] == failKeyByte;
    e->prewarmed = true;
    e->gate = gate;
    e->started = started;
    e->watchFile = watchFile;
    e->budget = budget;
    e->runs = &runs;
    std::lock_guard lock(mutex);
    if (!registry.emplace(keyOf(state, vs, fs), e).second)
      return nullptr;
    created++;
    lastPrewarm = e;
    return e;
  }

  bool psoStateValid(const uint8_t* state, const char** why) override {
    if (state[0] != invalidKeyByte)
      return true;
    if (why)
      *why = "fake invalid";
    return false;
  }

  bool psoSucceeded(MtlCompileTask* p) override {
    return p->isDone() && static_cast<FakePso*>(p)->ok;
  }

  uint64_t psoBuildNs(MtlCompileTask* p) override {
    return p->isDone() ? static_cast<FakePso*>(p)->ns : 0u;
  }

  uint32_t urgentCompilesQueued() override {
    return urgent.load();
  }

  MtlCacheFlush flush;
  std::atomic<uint32_t> flushes = { 0u };
  std::atomic<bool> dropped = { false };

  MtlCacheFlush flushCaches(bool dropQueued) override {
    flushes++;
    dropped = dropQueued;
    return flush;
  }
};

struct FakeFnTask : public MtlCompileTask {
  MtlShaderFunction* fn = nullptr;
  uint64_t lib = 0u;
  void run() override {
    std::this_thread::sleep_for(std::chrono::microseconds(100));
    fn->library = lib;
  }
};

struct FakeShader final : public RcObject, public MtlStateCacheShader {
  MtlShaderStage   stage = MtlShaderStage::Vertex;
  MtlShaderStateId id;
  uint64_t         libBase = 0u;
  std::mutex       mutex;
  std::map<MtlStateCacheShader*, Rc<MtlShaderFunction>> fns;

  Rc<MtlShaderFunction> prewarmFunction(MtlStateCacheShader* prev) override {
    std::lock_guard lock(mutex);
    auto& f = fns[prev];
    if (f == nullptr) {
      f = new MtlShaderFunction();
      f->stage = stage;
      f->stateId = id;
      f->stateId.linked = prev ? 1u : 0u;
      Rc<FakeFnTask> t = new FakeFnTask();
      t->fn  = f.ptr();
      t->lib = libBase + uint64_t(prev ? 1u : 0u);
      f->task = t;
    }
    return f;
  }

  // The draw path: the same function, compiled on demand.
  Rc<MtlShaderFunction> drawFunction(MtlStateCacheShader* prev) {
    Rc<MtlShaderFunction> f = prewarmFunction(prev);
    f->task->wait();
    return f;
  }
};

static Rc<FakeShader> makeShader(MtlShaderStage stage, uint32_t id) {
  Rc<FakeShader> s = new FakeShader();
  s->stage = stage;
  s->id.origin = uint8_t(Origin::D3D9);
  std::memcpy(s->id.sha, &id, sizeof(id));
  s->libBase = (uint64_t(id) << 8) | (stage == MtlShaderStage::Vertex ? 0x10u : 0x20u);
  return s;
}

struct Workload {
  std::vector<Rc<FakeShader>> vs, ps;
  struct Draw { uint32_t vs, ps; uint8_t state[KeyBytes]; };
  std::vector<Draw> draws;

  explicit Workload(uint32_t nVs, uint32_t nPs, uint32_t nDraws, uint32_t seed) {
    std::mt19937 rng(seed);
    for (uint32_t i = 0u; i < nVs; i++)
      vs.push_back(makeShader(MtlShaderStage::Vertex, 1000u + i));
    for (uint32_t i = 0u; i < nPs; i++)
      ps.push_back(makeShader(MtlShaderStage::Fragment, 5000u + i));
    for (uint32_t i = 0u; i < nDraws; i++) {
      Draw d;
      d.vs = rng() % nVs;
      d.ps = i % nPs;
      for (auto& b : d.state)
        b = uint8_t(rng() % 4u);
      d.state[1] = uint8_t(i);         // distinct keys
      d.state[2] = uint8_t(i >> 8);
      draws.push_back(d);
    }
  }

  void announceAll(MtlStateCache* sc) {
    for (auto& s : vs) sc->announce(s->stage, s->id, s.ptr());
    for (auto& s : ps) sc->announce(s->stage, s->id, s.ptr());
  }

  // The render thread: one miss per draw, recorded like RenderPsoCache::get.
  void render(MtlStateCache* sc, FakeBackend& be, uint64_t* pHits = nullptr) {
    uint64_t hits = 0u;
    for (const Draw& d : draws) {
      Rc<MtlShaderFunction> v = vs[d.vs]->drawFunction(nullptr);
      Rc<MtlShaderFunction> p = ps[d.ps]->drawFunction(vs[d.vs].ptr());
      MtlPsoUse use;
      Rc<FakePso> pso = be.renderMiss(d.state, v.ptr(), p.ptr(), use);
      if (use == MtlPsoUse::Late)
        sc->boostPrewarm(pso.ptr());
      pso->wait();   // runs it here if nobody has started it
      hits += use == MtlPsoUse::Hit;
      sc->record(d.state, v.ptr(), p.ptr(), pso.ptr(), use);
    }
    if (pHits)
      *pHits = hits;
  }
};

static std::string tempDir() {
  const char* base = std::getenv("D9MT_SCT_DIR");   // scripts/test-state-cache.sh: its own folder
  std::string buf = std::string(base ? base : "/tmp") + "/d9mt-sct.XXXXXX";
  const char* d = mkdtemp(buf.data());
  return d ? std::string(d) : std::string("/tmp");
}

static MtlStateCacheConfig configFor(const std::string& dir, uint32_t threads) {
  MtlStateCacheConfig c;
  c.file = dir + "/test.d9mtstate";
  c.displayPath = c.file;
  c.keySignature = Sig;
  c.threads = threads;
  return c;
}

static std::vector<uint8_t> readFile(const std::string& path) {
  std::vector<uint8_t> d;
  if (FILE* f = std::fopen(path.c_str(), "rb")) {
    std::fseek(f, 0, SEEK_END);
    d.resize(size_t(std::ftell(f)));
    std::fseek(f, 0, SEEK_SET);
    if (std::fread(d.data(), 1u, d.size(), f) != d.size())
      d.clear();
    std::fclose(f);
  }
  return d;
}

static void writeFile(const std::string& path, const std::vector<uint8_t>& d) {
  if (FILE* f = std::fopen(path.c_str(), "wb")) {
    std::fwrite(d.data(), 1u, d.size(), f);
    std::fclose(f);
  }
}

template<typename Pred>
static bool waitFor(Pred pred, int timeoutMs = 10000) {
  for (int i = 0; i < timeoutMs && !pred(); i++)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  return pred();
}

static void waitLoaded(MtlStateCache* sc) {
  CHECK(waitFor([&] { return sc->loaded(); }, 2000));
}

static std::vector<Entry> entriesOf(const std::string& path) {
  std::vector<Entry> out;
  const auto d = readFile(path);
  parse(d.data(), d.size(), Sig, out);
  return out;
}

// Records the workload's draws from `first` on into a cache file of their own.
static std::vector<Entry> recordTo(const std::string& dir, Workload& w, uint32_t first = 0u) {
  Workload part = w;
  part.draws.erase(part.draws.begin(), part.draws.begin() + first);
  FakeBackend be;
  const MtlStateCacheConfig cfg = configFor(dir, 0u);
  Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
  waitLoaded(sc.ptr());
  part.render(sc.ptr(), be);
  sc->shutdown();
  return entriesOf(cfg.file);
}

static std::vector<uint8_t> markerText(uint32_t trips, const std::vector<Entry>& inflight) {
  std::string t = "d9mt-prewarm 1\ntrips " + std::to_string(trips) + "\n";
  for (const Entry& e : inflight) {
    char hex[20];
    std::snprintf(hex, sizeof(hex), "%016llx\n", (unsigned long long)identityHash(e));
    t += hex;
  }
  return std::vector<uint8_t>(t.begin(), t.end());
}

static void testRecordLoadPrewarm() {
  const std::string dir = tempDir();
  const MtlStateCacheConfig cfg = configFor(dir, 2u);

  // Session 1: nothing on disk; 300 draws are recorded.
  {
    Workload w(8u, 60u, 300u, 1u);
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    waitLoaded(sc.ptr());
    w.announceAll(sc.ptr());
    w.render(sc.ptr(), be);
    sc->shutdown();
    const auto s = sc->stats();
    CHECK(s.misses == 300u && s.hits == 0u && s.recorded == 300u && s.ringDrops == 0u);
    CHECK(s.built == 0u && s.writes >= 1u && s.entries == 300u);
  }

  std::vector<Entry> onDisk;
  ParseResult r = parse(readFile(cfg.file).data(), readFile(cfg.file).size(), Sig, onDisk);
  CHECK(r.status == ParseStatus::Ok && onDisk.size() == 300u && r.session == 1u);

  // Session 2: same shaders (new library handles would be fine too); the
  // prewarm builds everything before the draws, which then all hit.
  {
    Workload w(8u, 60u, 300u, 1u);
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    w.announceAll(sc.ptr());       // announced before or after load: both work
    waitLoaded(sc.ptr());
    CHECK(sc->waitPrewarmIdle(10000u));
    uint64_t hits = 0u;
    w.render(sc.ptr(), be, &hits);
    sc->shutdown();
    const auto s = sc->stats();
    CHECK(s.built == 300u && s.failed == 0u && s.dup == 0u);
    CHECK(hits == 300u && s.hits == 300u && s.misses == 0u && s.recorded == 0u);
  }

  r = parse(readFile(cfg.file).data(), readFile(cfg.file).size(), Sig, onDisk);
  CHECK(r.status == ParseStatus::Ok && onDisk.size() == 300u && r.session == 2u);
  for (const Entry& e : onDisk)
    CHECK(e.sessionsUsed == 2u && e.lastSession == 2u);

  // Session 3: prewarm off (threads = 0) still loads and records.
  {
    Workload w(8u, 60u, 300u, 1u);
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, configFor(dir, 0u));
    waitLoaded(sc.ptr());
    w.announceAll(sc.ptr());
    w.render(sc.ptr(), be);
    sc->shutdown();
    const auto s = sc->stats();
    CHECK(s.built == 0u && s.misses == 300u && s.recorded == 0u && s.entries == 300u);
  }

  // Session 4: only some shaders exist; only their pipelines are built.
  {
    Workload w(8u, 60u, 300u, 1u);
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    waitLoaded(sc.ptr());
    for (auto& s : w.vs) sc->announce(s->stage, s->id, s.ptr());
    for (uint32_t i = 0u; i < 10u; i++) sc->announce(w.ps[i]->stage, w.ps[i]->id, w.ps[i].ptr());
    CHECK(sc->waitPrewarmIdle(10000u));
    uint32_t expected = 0u;
    for (const auto& d : w.draws)
      expected += d.ps < 10u;
    CHECK(sc->stats().built == expected);
    sc->shutdown();
  }
}

// D3DSHADE_FLAT: a pipeline whose pixel shader function is flat is never recorded (the session
// compiles it on first use; replay and prewarm know only Gouraud functions). The Gouraud draws
// of a session with flat draws record exactly what the same session without them records: the
// entry count and every identity (origins, link flag, shaders, key); timing and usage fields
// follow the session clock and aren't compared.
static void testFlatNotRecorded() {
  auto session = [] (const std::string& dir, bool withFlat, std::vector<Entry>& onDisk) {
    const MtlStateCacheConfig cfg = configFor(dir, 1u);
    Workload w(8u, 60u, 300u, 3u);
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    waitLoaded(sc.ptr());
    w.announceAll(sc.ptr());
    for (uint32_t i = 0u; i < w.draws.size(); i++) {
      const auto& d = w.draws[i];
      const bool isFlat = i % 3u == 0u;
      if (isFlat && !withFlat)
        continue;
      Rc<MtlShaderFunction> v = w.vs[d.vs]->drawFunction(nullptr);
      Rc<MtlShaderFunction> p = w.ps[d.ps]->drawFunction(w.vs[d.vs].ptr());
      if (isFlat) {
        // the flat variant: same shader identity, its own function
        Rc<MtlShaderFunction> f = new MtlShaderFunction();
        f->stage   = p->stage;
        f->library = p->library;
        f->stateId = p->stateId;
        f->flat    = true;
        p = f;
      }
      MtlPsoUse use;
      Rc<FakePso> pso = be.renderMiss(d.state, v.ptr(), p.ptr(), use);
      pso->wait();
      sc->record(d.state, v.ptr(), p.ptr(), pso.ptr(), use);
    }
    sc->shutdown();
    const auto s = sc->stats();
    CHECK(s.recorded == 200u && s.entries == 200u);
    CHECK(s.unrecorded == (withFlat ? 100u : 0u));
    const std::vector<uint8_t> file = readFile(cfg.file);
    ParseResult r = parse(file.data(), file.size(), Sig, onDisk);
    CHECK(r.status == ParseStatus::Ok && r.corrupt == 0u && onDisk.size() == 200u);
  };

  std::vector<Entry> withFlat, without;
  session(tempDir(), true, withFlat);
  session(tempDir(), false, without);
  CHECK(withFlat.size() == without.size());
  for (const Entry& e : withFlat) {
    bool found = false;
    for (const Entry& f : without)
      found = found || sameIdentity(e, f);
    CHECK(found);
  }
}

static void testFailedAndCorrupt() {
  const std::string dir = tempDir();
  const MtlStateCacheConfig cfg = configFor(dir, 1u);

  {
    Workload w(4u, 20u, 100u, 2u);
    recordTo(dir, w);
  }

  // Pipelines whose key starts with 3 no longer build: they are dropped.
  uint32_t kept = 0u;
  {
    Workload w(4u, 20u, 100u, 2u);
    uint32_t failing = 0u;
    for (const auto& d : w.draws)
      failing += d.state[0] == 3u;
    CHECK(failing > 0u);

    FakeBackend be;
    be.failKeyByte = 3u;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    w.announceAll(sc.ptr());
    waitLoaded(sc.ptr());
    CHECK(sc->waitPrewarmIdle(10000u));
    sc->shutdown();
    const auto s = sc->stats();
    CHECK(s.failed == failing && s.built == 100u - failing);
    CHECK(s.entries == 100u - failing);
    kept = 100u - failing;

    const std::vector<Entry> onDisk = entriesOf(cfg.file);
    CHECK(onDisk.size() == 100u - failing);
    for (const Entry& e : onDisk)
      CHECK(e.key[0] != 3u);
  }

  // A damaged entry in the file: skipped and the file is rewritten.
  {
    auto d = readFile(cfg.file);
    d[HeaderSize + 5u * EntrySize + 200u] ^= 0x10u;
    writeFile(cfg.file, d);

    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    waitLoaded(sc.ptr());
    sc->shutdown();

    std::vector<Entry> onDisk;
    auto d2 = readFile(cfg.file);
    ParseResult r = parse(d2.data(), d2.size(), Sig, onDisk);
    CHECK(r.status == ParseStatus::Ok && r.corrupt == 0u);
    CHECK(onDisk.size() == kept - 1u && sc->stats().entries == kept - 1u);
  }

  // Garbage file: replaced by a valid (empty) one.
  {
    writeFile(cfg.file, std::vector<uint8_t>(1000u, uint8_t(0x7fu)));
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    waitLoaded(sc.ptr());
    sc->shutdown();
    std::vector<Entry> onDisk;
    auto d = readFile(cfg.file);
    CHECK(parse(d.data(), d.size(), Sig, onDisk).status == ParseStatus::Ok);
  }

  // A newer d9mt's file is never overwritten, even with new records.
  {
    std::vector<uint8_t> newer = serialize({ makeEntry(1u) }, Sig, 9u);
    const uint32_t v = FormatVersion + 1u;
    std::memcpy(newer.data() + 8u, &v, 4u);
    writeFile(cfg.file, newer);

    Workload w(2u, 4u, 10u, 3u);
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    waitLoaded(sc.ptr());
    w.announceAll(sc.ptr());
    w.render(sc.ptr(), be);
    sc->shutdown();
    CHECK(readFile(cfg.file) == newer);
  }

  // Key signature change: old entries dropped, file rewritten with the new one.
  {
    writeFile(cfg.file, serialize({ makeEntry(1u), makeEntry(2u) }, Sig + 7u, 4u));
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    waitLoaded(sc.ptr());
    sc->shutdown();
    std::vector<Entry> onDisk;
    auto d = readFile(cfg.file);
    ParseResult r = parse(d.data(), d.size(), Sig, onDisk);
    CHECK(r.status == ParseStatus::Ok && onDisk.empty() && r.session == 5u);
  }

  // Cap: a file with more than the default maximum (1024) loads capped and
  // is rewritten capped, keeping the most recently used entries.
  std::vector<Entry> many;
  for (uint32_t i = 0u; i < DefaultMaxEntries + 300u; i++) {
    Entry e = makeEntry(i);
    e.lastSession = 1u + i / 1000u;
    many.push_back(e);
  }
  {
    writeFile(cfg.file, serialize(many, Sig, 6u));
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, configFor(dir, 0u));
    waitLoaded(sc.ptr());
    sc->shutdown();
    CHECK(sc->stats().entries == DefaultMaxEntries);
    const std::vector<Entry> onDisk = entriesOf(cfg.file);
    CHECK(onDisk.size() == DefaultMaxEntries);
    CHECK(readFile(cfg.file).size() == HeaderSize + size_t(DefaultMaxEntries) * EntrySize);
    // Sessions: entries 0..999 last used in session 1, 1000..1323 in
    // session 2. LRU keeps all 324 of session 2 and 700 of session 1.
    uint32_t newest = 0u;
    for (const Entry& e : onDisk)
      newest += e.lastSession == 2u;
    CHECK(newest == DefaultMaxEntries + 300u - 1000u);
  }

  // A larger configured maximum (D9MT_STATE_CACHE_MAX) keeps them all.
  {
    writeFile(cfg.file, serialize(many, Sig, 6u));
    FakeBackend be;
    MtlStateCacheConfig big = configFor(dir, 0u);
    big.maxEntries = 2000u;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, big);
    waitLoaded(sc.ptr());
    sc->shutdown();
    CHECK(sc->stats().entries == DefaultMaxEntries + 300u);
  }
}

static void testConcurrency() {
  // Announce on one thread, render (record) on another, prewarm on two,
  // the urgent-queue pause toggling: TSan checks the hand-offs; the end
  // state checks nothing was lost.
  const std::string dir = tempDir();
  const MtlStateCacheConfig cfg = configFor(dir, 2u);

  {
    Workload w(16u, 200u, 1000u, 5u);
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    w.announceAll(sc.ptr());
    w.render(sc.ptr(), be);
    sc->shutdown();
    CHECK(sc->stats().entries == 1000u);
  }

  for (int round = 0; round < 3; round++) {
    Workload w(16u, 200u, 1000u, 5u);
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);

    std::atomic<bool> stop = { false };
    std::thread pauser([&] {
      std::mt19937 rng(round);
      while (!stop.load()) {
        be.urgent.store(rng() % 3u == 0u ? 1u : 0u);
        std::this_thread::sleep_for(std::chrono::microseconds(500));
      }
      be.urgent.store(0u);
    });

    std::thread announcer([&] { w.announceAll(sc.ptr()); });
    uint64_t hits = 0u;
    std::thread renderer([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(round * 20));
      w.render(sc.ptr(), be, &hits);
    });

    announcer.join();
    renderer.join();
    stop = true;
    pauser.join();

    // Shut down while the prewarm may still be working (round 2: at once).
    if (round < 2)
      sc->waitPrewarmIdle(10000u);
    sc->shutdown();

    const auto s = sc->stats();
    CHECK(s.hits + s.late + s.misses == 1000u);
    CHECK(s.ringDrops == 0u && s.failed == 0u);
    CHECK(s.built <= be.created.load());
    CHECK(s.entries == 1000u);
  }
}

struct SavedEnv {
  std::string name; bool set; std::string value;
  explicit SavedEnv(const char* n) : name(n) {
    const char* v = std::getenv(n);
    set = v != nullptr;
    value = v ? v : "";
  }
  ~SavedEnv() { set ? setenv(name.c_str(), value.c_str(), 1) : unsetenv(name.c_str()); }
};

// Location and limits from the environment (native build: HOME stands in
// for Wine's WINEHOMEDIR). Real TMPDIR/HOME are replaced by fake dirs, so
// nothing outside /tmp is looked at.
static void testResolveConfig() {
  SavedEnv e1("D9MT_STATE_CACHE"), e2("TMPDIR"), e3("HOME"), e4("D9MT_STATE_CACHE_MAX"),
           e5("D9MT_STATE_CACHE_THREADS"), e6("D9MT_STATE_CACHE_EXE"), e7("D9MT_STATE_CACHE_SEED"),
           e8("D9MT_STATE_CACHE_EAGER_PREWARM"), e9("D9MT_STATE_CACHE_SHADER_STORE"),
           e10("D9MT_STATE_CACHE_OFFLINE");
  unsetenv("D9MT_STATE_CACHE_EAGER_PREWARM");
  unsetenv("D9MT_STATE_CACHE_SHADER_STORE");
  unsetenv("D9MT_STATE_CACHE_OFFLINE");

  const std::string root = tempDir();
  const std::string home = root + "/home", tmpT = root + "/var/folders/ab/cdef/T";
  std::string cmd = "mkdir -p '" + home + "' '" + tmpT + "'";
  CHECK(!std::system(cmd.c_str()));
  setenv("D9MT_STATE_CACHE_EXE", "swtor.exe", 1);
  setenv("TMPDIR", (tmpT + "/").c_str(), 1);
  setenv("HOME", home.c_str(), 1);
  unsetenv("D9MT_STATE_CACHE_MAX");
  unsetenv("D9MT_STATE_CACHE_THREADS");

  auto resolve = [] (MtlStateCacheConfig& c, std::string& reason) {
    c = MtlStateCacheConfig();
    reason.clear();
    return MtlStateCache::resolveConfig(c, reason);
  };
  MtlStateCacheConfig c;
  std::string reason;

  // Neither TMPDIR's sibling C/d9mt nor ~/Library/Caches exists: off, with a reason.
  unsetenv("D9MT_STATE_CACHE");
  CHECK(!resolve(c, reason) && reason.find("set D9MT_STATE_CACHE") != std::string::npos);

  // ~/Library/Caches exists: the fallback.
  cmd = "mkdir -p '" + home + "/Library/Caches'";
  CHECK(!std::system(cmd.c_str()));
  CHECK(resolve(c, reason) && c.file == home + "/Library/Caches/d9mt/state/swtor.exe.d9mtstate");

  // The user cache dir next to the AIR cache wins over ~/Library/Caches.
  const std::string cDir = root + "/var/folders/ab/cdef/C";
  cmd = "mkdir -p '" + cDir + "/d9mt'";
  CHECK(!std::system(cmd.c_str()));
  CHECK(resolve(c, reason) && c.file == cDir + "/d9mt/state/swtor.exe.d9mtstate");

  // The explicit variable wins over both: a directory, or a file.
  setenv("D9MT_STATE_CACHE", (root + "//explicit/").c_str(), 1);
  CHECK(resolve(c, reason) && c.file == root + "/explicit/swtor.exe.d9mtstate");
  setenv("D9MT_STATE_CACHE", (root + "/x/my.d9mtstate").c_str(), 1);
  CHECK(resolve(c, reason) && c.file == root + "/x/my.d9mtstate");

  // =0 turns it off whatever else exists; an empty value counts as unset.
  setenv("D9MT_STATE_CACHE", "0", 1);
  CHECK(!resolve(c, reason) && reason.find("D9MT_STATE_CACHE=0") != std::string::npos);
  setenv("D9MT_STATE_CACHE", "", 1);
  CHECK(resolve(c, reason) && c.file == cDir + "/d9mt/state/swtor.exe.d9mtstate");

  // A HOME that isn't a usable absolute path doesn't count.
  unsetenv("D9MT_STATE_CACHE");
  setenv("TMPDIR", "/nonexistent/T/", 1);
  setenv("HOME", "relative/home", 1);
  CHECK(!resolve(c, reason));
  setenv("HOME", home.c_str(), 1);
  CHECK(resolve(c, reason) && c.file == home + "/Library/Caches/d9mt/state/swtor.exe.d9mtstate");

  // The entry cap: default 1024, D9MT_STATE_CACHE_MAX within [64, 16384].
  CHECK(c.maxEntries == DefaultMaxEntries && DefaultMaxEntries == 1024u);
  setenv("D9MT_STATE_CACHE_MAX", "3000", 1);
  CHECK(resolve(c, reason) && c.maxEntries == 3000u);
  setenv("D9MT_STATE_CACHE_MAX", "10", 1);
  CHECK(resolve(c, reason) && c.maxEntries == MinMaxEntries);
  setenv("D9MT_STATE_CACHE_MAX", "999999", 1);
  CHECK(resolve(c, reason) && c.maxEntries == MaxMaxEntries);
  setenv("D9MT_STATE_CACHE_MAX", "junk", 1);
  CHECK(resolve(c, reason) && c.maxEntries == DefaultMaxEntries);

  setenv("D9MT_STATE_CACHE_THREADS", "9", 1);
  CHECK(resolve(c, reason) && c.threads == 4u);
  setenv("D9MT_STATE_CACHE_THREADS", "0", 1);
  CHECK(resolve(c, reason) && c.threads == 0u);
  setenv("D9MT_STATE_CACHE_THREADS", "junk", 1);
  CHECK(resolve(c, reason) && c.threads == 2u);       // not a number: the default
  setenv("D9MT_STATE_CACHE_THREADS", "1x", 1);
  CHECK(resolve(c, reason) && c.threads == 2u);
  unsetenv("D9MT_STATE_CACHE_THREADS");

  // The seed: none by default, an absolute Unix or Windows path; anything else is ignored.
  unsetenv("D9MT_STATE_CACHE_SEED");
  CHECK(resolve(c, reason) && c.seedFile.empty() && c.cpus);
  setenv("D9MT_STATE_CACHE_SEED", "", 1);
  CHECK(resolve(c, reason) && c.seedFile.empty());
  setenv("D9MT_STATE_CACHE_SEED", "relative.d9mtstate", 1);
  CHECK(resolve(c, reason) && c.seedFile.empty());
  setenv("D9MT_STATE_CACHE_SEED", (root + "//seed.d9mtstate").c_str(), 1);
  CHECK(resolve(c, reason) && c.seedFile == root + "/seed.d9mtstate" && c.seedDisplayPath == c.seedFile);
  setenv("D9MT_STATE_CACHE_SEED", "Z:\\seed.d9mtstate", 1);
  CHECK(resolve(c, reason) && c.seedFile == "Z:\\seed.d9mtstate");
  unsetenv("D9MT_STATE_CACHE_SEED");

  // The eager prewarm: only exactly 1.
  CHECK(!c.eagerPrewarm);
  setenv("D9MT_STATE_CACHE_EAGER_PREWARM", "1", 1);
  CHECK(resolve(c, reason) && c.eagerPrewarm);
  setenv("D9MT_STATE_CACHE_EAGER_PREWARM", "0", 1);
  CHECK(resolve(c, reason) && !c.eagerPrewarm);
  unsetenv("D9MT_STATE_CACHE_EAGER_PREWARM");

  // The shader store: only exactly 1.
  CHECK(!c.shaderStore);
  setenv("D9MT_STATE_CACHE_SHADER_STORE", "1", 1);
  CHECK(resolve(c, reason) && c.shaderStore);
  setenv("D9MT_STATE_CACHE_SHADER_STORE", "0", 1);
  CHECK(resolve(c, reason) && !c.shaderStore);
  unsetenv("D9MT_STATE_CACHE_SHADER_STORE");

  // The offline prewarm's threads and Metal compilers, at most 4 threads to a compiler.
  struct Pool { uint32_t cpus, threads, compilers; };
  for (const Pool& p : { Pool { 0u, 4u, 1u }, Pool { 4u, 4u, 1u }, Pool { 8u, 8u, 2u }, Pool { 10u, 10u, 3u },
                         Pool { 14u, 14u, 4u }, Pool { 16u, 16u, 4u }, Pool { 18u, 16u, 4u }, Pool { 32u, 16u, 4u } })
    CHECK(offlinePrewarmThreads(p.cpus) == p.threads && offlineCompilers(p.threads) == p.compilers);

  // Offline prewarm: only exactly 1. It builds with all of its threads, whatever else is set.
  CHECK(!c.offline);
  setenv("D9MT_STATE_CACHE_OFFLINE", "1", 1);
  setenv("D9MT_STATE_CACHE_THREADS", "0", 1);
  setenv("D9MT_STATE_CACHE_SHADER_STORE", "1", 1);
  CHECK(resolve(c, reason) && c.offline && c.eagerPrewarm && !c.shaderStore);
  CHECK(c.threads == offlinePrewarmThreads(c.cpus));
  setenv("D9MT_STATE_CACHE_OFFLINE", "0", 1);
  CHECK(resolve(c, reason) && !c.offline && c.threads == 0u && c.shaderStore);
  unsetenv("D9MT_STATE_CACHE_OFFLINE");
  unsetenv("D9MT_STATE_CACHE_THREADS");
  unsetenv("D9MT_STATE_CACHE_SHADER_STORE");

  // A relative D9MT_STATE_CACHE is ignored (logged): the default location.
  setenv("D9MT_STATE_CACHE", "relative/dir", 1);
  CHECK(resolve(c, reason) && c.file == home + "/Library/Caches/d9mt/state/swtor.exe.d9mtstate");
  setenv("D9MT_STATE_CACHE", "..\\up", 1);
  CHECK(resolve(c, reason) && c.file == home + "/Library/Caches/d9mt/state/swtor.exe.d9mtstate");
  // Windows absolute paths are taken as they are.
  setenv("D9MT_STATE_CACHE", "C:\\cache", 1);
  CHECK(resolve(c, reason) && c.file == "C:\\cache\\swtor.exe.d9mtstate");
  setenv("D9MT_STATE_CACHE", "\\\\server\\share\\x.d9mtstate", 1);
  CHECK(resolve(c, reason) && c.file == "\\\\server\\share\\x.d9mtstate");
  unsetenv("D9MT_STATE_CACHE");
}

// The key validator (backend/mtl_pso_key.h): a key shaped like resolvePso()'s
// passes; each forged variant (one invalid field) is rejected. These are the
// descriptors Metal terminates the process on, or reads past arrays with.
static backend::RenderPsoKey drawShapedKey() {
  backend::RenderPsoKey k = {};
  k.attrs[0] = { 30u /* Float3 */, 0u, 3u, 0u };
  k.attrs[1] = { 9u /* UChar4Normalized */, 12u, 3u, 0u };
  k.attrs[2] = { 31u /* Float4 */, 0u, 19u, 0u };   // the null stream
  k.attrCount = 3u;
  k.layouts[0] = { 16u, 1u, 3u };
  k.layouts[1] = { 16u, 1u, 19u };
  k.layoutCount = 2u;
  k.colors[0].pixelFormat  = uint32_t(MtlFormat::BGRA8Unorm);
  k.colors[0].blendEnabled = 1u;
  k.colors[0].rgbSrcFactor = 4u;
  k.colors[0].rgbDstFactor = 5u;
  k.colorCount = 1u;
  k.sampleCount = 1u;
  k.topologyClass = 0u;   // always 0 since kPsoKeyMappingVersion 4
  return k;
}

static void testTimingLine() {
  constexpr uint64_t T0 = 5000000000ull, ms = 1000000u;
  MissTiming t;
  t.id = 0xabcu;
  t.fields = Attributes | Strides;
  t.shaderReadyNs = T0 - 2u * ms;   // before the cache
  t.registeredNs = T0 + 10u * ms;
  t.queuedNs = T0 + 10u * ms + 1500u;
  t.demandNs = T0 + 9u * ms;
  t.doneNs = T0 + 25u * ms;
  t.buildNs = 12u * ms;
  t.waitNs = 14u * ms + 250000u;
  t.state = "ok";
  CHECK(missTimingLine(t, T0) == "STATECACHE timing id=0000000000000abc use=miss class=attributes+strides"
    " shaderReady=-2.000 registered=10.000 queued=10.002 demand=9.000 done=25.000 leadMs=11.000"
    " buildMs=12.000 waitMs=14.250 state=ok");
  MissTiming open;   // still building, never queued, shaders from before profiling
  open.late = true;
  open.fields = Exact;
  open.registeredNs = T0;
  open.demandNs = T0 + ms;
  CHECK(missTimingLine(open, T0) == "STATECACHE timing id=0000000000000000 use=late class=exact-existing"
    " shaderReady=n/a registered=0.000 queued=n/a demand=1.000 done=n/a leadMs=n/a buildMs=n/a waitMs=n/a state=building");
}

// The timing lines of a profiled session: one per miss and late use, once its build and the render
// thread's wait are over, none for a hit.
static void testTimings() {
  const auto cfg = configFor(tempDir(), 0u);
  FakeBackend be;
  auto vs = makeShader(MtlShaderStage::Vertex, 1u)->drawFunction(nullptr);
  vs->task->wait();
  std::vector<std::string> lines;
  std::mutex mutex;
  captureInfo = [&](const std::string& line) {
    std::lock_guard lock(mutex);
    if (!line.find("STATECACHE timing "))
      lines.push_back(line);
  };
  auto count = [&](const char* text) {
    std::lock_guard lock(mutex);
    return std::count_if(lines.begin(), lines.end(), [&](const auto& l) { return l.find(text) != std::string::npos; });
  };
  auto value = [&](size_t i, const char* name) {
    std::lock_guard lock(mutex);
    const size_t at = lines[i].find(std::string(" ") + name + "=");
    return at == std::string::npos ? NAN : std::strtod(lines[i].c_str() + at + std::strlen(name) + 2u, nullptr);
  };

  auto key = drawShapedKey();
  Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
  auto record = [&](Rc<FakePso>& pso, MtlPsoUse use) {
    sc->record(key.stateBytes(), vs.ptr(), nullptr, pso.ptr(), use, compile_stats::nowNs());
  };
  std::atomic<bool> gate = { false }, started = { false };
  Rc<FakePso> slow = new FakePso(), hit = new FakePso(), late = new FakePso(), open = new FakePso();
  slow->gate = &gate;
  slow->started = &started;
  hit->wait();
  late->fail = true;

  record(slow, MtlPsoUse::Miss);
  record(hit, MtlPsoUse::Hit);
  std::thread render([&] { compile_stats::waitOnRenderThread(slow.ptr()); });
  CHECK(waitFor([&] { return started.load(); }, 5000));
  std::this_thread::sleep_for(std::chrono::milliseconds(300));   // an intake sees it unfinished
  CHECK(count("STATECACHE timing ") == 0);
  gate = true;
  render.join();
  CHECK(waitFor([&] { return count("STATECACHE timing ") == 1; }, 5000));
  CHECK(count("use=miss class=new-pair ") == 1 && count("registered=n/a queued=n/a ") == 1 && count("state=ok") == 1);
  if (!lines.empty()) {
    CHECK(value(0, "shaderReady") <= value(0, "demand") && value(0, "demand") + 300.0 <= value(0, "done"));
    CHECK(value(0, "waitMs") >= 300.0 && value(0, "buildMs") == 0.3 && value(0, "leadMs") >= 0.0);
  }

  CHECK(waitFor([&] { return sc->stats().recorded == 1u; }, 5000));
  record(late, MtlPsoUse::Late);
  late->wait();
  CHECK(waitFor([&] { return count("STATECACHE timing ") == 2; }, 5000));
  CHECK(count("use=late class=exact-existing ") == 1 && count("waitMs=0.000 state=failed") == 1);

  key.layouts[0].stride++;
  record(open, MtlPsoUse::Miss);
  sc->shutdown();
  CHECK(count("STATECACHE timing ") == 3);
  CHECK(count("use=miss class=strides ") == 1 && count("done=n/a") == 1 && count("state=building") == 1);
  captureInfo = {};
}

static void testMissClasses() {
  const auto key = drawShapedKey();
  auto entry = [](const backend::RenderPsoKey& k) {
    auto e = makeEntry(1u);
    std::memcpy(e.key, k.stateBytes(), KeyBytes);
    return e;
  };
  const auto miss = entry(key);
  auto changed = [&](auto mutate) {
    auto k = key;
    mutate(k);
    return entry(k);
  };
  auto check = [&](uint32_t fields, auto mutate) {
    CHECK(classifyMiss(miss, { changed(mutate) }).fields == fields);
  };
  check(Attributes, [](auto& k) { k.attrs[19].offset++; });
  check(Counts, [](auto& k) { k.attrCount++; });
  check(Counts, [](auto& k) { k.layoutCount++; });
  check(Strides, [](auto& k) { k.layouts[19].stride = 256; });
  check(Strides, [](auto& k) { k.dynamicStrides = 0x8001; });
  check(Steps, [](auto& k) { k.layouts[0].stepFunction++; });
  check(Steps, [](auto& k) { k.layouts[19].pad++; });
  check(Formats, [](auto& k) { k.colors[3].pixelFormat++; });
  check(Blend, [](auto& k) { k.colors[0].writeMask--; });
  check(Blend, [](auto& k) { k.colors[3].alphaBlendOp++; });
  check(Other, [](auto& k) { k.sampleCount++; });
  check(Other, [](auto& k) { k.colorCount++; });
  check(Formats | Blend, [](auto& k) { k.colors[1].pixelFormat++; k.colors[1].blendEnabled++; });

  std::vector<Entry> unrelated(5, miss);
  unrelated[0].vsOrigin++;
  unrelated[1].psOrigin++;
  unrelated[2].psLinked = 0;
  unrelated[3].vsSha[19]++;
  unrelated[4].psSha[19]++;
  CHECK(classifyMiss(miss, unrelated).fields == NewPair);
  auto same = miss;
  same.lastSession++;
  CHECK(classifyMiss(miss, {same}).fields == Exact);

  auto two = changed([](auto& k) { k.layoutCount++; k.sampleCount++; });
  auto threeBytes = changed([](auto& k) { k.attrs[1].format = 0xffffff; });
  auto stride = changed([](auto& k) { k.layouts[0].stride++; });
  auto blend = changed([](auto& k) { k.colors[0].writeMask--; });
  CHECK(classifyMiss(miss, {two, threeBytes}).fields == Attributes);
  CHECK(classifyMiss(miss, {threeBytes, stride}).fields == Strides);
  CHECK(classifyMiss(miss, {stride, blend}).fields == Blend);
  CHECK(classifyMiss(miss, {blend, stride}).fields == Blend);
  CHECK(classifyMiss(miss, {stride, same}).fields == Exact);
}

static void testMissProfile() {
  SavedEnv profile("D9MT_PROFILE");
  const auto cfg = configFor(tempDir(), 0u);
  FakeBackend be;
  auto vs = makeShader(MtlShaderStage::Vertex, 1u)->drawFunction(nullptr);
  auto other = makeShader(MtlShaderStage::Vertex, 2u)->drawFunction(nullptr);
  Rc<FakePso> done = new FakePso(), failed = new FakePso(), delayed = new FakePso();
  done->wait();
  failed->fail = true;
  failed->wait();
  auto key = drawShapedKey();
  std::vector<std::string> lines;
  std::atomic<bool> holdLoad = false;
  captureInfo = [&](const std::string& line) {
    if (!line.find("STATECACHE load "))
      while (holdLoad.load())
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (!line.find("STATECACHE miss ") || !line.find("STATECACHE class ") || !line.find("STATECACHE summary "))
      lines.push_back(line);
  };
  auto count = [&](const char* text) {
    return std::count_if(lines.begin(), lines.end(), [&](const auto& line) {
      return line.find(text) != std::string::npos;
    });
  };

  unsetenv("D9MT_PROFILE");
  Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
  sc->record(key.stateBytes(), vs.ptr(), nullptr, done.ptr(), MtlPsoUse::Miss);
  sc->shutdown();
  CHECK(lines.empty());

  for (const char* off : { "0", "" }) {
    setenv("D9MT_PROFILE", off, 1);
    sc = new MtlStateCache(&be, cfg);
    sc->record(key.stateBytes(), vs.ptr(), nullptr, done.ptr(), MtlPsoUse::Miss);
    sc->shutdown();
    CHECK(lines.empty());
  }

  setenv("D9MT_PROFILE", "1", 1);
  sc = new MtlStateCache(&be, cfg);
  sc->record(key.stateBytes(), vs.ptr(), nullptr, done.ptr(), MtlPsoUse::Late);
  sc->record(key.stateBytes(), vs.ptr(), nullptr, done.ptr(), MtlPsoUse::Hit);
  sc->record(key.stateBytes(), nullptr, nullptr, done.ptr(), MtlPsoUse::Miss);
  sc->record(key.stateBytes(), vs.ptr(), nullptr, done.ptr(), MtlPsoUse::Miss);
  key.colors[0].writeMask--;
  sc->record(key.stateBytes(), vs.ptr(), nullptr, failed.ptr(), MtlPsoUse::Miss);
  sc->record(key.stateBytes(), vs.ptr(), nullptr, delayed.ptr(), MtlPsoUse::Miss);
  sc->record(key.stateBytes(), other.ptr(), nullptr, done.ptr(), MtlPsoUse::Miss);
  CHECK(waitFor([&] { return sc->stats().recorded == 1u; }, 5000));
  delayed->wait();
  CHECK(waitFor([&] { return sc->stats().recorded == 2u; }, 5000));
  Rc<FakePso> pending = new FakePso();
  sc->record(key.stateBytes(), vs.ptr(), nullptr, pending.ptr(), MtlPsoUse::Miss);
  sc->shutdown();
  sc->shutdown();
  CHECK(sc->stats().misses == 5u && count("STATECACHE miss ") == 5);
  CHECK(count("class=exact-existing source=loaded") == 1);
  CHECK(count("class=blend source=loaded") == 2);
  CHECK(count("class=new-pair source=none") == 1);
  CHECK(count("class=exact-existing source=session") == 1);
  CHECK(count("STATECACHE class exact-existing=2") == 1);
  CHECK(count("STATECACHE class blend=2") == 1);
  CHECK(count("STATECACHE class new-pair=1") == 1);
  CHECK(count("summary misses=5 classified=5 loaded=3 session=1 ringDrops=0 ring-drop=0 incomplete=0 (final)") == 1);

  lines.clear();
  holdLoad = true;
  sc = new MtlStateCache(&be, cfg);
  for (int i = 0; i < 1025; i++)
    sc->record(key.stateBytes(), vs.ptr(), nullptr, done.ptr(), MtlPsoUse::Miss);
  sc->record(key.stateBytes(), vs.ptr(), nullptr, done.ptr(), MtlPsoUse::Late);
  holdLoad = false;
  sc->shutdown();
  CHECK(count("STATECACHE miss ") == 1025);
  CHECK(count("class=ring-drop") == 1);
  CHECK(count("ringDrops=2 ring-drop=1 incomplete=1 (final)") == 1);
  captureInfo = {};
}

// #60: a bound stride of 0 and a divisor of 0 or above 254 are constant; per vertex is 1;
// per instance is the divisor + 1, so the values before #60 (1, and 2 at divisor 1) stay.
static void testStepFunction() {
  using backend::psoStepFunction;
  CHECK(psoStepFunction(0u, false, 0u) == 0u);     // D3D9 stride 0, an unbound stream
  CHECK(psoStepFunction(0u, true, 0u) == 0u);      // the null stream
  CHECK(psoStepFunction(0u, true, 3u) == 0u);      // stride 0 wins over the divisor
  CHECK(psoStepFunction(24u, false, 0u) == 1u);
  CHECK(psoStepFunction(24u, false, 7u) == 1u);    // a divisor without instance data
  CHECK(psoStepFunction(16u, true, 1u) == 2u);
  CHECK(psoStepFunction(16u, true, 2u) == 3u);
  CHECK(psoStepFunction(16u, true, 254u) == 255u);
  CHECK(psoStepFunction(16u, true, 255u) == 0u);
  CHECK(psoStepFunction(16u, true, 0x7fffffu) == 0u);
  CHECK(psoStepFunction(16u, true, 0u) == 0u);
}

static void testKeyValidator() {
  using backend::RenderPsoKey;
  const char* why = nullptr;

  RenderPsoKey ok = drawShapedKey();
  CHECK(backend::psoStateValid(ok.stateBytes(), &why));

  // Also valid: an empty slot inside the count, garbage past the counts,
  // MSAA, blending on 16- and 32-bit float targets, 4 targets.
  RenderPsoKey v = ok;
  v.colors[1] = { };
  v.colors[1].pixelFormat = 0u;
  v.colors[2].pixelFormat = uint32_t(MtlFormat::RGBA16Float);
  v.colors[2].blendEnabled = 1u;
  v.colors[3].pixelFormat = uint32_t(MtlFormat::R32Uint);
  v.colorCount = 4u;
  v.colors[0].pixelFormat = uint32_t(MtlFormat::RGBA32Float);   // blending on 32-bit float: fine
  v.attrs[10].format = 9999u;
  v.layouts[15].stride = 0u;
  v.sampleCount = 4u;
  CHECK(backend::psoStateValid(v.stateBytes(), &why));
  // Every step function byte (#60): constant, per vertex, per instance at rates 1..254.
  for (uint32_t step : { 0u, 1u, 2u, 3u, 255u }) {
    RenderPsoKey b = ok;
    b.layouts[0].stepFunction = uint8_t(step);
    CHECK(backend::psoStateValid(b.stateBytes(), &why));
  }
  // A dynamic stride (dynamicVertexStride): none in the layout, per vertex.
  {
    RenderPsoKey b = ok;
    b.dynamicStrides = 1u;
    b.layouts[0].stride = 0u;
    CHECK(backend::psoStateValid(b.stateBytes(), &why));
  }
  for (MtlFormat f : { MtlFormat::R32Float, MtlFormat::RG32Float, MtlFormat::RGBA32Float }) {
    RenderPsoKey b = ok;
    b.colors[0].pixelFormat = uint32_t(f);
    CHECK(backend::psoStateValid(b.stateBytes(), &why));
  }

  struct Case { const char* name; const char* why; void (*mutate)(RenderPsoKey&); };
  const Case cases[] = {
    { "attrCount 21",          "count", [] (RenderPsoKey& k) { k.attrCount = 21u; } },
    { "layoutCount 21",        "count", [] (RenderPsoKey& k) { k.layoutCount = 21u; } },
    { "colorCount 5",          "count", [] (RenderPsoKey& k) { k.colorCount = 5u; } },
    { "zero stride",           "layout stride", [] (RenderPsoKey& k) { k.layouts[0].stride = 0u; } },
    { "buffer index 2",        "layout buffer index", [] (RenderPsoKey& k) { k.layouts[0].pad = 2u; k.attrs[0].bufferIndex = 2u; k.attrs[1].bufferIndex = 2u; } },
    { "buffer index 20",       "layout buffer index", [] (RenderPsoKey& k) { k.layouts[1].pad = 20u; k.attrs[2].bufferIndex = 20u; } },
    { "layout twice",          "layout buffer index twice", [] (RenderPsoKey& k) { k.layouts[1].pad = 3u; } },
    { "vertex format 0",       "vertex format", [] (RenderPsoKey& k) { k.attrs[0].format = 0u; } },
    { "vertex format UChar2",  "vertex format", [] (RenderPsoKey& k) { k.attrs[0].format = 1u; } },
    { "vertex format 999",     "vertex format", [] (RenderPsoKey& k) { k.attrs[1].format = 999u; } },
    { "buffer without layout", "attribute buffer without layout", [] (RenderPsoKey& k) { k.attrs[1].bufferIndex = 5u; } },
    { "pixel format 999",      "pixel format", [] (RenderPsoKey& k) { k.colors[0].pixelFormat = 999u; } },
    { "pixel format depth",    "pixel format", [] (RenderPsoKey& k) { k.colors[0].pixelFormat = uint32_t(MtlFormat::Depth32Float); } },
    { "pixel format BC1",      "pixel format", [] (RenderPsoKey& k) { k.colors[0].pixelFormat = uint32_t(MtlFormat::BC1_RGBA); } },
    { "pixel format vtx-only", "pixel format", [] (RenderPsoKey& k) { k.colors[0].pixelFormat = uint32_t(MtlFormat::RGB32Float); } },
    { "blend on R32Uint",      "blending on a non-blendable format", [] (RenderPsoKey& k) { k.colors[0].pixelFormat = uint32_t(MtlFormat::R32Uint); } },
    { "blend on R8Uint",       "blending on a non-blendable format", [] (RenderPsoKey& k) { k.colors[0].pixelFormat = uint32_t(MtlFormat::R8Uint); } },
    { "blend on R16Uint",      "blending on a non-blendable format", [] (RenderPsoKey& k) { k.colors[0].pixelFormat = uint32_t(MtlFormat::R16Uint); } },
    { "blend on empty slot",   "blending on a non-blendable format", [] (RenderPsoKey& k) { k.colors[0].pixelFormat = 0u; } },
    { "blendEnabled 2",        "blend enable or write mask", [] (RenderPsoKey& k) { k.colors[0].blendEnabled = 2u; } },
    { "write mask 0x1f",       "blend enable or write mask", [] (RenderPsoKey& k) { k.colors[0].writeMask = 0x1fu; } },
    { "blend factor 19",       "blend factor or operation", [] (RenderPsoKey& k) { k.colors[0].alphaDstFactor = 19u; } },
    { "blend op 5",            "blend factor or operation", [] (RenderPsoKey& k) { k.colors[0].rgbBlendOp = 5u; } },
    { "sample count 0",        "sample count", [] (RenderPsoKey& k) { k.sampleCount = 0u; } },
    { "sample count 3",        "sample count", [] (RenderPsoKey& k) { k.sampleCount = 3u; } },
    { "sample count 16",       "sample count", [] (RenderPsoKey& k) { k.sampleCount = 16u; } },
    { "topology 3",            "topology or alpha to coverage", [] (RenderPsoKey& k) { k.topologyClass = 3u; } },
    { "dynamic, with stride",  "dynamic stride", [] (RenderPsoKey& k) { k.dynamicStrides = 1u; } },
    { "dynamic, constant",     "dynamic stride", [] (RenderPsoKey& k) { k.dynamicStrides = 1u; k.layouts[0].stride = 0u; k.layouts[0].stepFunction = 0u; } },
    { "dynamic, instanced",    "dynamic stride", [] (RenderPsoKey& k) { k.dynamicStrides = 1u; k.layouts[0].stride = 0u; k.layouts[0].stepFunction = 2u; } },
    { "dynamic, no layout",    "dynamic stride", [] (RenderPsoKey& k) { k.dynamicStrides = 1u << 9; } },
    { "alpha to coverage 2",   "topology or alpha to coverage", [] (RenderPsoKey& k) { k.alphaToCoverage = 2u; } },
    { "depth format",          "depth/stencil format", [] (RenderPsoKey& k) { k.depthFormat = uint32_t(MtlFormat::Depth32Float); } },
    { "stencil format",        "depth/stencil format", [] (RenderPsoKey& k) { k.stencilFormat = uint32_t(MtlFormat::Stencil8); } },
  };

  for (const Case& c : cases) {
    RenderPsoKey k = ok;
    c.mutate(k);
    why = nullptr;
    const bool valid = backend::psoStateValid(k.stateBytes(), &why);
    const bool ok = !valid && why && !std::strcmp(why, c.why);
    if (!ok)
      std::fprintf(stderr, "validator: %s: %s, want '%s'\n", c.name, valid ? "accepted" : why ? why : "no reason", c.why);
    CHECK(ok);
  }
}

// Entries the backend rejects are dropped at load, never prewarmed, and the
// file is rewritten without them.
static void testLoadValidation() {
  const std::string dir = tempDir();
  const MtlStateCacheConfig cfg = configFor(dir, 2u);
  uint32_t forged = 0u;

  {
    Workload w(4u, 20u, 100u, 9u);
    for (uint32_t i = 0u; i < w.draws.size(); i += 7u) {
      w.draws[i].state[0] = 0xeeu;
      forged++;
    }
    CHECK(recordTo(dir, w).size() == 100u);   // the draw path doesn't validate: all recorded
  }

  {
    Workload w(4u, 20u, 100u, 9u);
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    w.announceAll(sc.ptr());
    waitLoaded(sc.ptr());
    CHECK(sc->waitPrewarmIdle(10000u));
    sc->shutdown();
    const auto s = sc->stats();
    CHECK(s.invalid == forged && s.built == 100u - forged && s.entries == 100u - forged);

    const std::vector<Entry> onDisk = entriesOf(cfg.file);
    CHECK(onDisk.size() == 100u - forged);
    for (const Entry& e : onDisk)
      CHECK(e.key[0] != 0xeeu);
  }
}

static bool exists(const std::string& path) {
  return access(path.c_str(), F_OK) == 0;
}

// The crash-loop guard: <file>.prewarm exists while prewarm builds run, is
// gone after the queue drains and after a clean shutdown, and if found at
// load (the last session died during the prewarm) the file is dropped and
// nothing is prewarmed.
static void testCrashGuard() {
  const std::string dir = tempDir();
  const MtlStateCacheConfig cfg = configFor(dir, 1u);
  const std::string marker = cfg.file + ".prewarm";

  {
    Workload w(4u, 20u, 60u, 11u);
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    waitLoaded(sc.ptr());
    w.announceAll(sc.ptr());
    w.render(sc.ptr(), be);
    sc->shutdown();
    CHECK(!exists(marker));   // no prewarm ran: no marker ever
  }

  // A session whose first prewarm build blocks: the marker is on disk
  // during the build (seen from inside it), gone once the queue drains.
  {
    Workload w(4u, 20u, 60u, 11u);
    std::atomic<bool> gate = { false }, started = { false };
    FakeBackend be;
    be.gate = &gate;
    be.started = &started;
    be.watchFile = marker;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    w.announceAll(sc.ptr());
    waitLoaded(sc.ptr());
    CHECK(waitFor([&] { return started.load(); }, 5000) && exists(marker));
    gate = true;
    CHECK(sc->waitPrewarmIdle(10000u));
    CHECK(waitFor([&] { return !exists(marker); }, 1000));
    CHECK(be.lastPrewarm != nullptr && be.lastPrewarm->sawFile.load());
    CHECK(sc->stats().built == 60u);
    sc->shutdown();
  }

  // Shut down while the prewarm is busy (queue not drained): a clean
  // shutdown removes the marker too.
  {
    Workload w(4u, 20u, 60u, 11u);
    std::atomic<bool> gate = { false }, started = { false };
    FakeBackend be;
    be.gate = &gate;
    be.started = &started;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    w.announceAll(sc.ptr());
    waitLoaded(sc.ptr());
    waitFor([&] { return started.load(); }, 5000);
    CHECK(exists(marker));
    std::thread releaser([&gate] {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      gate = true;
    });
    sc->shutdown();
    releaser.join();
    CHECK(!exists(marker) && sc->stats().built < 60u);
  }

  // While a job runs, the marker names it.
  {
    Workload w(4u, 20u, 60u, 11u);
    std::atomic<bool> gate = { false }, started = { false };
    FakeBackend be;
    be.gate = &gate;
    be.started = &started;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    w.announceAll(sc.ptr());
    waitLoaded(sc.ptr());
    waitFor([&] { return started.load(); }, 5000);
    const auto m = readFile(marker);
    const std::string text(m.begin(), m.end());
    uint32_t named = 0u;
    for (const Entry& e : entriesOf(cfg.file)) {
      char hex[20];
      std::snprintf(hex, sizeof(hex), "%016llx", (unsigned long long)identityHash(e));
      named += text.find(hex) != std::string::npos;
    }
    CHECK(!text.compare(0u, 23u, "d9mt-prewarm 1\ntrips 0\n") && named == 1u);   // 1 thread: 1 job
    gate = true;
    CHECK(sc->waitPrewarmIdle(10000u));
    sc->shutdown();
    CHECK(!exists(marker));
  }

  // The last session ended during the prewarm (crash, kill, or an exit that
  // never released the device): only the two entries that were in flight
  // are dropped; the rest is kept and prewarmed.
  {
    const std::vector<Entry> before = entriesOf(cfg.file);
    CHECK(before.size() == 60u);
    writeFile(marker, markerText(0u, { before[7], before[31] }));

    Workload w(4u, 20u, 60u, 11u);
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    w.announceAll(sc.ptr());
    waitLoaded(sc.ptr());
    CHECK(sc->waitPrewarmIdle(10000u));
    auto s = sc->stats();
    CHECK(s.guardTripped && s.suspects == 2u && s.trips == 1u && !s.prewarmOff);
    CHECK(s.built == 58u && s.entries == 58u);
    CHECK(waitFor([&] { return !exists(marker); }, 1000));

    // A draw that needs them again records them again: nothing is lost
    // for good.
    w.render(sc.ptr(), be);
    sc->shutdown();
    s = sc->stats();
    CHECK(s.recorded == 2u && s.entries == 60u && entriesOf(cfg.file).size() == 60u);
  }

  // Unreadable marker: a trip without suspects; nothing is dropped.
  {
    writeFile(marker, std::vector<uint8_t>(4u, uint8_t('x')));
    Workload w(4u, 20u, 60u, 11u);
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    w.announceAll(sc.ptr());
    waitLoaded(sc.ptr());
    CHECK(sc->waitPrewarmIdle(10000u));
    sc->shutdown();
    const auto s = sc->stats();
    CHECK(s.guardTripped && s.suspects == 0u && s.built == 60u && s.entries == 60u);
  }

  // Three sessions in a row ended during the prewarm: this one runs
  // without prewarm (so it can't trip) and keeps the file; the next one
  // (no marker left) prewarms again with the count still at 3, and its
  // drained queue resets the count.
  {
    writeFile(marker, markerText(2u, { }));
    Workload w(4u, 20u, 60u, 11u);
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    w.announceAll(sc.ptr());
    waitLoaded(sc.ptr());
    CHECK(sc->waitPrewarmIdle(5000u));
    const auto s = sc->stats();
    CHECK(s.guardTripped && s.trips == 3u && s.prewarmOff && s.built == 0u && s.entries == 60u);
    CHECK(!exists(marker));
    w.render(sc.ptr(), be);
    sc->shutdown();
    CHECK(entriesOf(cfg.file).size() == 60u);
  }
  {
    Workload w(4u, 20u, 60u, 11u);
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    w.announceAll(sc.ptr());
    waitLoaded(sc.ptr());
    CHECK(sc->waitPrewarmIdle(10000u));
    sc->shutdown();
    const auto s = sc->stats();
    CHECK(!s.guardTripped && s.trips == 3u && s.built == 60u);
    CHECK(!exists(cfg.file + ".trips"));
  }

  // A trip counter carries over while sessions keep ending mid-prewarm:
  // a marker written by a session that had tripped once says "trips 1".
  {
    writeFile(marker, markerText(0u, { }));
    Workload w(4u, 20u, 60u, 11u);
    std::atomic<bool> gate = { false }, started = { false };
    FakeBackend be;
    be.gate = &gate;
    be.started = &started;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    w.announceAll(sc.ptr());
    waitLoaded(sc.ptr());
    waitFor([&] { return started.load(); }, 5000);
    const auto m = readFile(marker);
    CHECK(std::string(m.begin(), m.end()).find("trips 1\n") != std::string::npos);
    gate = true;
    CHECK(sc->waitPrewarmIdle(10000u));
    sc->shutdown();
  }

  // Two processes on one file: B takes A's marker as a trip and removes
  // it; A's next job writes it again, so A's builds stay guarded.
  {
    Workload wa(4u, 20u, 60u, 11u), wb(4u, 20u, 60u, 11u);
    std::atomic<bool> gate = { false }, started = { false };
    FakeBackend beA, beB;
    beA.gate = &gate;
    beA.started = &started;
    beA.watchFile = marker;
    Rc<MtlStateCache> a = new MtlStateCache(&beA, cfg);
    wa.announceAll(a.ptr());
    waitLoaded(a.ptr());
    waitFor([&] { return started.load(); }, 5000);
    CHECK(exists(marker));

    Rc<MtlStateCache> b = new MtlStateCache(&beB, configFor(dir, 0u));
    waitLoaded(b.ptr());
    CHECK(b->stats().guardTripped && b->stats().suspects == 1u && !exists(marker));

    gate = true;   // A goes on: its next jobs write the marker again
    CHECK(a->waitPrewarmIdle(10000u));
    CHECK(beA.lastPrewarm != nullptr && beA.lastPrewarm->sawFile.load());
    a->shutdown();
    b->shutdown();
  }
}

// A crash the in-flight list doesn't catch (another thread, a torn marker)
// that happens in every session with a prewarm: the trip count survives
// the session without prewarm, and at 6 the file is dropped; after that
// things are normal again. Also: a drain resets the count, and a crash in
// the marker-write window leaves the old marker intact.
static void testCrashChain() {
  const std::string dir = tempDir();
  const MtlStateCacheConfig cfg = configFor(dir, 1u);
  const std::string marker = cfg.file + ".prewarm", trips = cfg.file + ".trips";

  { Workload w(4u, 20u, 60u, 21u);
    recordTo(dir, w);
  }

  // One session: its prewarm "crashes" (blocked, then the process goes
  // without a drain: a clean shutdown here, then the marker it would have
  // left is planted). Returns the stats as loaded.
  auto crashingSession = [&] (bool expectPrewarm) {
    Workload w(4u, 20u, 60u, 21u);
    std::atomic<bool> gate = { false }, started = { false };
    FakeBackend be;
    be.gate = &gate;
    be.started = &started;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    w.announceAll(sc.ptr());
    waitLoaded(sc.ptr());
    if (expectPrewarm) {
      CHECK(waitFor([&] { return started.load(); }, 5000));
    }
    const auto s = sc->stats();
    std::thread releaser([&gate] {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      gate = true;
    });
    sc->shutdown();
    releaser.join();
    if (expectPrewarm)
      writeFile(marker, markerText(0u, { }));   // the crash left its marker
    return s;
  };

  writeFile(marker, markerText(0u, { }));   // session 0 crashed during its prewarm
  auto s = crashingSession(true);           // 1
  CHECK(s.guardTripped && s.trips == 1u && !s.prewarmOff && s.entries == 60u);
  s = crashingSession(true);                // 2
  CHECK(s.trips == 2u && !s.prewarmOff);
  s = crashingSession(false);               // 3: no prewarm, so no crash, no marker left
  CHECK(s.trips == 3u && s.prewarmOff && s.entries == 60u && !exists(marker) && exists(trips));
  s = crashingSession(true);                // count kept across the skip session
  CHECK(!s.guardTripped && s.trips == 3u && !s.prewarmOff && s.entries == 60u);
  s = crashingSession(true);                // 4
  CHECK(s.trips == 4u && !s.prewarmOff && !s.fileDropped);
  s = crashingSession(true);                // 5
  CHECK(s.trips == 5u && !s.fileDropped);

  { // 6: the file is dropped; nothing to prewarm, so nothing to trip on.
    Workload w(4u, 20u, 60u, 21u);
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    w.announceAll(sc.ptr());
    waitLoaded(sc.ptr());
    CHECK(sc->waitPrewarmIdle(5000u));
    s = sc->stats();
    CHECK(s.guardTripped && s.trips == 6u && s.fileDropped && s.entries == 0u && s.built == 0u);
    CHECK(!exists(trips) && !exists(marker));
    w.render(sc.ptr(), be);                 // records afresh
    sc->shutdown();
    CHECK(sc->stats().entries == 60u);
  }

  { // Normal again: prewarm, drain, no trips.
    Workload w(4u, 20u, 60u, 21u);
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    w.announceAll(sc.ptr());
    waitLoaded(sc.ptr());
    CHECK(sc->waitPrewarmIdle(10000u));
    sc->shutdown();
    s = sc->stats();
    CHECK(!s.guardTripped && s.trips == 0u && s.built == 60u);
  }

  { // A drained queue resets a count left by earlier sessions.
    writeFile(trips, markerText(4u, { }));
    Workload w(4u, 20u, 60u, 21u);
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    w.announceAll(sc.ptr());
    waitLoaded(sc.ptr());
    CHECK(sc->waitPrewarmIdle(10000u));
    CHECK(waitFor([&] { return !exists(trips); }, 1000));
    CHECK(sc->stats().trips == 4u);
    sc->shutdown();
  }

  { // A crash while the marker was being rewritten: the temp file is torn,
    // the marker itself is the previous, complete one.
    const std::vector<uint8_t> m = markerText(0u, { entriesOf(cfg.file)[5] });
    writeFile(marker, m);
    writeFile(marker + ".tmp-999-1", std::vector<uint8_t>(m.begin(), m.begin() + 9));

    Workload w(4u, 20u, 60u, 21u);
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    w.announceAll(sc.ptr());
    waitLoaded(sc.ptr());
    CHECK(sc->waitPrewarmIdle(10000u));
    sc->shutdown();
    s = sc->stats();
    CHECK(s.guardTripped && s.suspects == 1u && s.trips == 1u && s.built == 59u);
    unlink((marker + ".tmp-999-1").c_str());
  }

  { // The marker is replaced atomically: at no point is it empty or torn
    // while prewarm jobs keep rewriting it.
    Workload w(4u, 20u, 60u, 21u);
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, configFor(dir, 2u));
    std::atomic<bool> stop = { false };
    std::atomic<uint32_t> torn = { 0u }, seen = { 0u };
    std::thread reader([&] {
      while (!stop.load()) {
        struct stat st;
        if (!::stat(marker.c_str(), &st) && !st.st_size)
          torn++;
        auto d = readFile(marker);
        if (!d.empty()) {
          seen++;
          const std::string t(d.begin(), d.end());
          if (t.compare(0u, 15u, "d9mt-prewarm 1\n") || t.find("trips ") == std::string::npos || t.back() != '\n')
            torn++;
        }
      }
    });
    w.announceAll(sc.ptr());
    waitLoaded(sc.ptr());
    CHECK(sc->waitPrewarmIdle(10000u));
    stop = true;
    reader.join();
    sc->shutdown();
    CHECK(seen.load() && torn.load() == 0u);
  }
}

// A draw that would wait for a prewarm build in progress raises the
// building thread (counted; the priority call itself is Win32 only).
static void testBoost() {
  const std::string dir = tempDir();
  const MtlStateCacheConfig cfg = configFor(dir, 1u);

  Workload w(1u, 1u, 1u, 13u);
  recordTo(dir, w);

  std::atomic<bool> gate = { false }, started = { false };
  FakeBackend be;
  be.gate = &gate;
  be.started = &started;
  Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
  w.announceAll(sc.ptr());
  waitLoaded(sc.ptr());
  CHECK(waitFor([&] { return started.load(); }, 5000));

  std::thread renderer([&] { w.render(sc.ptr(), be); });   // Late: boosts, then waits
  waitFor([&] { return sc->stats().boosts != 0u; }, 2000);
  gate = true;
  renderer.join();
  sc->shutdown();
  const auto s = sc->stats();
  CHECK(s.boosts == 1u && s.late == 1u && s.built == 1u);

  // A boost for a PSO no prewarm thread is building does nothing.
  sc->boostPrewarm(nullptr);
  CHECK(sc->stats().boosts == 1u);
}

// A launch burst: 1024 recorded pipelines whose shaders come in any order, and a scene that needs
// 20 of them when two workers have built half. The last session used all 20, but first drew them
// late, so ordered by first use alone they wait behind pipelines no recent session drew.
static void testLaunchBurst() {
  constexpr uint32_t Count = 1024u, Recent = 400u, Needed = 20u, BuiltAtDemand = 512u;
  constexpr uint32_t LastSession = 100u;
  enum Order { Production, FirstUse, Arrival };

  // `order` is what the workers follow: the two old ones come from entries whose counters leave
  // the production order nothing else to go by.
  auto waits = [&] (Order order) {
    std::mt19937 rng(41u);
    std::vector<uint32_t> arrival(Count), rank(Count);
    for (uint32_t i = 0u; i < Count; i++)
      arrival[i] = i;
    std::shuffle(arrival.begin(), arrival.end(), rng);
    for (uint32_t i = 0u; i < Count; i++)
      rank[arrival[i]] = i;

    // Entry i: 0 to 19 the scene's, up to 399 the rest of the last session's, then older ones.
    std::vector<Rc<FakeShader>> vs, ps;
    std::vector<Entry> entries;
    for (uint32_t i = 0u; i < 64u; i++)
      vs.push_back(makeShader(MtlShaderStage::Vertex, 1000u + i));
    for (uint32_t i = 0u; i < Count; i++) {
      ps.push_back(makeShader(MtlShaderStage::Fragment, 5000u + i));
      Entry e = makeEntry(i);
      std::memcpy(e.vsSha, vs[i % 64u]->id.sha, sizeof(e.vsSha));
      std::memcpy(e.psSha, ps[i]->id.sha, sizeof(e.psSha));
      e.firstUseMs   = i < Needed ? 50000u + i * 7000u : 8000u + (i * 7919u) % 25000u;
      e.lastSession  = i < Recent ? LastSession : LastSession - 8u - i % 20u;
      e.sessionsUsed = i < Needed ? 1u : 10u;
      if (order != Production)
        e.lastSession = LastSession;
      if (order == Arrival)
        e.firstUseMs = rank[i];
      entries.push_back(e);
    }

    const MtlStateCacheConfig cfg = configFor(tempDir(), 2u);
    writeFile(cfg.file, serialize(entries, Sig, LastSession));

    std::atomic<int> budget = { 0 };
    FakeBackend be;
    be.budget = &budget;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    waitLoaded(sc.ptr());
    for (auto& s : vs)
      sc->announce(s->stage, s->id, s.ptr());
    for (uint32_t i : arrival)
      sc->announce(ps[i]->stage, ps[i]->id, ps[i].ptr());

    // Both workers are in a build when the draws come, and those pause the next ones.
    budget += int(BuiltAtDemand);   // added, not stored: a waiting worker may be between its two steps
    CHECK(waitFor([&] { return sc->stats().built == BuiltAtDemand && be.created == BuiltAtDemand + 2u; }));
    be.urgent = 1u;
    budget += int(Count);
    CHECK(waitFor([&] { return sc->stats().built == BuiltAtDemand + 2u; }));

    uint32_t waited = 0u;
    for (uint32_t i = 0u; i < Needed; i++) {
      FakeShader* v = vs[i % 64u].ptr();
      Rc<MtlShaderFunction> vf = v->drawFunction(nullptr), pf = ps[i]->drawFunction(v);
      MtlPsoUse use;
      Rc<FakePso> pso = be.renderMiss(entries[i].key, vf.ptr(), pf.ptr(), use);
      pso->wait();
      sc->record(entries[i].key, vf.ptr(), pf.ptr(), pso.ptr(), use);
      waited += use != MtlPsoUse::Hit;
    }
    CHECK(be.created == BuiltAtDemand + 2u && exists(cfg.file + ".prewarm"));
    be.urgent = 0u;

    CHECK(sc->waitPrewarmIdle(20000u));
    CHECK(waitFor([&] { return !exists(cfg.file + ".prewarm"); }));
    sc->shutdown();

    // Each pipeline was built once, by a worker or by the draw that got there first.
    const auto s = sc->stats();
    CHECK(be.runs == Count && s.dup == waited && s.built == Count - waited && !s.failed && !s.skipped);
    CHECK(entriesOf(cfg.file).size() == Count);
    return waited;
  };

  const uint32_t production = waits(Production), firstUse = waits(FirstUse), arrival = waits(Arrival);
  std::printf("launch burst: the draws waited for %u of %u builds (by first use alone %u, by arrival %u)\n",
    production, Needed, firstUse, arrival);
  CHECK(production * 2u <= firstUse && production * 2u <= arrival);
  CHECK(firstUse && arrival);
}

// A failed prewarm build is not adopted: the draw builds its own.
static void testFailedPrewarmNotAdopted() {
  const std::string dir = tempDir();
  const MtlStateCacheConfig cfg = configFor(dir, 1u);
  Workload w(2u, 4u, 20u, 15u);
  recordTo(dir, w);

  uint32_t failing = 0u;
  for (const auto& d : w.draws)
    failing += d.state[0] == 2u;
  CHECK(failing > 0u);

  FakeBackend be;
  be.failKeyByte = 2u;
  Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
  w.announceAll(sc.ptr());
  waitLoaded(sc.ptr());
  CHECK(sc->waitPrewarmIdle(10000u));
  uint64_t hits = 0u;
  w.render(sc.ptr(), be, &hits);
  sc->shutdown();
  const auto s = sc->stats();
  CHECK(s.failed == failing && hits == 20u - failing && s.misses == failing);
  CHECK(s.entries == 20u);   // the draws built them: they stay in the file
}

// ---------------------------------------------------------------------------
// The read-only seed (D9MT_STATE_CACHE_SEED, docs/state-cache.md §3).

static const Entry* findEntry(const std::vector<Entry>& entries, const Entry& e) {
  for (const Entry& o : entries) {
    if (sameIdentity(o, e))
      return &o;
  }
  return nullptr;
}

static void testSeedDatabase() {
  Database db;
  for (uint32_t i = 0u; i < 4u; i++) {
    Entry e = makeEntry(i);
    e.lastSession  = 3u + i;
    e.sessionsUsed = 2u;
    db.merge(e);
  }

  // The seed's counters come from another machine: never merged into an existing entry.
  std::vector<Entry> seed;
  for (uint32_t i = 2u; i < 10u; i++) {
    Entry e = makeEntry(i);
    e.lastSession  = 100u + i;
    e.sessionsUsed = 50u;
    e.firstUseMs   = 0u;
    seed.push_back(e);
  }

  CHECK(db.seed(seed, 40u, 7u) == 3u && db.size() == 7u);
  const Entry* own = db.get(makeEntry(3u));
  CHECK(own && own->lastSession == 6u && own->sessionsUsed == 2u && own->firstUseMs == 3u);
  // The seed's most recently used came first; stamped unused, in the session before this one.
  for (uint32_t i = 7u; i < 10u; i++) {
    const Entry* e = db.get(makeEntry(i));
    CHECK(e && e->lastSession == 39u && e->sessionsUsed == 0u);
  }
  CHECK(!db.get(makeEntry(6u)));
  CHECK(db.seed(seed, 40u, 7u) == 0u);   // full

  // The cap drops unused seed entries before older entries of the player's own.
  CHECK(!db.use(makeEntry(9u), 40u));
  // Its first use is the measured one: the seed's was earlier (0).
  CHECK(db.get(makeEntry(9u))->sessionsUsed == 1u && db.get(makeEntry(9u))->firstUseMs == 9u);
  // The same when another process's file brings the use, and never the other way round.
  Entry unused = makeEntry(8u);
  unused.sessionsUsed = 0u;
  unused.firstUseMs = 0u;
  for (const Entry& e : { makeEntry(8u), unused }) {
    CHECK(!db.merge(e));
    CHECK(db.get(e)->sessionsUsed == 1u && db.get(e)->firstUseMs == 8u && db.get(e)->lastSession == 1u);
  }
  CHECK(db.applyCap(5u) == 2u);
  for (uint32_t i : { 0u, 1u, 2u, 3u, 9u })
    CHECK(db.get(makeEntry(i)));

  // A seed entry that fails to build is erased although it is stamped.
  Database first;
  CHECK(first.seed({ makeEntry(1u) }, 1u, 10u) == 1u);
  CHECK(first.entries()[0].lastSession == 0u);
  CHECK(first.eraseUnlessUsedIn(makeEntry(1u), 1u));
}

static void testSeedMerge() {
  Workload w(8u, 40u, 200u, 21u);
  const std::string seedDir = tempDir();
  recordTo(seedDir, w);
  const std::string seedFile = seedDir + "/test.d9mtstate";
  const auto seedBytes = readFile(seedFile);
  CHECK(!::chmod(seedFile.c_str(), 0444));

  // Into an empty cache: everything is prewarmed, all draws hit in the first session.
  {
    MtlStateCacheConfig cfg = configFor(tempDir(), 2u);
    cfg.seedFile = seedFile;
    std::string line;
    captureInfo = [&] (const std::string& m) {   // the writer thread's, before loaded()
      if (m.find("STATECACHE seed ") == 0u)
        line = m;
    };
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    waitLoaded(sc.ptr());
    w.announceAll(sc.ptr());
    CHECK(sc->waitPrewarmIdle(10000u));
    uint64_t hits = 0u;
    w.render(sc.ptr(), be, &hits);
    sc->shutdown();
    captureInfo = nullptr;
    CHECK(sc->stats().seeded == 200u && sc->stats().built == 200u && hits == 200u);
    CHECK(line.find(" status=ok entries=200 added=200 present=0 over=0 skipped=0 invalid=0") != std::string::npos);
    const auto onDisk = entriesOf(cfg.file);
    CHECK(onDisk.size() == 200u);
    for (const Entry& e : onDisk)
      CHECK(e.lastSession == 1u && e.sessionsUsed == 1u);
  }

  // Into a cache with 50 of them: those keep their counters, only the rest is added, and a
  // session that draws nothing leaves the file alone. A cap leaves room for 30, and new records
  // push out seed entries, never the player's.
  for (uint32_t cap : { 1024u, 80u }) {
    const std::string dir = tempDir();
    const auto own = recordTo(dir, w, 150u);
    CHECK(own.size() == 50u);
    MtlStateCacheConfig cfg = configFor(dir, 0u);
    cfg.seedFile = seedFile;
    cfg.maxEntries = cap;
    const uint32_t added = std::min(150u, cap - 50u);
    const auto ownBytes = readFile(cfg.file);
    {
      FakeBackend be;
      Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
      waitLoaded(sc.ptr());
      sc->shutdown();
      CHECK(sc->stats().seeded == added && sc->stats().entries == 50u + added);
    }
    CHECK(readFile(cfg.file) == ownBytes);
    if (cap != 80u)
      continue;

    Workload fresh(2u, 10u, 20u, 77u);
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    waitLoaded(sc.ptr());
    CHECK(sc->stats().seeded == added);
    fresh.render(sc.ptr(), be);
    sc->shutdown();
    CHECK(sc->stats().entries == cap);
    const auto onDisk = entriesOf(cfg.file);
    CHECK(onDisk.size() == 70u);
    for (const Entry& e : own)
      CHECK(findEntry(onDisk, e));
    for (const Entry& e : onDisk)
      CHECK(e.sessionsUsed);
  }

  CHECK(readFile(seedFile) == seedBytes);
  CHECK(!exists(seedFile + ".journal") && !exists(seedFile + ".prewarm") && !exists(seedFile + ".seedskip"));
}

// Whatever is wrong with the seed: the player's cache loads, prewarms and stays on disk as it
// was, byte for byte.
static void testSeedBad() {
  Workload w(4u, 20u, 100u, 23u);
  const std::string seedDir = tempDir();
  recordTo(seedDir, w);
  const auto good = readFile(seedDir + "/test.d9mtstate");
  const std::string dir = tempDir();
  recordTo(dir, w, 60u);
  const auto userBytes = readFile(dir + "/test.d9mtstate");

  std::string line;
  auto load = [&] (const std::string& seedFile) {
    captureInfo = [&] (const std::string& m) {
      if (m.find("STATECACHE seed ") == 0u)
        line = m;
    };
    MtlStateCacheConfig cfg = configFor(dir, 2u);
    cfg.seedFile = seedFile;
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    waitLoaded(sc.ptr());
    w.announceAll(sc.ptr());
    CHECK(sc->waitPrewarmIdle(10000u));
    sc->shutdown();
    captureInfo = nullptr;
    CHECK(sc->stats().built == 40u + sc->stats().seeded);
    return sc->stats().seeded;
  };

  const std::string bad = seedDir + "/bad.d9mtstate";
  auto rejected = [&] (std::vector<uint8_t> bytes) {
    writeFile(bad, bytes);
    CHECK(load(bad) == 0u);
    CHECK(readFile(bad) == bytes);
    CHECK(readFile(dir + "/test.d9mtstate") == userBytes);
  };

  CHECK(load(seedDir + "/none.d9mtstate") == 0u);
  CHECK(!exists(seedDir + "/none.d9mtstate"));
  CHECK(line.find(" status=missing ") != std::string::npos);
  CHECK(load(seedDir) == 0u);
  CHECK(line.find(" status=directory ") != std::string::npos);
  rejected({ });
  rejected(std::vector<uint8_t>(500u, 0x5au));
  rejected(std::vector<uint8_t>(good.begin(), good.begin() + 40));
  rejected(serialize(entriesOf(seedDir + "/test.d9mtstate"), Sig ^ 1u, 1u));
  auto bytes = good;
  bytes[8] = uint8_t(FormatVersion + 1u);
  rejected(bytes);
  bytes = good;
  bytes[20] ^= 1u;   // the entry count, without its header check
  rejected(bytes);

  if (::geteuid()) {   // root reads anything
    writeFile(bad, good);
    CHECK(!::chmod(bad.c_str(), 0));
    CHECK(load(bad) == 0u);
    CHECK(line.find(" status=unreadable ") != std::string::npos);
    CHECK(!::chmod(bad.c_str(), 0644));
  }
  CHECK(readFile(dir + "/test.d9mtstate") == userBytes);

  // A good header: what passes the checks is used. One entry damaged, one the backend
  // rejects, the file cut inside the last.
  auto entries = entriesOf(seedDir + "/test.d9mtstate");
  std::vector<Entry> missing;
  const auto own = entriesOf(dir + "/test.d9mtstate");
  for (const Entry& e : entries) {
    if (!findEntry(own, e))
      missing.push_back(e);
  }
  CHECK(missing.size() == 60u);
  missing[1].key[0] = 0xeeu;
  bytes = serialize(missing, Sig, 1u);
  bytes[HeaderSize + 100u] ^= 0xffu;
  bytes.resize(bytes.size() - 10u);
  writeFile(bad, bytes);
  CHECK(load(bad) == 57u);
  CHECK(readFile(bad) == bytes);
}

// A cache file from a newer d9mt: the seed isn't used, and nothing beside or in it changes.
static void testSeedNewerCache() {
  Workload w(4u, 20u, 60u, 31u);
  const std::string seedDir = tempDir(), dir = tempDir();
  recordTo(seedDir, w);
  recordTo(dir, w, 30u);
  MtlStateCacheConfig cfg = configFor(dir, 2u);
  cfg.seedFile = seedDir + "/test.d9mtstate";
  auto newer = readFile(cfg.file);
  newer[8] = uint8_t(FormatVersion + 1u);
  writeFile(cfg.file, newer);

  FakeBackend be;
  Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
  waitLoaded(sc.ptr());
  w.announceAll(sc.ptr());
  CHECK(sc->waitPrewarmIdle(10000u));
  CHECK(sc->stats().seeded == 0u && sc->stats().built == 0u && sc->stats().entries == 0u);
  w.render(sc.ptr(), be);
  sc->shutdown();
  CHECK(readFile(cfg.file) == newer && sc->stats().writes == 0u);
  CHECK(!exists(cfg.file + ".journal") && !exists(cfg.file + ".seedskip"));
}

// The crash-loop guard: a seed entry in flight when the last session ended, or one that fails
// to build, isn't taken from the seed again, in any later session.
static void testSeedGuard() {
  Workload w(4u, 20u, 60u, 25u);
  uint32_t failing = 0u;
  for (const auto& d : w.draws)
    failing += d.state[0] == 2u;
  CHECK(failing > 0u);
  const std::string seedDir = tempDir();
  const auto entries = recordTo(seedDir, w);

  MtlStateCacheConfig cfg = configFor(tempDir(), 2u);
  cfg.seedFile = seedDir + "/test.d9mtstate";

  auto session = [&] (uint8_t failKeyByte) {
    FakeBackend be;
    be.failKeyByte = failKeyByte;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    waitLoaded(sc.ptr());
    w.announceAll(sc.ptr());
    CHECK(sc->waitPrewarmIdle(10000u));
    sc->shutdown();
    return sc->stats();
  };

  // The dead session never wrote the file: only the marker names the entry.
  writeFile(cfg.file + ".prewarm", markerText(0u, { entries[0] }));
  auto s = session(0xffu);
  CHECK(s.guardTripped && s.seeded == 59u && s.built == 59u);
  s = session(0xffu);
  CHECK(!s.guardTripped && s.seeded == 59u && s.built == 59u);
  CHECK(!exists(cfg.file));

  // Builds that fail: tried once.
  cfg.file = tempDir() + "/test.d9mtstate";
  s = session(2u);
  CHECK(s.seeded == 60u && s.failed == failing && s.entries == 60u - failing);
  s = session(2u);
  CHECK(s.seeded == 60u - failing && s.failed == 0u && s.built == 60u - failing);

  // The guard gave up on the file (6 trips in a row): the seed doesn't fill it again.
  cfg.file = tempDir() + "/test.d9mtstate";
  writeFile(cfg.file + ".prewarm", markerText(5u, { }));
  s = session(0xffu);
  CHECK(s.fileDropped && s.seeded == 0u && s.built == 0u);
  s = session(0xffu);
  CHECK(!s.guardTripped && s.seeded == 0u && s.built == 0u);

  // A draw still records such a pipeline.
  {
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    waitLoaded(sc.ptr());
    w.render(sc.ptr(), be);
    sc->shutdown();
    CHECK(sc->stats().entries == 60u);
  }
  CHECK(session(0xffu).built == 60u);
}

static void copyFileIfExists(const std::string& from, const std::string& to);

// Seed entries live in memory until a draw uses them: switching seeds never grows the player's
// file, and the ones a draw used stay without the seed.
static void testSeedTransient() {
  Workload w(8u, 40u, 200u, 27u);
  const std::string seedDirs[2] = { tempDir(), tempDir() };
  for (uint32_t i = 0u; i < 2u; i++) {
    Workload half = w;
    half.draws.assign(w.draws.begin() + 100u * i, w.draws.begin() + 100u * (i + 1u));
    CHECK(recordTo(seedDirs[i], half).size() == 100u);
  }
  Workload played = w;
  played.draws.resize(10u);

  MtlStateCacheConfig cfg = configFor(tempDir(), 2u);
  for (uint32_t session = 1u; session <= 6u; session++) {
    cfg.seedFile = seedDirs[(session - 1u) % 2u] + "/test.d9mtstate";
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    waitLoaded(sc.ptr());
    w.announceAll(sc.ptr());
    CHECK(sc->waitPrewarmIdle(10000u));
    const bool first = session % 2u;
    CHECK(sc->stats().seeded == (session > 1u && first ? 90u : 100u));
    CHECK(sc->stats().built == (session > 1u && !first ? 110u : 100u));
    if (session == 1u) {
      uint64_t hits = 0u;
      played.render(sc.ptr(), be, &hits);
      CHECK(hits == 10u);
      // Killed before the first write: the journal has exactly the used ones.
      CHECK(waitFor([&] { return sc->stats().journaled == 10u; }));
      MtlStateCacheConfig killed = configFor(tempDir(), 0u);
      copyFileIfExists(cfg.file + ".journal", killed.file + ".journal");
      FakeBackend be2;
      Rc<MtlStateCache> next = new MtlStateCache(&be2, killed);
      waitLoaded(next.ptr());
      next->shutdown();
      CHECK(next->stats().journalReplayed == 10u && entriesOf(killed.file).size() == 10u);
    }
    sc->shutdown();
    const auto onDisk = entriesOf(cfg.file);
    CHECK(onDisk.size() == 10u);
    for (const Entry& e : onDisk)
      CHECK(e.sessionsUsed == 1u && e.lastSession == 1u);
  }

  // Unused entries an older d9mt saved: gone at load, and again when another process writes them.
  auto stale = entriesOf(seedDirs[1] + "/test.d9mtstate");
  for (Entry& e : stale)
    e.sessionsUsed = 0u;
  auto file = entriesOf(cfg.file);
  file.insert(file.end(), stale.begin(), stale.end());
  writeFile(cfg.file, serialize(file, Sig, 1u));
  cfg.seedFile = seedDirs[0] + "/test.d9mtstate";
  FakeBackend be;
  Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
  waitLoaded(sc.ptr());
  CHECK(sc->stats().entries == 100u && sc->stats().seeded == 90u);
  writeFile(cfg.file, serialize(stale, Sig, 1u));
  sc->shutdown();
  CHECK(entriesOf(cfg.file).size() == 10u);
}

// ---------------------------------------------------------------------------
// The prewarm workers' wake and pause rules (docs/state-cache.md §5).

static void testWorkerRules() {
  for (uint32_t cpus : { 0u, 1u, 8u }) {
    for (uint32_t threads = 0u; threads <= 4u; threads++)
      CHECK(renderWaitWorkers(cpus, threads) == 0u);
  }
  const uint32_t expected[] = { 0u, 1u, 1u, 1u, 2u };
  for (uint32_t cpus : { 9u, 10u, 18u }) {
    for (uint32_t threads = 0u; threads <= 4u; threads++)
      CHECK(renderWaitWorkers(cpus, threads) == expected[threads]);
  }

  // The second worker joins at 33 ready pipelines, or at 2 with the eager prewarm. The first
  // may have taken one by then, so exactly 33 (or 2) can go either way.
  struct Burst { bool eager; uint32_t ready, workers; };
  for (const Burst& b : { Burst { false, 3u, 1u }, Burst { false, 32u, 1u }, Burst { false, 34u, 2u },
                          Burst { true, 1u, 1u }, Burst { true, 3u, 2u } }) {
    const uint32_t burst = b.ready;
    Workload w(1u, 1u, burst, 27u);
    const std::string dir = tempDir();
    recordTo(dir, w);
    std::atomic<bool> gate = { false };
    FakeBackend be;
    be.gate = &gate;
    MtlStateCacheConfig cfg = configFor(dir, 2u);
    cfg.eagerPrewarm = b.eager;
    // All ready before the first build.
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    w.announceAll(sc.ptr());
    waitLoaded(sc.ptr());
    CHECK(waitFor([&] { return be.created.load() == b.workers; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(be.created.load() == b.workers);
    gate = true;
    CHECK(sc->waitPrewarmIdle(10000u));
    CHECK(sc->stats().built == burst);
    sc->shutdown();
  }

  // The render thread waits for a compile: nothing is built by default, or up to 8 cores.
  // Eager above that: the first half of the workers carries on, and each of the others holds
  // at most one job.
  Workload w(4u, 10u, 40u, 29u);
  const std::string dir = tempDir();
  recordTo(dir, w);

  struct Case { uint32_t cpus, threads, running; bool eager = true; };
  for (const Case& c : { Case { 8u, 2u, 0u }, Case { 8u, 4u, 0u }, Case { 10u, 2u, 0u, false }, Case { 18u, 4u, 0u, false },
                         Case { 10u, 1u, 1u }, Case { 10u, 2u, 1u }, Case { 10u, 4u, 2u } }) {
    MtlStateCacheConfig cfg = configFor(dir, c.threads);
    cfg.cpus = c.cpus;
    cfg.eagerPrewarm = c.eager;
    FakeBackend be;
    auto wait = std::make_unique<compile_stats::RenderWaitScope>();
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    waitLoaded(sc.ptr());
    w.announceAll(sc.ptr());
    if (c.running) {
      CHECK(waitFor([&] { return sc->stats().built >= 40u - (c.threads - c.running); }));
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      CHECK(!be.created.load());
    }
    wait = nullptr;
    CHECK(sc->waitPrewarmIdle(10000u));
    CHECK(sc->stats().built == 40u);
    sc->shutdown();
  }

  // A queued urgent compile pauses all of them on any Mac, and shutdown doesn't wait for the
  // render thread or the queue.
  for (uint32_t cpus : { 8u, 10u }) {
    MtlStateCacheConfig cfg = configFor(dir, 2u);
    cfg.cpus = cpus;
    cfg.eagerPrewarm = true;
    FakeBackend be;
    be.urgent = 1u;
    compile_stats::RenderWaitScope wait;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    waitLoaded(sc.ptr());
    w.announceAll(sc.ptr());
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(!be.created.load());
    sc->shutdown();
    CHECK(!be.created.load() && !exists(cfg.file + ".prewarm"));
  }
}

// ---------------------------------------------------------------------------
// The journal (docs/state-cache-journal.md).

static void testJournalFormat() {
  std::vector<Entry> in;
  for (uint32_t i = 0u; i < 10u; i++) {
    Entry e = makeEntry(100u + i);
    e.lastSession = 3u + (i == 4u ? 4u : 0u);
    in.push_back(e);
  }
  std::vector<uint8_t> j = journalHeader(Sig);
  CHECK(j.size() == JournalHeaderSize);
  appendRecords(j, in);
  CHECK(j.size() == JournalHeaderSize + 10u * EntrySize);

  std::vector<Entry> out;
  JournalParseResult r = parseJournal(j.data(), j.size(), Sig, out);
  CHECK(r.status == ParseStatus::Ok && r.records == 10u && r.corrupt == 0u && r.tornBytes == 0u);
  CHECK(out.size() == 10u && r.maxSession == 7u);
  for (uint32_t i = 0u; i < 10u; i++)
    CHECK(!std::memcmp(&out[i], &in[i], sizeof(Entry)));

  // A torn tail (the last append cut short at any byte): every whole record kept.
  for (size_t cut = 1u; cut < EntrySize; cut += 37u) {
    std::vector<uint8_t> t(j.begin(), j.end() - std::ptrdiff_t(cut));
    r = parseJournal(t.data(), t.size(), Sig, out);
    CHECK(r.status == ParseStatus::Ok && out.size() == 9u && r.corrupt == 0u && r.tornBytes == EntrySize - cut);
  }

  // A bit flip in the middle record: only that one dropped.
  std::vector<uint8_t> f = j;
  f[JournalHeaderSize + 5u * EntrySize + 100u] ^= 0x10u;
  r = parseJournal(f.data(), f.size(), Sig, out);
  CHECK(r.status == ParseStatus::Ok && r.records == 9u && r.corrupt == 1u && out.size() == 9u && r.tornBytes == 0u);
  for (const Entry& e : out)
    CHECK(!sameIdentity(e, in[5]));
  // ... also in its check.
  f = j;
  f[JournalHeaderSize + 2u * EntrySize + 3u] ^= 0x01u;
  r = parseJournal(f.data(), f.size(), Sig, out);
  CHECK(r.corrupt == 1u && out.size() == 9u);

  // Resync: the file is never cut, so a torn append can be followed by whole ones (a kill, then
  // the next session's appends), and two writers' records can overlap. Every good record after
  // such a stretch is found again.
  auto rec = [&](uint32_t i) { return std::vector<uint8_t>(j.begin() + JournalHeaderSize + i * EntrySize,
                                                           j.begin() + JournalHeaderSize + (i + 1u) * EntrySize); };
  auto cat = [](std::vector<uint8_t>& to, const std::vector<uint8_t>& from, size_t a = 0u, size_t b = SIZE_MAX) {
    to.insert(to.end(), from.begin() + a, from.begin() + std::min(b, from.size()));
  };
  {
    std::vector<uint8_t> t = journalHeader(Sig);
    for (uint32_t i = 0u; i < 4u; i++) cat(t, rec(i));
    cat(t, rec(4u), 0u, 200u);                     // torn
    for (uint32_t i = 5u; i < 10u; i++) cat(t, rec(i));
    r = parseJournal(t.data(), t.size(), Sig, out);
    CHECK(r.status == ParseStatus::Ok && r.records == 9u && out.size() == 9u && r.corrupt == 1u && r.tornBytes == 0u);
    for (const Entry& e : out)
      CHECK(!sameIdentity(e, in[4]));
  }
  {
    std::vector<uint8_t> t = journalHeader(Sig);   // record 1 split by record 2 (an overlap)
    cat(t, rec(0u)); cat(t, rec(1u), 0u, 150u); cat(t, rec(2u)); cat(t, rec(1u), 150u); cat(t, rec(3u));
    r = parseJournal(t.data(), t.size(), Sig, out);
    CHECK(r.records == 3u && r.corrupt == 2u && r.tornBytes == 0u);
    CHECK(out.size() == 3u && !std::memcmp(&out[0], &in[0], sizeof(Entry))
       && !std::memcmp(&out[1], &in[2], sizeof(Entry)) && !std::memcmp(&out[2], &in[3], sizeof(Entry)));
  }
  {
    // Damage of any kind (overwritten, cut out, inserted, repeated bytes): a record that is
    // kept is always one that was written, and records away from the damage stay.
    std::mt19937 rng(1234u);
    uint32_t kept = 0u;
    for (int it = 0; it < 400; it++) {
      std::vector<uint8_t> t = j;
      const int ops = 1 + int(rng() % 3u);
      for (int o = 0; o < ops; o++) {
        const size_t at = JournalHeaderSize + rng() % (t.size() - JournalHeaderSize);
        const size_t len = 1u + rng() % 500u;
        switch (rng() % 4u) {
          case 0: for (size_t k = at; k < std::min(t.size(), at + len); k++) t[k] = uint8_t(rng()); break;
          case 1: t.erase(t.begin() + at, t.begin() + std::min(t.size(), at + len)); break;
          case 2: { std::vector<uint8_t> g(len); for (auto& b : g) b = uint8_t(rng()); t.insert(t.begin() + at, g.begin(), g.end()); break; }
          case 3: { const size_t from = JournalHeaderSize + rng() % (j.size() - JournalHeaderSize);
                    t.insert(t.begin() + at, j.begin() + from, j.begin() + std::min(j.size(), from + len)); break; }
        }
      }
      r = parseJournal(t.data(), t.size(), Sig, out);
      CHECK(r.status == ParseStatus::Ok);
      for (const Entry& e : out) {
        bool written = false;
        for (const Entry& w : in)
          written |= !std::memcmp(&e, &w, sizeof(Entry));
        CHECK(written);
      }
      kept += uint32_t(out.size());
    }
    CHECK(kept > 400u * 4u);   // most records survive 1-3 damaged spots
  }

  // Header cases.
  r = parseJournal(nullptr, 0u, Sig, out);
  CHECK(r.status == ParseStatus::Empty);
  r = parseJournal(j.data(), j.size(), Sig + 1u, out);
  CHECK(r.status == ParseStatus::KeyMismatch && out.empty());
  f = j; f[20] ^= 0x01u;   // the key signature, without fixing the check
  r = parseJournal(f.data(), f.size(), Sig, out);
  CHECK(r.status == ParseStatus::BadHeader);
  f = j; f[8] = uint8_t(JournalVersion + 1u);
  r = parseJournal(f.data(), f.size(), Sig, out);
  CHECK(r.status == ParseStatus::NewerVersion);
  std::vector<uint8_t> mainFile = serialize(in, Sig, 1u);   // the main file is no journal
  r = parseJournal(mainFile.data(), mainFile.size(), Sig, out);
  CHECK(r.status == ParseStatus::BadHeader);
  r = parseJournal(j.data(), JournalHeaderSize - 1u, Sig, out);
  CHECK(r.status == ParseStatus::BadHeader);
}

static void copyFileIfExists(const std::string& from, const std::string& to) {
  if (exists(from))
    writeFile(to, readFile(from));
  else
    unlink(to.c_str());
}

static void testJournalSessions() {
  const std::string dir = tempDir();
  const MtlStateCacheConfig cfg = configFor(dir, 1u);
  const std::string journal = cfg.file + ".journal";
  Workload w(4u, 20u, 60u, 21u);

  // A session that dies before its first write (the writer waits 20 s after the last change):
  // a copy of the directory once the journal holds the 60 records is the state a kill leaves.
  const std::string killed = tempDir();
  const MtlStateCacheConfig kcfg = configFor(killed, 1u);
  {
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    waitLoaded(sc.ptr());
    CHECK(!exists(journal));   // created by the first append, not at load
    w.announceAll(sc.ptr());
    w.render(sc.ptr(), be);
    CHECK(waitFor([&] { return sc->stats().journaled == 60u; }, 5000));
    CHECK(sc->stats().writes == 0u);
    copyFileIfExists(cfg.file, kcfg.file);
    copyFileIfExists(journal, kcfg.file + ".journal");
    CHECK(!exists(kcfg.file) && exists(kcfg.file + ".journal"));
    sc->shutdown();
    CHECK(!exists(journal) && exists(cfg.file));   // folded in by the final write
  }
  CHECK(readFile(kcfg.file + ".journal").size() == JournalHeaderSize + 60u * EntrySize);

  // Next session after the kill: the journal's records are back and prewarmed.
  const std::vector<uint8_t> killedJournal = readFile(kcfg.file + ".journal");
  auto loadKilled = [&](uint64_t wantReplayed, uint64_t wantBuilt) {
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, kcfg);
    w.announceAll(sc.ptr());
    waitLoaded(sc.ptr());
    CHECK(sc->waitPrewarmIdle(10000u));
    const auto s = sc->stats();
    CHECK(s.journalReplayed == wantReplayed && s.entries == wantReplayed && s.built == wantBuilt);
    sc->shutdown();
    std::vector<Entry> onDisk;
    const ParseResult r = parse(readFile(kcfg.file).data(), readFile(kcfg.file).size(), Sig, onDisk);
    CHECK(r.status == ParseStatus::Ok && onDisk.size() == wantReplayed);
    // The killed session never wrote the file: its records are session 1, this one is 2.
    CHECK(r.session == 2u);
    for (const Entry& e : onDisk)
      CHECK(e.lastSession == 1u);
    CHECK(!exists(kcfg.file + ".journal"));
  };
  loadKilled(60u, 60u);

  // A torn tail (the kill hit an append): every whole record survives.
  unlink(kcfg.file.c_str());
  {
    std::vector<uint8_t> t = killedJournal;
    t.resize(t.size() - 100u);   // the last record cut short
    writeFile(kcfg.file + ".journal", t);
  }
  loadKilled(59u, 59u);

  // A bit flip in a record in the middle: that one dropped, the rest stays.
  unlink(kcfg.file.c_str());
  {
    std::vector<uint8_t> f = killedJournal;
    f[JournalHeaderSize + 30u * EntrySize + 200u] ^= 0x04u;
    writeFile(kcfg.file + ".journal", f);
  }
  loadKilled(59u, 59u);

  // The next appends after a torn tail: the file is not cut (another client may be appending),
  // they follow the fragment, and the parser finds every whole record on both sides of it.
  unlink(kcfg.file.c_str());
  {
    std::vector<uint8_t> t = killedJournal;
    t.resize(t.size() - 7u);
    writeFile(kcfg.file + ".journal", t);
    Workload w2(4u, 20u, 70u, 22u);   // other draws: new records to journal
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, kcfg);
    waitLoaded(sc.ptr());
    w2.announceAll(sc.ptr());
    w2.render(sc.ptr(), be);
    waitFor([&] { return sc->stats().journaled >= 70u; }, 5000);
    const std::vector<uint8_t> after = readFile(kcfg.file + ".journal");
    CHECK(after.size() == t.size() + 70u * EntrySize);
    std::vector<Entry> recs;
    const JournalParseResult jr = parseJournal(after.data(), after.size(), Sig, recs);
    CHECK(jr.status == ParseStatus::Ok && jr.corrupt == 1u && jr.tornBytes == 0u && recs.size() == 59u + 70u);
    sc->shutdown();
  }

  // An old state file and no journal (every file before the journal): loads as before, and
  // nothing is created at load.
  {
    const std::string old = tempDir();
    const MtlStateCacheConfig ocfg = configFor(old, 0u);
    std::vector<Entry> es;
    for (uint32_t i = 0u; i < 20u; i++) { Entry e = makeEntry(300u + i); e.lastSession = 4u; e.sessionsUsed = 2u; es.push_back(e); }
    writeFile(ocfg.file, serialize(es, Sig, 4u));
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, ocfg);
    waitLoaded(sc.ptr());
    const auto s = sc->stats();
    CHECK(s.entries == 20u && s.journalReplayed == 0u && s.journaled == 0u);
    CHECK(!exists(ocfg.file + ".journal"));
    sc->shutdown();
    CHECK(entriesOf(ocfg.file).size() == 20u);
  }

  // The crash-loop guard applies to the journal too: a suspect only the journal has is dropped.
  unlink(kcfg.file.c_str());
  writeFile(kcfg.file + ".journal", killedJournal);
  {
    std::vector<Entry> recs;
    parseJournal(killedJournal.data(), killedJournal.size(), Sig, recs);
    CHECK(recs.size() == 60u);
    if (recs.size() < 8u)
      return;
    writeFile(kcfg.file + ".prewarm", markerText(0u, { recs[7] }));
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, kcfg);
    waitLoaded(sc.ptr());
    const auto s = sc->stats();
    CHECK(s.guardTripped && s.journalReplayed == 59u && s.entries == 59u);
    sc->shutdown();
  }

  // The journal's records as another set (forged, another key signature), on a fresh file.
  std::vector<Entry> recs;
  parseJournal(killedJournal.data(), killedJournal.size(), Sig, recs);
  auto fresh = [&](const std::vector<uint8_t>& j) {
    for (const char* ext : { "", ".prewarm", ".trips", ".journal" })
      unlink((kcfg.file + ext).c_str());
    writeFile(kcfg.file + ".journal", j);
  };

  // A forged record (a valid check, a key psoStateValid rejects): dropped, never prewarmed.
  {
    std::vector<Entry> forged = recs;
    forged[11].key[0] = 0xeeu;
    std::vector<uint8_t> j = journalHeader(Sig);
    appendRecords(j, forged);
    fresh(j);
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, kcfg);
    w.announceAll(sc.ptr());
    waitLoaded(sc.ptr());
    CHECK(sc->waitPrewarmIdle(10000u));
    const auto s = sc->stats();
    CHECK(s.journalReplayed == 59u && s.invalid == 1u && s.entries == 59u && s.built == 59u);
    sc->shutdown();
  }

  // A journal of another key signature (another d9mt's key layout): ignored and removed, the
  // main file's rules apply.
  {
    std::vector<uint8_t> j = journalHeader(Sig ^ 1u);
    appendRecords(j, recs);
    fresh(j);
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, kcfg);
    waitLoaded(sc.ptr());
    const auto s = sc->stats();
    CHECK(s.journalReplayed == 0u && s.entries == 0u);
    CHECK(!exists(kcfg.file + ".journal"));
    sc->shutdown();
  }

  // A write that fails (the directory read-only by then) leaves the journal whole.
  if (::geteuid()) {   // root writes anywhere
    const std::string ro = tempDir();
    const MtlStateCacheConfig rcfg = configFor(ro, 0u);
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, rcfg);
    waitLoaded(sc.ptr());
    w.announceAll(sc.ptr());
    w.render(sc.ptr(), be);
    CHECK(waitFor([&] { return sc->stats().journaled == 60u; }, 5000));
    chmod(ro.c_str(), 0555);
    sc->shutdown();
    chmod(ro.c_str(), 0755);
    CHECK(!exists(rcfg.file) && sc->stats().writes == 0u);
    CHECK(readFile(rcfg.file + ".journal").size() == JournalHeaderSize + 60u * EntrySize);
  }
}

// After a write that fails, the next try waits another debounce, not one poll of the writer (250 ms).
constexpr uint64_t StaticSig = Sig ^ 2u;

// An entry of the shaders `shader` as a draw records it with every stride in the key.
static Entry staticEntry(uint32_t shader, uint32_t stride, uint32_t step = backend::kPsoStepPerVertex) {
  Entry e;
  e.vsOrigin = e.psOrigin = uint8_t(Origin::D3D9);
  e.psLinked = 1u;
  e.lastSession = e.sessionsUsed = 1u;
  e.firstUseMs = 100u * stride;
  const uint32_t vs = 1000u + shader, ps = 5000u + shader;
  std::memcpy(e.vsSha, &vs, sizeof(vs));
  std::memcpy(e.psSha, &ps, sizeof(ps));
  backend::RenderPsoKey k = drawShapedKey();   // stream 0: 16 bytes per vertex
  k.layouts[0].stride = uint16_t(stride);
  k.layouts[0].stepFunction = uint8_t(step);
  std::memcpy(e.key, k.stateBytes(), sizeof(e.key));
  return e;
}

// The same pipeline as a draw of the swtor app profile records it.
static Entry dynamicEntry(uint32_t shader) {
  Entry e = staticEntry(shader, 16u);
  backend::RenderPsoKey k = drawShapedKey();
  k.layouts[0].stride = 0u;
  k.dynamicStrides = 1u;
  std::memcpy(e.key, k.stateBytes(), sizeof(e.key));
  return e;
}

// The state cache of a game from before dynamicVertexStride: converted at load, from the file and
// a torn journal, and saved at once; converted again when another process's write is merged.
static void testStrideMigration() {
  // 0: strides that become one pipeline. 1: one that overlaps, constant and instance data.
  std::vector<Entry> old = { staticEntry(0u, 32u), staticEntry(0u, 16u), staticEntry(1u, 15u),
    staticEntry(1u, 16u, backend::kPsoStepConstant), staticEntry(1u, 32u, 2u) };
  old[0].lastSession = 7u;
  old[1].sessionsUsed = 5u;
  std::vector<Entry> kept(old.begin() + 2, old.end());
  Entry reserved = staticEntry(2u, 16u);
  reserved.reserved[0] = 1u;
  Entry seed = staticEntry(2u, 16u);
  seed.sessionsUsed = 0u;
  const std::vector<Entry> journaled = { staticEntry(0u, 20u), staticEntry(3u, 16u), staticEntry(3u, 24u) };

  auto file = old;
  file.insert(file.end(), { reserved, seed, staticEntry(4u, 16u) });
  auto fileBytes = serialize(file, StaticSig, 7u);
  fileBytes[fileBytes.size() - 1u] ^= 1u;   // damages the last one
  auto journal = journalHeader(StaticSig);
  appendRecords(journal, { journaled[0] });
  journal.insert(journal.end(), 100u, 0x5au);
  appendRecords(journal, { journaled[1], journaled[2], staticEntry(5u, 16u) });
  journal.resize(journal.size() - 9u);

  // The converted file: dynamic for shaders 0 and 3, the other strides as they were.
  auto check = [&] (const std::string& path) {
    const auto onDisk = entriesOf(path);
    CHECK(onDisk.size() == 5u);
    const Entry* merged = findEntry(onDisk, dynamicEntry(0u));
    CHECK(merged && merged->firstUseMs == 1600u && merged->lastSession == 7u && merged->sessionsUsed == 5u);
    CHECK(findEntry(onDisk, dynamicEntry(3u)));
    for (const Entry& e : kept) {
      const Entry* d = findEntry(onDisk, e);
      CHECK(d && !std::memcmp(d, &e, sizeof(e)));
    }
  };

  std::string line;
  auto session = [&] (const MtlStateCacheConfig& cfg, auto&& during) {
    captureInfo = [&] (const std::string& m) {   // the writer thread's, before loaded() is checked
      if (m.find("STATECACHE load ") == 0u)
        line = m;
    };
    Workload w(6u, 6u, 0u, 1u);
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    w.announceAll(sc.ptr());
    waitLoaded(sc.ptr());
    CHECK(sc->waitPrewarmIdle(10000u));
    during(*sc);
    sc->shutdown();
    captureInfo = nullptr;
    return sc->stats();
  };
  auto none = [] (MtlStateCache&) { };

  MtlStateCacheConfig cfg = configFor(tempDir(), 1u);
  cfg.staticKeySignature = StaticSig;
  auto plant = [&] {
    writeFile(cfg.file, fileBytes);
    writeFile(cfg.file + ".journal", journal);
  };
  plant();
  auto s = session(cfg, [&] (MtlStateCache& sc) {
    CHECK(waitFor([&] { return sc.stats().writes == 1u; }));   // not after the usual 20 s
    check(cfg.file);
    CHECK(!exists(cfg.file + ".journal"));
    // Another process with the old key writes meanwhile.
    writeFile(cfg.file, serialize({ staticEntry(0u, 48u), staticEntry(4u, 40u) }, StaticSig, 9u));
  });
  CHECK(line.find(" status=migrated ") != std::string::npos && line.find(" corrupt=1 ") != std::string::npos);
  CHECK(line.find(" converted=9 skipped=1 unusedSeed=1 ") != std::string::npos);
  CHECK(line.find(" journal=migrated/3/3 corrupt=1 torn=375") != std::string::npos);
  CHECK(s.built == 5u && s.entries == 5u && s.journalReplayed == 3u);

  // Saved: the next session, where the other process's file is what it finds.
  s = session(cfg, none);
  CHECK(line.find(" status=migrated ") != std::string::npos && s.entries == 2u && s.built == 2u);
  const auto two = entriesOf(cfg.file);
  CHECK(two.size() == 2u && findEntry(two, dynamicEntry(0u)) && findEntry(two, dynamicEntry(4u)));
  s = session(cfg, none);
  CHECK(line.find(" status=ok ") != std::string::npos && s.entries == 2u && s.writes == 0u);

  // The write merges a file with the old key.
  {
    FakeBackend be;
    Workload w(1u, 1u, 1u, 3u);
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    waitLoaded(sc.ptr());
    writeFile(cfg.file, fileBytes);
    w.render(sc.ptr(), be);
    sc->shutdown();
    CHECK(entriesOf(cfg.file).size() == 4u + 2u);   // shaders 0 and 4, the three kept, the draw's
  }

  // Without the app profile field, or with another signature: dropped, as before.
  for (uint64_t from : { uint64_t(0u), StaticSig ^ 4u }) {
    plant();
    MtlStateCacheConfig other = cfg;
    other.staticKeySignature = from;
    s = session(other, none);
    CHECK(line.find(" status=key-changed ") != std::string::npos && s.entries == 0u && s.built == 0u);
    CHECK(!exists(cfg.file + ".journal"));
  }

  // The crash-loop guard's marker names the old keys. In flight: a stride only the journal has, of
  // a pipeline the file has with other strides.
  plant();
  writeFile(cfg.file + ".prewarm", markerText(0u, { journaled[0], kept[0] }));
  s = session(cfg, none);
  CHECK(s.guardTripped && s.suspects == 2u && !s.unknownSuspects && !s.prewarmOff && s.built == 3u);
  auto left = entriesOf(cfg.file);
  CHECK(left.size() == 3u && !findEntry(left, dynamicEntry(0u)) && !findEntry(left, kept[0]));
  CHECK(findEntry(left, dynamicEntry(3u)));

  // One that couldn't be converted is gone anyway. One the files don't have (the damaged one):
  // nothing is built this session, and nothing is lost.
  plant();
  writeFile(cfg.file + ".prewarm", markerText(0u, { reserved }));
  s = session(cfg, none);
  CHECK(!s.unknownSuspects && s.built == 5u);
  plant();
  writeFile(cfg.file + ".prewarm", markerText(0u, { staticEntry(4u, 16u) }));
  s = session(cfg, none);
  CHECK(s.unknownSuspects == 1u && s.prewarmOff && s.built == 0u && s.entries == 5u);
  check(cfg.file);
  s = session(cfg, none);
  CHECK(!s.prewarmOff && s.built == 5u);

  // A record that can't be converted, of the same pipeline as one that can: the marker's entry is
  // still found under its new key.
  Entry unconvertible = staticEntry(0u, 16u);
  unconvertible.reserved[0] = 1u;
  for (bool last : { false, true }) {
    plant();
    std::vector<Entry> pair = { staticEntry(0u, 16u), unconvertible };
    if (!last)
      std::swap(pair[0], pair[1]);
    writeFile(cfg.file, serialize(pair, StaticSig, 7u));
    unlink((cfg.file + ".journal").c_str());
    writeFile(cfg.file + ".prewarm", markerText(0u, { pair[0] }));
    s = session(cfg, none);
    CHECK(s.guardTripped && s.suspects == 1u && s.built == 0u && s.entries == 0u);
  }
}

// The converted file can't be written: the old journal is the only copy of its records, so
// nothing replaces it until a write succeeds, and nothing recorded meanwhile is lost.
static void testStrideMigrationFailedWrite() {
  MtlStateCacheConfig cfg = configFor(tempDir(), 0u);
  cfg.staticKeySignature = StaticSig;
  auto journal = journalHeader(StaticSig);
  appendRecords(journal, { staticEntry(0u, 16u), staticEntry(3u, 16u) });
  writeFile(cfg.file + ".journal", journal);
  // The folder is writable, so the journal could be replaced; a folder in the file's place can't be.
  const std::string inTheWay = cfg.file + "/x";
  CHECK(!mkdir(cfg.file.c_str(), 0755) && !mkdir(inTheWay.c_str(), 0755));

  Workload w(4u, 20u, 30u, 22u);
  FakeBackend be;
  Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
  waitLoaded(sc.ptr());
  w.render(sc.ptr(), be);
  CHECK(waitFor([&] { return sc->stats().recorded == 30u; }));
  std::this_thread::sleep_for(std::chrono::milliseconds(700));   // two more intakes
  CHECK(sc->stats().writes == 0u && sc->stats().journaled == 0u);
  CHECK(readFile(cfg.file + ".journal") == journal);

  CHECK(!rmdir(inTheWay.c_str()) && !rmdir(cfg.file.c_str()));
  sc->shutdown();
  const auto onDisk = entriesOf(cfg.file);
  CHECK(sc->stats().writes == 1u && onDisk.size() == 32u);
  CHECK(findEntry(onDisk, dynamicEntry(0u)) && findEntry(onDisk, dynamicEntry(3u)));
  CHECK(!exists(cfg.file + ".journal"));
}

static void testFailedWriteDebounce() {
  if (!::geteuid()) return;   // root writes anywhere
  constexpr auto Debounce = std::chrono::milliseconds(3000);
  const std::string ro = tempDir();
  MtlStateCacheConfig cfg = configFor(ro, 0u);
  cfg.writeDebounceMs = uint32_t(Debounce.count());
  Workload w(4u, 20u, 60u, 21u);
  FakeBackend be;
  Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
  waitLoaded(sc.ptr());
  w.announceAll(sc.ptr());
  w.render(sc.ptr(), be);
  CHECK(waitFor([&] { return sc->stats().journaled == 60u; }, 5000));
  chmod(ro.c_str(), 0555);
  std::this_thread::sleep_for(Debounce + std::chrono::milliseconds(600));   // the write has failed by now
  chmod(ro.c_str(), 0755);
  std::this_thread::sleep_for(std::chrono::milliseconds(1000));
  CHECK(sc->stats().writes == 0u);
  CHECK(waitFor([&] { return sc->stats().writes == 1u; }, 10000) && exists(cfg.file));
  sc->shutdown();
}

// Opening the journal: missing, ours (never cut), a creator's short file, foreign, newer.
static void testJournalOpen() {
  const std::string dir = tempDir();
  const std::string path = dir + "/o.d9mtstate.journal";
  CHECK(MtlStateCache::openJournal(path, Sig) == JournalOpen::Ready);
  CHECK(readFile(path) == journalHeader(Sig));

  std::vector<uint8_t> t = journalHeader(Sig);
  appendRecords(t, { makeEntry(1u), makeEntry(2u) });
  t.resize(t.size() - 50u);   // a torn tail: kept as it is
  writeFile(path, t);
  CHECK(MtlStateCache::openJournal(path, Sig) == JournalOpen::Ready);
  CHECK(readFile(path) == t);

  writeFile(path, std::vector<uint8_t>(10u, uint8_t(0u)));   // a creator killed after the create
  CHECK(MtlStateCache::openJournal(path, Sig) == JournalOpen::Ready);
  CHECK(readFile(path) == journalHeader(Sig));

  writeFile(path, journalHeader(Sig ^ 1u));   // another key signature
  CHECK(MtlStateCache::openJournal(path, Sig) == JournalOpen::Ready);
  CHECK(readFile(path) == journalHeader(Sig));

  std::vector<uint8_t> newer = journalHeader(Sig);
  newer[8] = uint8_t(JournalVersion + 1u);
  writeFile(path, newer);
  CHECK(MtlStateCache::openJournal(path, Sig) == JournalOpen::Newer);
  CHECK(readFile(path) == newer);

  unlink(path.c_str());
  CHECK(MtlStateCache::appendJournalRecords(path, t) == JournalAppend::Gone);   // appends never create it
  CHECK(!exists(path));
}

// Two clients appending to one journal at once, a third opening it over and over (another
// client's first append of a session): nothing accepted is wrong, and natively (O_APPEND)
// nothing is lost.
static void testJournalConcurrentAppend() {
  const std::string dir = tempDir();
  const std::string path = dir + "/c.d9mtstate.journal";
  CHECK(MtlStateCache::openJournal(path, Sig) == JournalOpen::Ready);

  constexpr uint32_t Writers = 2u, Batches = 300u;
  static const uint32_t sizes[3] = { 1u, 3u, 17u };
  std::atomic<bool> stop = { false };
  std::atomic<uint32_t> written = { 0u }, failed = { 0u }, busy = { 0u };

  std::vector<std::thread> threads;
  for (uint32_t w = 0u; w < Writers; w++) {
    threads.emplace_back([&, w] {
      uint32_t seq = 0u;
      for (uint32_t b = 0u; b < Batches; b++) {
        std::vector<Entry> es;
        for (uint32_t k = 0u; k < sizes[(b + w) % 3u]; k++)
          es.push_back(makeEntry((w + 1u) * 100000u + seq++));
        std::vector<uint8_t> bytes;
        appendRecords(bytes, es);
        // Busy (the other writer held the lock past JournalLockWaitMs, e.g. on a loaded machine)
        // is the lock working: retried as the driver's next intake would. Only Failed/Gone fail.
        JournalAppend a;
        while ((a = MtlStateCache::appendJournalRecords(path, bytes)) == JournalAppend::Busy)
          busy++;
        if (a == JournalAppend::Ok)
          written += uint32_t(es.size());
        else
          failed++;
      }
    });
  }
  std::thread opener([&] {
    while (!stop.load())
      if (MtlStateCache::openJournal(path, Sig) != JournalOpen::Ready)
        failed++;
  });
  for (auto& t : threads)
    t.join();
  stop = true;
  opener.join();

  std::vector<Entry> recs;
  const std::vector<uint8_t> data = readFile(path);
  const JournalParseResult r = parseJournal(data.data(), data.size(), Sig, recs);
  CHECK(failed.load() == 0u && r.status == ParseStatus::Ok);
  std::printf("journal concurrent append: %u records, %u Busy retries\n", written.load(), busy.load());
  CHECK(r.records == written.load() && r.corrupt == 0u && r.tornBytes == 0u);
  std::unordered_set<uint64_t> seen;
  for (const Entry& e : recs) {
    const Entry want = makeEntry(e.firstUseMs);
    CHECK(!std::memcmp(&e, &want, sizeof(Entry)));   // exactly a written record
    CHECK(seen.insert(identityHash(e)).second);               // once
  }
}

// The journal lock: another client holding it (or frozen while holding it, SIGSTOP style)
// makes an append Busy within ~JournalLockWaitMs, never a long wait; the cache keeps those
// records pending and journals them once the lock is free, none lost.
static void testJournalLock() {
  const std::string dir = tempDir();
  const MtlStateCacheConfig cfg = configFor(dir, 0u);
  const std::string path = cfg.file + ".journal";
  CHECK(MtlStateCache::openJournal(path, Sig) == JournalOpen::Ready);

  const int holder = ::open(path.c_str(), O_RDONLY);
  CHECK(holder >= 0 && !::flock(holder, LOCK_EX));

  std::vector<uint8_t> bytes;
  appendRecords(bytes, { makeEntry(7u) });
  auto t0 = std::chrono::steady_clock::now();
  CHECK(MtlStateCache::appendJournalRecords(path, bytes) == JournalAppend::Busy);
  const auto waitedMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
  std::printf("journal lock: Busy after %lld ms (bound %u ms)\n", (long long)waitedMs, JournalLockWaitMs);
  // At least the lock's time bound. The upper bound only shows it never blocks: timer coalescing
  // (taskpolicy -b) and a loaded machine stretch the 1 ms retries to ~60 ms.
  CHECK(waitedMs >= JournalLockWaitMs && waitedMs < 1000);

  // A cache whose intakes all find the lock held: the records wait, nothing is dropped.
  Workload w(4u, 20u, 30u, 31u);
  {
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    waitLoaded(sc.ptr());
    w.announceAll(sc.ptr());
    w.render(sc.ptr(), be);
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));   // ~4 intakes, all Busy
    CHECK(sc->stats().journaled == 0u);
    ::flock(holder, LOCK_UN);
    ::close(holder);
    CHECK(waitFor([&] { return sc->stats().journaled == 30u; }, 5000));
    std::vector<Entry> recs;
    const std::vector<uint8_t> data = readFile(path);
    const JournalParseResult r = parseJournal(data.data(), data.size(), Sig, recs);
    CHECK(r.status == ParseStatus::Ok && r.records == 30u && r.corrupt == 0u);
    sc->shutdown();
  }

  // write() while another client holds the lock: the file is written and the journal kept
  // (only removed under the lock, so never with an append in flight).
  {
    Workload w2(4u, 20u, 10u, 32u);
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    waitLoaded(sc.ptr());
    w2.announceAll(sc.ptr());
    w2.render(sc.ptr(), be);
    CHECK(waitFor([&] { return sc->stats().journaled == 10u; }, 5000));
    const int h = ::open(path.c_str(), O_RDONLY);
    CHECK(h >= 0 && !::flock(h, LOCK_EX));
    sc->shutdown();
    CHECK(sc->stats().writes >= 1u && exists(path));
    ::flock(h, LOCK_UN);
    ::close(h);
  }

  // An append that opened the journal before a write() removed it, waiting for the lock: it
  // must not land in the removed file.
  {
    const std::string p2 = dir + "/r.d9mtstate.journal";
    CHECK(MtlStateCache::openJournal(p2, Sig) == JournalOpen::Ready);
    const int h = ::open(p2.c_str(), O_RDONLY);
    CHECK(h >= 0 && !::flock(h, LOCK_EX));
    std::atomic<int> res = { -1 };
    std::thread t([&] { res = int(MtlStateCache::appendJournalRecords(p2, bytes)); });
    // A spin, not a sleep: under taskpolicy -b a 5 ms sleep can outlast the append's 20 ms.
    for (auto t0 = std::chrono::steady_clock::now(); std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(3); ) { }
    ::unlink(p2.c_str());
    ::flock(h, LOCK_UN);
    t.join();
    struct stat st;
    CHECK(!::fstat(h, &st) && st.st_size == off_t(JournalHeaderSize));
    CHECK(res.load() == int(JournalAppend::Gone));
    ::close(h);
  }
}

// Two processes on one cache: one's journal survives the other's write (it merges it first).
static void testJournalTwoProcesses() {
  const std::string dir = tempDir();
  const MtlStateCacheConfig cfg = configFor(dir, 0u);
  Workload wa(4u, 10u, 30u, 31u), wb(4u, 10u, 40u, 32u);
  FakeBackend bea, beb;
  Rc<MtlStateCache> a = new MtlStateCache(&bea, cfg);
  Rc<MtlStateCache> b = new MtlStateCache(&beb, cfg);
  waitLoaded(a.ptr());
  waitLoaded(b.ptr());
  wa.announceAll(a.ptr());
  wa.render(a.ptr(), bea);
  waitFor([&] { return a->stats().journaled >= 30u; }, 5000);
  wb.announceAll(b.ptr());
  wb.render(b.ptr(), beb);
  waitFor([&] { return b->stats().journaled >= 40u; }, 5000);
  b->shutdown();   // writes: its records and a's journaled ones, removes the journal
  CHECK(entriesOf(cfg.file).size() == 70u);
  a->shutdown();
  CHECK(entriesOf(cfg.file).size() == 70u);
}

// ---------------------------------------------------------------------------
// The shader store (docs/state-cache.md §3).

using Bytes = std::vector<uint8_t>;
static const Bytes StoreOptions = { 0u, 1u, 0u };

static Bytes shaderCode(uint32_t id) {
  Bytes code(64u + 4u * (id % 50u));
  for (size_t i = 0u; i < code.size(); i++)
    code[i] = uint8_t(id * 7u + i);
  std::memcpy(code.data(), &id, sizeof(id));
  return code;
}

static MtlShaderStateId shaderId(const Bytes& code, const Bytes& options = StoreOptions) {
  const Sha1Data chunks[2] = { { code.data(), code.size() }, { options.data(), options.size() } };
  MtlShaderStateId id;
  id.origin = uint8_t(Origin::D3D9);
  std::memcpy(id.sha, Sha1Hash::compute(2u, chunks).digest(), sizeof(id.sha));
  return id;
}

static StoredShader storedShader(const Bytes& code, uint8_t stage, const Bytes& options = StoreOptions) {
  StoredShader s;
  s.ref.stage  = stage;
  s.ref.origin = uint8_t(Origin::D3D9);
  std::memcpy(s.ref.sha, shaderId(code, options).sha, sizeof(s.ref.sha));
  std::copy(options.begin(), options.end(), s.options);
  s.optionBytes = uint8_t(options.size());
  s.code        = code.data();
  s.codeBytes   = uint32_t(code.size());
  return s;
}

// What D3D9ShaderModuleSet does: one shader per stage and SHA-1, whoever creates it first; only
// a new one is stored and announced.
struct Modules {
  struct Id { uint32_t vs, ps; };
  static constexpr uint32_t VsCount = 4u, PsCount = 20u, DrawCount = 60u;

  MtlStateCache* sc;
  std::mutex mutex;
  std::map<Bytes, Rc<FakeShader>> modules;   // stage, then the bytecode
  std::atomic<uint32_t> byFactory = { 0u };

  explicit Modules(MtlStateCache* cache) : sc(cache) { }

  Rc<FakeShader> create(MtlShaderStage stage, const void* code, size_t size) {
    Bytes key(1u, uint8_t(stage));
    const Bytes bytes(static_cast<const uint8_t*>(code), static_cast<const uint8_t*>(code) + size);
    key.insert(key.end(), bytes.begin(), bytes.end());

    std::lock_guard lock(mutex);
    Rc<FakeShader>& s = modules[key];
    if (s == nullptr) {
      static std::atomic<uint32_t> s_next = { 1u };
      s = makeShader(stage, s_next++);   // a library handle of its own per object
      s->id = shaderId(bytes);
      sc->storeShader(stage, s->id, code, size);
      sc->announce(stage, s->id, s.ptr());
    }
    return s;
  }

  Rc<FakeShader> create(MtlShaderStage stage, uint32_t id) {
    const Bytes code = shaderCode(id);
    return create(stage, code.data(), code.size());
  }

  MtlStateCache::ShaderFactory factory() {
    return [this] (MtlShaderStage stage, const void* code, size_t size) {
      byFactory++;
      return create(stage, code, size) != nullptr;
    };
  }

  static Id draw(uint32_t i) { return { 100u + i % VsCount, 500u + i % PsCount }; }

  // The game: each draw creates its shaders just before it, as a game that loads lazily does.
  uint32_t render(FakeBackend& be, uint32_t first = 0u, uint32_t last = DrawCount) {
    uint32_t hits = 0u;
    for (uint32_t i = first; i < last; i++) {
      const Id id = draw(i);
      Rc<FakeShader> vs = create(MtlShaderStage::Vertex, id.vs), ps = create(MtlShaderStage::Fragment, id.ps);
      uint8_t state[KeyBytes] = { 1u, uint8_t(i) };
      Rc<MtlShaderFunction> v = vs->drawFunction(nullptr), p = ps->drawFunction(vs.ptr());
      MtlPsoUse use;
      Rc<FakePso> pso = be.renderMiss(state, v.ptr(), p.ptr(), use);
      pso->wait();
      hits += use == MtlPsoUse::Hit;
      sc->record(state, v.ptr(), p.ptr(), pso.ptr(), use);
    }
    return hits;
  }
};

static MtlStateCacheConfig storeConfig(const std::string& dir, uint32_t threads = 2u) {
  MtlStateCacheConfig c = configFor(dir, threads);
  c.shaderStore   = true;
  c.shaderOptions = StoreOptions;
  return c;
}

struct StoreRun {
  MtlStateCache::Stats stats;
  uint32_t hits = 0u, byFactory = 0u;
};

// One session: the stored shaders are created and prewarmed, then the game renders draws
// [first, last).
static StoreRun storeSession(const MtlStateCacheConfig& cfg, uint32_t first = 0u, uint32_t last = Modules::DrawCount,
                             const std::function<void(Modules&)>& beforeRender = nullptr) {
  StoreRun r;
  std::atomic<bool> finished = { false };
  captureInfo = [&] (const std::string& m) {   // set before the cache's threads start
    if (m.find("STATECACHE shaders prewarm ") == 0u)
      finished = true;
  };
  FakeBackend be;
  Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
  Modules game(sc.ptr());
  sc->setShaderFactory(game.factory());
  waitLoaded(sc.ptr());
  if (cfg.shaderStore) {
    CHECK(waitFor([&] { return sc->stats().storeLoaded; }));
    // Nothing usable in the store: no such line.
    waitFor([&] { return finished.load(); }, sc->stats().storedShaders ? 300 : 0);
  }
  CHECK(sc->waitPrewarmIdle(10000u));
  if (beforeRender)
    beforeRender(game);
  r.hits = game.render(be, first, last);
  sc->shutdown();
  captureInfo = nullptr;
  r.stats = sc->stats();
  r.byFactory = game.byFactory;
  return r;
}

static std::vector<StoredShader> storeOf(const Bytes& data, ShaderParseResult* pResult = nullptr) {
  std::vector<StoredShader> out;
  const ShaderParseResult r = parseShaders(data, out);
  if (pResult)
    *pResult = r;
  return out;
}

static void testShaderStoreFormat() {
  std::vector<Bytes> codes;
  std::vector<StoredShader> in;
  for (uint32_t i = 0u; i < 6u; i++)
    codes.push_back(shaderCode(i));
  for (uint32_t i = 0u; i < 6u; i++)
    in.push_back(storedShader(codes[i], uint8_t(i & 1u), i == 5u ? Bytes { 1u } : StoreOptions));

  uint32_t written = 0u, capped = 0u;
  const Bytes good = serializeShaders(in, DefaultShaderStoreBytes, written, capped);
  CHECK(written == 6u && !capped);

  ShaderParseResult r;
  auto out = storeOf(good, &r);
  CHECK(r.status == ParseStatus::Ok && !r.corrupt && !r.mismatched && !r.truncated && out.size() == 6u);
  for (size_t i = 0u; i < out.size(); i++) {
    CHECK(out[i].ref == in[i].ref && Bytes(out[i].code, out[i].code + out[i].codeBytes) == codes[i]);
    CHECK(out[i].hasOptions(i == 5u ? Bytes { 1u } : StoreOptions));
    CHECK(!(uintptr_t(out[i].code) % 4u));   // read as DWORDs
  }

  CHECK(storeOf({ }, &r).empty() && r.status == ParseStatus::Empty);

  // No options at all: an empty vector has no data to compare (UBSan).
  StoredShader none = in[0];
  none.optionBytes = 0u;
  CHECK(none.hasOptions({ }) && !none.hasOptions(StoreOptions) && !in[0].hasOptions({ }));

  // One damaged record is skipped, the ones around it are read.
  Bytes f = good;
  f[ShaderStoreHeaderSize + sizeof(ShaderRecordHead) + codes[0].size() + sizeof(ShaderRecordHead) + 9u] ^= 1u;
  CHECK(storeOf(f, &r).size() == 5u && r.corrupt == 1u);

  // A good check over bytecode that isn't the SHA-1's.
  auto bad = in;
  bad[2].ref.sha[7] ^= 1u;
  f = serializeShaders(bad, DefaultShaderStoreBytes, written, capped);
  CHECK(storeOf(f, &r).size() == 5u && r.mismatched == 1u && !r.corrupt);

  // Cut inside the last record, and at its start.
  f = good;
  f.resize(f.size() - 4u);
  CHECK(storeOf(f, &r).size() == 5u && r.truncated == 1u);
  f.resize(good.size() - codes[5].size() - sizeof(ShaderRecordHead));
  CHECK(storeOf(f, &r).size() == 5u && r.truncated == 1u);

  // A size no shader has ends the file there.
  f = good;
  const uint32_t huge = MaxStoredShaderBytes + 4u;
  std::memcpy(f.data() + ShaderStoreHeaderSize + offsetof(ShaderRecordHead, codeBytes), &huge, 4u);
  CHECK(storeOf(f, &r).empty() && r.corrupt == 1u);

  f = good;
  f[16] ^= 1u;   // the record count, without its header check
  CHECK(storeOf(f, &r).empty() && r.status == ParseStatus::BadHeader);
  f = good;
  f[8] = uint8_t(ShaderStoreVersion + 1u);
  CHECK(storeOf(f, &r).empty() && r.status == ParseStatus::NewerVersion);
  f[8] = 0u;
  CHECK(storeOf(f, &r).empty() && r.status == ParseStatus::OlderVersion);

  // Any damaged byte, any cut: whatever comes out is a shader that went in.
  std::mt19937 rng(7u);
  for (int i = 0; i < 2000; i++) {
    f = good;
    f[rng() % f.size()] ^= uint8_t(1u + rng() % 255u);
    if (i & 1)
      f.resize(rng() % (f.size() + 1u));
    for (const StoredShader& s : storeOf(f)) {
      bool known = false;
      for (size_t c = 0u; c < codes.size(); c++)
        known |= s.ref == in[c].ref && Bytes(s.code, s.code + s.codeBytes) == codes[c];
      CHECK(known);
    }
  }

  // The size cap: the first ones that fit.
  const uint32_t cap = uint32_t(ShaderStoreHeaderSize + 2u * sizeof(ShaderRecordHead) + codes[0].size() + codes[1].size());
  f = serializeShaders(in, cap, written, capped);
  CHECK(f.size() == cap && written == 2u && capped == 4u && storeOf(f, &r).size() == 2u && !r.truncated);
}

static void testShaderStoreSessions() {
  const uint32_t all = Modules::VsCount + Modules::PsCount;

  // Off (the default): nothing is read, kept, created or written, a store from before included.
  {
    MtlStateCacheConfig cfg = storeConfig(tempDir());
    cfg.shaderStore = false;
    storeSession(cfg);
    CHECK(!exists(cfg.file + ".shaders"));
    const Bytes junk = { 1u, 2u, 3u };
    writeFile(cfg.file + ".shaders", junk);
    const auto r = storeSession(cfg);
    CHECK(!r.byFactory && !r.stats.storedShaders && !r.stats.storeLoaded);
    CHECK(readFile(cfg.file + ".shaders") == junk);
  }

  const MtlStateCacheConfig cfg = storeConfig(tempDir());
  const std::string store = cfg.file + ".shaders";

  // Session 1: only the shaders a pipeline used are stored, not one the game merely created.
  auto r = storeSession(cfg, 0u, Modules::DrawCount, [] (Modules& game) {
    for (uint32_t i = 0u; i < 5u; i++)
      game.create(MtlShaderStage::Vertex, 900u + i);
  });
  CHECK(!r.byFactory && !r.hits && r.stats.shadersWritten == all);
  const Bytes first = readFile(store);
  CHECK(storeOf(first).size() == all);

  // Session 2: every pipeline is built before the game creates any shader. Its create calls then
  // find those modules, so its draws have the same library handles and hit; nothing is made twice.
  r = storeSession(cfg, 0u, Modules::DrawCount, [&] (Modules& game) {
    CHECK(game.byFactory == all && game.modules.size() == all);
    CHECK(game.sc->stats().built == Modules::DrawCount);
    game.create(MtlShaderStage::Vertex, 100u);
    CHECK(game.modules.size() == all);
  });
  CHECK(r.hits == Modules::DrawCount && !r.stats.misses && r.stats.built == Modules::DrawCount);
  CHECK(r.stats.storedShaders == all && r.stats.shadersPrewarmed == all);
  CHECK(!r.stats.shadersWritten && readFile(store) == first);   // nothing new: not rewritten
  CHECK(!exists(cfg.file + ".prewarm"));

  // The game was first with some of them: only the others are created for it.
  {
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    Modules game(sc.ptr());
    game.create(MtlShaderStage::Vertex, 100u);
    game.create(MtlShaderStage::Fragment, 500u);
    sc->setShaderFactory(game.factory());
    CHECK(waitFor([&] { return sc->stats().shadersPrewarmed == all - 2u; }));
    CHECK(sc->waitPrewarmIdle(10000u));
    CHECK(game.byFactory == all - 2u && sc->stats().built == Modules::DrawCount);
    sc->shutdown();
  }

  // Without prewarm threads there is nothing to create them for.
  r = storeSession(storeConfig(cfg.file.substr(0u, cfg.file.rfind('/')), 0u));
  CHECK(!r.byFactory && !r.hits && readFile(store) == first);

  // Other shader options give every shader another identity: theirs aren't created, and stay.
  {
    MtlStateCacheConfig other = cfg;
    other.shaderOptions = { 1u, 1u, 0u };
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, other);
    Modules game(sc.ptr());
    sc->setShaderFactory(game.factory());
    CHECK(waitFor([&] { return sc->stats().storeLoaded; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    sc->shutdown();
    CHECK(!game.byFactory && sc->stats().storedShaders == all && readFile(store) == first);
  }

  // A pipeline that lacks a shader doesn't bring in the other one; a new pipeline adds its own.
  const std::string dir = tempDir();
  const MtlStateCacheConfig part = storeConfig(dir);
  storeSession(part, 0u, 1u);
  r = storeSession(part, 0u, 2u);
  CHECK(r.byFactory == 2u && r.hits == 1u && storeOf(readFile(part.file + ".shaders")).size() == 4u);
  std::vector<StoredShader> kept;
  const Bytes data = readFile(part.file + ".shaders");
  const Bytes missing = shaderCode(Modules::draw(1u).ps);
  for (const StoredShader& s : storeOf(data)) {
    if (!(s.ref == storedShader(missing, 1u).ref))
      kept.push_back(s);
  }
  uint32_t written = 0u, capped = 0u;
  writeFile(part.file + ".shaders", serializeShaders(kept, DefaultShaderStoreBytes, written, capped));
  r = storeSession(part, 0u, 2u);
  CHECK(written == 3u && r.byFactory == 2u && r.hits >= 1u);
  CHECK(storeOf(readFile(part.file + ".shaders")).size() == 4u);   // stored again
}

// Damage costs the damaged shaders' prewarm, no more, and the next write repairs it.
static void testShaderStoreDamage() {
  const MtlStateCacheConfig cfg = storeConfig(tempDir());
  const std::string store = cfg.file + ".shaders";
  storeSession(cfg);
  const Bytes good = readFile(store);
  const size_t all = Modules::VsCount + Modules::PsCount;

  auto run = [&] (const Bytes& bytes, size_t usable) {
    writeFile(store, bytes);
    const auto r = storeSession(cfg);
    CHECK(r.stats.storedShaders == usable && r.byFactory <= usable && r.stats.failed == 0u);
    CHECK(usable != all || r.hits == Modules::DrawCount);
    CHECK(r.stats.hits + r.stats.misses + r.stats.late == Modules::DrawCount);
    CHECK(storeOf(readFile(store)).size() == all);
  };

  Bytes f = good;
  f[ShaderStoreHeaderSize + 60u] ^= 0x10u;
  run(f, all - 1u);

  auto shaders = storeOf(good);
  shaders[1].ref.sha[0] ^= 1u;
  uint32_t written = 0u, capped = 0u;
  run(serializeShaders(shaders, DefaultShaderStoreBytes, written, capped), all - 1u);

  f = good;
  f.resize(f.size() - 1u);
  run(f, all - 1u);
  run(Bytes(good.begin(), good.begin() + 20u), 0u);
  run(Bytes(500u, 0x5au), 0u);
  run({ }, 0u);
  run(good, all);
}

static void testShaderStoreCap() {
  // The file: the shaders of the pipelines used last stay, whoever wrote them.
  MtlStateCacheConfig cfg = storeConfig(tempDir());
  cfg.shaderStoreBytes = 2000u;
  storeSession(cfg, 0u, 5u);
  const Bytes before = readFile(cfg.file + ".shaders");
  CHECK(!before.empty() && before.size() <= 2000u);
  storeSession(cfg, 10u, 15u);
  const Bytes after = readFile(cfg.file + ".shaders");
  CHECK(after.size() <= 2000u && after != before);
  bool found = false;
  const Bytes newest = shaderCode(Modules::draw(10u).ps);
  for (const StoredShader& s : storeOf(after))
    found |= s.ref == storedShader(newest, 1u).ref;
  CHECK(found);

  // Memory, one shader's size, and sizes that aren't whole DWORDs.
  FakeBackend be;
  cfg = storeConfig(tempDir());
  cfg.shaderStoreBytes = MaxStoredShaderBytes + 4u;
  std::string line;
  captureInfo = [&] (const std::string& m) {   // the writer thread's, joined by shutdown()
    if (m.find("STATECACHE shaders write ") == 0u)
      line = m;
  };
  Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
  waitLoaded(sc.ptr());
  Modules game(sc.ptr());
  const Bytes large(MaxStoredShaderBytes, 1u), tooLarge(MaxStoredShaderBytes + 4u, 2u), odd(63u, 3u);
  for (const Bytes* b : { &tooLarge, &odd, &large })
    game.create(MtlShaderStage::Fragment, b->data(), b->size());
  game.render(be, 0u, 1u);   // no room left for its two shaders
  sc->shutdown();
  captureInfo = nullptr;
  CHECK(line.empty() && !exists(cfg.file + ".shaders"));
}

// Files a newer d9mt wrote stay byte for byte: with its state cache, the store too.
static void testShaderStoreNewer() {
  const MtlStateCacheConfig cfg = storeConfig(tempDir());
  const std::string store = cfg.file + ".shaders";
  storeSession(cfg, 0u, 20u);
  const Bytes cache = readFile(cfg.file), shaders = readFile(store);

  Bytes newer = cache;
  newer[8] = uint8_t(FormatVersion + 1u);
  writeFile(cfg.file, newer);
  auto r = storeSession(cfg);
  CHECK(!r.byFactory && !r.hits && !r.stats.storedShaders && !r.stats.shadersWritten);
  CHECK(readFile(cfg.file) == newer && readFile(store) == shaders);

  // Only the store is newer: the cache works as without one.
  writeFile(cfg.file, cache);
  newer = shaders;
  newer[8] = uint8_t(ShaderStoreVersion + 1u);
  writeFile(store, newer);
  r = storeSession(cfg);
  CHECK(!r.byFactory && r.stats.entries == Modules::DrawCount && r.stats.writes);
  CHECK(readFile(store) == newer);

  // Not even when the crash-loop guard gives up on the cache file.
  writeFile(cfg.file + ".prewarm", markerText(5u, { }));
  r = storeSession(cfg, 0u, 5u);
  CHECK(r.stats.fileDropped && !r.byFactory && readFile(store) == newer);

  // A newer d9mt takes over the cache file during the session: the next write notices, and no
  // more bytecode is kept for a store that won't be written.
  MtlStateCacheConfig live = storeConfig(tempDir());
  live.writeDebounceMs = 0u;
  FakeBackend be;
  Rc<MtlStateCache> sc = new MtlStateCache(&be, live);
  waitLoaded(sc.ptr());
  Modules game(sc.ptr());
  game.render(be, 0u, 5u);
  CHECK(waitFor([&] { return sc->stats().shadersWritten != 0u; }));
  Bytes taken = readFile(live.file);
  taken[8] = uint8_t(FormatVersion + 1u);
  const Bytes before = readFile(live.file + ".shaders");
  writeFile(live.file, taken);
  CHECK(sc->storesShaders());
  game.render(be, 5u, 10u);
  CHECK(waitFor([&] { return !sc->storesShaders(); }));
  sc->shutdown();
  CHECK(readFile(live.file) == taken && readFile(live.file + ".shaders") == before);
}

// The crash-loop guard covers the creation of stored shaders, before any pipeline is in flight.
static void testShaderStoreGuard() {
  const MtlStateCacheConfig cfg = storeConfig(tempDir());
  const std::string marker = cfg.file + ".prewarm", store = cfg.file + ".shaders";
  storeSession(cfg);

  {
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    std::atomic<bool> marked = { false };
    sc->setShaderFactory([&] (MtlShaderStage, const void*, size_t) -> bool {
      if (exists(marker))
        marked = true;
      throw std::runtime_error("a factory that fails");
    });
    CHECK(waitFor([&] { return marked.load(); }));
    CHECK(waitFor([&] { return !exists(marker); }));   // nothing got ready: removed again
    sc->shutdown();
    CHECK(!sc->stats().shadersPrewarmed);
  }

  // Third trip in a row: a session without prewarm creates none. Sixth: the store goes with
  // the cache file.
  writeFile(marker, markerText(2u, { }));
  auto r = storeSession(cfg);
  CHECK(r.stats.prewarmOff && !r.byFactory && !r.hits && exists(store));
  writeFile(marker, markerText(5u, { }));
  r = storeSession(cfg, 0u, 1u);
  CHECK(r.stats.fileDropped && !r.byFactory && storeOf(readFile(store)).size() == 2u);
}

static void testShaderStoreThreads() {
  const MtlStateCacheConfig cfg = storeConfig(tempDir());
  storeSession(cfg);

  // The game creates the same shaders and draws while they are being created and prewarmed.
  for (int i = 0; i < 20; i++) {
    FakeBackend be;
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    Modules game(sc.ptr());
    sc->setShaderFactory(game.factory());
    if (i & 1)
      CHECK(waitFor([&] { return game.byFactory > uint32_t(i / 2); }));
    game.render(be);
    CHECK(game.modules.size() == Modules::VsCount + Modules::PsCount);
    CHECK(sc->waitPrewarmIdle(10000u));
    sc->shutdown();
    CHECK(!sc->stats().failed && sc->stats().ringDrops == 0u);
    CHECK(!exists(cfg.file + ".prewarm"));
  }

  // Teardown at any point: during a create it waits for that one only, and no later one starts.
  std::atomic<bool> inside = { false }, release = { false };
  std::atomic<uint32_t> calls = { 0u };
  FakeBackend be;
  Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
  sc->setShaderFactory([&] (MtlShaderStage, const void*, size_t) {
    calls++;
    inside = true;
    while (!release)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return true;
  });
  CHECK(waitFor([&] { return inside.load(); }));
  std::thread down([&] { sc->shutdown(); });
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  release = true;
  down.join();
  CHECK(calls == 1u && !exists(cfg.file + ".prewarm"));

  // Shut down right away, with and without a factory.
  for (int i = 0; i < 20; i++) {
    Rc<MtlStateCache> c = new MtlStateCache(&be, cfg);
    Modules game(c.ptr());
    if (i & 1)
      c->setShaderFactory(game.factory());
    std::this_thread::sleep_for(std::chrono::microseconds(100 * i));
    c->shutdown();
    CHECK(!exists(cfg.file + ".prewarm"));
  }
}

// The worker pool before a flush: nothing runs or is queued afterwards, what a running task
// submits (as a shader's first phase does) included; or the queue is dropped.
static void testWorkerDrain() {
  struct Task : public MtlCompileTask {
    MtlCompileWorkers*     workers = nullptr;
    Rc<Task>               next;
    std::atomic<uint32_t>* runs = nullptr;
    std::atomic<bool>*     gate = nullptr;
    std::atomic<bool>*     started = nullptr;
    void run() override {
      if (started) *started = true;
      while (gate && !gate->load())
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      if (next != nullptr) workers->submit(next, false);
      (*runs)++;
    }
  };

  for (bool drop : { false, true }) {
    std::atomic<uint32_t> runs = { 0u };
    std::atomic<bool> gate = { false }, started = { false };
    MtlCompileWorkers workers(2u);
    auto submit = [&] (bool gated) {
      Rc<Task> t = new Task(), next = new Task();
      t->workers = &workers;
      t->next = next;
      t->runs = next->runs = &runs;
      if (gated) { t->gate = &gate; t->started = &started; }
      workers.submit(t, false);
    };
    submit(true);
    CHECK(waitFor([&] { return started.load(); }));
    submit(true);
    for (uint32_t i = 0u; i < 20u; i++)
      submit(false);
    std::thread open([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      gate = true;
    });
    workers.drain(drop);
    const uint32_t after = runs.load();
    CHECK(gate.load() && !workers.pending() && (drop ? after && after <= 4u : after == 44u));
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    CHECK(runs.load() == after);
    open.join();
  }

  MtlCompileWorkers none(0u);   // D9MT_COMPILE_THREADS=0
  none.drain(false);
}

// Every file of a folder, by name.
static std::map<std::string, std::vector<uint8_t>> folder(const std::string& dir) {
  std::map<std::string, std::vector<uint8_t>> files;
  for (const auto& f : std::filesystem::directory_iterator(dir))
    files[f.path().filename().string()] = readFile(f.path().string());
  return files;
}

static MtlStateCacheConfig offlineConfig(const std::string& dir) {
  MtlStateCacheConfig cfg = configFor(dir, MaxOfflineThreads);
  cfg.offline = true;
  cfg.eagerPrewarm = true;
  return cfg;
}

// Offline prewarm (docs/prewarm-host.md): what it asks for, when it builds, what it counts, and
// that the player's files stay as they are.
static void testOffline() {
  const std::string dir = tempDir();
  Workload game(4u, 20u, 60u, 41u), seedW(4u, 20u, 30u, 42u);
  const std::vector<Entry> recorded = recordTo(dir, game);
  std::vector<Entry> seed = recordTo(tempDir(), seedW);
  for (Entry& e : seed)
    e.sessionsUsed = 0u;
  CHECK(recorded.size() == 60u && seed.size() == 30u);

  MtlStateCacheConfig cfg = offlineConfig(dir);
  cfg.seedFile = dir + "/seed";
  writeFile(cfg.seedFile, serialize(seed, Sig, 1u));
  auto journal = journalHeader(Sig);
  appendRecords(journal, { recorded[0] });
  writeFile(cfg.file + ".journal", journal);
  writeFile(cfg.file + ".tmp.1", { 1u });

  Database all;
  for (const Entry& e : recorded) all.merge(e);
  for (const Entry& e : seed) all.merge(e);

  const auto before = folder(dir);

  // One vertex shader doesn't compile, one pixel shader is never found, some pipelines fail.
  Workload w(4u, 20u, 60u, 41u);
  FakeBackend be;
  be.failKeyByte = 1u;
  be.flush = { true, true };
  FakeShader* broken = w.vs[0].ptr();
  FakeShader* absent = w.ps[0].ptr();
  broken->libBase = 0u;
  Rc<FakeShader> unused = makeShader(MtlShaderStage::Vertex, 3000u);

  PrewarmProgress want;
  for (const Entry& e : all.entries()) {
    want.total++;
    if (!std::memcmp(e.psSha, absent->id.sha, sizeof(e.psSha)))      want.unavailable++;
    else if (!std::memcmp(e.vsSha, broken->id.sha, sizeof(e.vsSha))) want.skipped++;
    else if (e.key[0] == be.failKeyByte)                           want.failed++;
    else                                                           want.completed++;
  }
  CHECK(want.unavailable && want.skipped && want.failed && want.completed);

  {
    Rc<MtlStateCache> sc = new MtlStateCache(&be, cfg);
    const auto needed = sc->neededShaders();   // waits for the load
    CHECK(sc->loaded() || waitFor([&] { return sc->loaded(); }));
    std::unordered_set<ShaderRef, ShaderRefHash> refs(needed.begin(), needed.end()), wantRefs;
    for (const Entry& e : all.entries()) {
      wantRefs.insert(vsRef(e));
      wantRefs.insert(psRef(e));
    }
    CHECK(refs.size() == needed.size() && refs == wantRefs);

    for (auto& s : w.vs) sc->announce(s->stage, s->id, s.ptr());
    for (auto& s : w.ps) if (s.ptr() != absent) sc->announce(s->stage, s->id, s.ptr());
    sc->announce(unused->stage, unused->id, unused.ptr());

    // Not sealed: nothing is built, and there is nothing to flush.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    PrewarmProgress p = sc->progress();
    CHECK(p.phase == PrewarmPhase::Open && p.total == want.total);
    CHECK(!p.completed && !p.failed && !p.skipped && !p.unavailable && !be.created.load());
    CHECK(!sc->flush().psoArchive && !be.flushes.load());

    sc->seal();
    sc->announce(absent->stage, absent->id, absent);   // too late: ignored
    CHECK(waitFor([&] { return sc->progress().phase == PrewarmPhase::Done; }));
    p = sc->progress();
    CHECK(p.total == want.total && p.completed == want.completed && p.failed == want.failed);
    CHECK(p.skipped == want.skipped && p.unavailable == want.unavailable);
    CHECK(p.completed + p.failed + p.skipped + p.unavailable == p.total);

    // The game compiles every vertex shader it creates, used or not.
    const MtlCacheFlush f = sc->flush();
    CHECK(f.psoArchive && f.airCache && be.flushes.load() == 1u && !be.dropped.load());
    CHECK(unused->prewarmFunction(nullptr)->task->isDone());
    sc->shutdown();
    CHECK(sc->stats().writes == 0u);
  }
  CHECK(folder(dir) == before);

  // Cancelled before the seal: nothing is built. While builds run: those finish, no other starts.
  {
    FakeBackend none;
    Rc<MtlStateCache> sc = new MtlStateCache(&none, cfg);
    sc->neededShaders();
    w.announceAll(sc.ptr());
    sc->cancel();
    sc->seal();
    CHECK(sc->progress().phase == PrewarmPhase::Cancelled);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(!none.created.load());
  }
  {
    std::atomic<bool> gate = { false }, started = { false };
    FakeBackend held;
    held.gate = &gate;
    held.started = &started;
    held.flush = { true, false };
    Rc<MtlStateCache> sc = new MtlStateCache(&held, cfg);
    sc->neededShaders();
    Workload fresh(4u, 20u, 60u, 41u);
    fresh.announceAll(sc.ptr());
    Rc<FakeShader> notReached = makeShader(MtlShaderStage::Vertex, 3000u);
    sc->announce(notReached->stage, notReached->id, notReached.ptr());
    sc->seal();
    CHECK(waitFor([&] { return started.load(); }));
    CHECK(folder(dir) == before);   // no crash marker either
    sc->cancel();
    CHECK(sc->progress().phase == PrewarmPhase::Running && !sc->flush().psoArchive && !held.flushes.load());
    gate = true;
    CHECK(waitFor([&] { return sc->progress().phase == PrewarmPhase::Cancelled; }));
    const PrewarmProgress p = sc->progress();
    CHECK(p.completed && p.completed <= cfg.threads && p.completed < p.total);
    const MtlCacheFlush f = sc->flush();
    CHECK(held.dropped.load() && f.psoArchive && !f.airCache && sc->progress().completed == p.completed);
    CHECK(!notReached->prewarmFunction(nullptr)->task->isDone());
    sc->shutdown();
  }
  CHECK(folder(dir) == before);

  // The game crashed during its own prewarm: the suspect is left out, and the marker stays for the
  // game's next session to count, also when that session will drop the file.
  for (uint32_t trips : { 0u, 5u }) {
    writeFile(cfg.file + ".prewarm", markerText(trips, { recorded[1] }));
    const auto marked = folder(dir);
    FakeBackend after;
    Rc<MtlStateCache> sc = new MtlStateCache(&after, cfg);
    sc->neededShaders();
    CHECK(sc->progress().total == (trips ? 0u : want.total - 1u));
    sc->shutdown();
    CHECK(folder(dir) == marked);
  }
}

static uint32_t g_benchRounds = 200u;   // state_cache_test bench [rounds]

// Render-thread cost of recording one PSO miss (the only state cache work
// on the render thread), against the same loop without it. `bench` mode.
static int benchRecord() {
  const std::string dir = tempDir();
  FakeBackend be;
  Rc<MtlStateCache> sc = new MtlStateCache(&be, configFor(dir, 0u));
  waitLoaded(sc.ptr());

  Rc<FakeShader> v = makeShader(MtlShaderStage::Vertex, 1u), p = makeShader(MtlShaderStage::Fragment, 2u);
  Rc<MtlShaderFunction> vf = v->drawFunction(nullptr), pf = p->drawFunction(v.ptr());
  Rc<FakePso> pso = new FakePso();
  pso->tryRun();
  uint8_t state[KeyBytes] = { };

  constexpr uint32_t Batch = 512u;   // below the ring size: the writer drains between batches
  const uint32_t Rounds = g_benchRounds;
  std::vector<uint64_t> perRound;
  uint64_t recordNs = 0u, emptyNs = 0u;
  volatile uint64_t sink = 0u;

  for (uint32_t r = 0u; r < Rounds; r++) {
    auto t0 = std::chrono::steady_clock::now();
    for (uint32_t i = 0u; i < Batch; i++) {
      state[0] = uint8_t(i);
      sc->record(state, vf.ptr(), pf.ptr(), pso.ptr(), MtlPsoUse::Miss);
    }
    auto t1 = std::chrono::steady_clock::now();
    for (uint32_t i = 0u; i < Batch; i++) {
      state[0] = uint8_t(i);
      sink = sink + state[0];
    }
    auto t2 = std::chrono::steady_clock::now();
    const uint64_t roundNs = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
    recordNs += roundNs;
    perRound.push_back(roundNs);
    emptyNs  += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(t2 - t1).count());
    std::this_thread::sleep_for(std::chrono::milliseconds(300));   // let the writer drain
  }

  const auto s = sc->stats();
  sc->shutdown();
  std::printf("state_cache_bench: record() %.1f ns per PSO miss (loop alone %.1f ns), %u records, ring drops %llu\n",
    double(recordNs) / double(Batch * Rounds), double(emptyNs) / double(Batch * Rounds),
    Batch * Rounds, (unsigned long long)s.ringDrops);
  // A record that was dropped (ring full) or not recorded didn't cost what a recorded one
  // does: the timing would be wrong, so the run fails.
  if (s.ringDrops || s.unrecorded) {
    std::printf("RESULT FAIL state_cache_bench ringDrops=%llu unrecorded=%llu\n",
      (unsigned long long)s.ringDrops, (unsigned long long)s.unrecorded);
    return 1;
  }
  // The median is robust against rounds a CPU frequency or core change hits (bimodal: ~25 and ~88 ns).
  std::sort(perRound.begin(), perRound.end());
  std::printf("RESULT state_cache_bench rounds=%u median_ns=%.1f mean_ns=%.1f\n", Rounds,
    double(perRound[perRound.size() / 2]) / double(Batch), double(recordNs) / double(Batch * Rounds));
  return 0;
}

int main(int argc, char** argv) {
  if (argc > 1 && !std::strcmp(argv[1], "bench")) {
    if (argc > 2) {
      if (std::atoi(argv[2]) <= 0) {
        std::printf("RESULT FAIL usage: state_cache_test bench [rounds > 0]\n");
        return 2;
      }
      g_benchRounds = uint32_t(std::atoi(argv[2]));
    }
    return benchRecord();
  }

  if (argc > 1 && !std::strcmp(argv[1], "timing")) {
    testTimings();
    std::printf("state_cache_test: %s\n", g_failures ? "timing FAILED" : "OK");
    return g_failures ? 1 : 0;
  }

  testFormat();
  testCorruption();
  testVersions();
  testDatabase();
  testCap();
  testIndex();
  testRing();
  testRecordLoadPrewarm();
  testFlatNotRecorded();
  testFailedAndCorrupt();
  testConcurrency();
  testResolveConfig();
  testMissClasses();
  testTimingLine();
  testMissProfile();
  testStepFunction();
  testKeyValidator();
  testLoadValidation();
  testCrashGuard();
  testCrashChain();
  testBoost();
  testLaunchBurst();
  testFailedPrewarmNotAdopted();
  testSeedDatabase();
  testSeedMerge();
  testSeedBad();
  testSeedNewerCache();
  testSeedGuard();
  testSeedTransient();
  testWorkerRules();
  testJournalFormat();
  testJournalSessions();
  testStrideMigration();
  testStrideMigrationFailedWrite();
  testFailedWriteDebounce();
  testJournalOpen();
  testJournalConcurrentAppend();
  testJournalLock();
  testJournalTwoProcesses();
  testShaderStoreFormat();
  testShaderStoreSessions();
  testShaderStoreDamage();
  testShaderStoreCap();
  testShaderStoreNewer();
  testShaderStoreGuard();
  testShaderStoreThreads();
  testWorkerDrain();
  testOffline();

  if (!compile_stats::g_enabled) {   // read at start: the last test runs in a profiled copy
    if (!g_failures) {
      setenv("D9MT_PROFILE", "1", 1);
      std::fflush(stdout);
      execl(argv[0], argv[0], "timing", nullptr);
      g_failures++;
    }
  } else {
    testTimings();
  }

  if (g_failures) {
    std::printf("state_cache_test: %d FAILED\n", g_failures);
    return 1;
  }

  std::printf("state_cache_test: OK\n");
  return 0;
}
