// Native unit test of D9MT_PROFILE's CSPACK counters: the front end's own emitters
// (test/native/cs_profile_extract.py cuts them out) fill the driver's chunks for the driver's CS thread,
// first without D9MT_PROFILE, then with it. The chunks must be the same both times.
//   scripts/run-native-tests.sh
#include "../../driver/cs/dxvk_cs.h"
#include "../../driver/backend/mtl_profiler_scope.h"
#include "../../driver/d3d9/d3d9_stats.h"
#include "../../driver/util/log/log.h"
#include "../../driver/util/util_env.h"
#include "../../driver/util/util_exit_trace.h"

#include <cstdio>
#include <random>
#include <thread>
#include <unistd.h>

using namespace dxvk;

void env::setThreadName(const std::string&) { }
void Logger::debug(const std::string&) { }
void Logger::err(const std::string& m) { std::printf("%s\n", m.c_str()); std::abort(); }

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { if (g_fail++ < 20) std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

constexpr uint32_t kFamilies = uint32_t(CsFamily::Count), kDispatches = uint32_t(CsDispatch::Count);

// The back end's counting; the other commands are the stub's.
struct Context : MtlContext {
  Context() : MtlContext(nullptr) { }
  void noteCsChunk(const rstats::CsTally& tally, size_t slack) override {
    uint32_t bytes = 0u;
    for (uint32_t i = 0u; i < kFamilies; i++)
      bytes += tally.bytes[i];
    CHECK(bytes == tally.used && bytes + slack == DxvkCsChunkSize);
    rstats::countCsChunk(rs, tally, slack);
  }
  uint64_t rs[rstats::Count] = { };
};

enum class D3D9CmdType { None, Draw };

struct Device {
  struct Initializer {
    Device*        m_parent;
    dxvk::mutex    m_csMutex;
    DxvkCsChunkRef m_csChunk = m_parent->AllocCsChunk();

    void FlushCsChunkLocked() {
      m_parent->InjectCsChunk(std::move(m_csChunk), false);
      m_csChunk = m_parent->AllocCsChunk();
    }
    void FlushCsChunk() {
      std::lock_guard<dxvk::mutex> lock(m_csMutex);
      if (!m_csChunk->empty())
        FlushCsChunkLocked();
    }
    #include "initializer.inc"
  };
  struct Cbv { void ResetStreamCommand() { } };

  Rc<Context>      m_context = new Context();
  DxvkCsChunkPool  m_csChunkPool;
  DxvkCsThread     m_csThread { nullptr, m_context };
  DxvkCsChunkRef   m_csChunk = AllocCsChunk();
  uint64_t         m_csSeqNum = 0u;
  D3D9CmdType      m_csDataType = D3D9CmdType::None;
  DxvkCsDataBlock* m_csData = nullptr;
  Cbv              m_constantBuffers[1];
  Initializer      m_init { this }, *m_initializer = &m_init;

  uint64_t commands[kFamilies] = { };       // what the test recorded
  uint64_t chunks[kDispatches] = { }, layout = 14695981039346656037ull;
  uint32_t hints = 0u;

  DxvkCsChunkRef AllocCsChunk() {
    return DxvkCsChunkRef(m_csChunkPool.allocChunk(DxvkCsChunkFlag::SingleUse), &m_csChunkPool);
  }
  // Every third hint of a full chunk flushes, before the command that didn't fit is recorded.
  void ConsiderFlush(GpuFlushType, stats::FlushOrigin, bool) {
    if (++hints % 3u == 0u)
      flush(CsDispatch::Flush);
  }
  void flush(CsDispatch reason) {
    EmitCs<CsFamily::Control, false>([] (MtlContext*) { });
    commands[uint32_t(CsFamily::Control)]++;
    FlushCsChunk(reason);
  }
  void drain() {
    FlushCsChunk(CsDispatch::Sync);
    m_csThread.synchronize(DxvkCsThread::SynchronizeAll);
  }

  // The driver's, with a note of each chunk's fill as it leaves.
  void EmitCsChunk(DxvkCsChunkRef&& chunk, CsDispatch reason) {
    layout = (layout ^ (chunk->byteCount() << 16 | chunk->commandCount() << 3 | uint32_t(reason))) * 1099511628211ull;
    chunks[uint32_t(reason)]++;
    DispatchCsChunk(std::move(chunk), reason);
  }

#include "device.inc"
};

template<size_t N> struct Payload { uint8_t bytes[N]; };

template<CsFamily F, size_t N>
static void emit(Device& d) {
  d.EmitCs<F>([p = Payload<N> { }] (MtlContext*) { (void) p; });
  d.commands[uint32_t(F)]++;
}

static void draw(Device& d) {
  if (d.m_csDataType == D3D9CmdType::Draw) {
    if (void* args = d.m_csChunk->pushData(d.m_csData, 1u)) {
      new (args) MtlDrawArgs();
      if (hitch::g_enabled)
        d.m_csChunk->notePush(CsFamily::Draw, 0u);
      return;
    }
  }
  d.EmitCsCmd<CsFamily::Draw, MtlDrawArgs>(D3D9CmdType::Draw, 1u, [] (MtlContext*, MtlDrawArgs*, size_t) { });
  new (d.m_csData->first()) MtlDrawArgs();
  d.commands[uint32_t(CsFamily::Draw)]++;
}

// Known commands: each family's bytes to the byte.
static void testBytes() {
  Device d;
  const auto tally = [&] { return d.m_csChunk->tally(); };
  auto small = [] (MtlContext*) { };
  struct alignas(64) Wide { uint8_t b[64]; void operator()(MtlContext*) const { } };
  constexpr size_t smallSize = sizeof(DxvkCsTypedCmd<decltype(small)>), wideSize = sizeof(DxvkCsTypedCmd<Wide>);
  d.EmitCs<CsFamily::State>(small);
  d.EmitCs<CsFamily::Texture>(Wide { });
  auto fill = [] (MtlContext*, MtlDrawArgs*, size_t) { };
  constexpr size_t dataSize = sizeof(DxvkCsDataCmd<decltype(fill), MtlDrawArgs>);
  d.EmitCsCmd<CsFamily::Draw, MtlDrawArgs>(D3D9CmdType::Draw, 2u, std::move(fill));
  void* more = d.m_csChunk->pushData(d.m_csData, 3u);
  CHECK(more != nullptr);
  if (hitch::g_enabled)
    d.m_csChunk->notePush(CsFamily::Draw, 0u);
  const size_t wideEnd = 64u + wideSize;   // the gap after the small command is the wide one's
  static_assert(smallSize <= 64u);
  const rstats::CsTally t = tally();
  if (!hitch::g_enabled) {
    for (uint32_t i = 0u; i < kFamilies; i++)
      CHECK(!t.bytes[i] && !t.commands[i]);
    CHECK(!t.used);
  } else {
    CHECK(t.bytes[uint32_t(CsFamily::State)] == smallSize);
    CHECK(t.bytes[uint32_t(CsFamily::Texture)] == wideEnd - smallSize);
    CHECK(t.bytes[uint32_t(CsFamily::Draw)] == dataSize + 5u * sizeof(MtlDrawArgs));
    CHECK(t.commands[uint32_t(CsFamily::Draw)] == 1u && t.used == d.m_csChunk->byteCount());
  }
  d.drain();
}

static uint64_t testStream() {
  Device d;
  std::thread creator([&d] {   // resources created on another thread: the high-priority queue
    for (int i = 0; i < 3000; i++) {
      d.m_init.EmitCs<CsFamily::Resource>([p = Payload<40> { }] (MtlContext*) { (void) p; });
      if (i % 100 == 0)
        d.InjectCs<CsFamily::Control>([] (MtlContext*) { });
    }
  });
  std::mt19937 rng(7u);
  for (int i = 0; i < 60000; i++) {
    switch (rng() % 12u) {
      case 0: emit<CsFamily::Geometry, 48>(d); break;
      case 1: emit<CsFamily::Constants, 24>(d); break;
      case 2: emit<CsFamily::Shader, 16>(d); break;
      case 3: emit<CsFamily::Texture, 20>(d); break;
      case 4: emit<CsFamily::State, 1>(d); break;
      case 5: emit<CsFamily::Target, 90>(d); break;
      case 6: emit<CsFamily::Resource, 120>(d); break;
      case 7: emit<CsFamily::Other, 8>(d); break;
      default: draw(d);
    }
    if (rng() % 2000u == 0u)
      d.flush(rng() % 2u ? CsDispatch::Present : CsDispatch::Flush);
    if (rng() % 5000u == 0u)
      d.drain();
  }
  creator.join();
  d.m_init.FlushCsChunk();
  d.drain();
  d.m_csThread.injectChunk(DxvkCsQueue::HighPriority, d.AllocCsChunk(), true);   // the injected ones have run
  d.commands[uint32_t(CsFamily::Resource)] += 3000u;
  d.commands[uint32_t(CsFamily::Control)] += 30u;

  const uint64_t* rs = d.m_context->rs;
  if (!hitch::g_enabled) {
    for (uint32_t i = 0u; i < rstats::Count; i++)
      CHECK(!rs[i]);
    return d.layout;
  }
  uint64_t commands = 0u, bytes = 0u, chunks = 0u, slack = 0u;
  for (uint32_t i = 0u; i < kFamilies; i++) {
    CHECK(rs[rstats::CsPacked + i * 2u] == d.commands[i]);
    commands += rs[rstats::CsPacked + i * 2u];
    bytes    += rs[rstats::CsPacked + i * 2u + 1u];
  }
  for (uint32_t i = 0u; i < kDispatches; i++) {
    if (CsDispatch(i) != CsDispatch::Inject)
      CHECK(rs[rstats::CsDispatched + i * 2u] == d.chunks[i] && d.chunks[i]);
    chunks += rs[rstats::CsDispatched + i * 2u];
    slack  += rs[rstats::CsDispatched + i * 2u + 1u];
  }
  CHECK(bytes + slack == chunks * DxvkCsChunkSize);
  // PROF counts the same chunks on its own.
  using namespace backend::prof;
  CHECK(commands == g_counts[CntCsCmd] && bytes == g_counts[CntCsBytes]);
  CHECK(chunks == g_counts[CntCsChunk] + g_counts[CntCsInject]);
  CHECK(rs[rstats::CsDispatched + uint32_t(CsDispatch::Inject) * 2u] == g_counts[CntCsInject]);
  return d.layout;
}

int main(int argc, char** argv) {
  if (argc == 1 && hitch::g_enabled) {   // started with D9MT_PROFILE set
    unsetenv("D9MT_PROFILE");
    execv(argv[0], argv);
    return 1;
  }
  testBytes();
  for (uint64_t& n : backend::prof::g_counts)
    n = 0u;
  const std::string layout = std::to_string(testStream());
  if (!hitch::g_enabled) {
    if (g_fail)
      return 1;
    setenv("D9MT_PROFILE", "1", 1);
    char* next[] = { argv[0], const_cast<char*>(layout.c_str()), nullptr };
    execv(argv[0], next);
    return 1;
  }
  CHECK(argc == 2 && layout == argv[1]);   // the chunks were cut in the same places
  std::printf("%s\n", g_fail ? "FAIL" : "ok");
  return g_fail ? 1 : 0;
}
