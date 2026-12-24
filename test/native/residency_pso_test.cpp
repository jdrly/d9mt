// Native unit test for pipeline states in the residency set (#63; driver/backend/mtl_residency.cpp,
// compiled as is against stubbed bridge calls that model the set: what is added, what is
// committed, and every object's reference count):
//  - a pipeline added by pipelineCreated is in the set and committed by the next beforeSubmit,
//    not before (Metal reads a set's committed state at commit), and counted in residentPsos();
//  - the tracker holds its own reference: the pipeline outlives the caller's;
//  - serialRetired never takes a pipeline out (d9mt never evicts one);
//  - at teardown the pipelines leave the set, that removal is committed, and only then are they
//    released, each exactly once (no leak, no early release);
//  - pipelines added from several threads while another one commits are all counted and resident;
//  - without a residency set (newResidencySet failed) nothing is retained;
//  - a failed host allocation: a rename that requires host memory stops before the bridge, and
//    memory Metal allocated instead is never freed as the driver's own;
//  - the tracker's lock: a live owner is waited for; while the process detaches, an owner that
//    died holding it (ExitProcess kills the other threads first, e.g. a compile worker inside
//    pipelineCreated) is not: every entry point and the destructor return, and skip (leak) their
//    work, and beforeSubmit reports that it committed nothing (false), so no queue commit may
//    follow. A watchdog fails the test if one blocks. (Not under TSan: it would report the dead
//    owner's lock, which is the point.)
// DXVK's native headers (log.h includes the COM ones), as scripts/test-pso-key-hash.sh:
//   N=<DXVK or dxmt>/include/native; clang++ -std=c++17 -I driver/backend -I $N/windows \
//     -I $N/directx -include test/native/stubs/virtual_free.h test/native/residency_pso_test.cpp \
//     driver/backend/mtl_residency.cpp -o residency_pso_test && ./residency_pso_test
#include "mtl_profiler_scope.h"
#include "mtl_residency.h"
#include "mtl/mtl_resource.h"
#include "mtl/mtl_memory_profile.h"

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <new>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "../util/log/log.h"

using namespace dxvk::backend;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

// ---- the model: one residency set, reference counts -------------------------------------

static constexpr obj_handle_t kSet = 0x5e7u;
static std::mutex g_model;
static bool g_setFails = false;
static std::set<obj_handle_t> g_staged;      // the set's contents as last changed
static std::set<obj_handle_t> g_committed;   // the contents the GPU sees (as of the last commit)
static std::map<obj_handle_t, int> g_refs;   // our references (1 = the creator's)
static uint64_t g_commits = 0u;
static std::vector<std::string> g_errors;

static void created(obj_handle_t h) { std::lock_guard l(g_model); g_refs[h] = 1; }

extern "C" obj_handle_t MTLDevice_newResidencySet(obj_handle_t, const WMTResidencySetInfo*) {
  if (g_setFails)
    return 0u;
  created(kSet);                             // the tracker owns it (WmtResidencySet::adopt)
  return kSet;
}
extern "C" void MTLResidencySet_requestResidency(obj_handle_t) { }
extern "C" void MTL4CommandQueue_addResidencySet(obj_handle_t, obj_handle_t) { }
extern "C" void MTL4CommandQueue_removeResidencySet(obj_handle_t, obj_handle_t) { }
static obj_handle_t g_layerSet = 0u;
extern "C" obj_handle_t MetalLayer_residencySet(obj_handle_t) { return g_layerSet; }

// An add of g_blockOn blocks (inside the tracker's lock) until g_unblock: an owner that is slow,
// or, never unblocked, one that died there.
static std::mutex g_blockMutex;
static auto& g_blockCond = *new std::condition_variable;
static obj_handle_t g_blockOn = 0u;
static bool g_holding = false, g_unblock = false;

extern "C" void MTLResidencySet_addAllocation(obj_handle_t set, obj_handle_t a) {
  { std::unique_lock l(g_blockMutex);
    if (a == g_blockOn && a) {
      g_holding = true;
      g_blockCond.notify_all();
      g_blockCond.wait(l, [] { return g_unblock; });
    }
  }
  std::lock_guard l(g_model);
  CHECK(set == kSet);
  CHECK(g_refs[a] > 0);                      // never a released object
  g_staged.insert(a);
}
extern "C" void MTLResidencySet_removeAllocation(obj_handle_t set, obj_handle_t a) {
  std::lock_guard l(g_model);
  CHECK(set == kSet);
  CHECK(g_staged.erase(a) == 1u);
}
extern "C" void MTLResidencySet_commit(obj_handle_t set) {
  std::lock_guard l(g_model);
  CHECK(set == kSet);
  g_committed = g_staged;
  g_commits++;
}
extern "C" void NSObject_retain(obj_handle_t h) {
  std::lock_guard l(g_model);
  CHECK(g_refs[h] > 0);
  g_refs[h]++;
}
extern "C" void NSObject_release(obj_handle_t h) {
  std::lock_guard l(g_model);
  CHECK(g_refs[h] > 0);
  // The last reference: Metal frees the object. It must not be in the set the GPU sees.
  if (--g_refs[h] == 0)
    CHECK(g_committed.count(h) == 0u);
}

static constexpr auto kPrivate = WMTResourceStorageModePrivate;
static std::map<void*, obj_handle_t> g_host;
static bool g_failBuffer = false;
static unsigned g_failHost = 0u;              // how many of the next VirtualAllocs fail
static unsigned g_hostTries = 0u, g_newBuffers = 0u;
static char g_metalMemory[64];                // what [buffer contents] returns

#define MEM_COMMIT 0x1000u
#define MEM_RESERVE 0x2000u
#define PAGE_READWRITE 0x04u
static void* VirtualAlloc(void*, size_t size, unsigned, unsigned) {
  g_hostTries++;
  if (g_failHost) {
    g_failHost--;
    return nullptr;
  }
  auto* ptr = new char[size];
  g_host.emplace(ptr, 0u);
  return ptr;
}

extern "C" obj_handle_t MTLDevice_newBuffer(obj_handle_t, WMTBufferInfo* info) {
  static obj_handle_t next = 0xf000u;
  g_newBuffers++;
  if (g_failBuffer)
    return 0u;
  created(++next);
  if (info->memory.get())
    g_host.at(info->memory.get()) = next;
  else if (info->options != kPrivate)        // the bridge: Metal allocates, and owns, the memory
    info->memory.set(g_metalMemory);
  return next;
}

extern "C" int VirtualFree(void* ptr, size_t size, unsigned type) {
  CHECK(size == 0 && type == MEM_RELEASE);
  const auto handle = g_host.at(ptr);
  CHECK(!handle || g_refs.at(handle) == 0);
  g_host.erase(ptr);
  delete[] static_cast<char*>(ptr);
  return 1;
}

namespace dxvk {
  void Logger::warn(const std::string&) { }
  void Logger::err(const std::string& message) { std::lock_guard l(g_model); g_errors.push_back(message); }
}

namespace dxvk::backend::lifetime {
  const int g_mode = 0;
  void checkReleaseSlow(obj_handle_t, const char*) { }
}

static int refs(obj_handle_t h) { std::lock_guard l(g_model); return g_refs[h]; }
static bool staged(obj_handle_t h) { std::lock_guard l(g_model); return g_staged.count(h) != 0u; }
static bool committed(obj_handle_t h) { std::lock_guard l(g_model); return g_committed.count(h) != 0u; }

// ---- tests ------------------------------------------------------------------------------

namespace dxvk {
  #include "buffer_info.inc"
  class MtlDevice { };
}

namespace dxvk::backend {
  #include "buffer_types.inc"

  class MtlDeviceImpl : public MtlDevice {
  public:
    MtlResidencyTracker* m_residency;
    MtlMemoryProfile profile;
    WmtDevice m_device;
    bool m_labels = false;
    unsigned m_diagBuffersCreated = 0, m_diagBuffersRenamed = 0, m_diagBuffersRecycled = 0;

    Rc<MtlBuffer> createBuffer(const MtlBufferCreateInfo&);
    Rc<MtlAllocation> renameBuffer(MtlBuffer*, bool);
    void* hostAlloc(uint64_t);
    MtlDeviceImpl* m_tracker = this;
    unsigned drains = 0u;
    void waitForIdle() { drains++; }
    void processRetirements() { }
    uint64_t completedSerial() { return 1u; }
    MtlResidencyTracker& residency() { return *m_residency; }
    MtlDeviceImpl& submissions() { return *this; }
    uint64_t nextSerial() { return 1u; }
    const MtlMemoryProfile& memoryProfile() { return profile; }
    bool tryRecycle(uint64_t, uint64_t) { return true; }
    void memRecycled(int64_t) { }
    void memAdd(MtlMemCategory, uint64_t) { }
    void memSub(MtlMemCategory, uint64_t) { }
    void labelResource(obj_handle_t, MtlMemCategory, const char*, uint64_t) { }
    WMTResourceOptions storageOptions(MtlCpuAccess access) {
      return access == MtlCpuAccess::None ? kPrivate : WMTResourceStorageModeShared;
    }
  };

  #include "buffer_impl.inc"
}

static void testBufferOwnership() {
  MtlResidencyTracker tracker(1u, 2u);
  MtlDeviceImpl device;
  device.m_residency = &tracker;
  device.profile.recycledPerBuffer = 1u;
  dxvk::MtlBufferCreateInfo info;
  info.size = 64u;
  info.cpuAccess = dxvk::MtlCpuAccess::Write;
  auto buffer = device.createBuffer(info);
  const auto initial = buffer->handle.buf;
  auto* ptr = buffer->mapPtr(0);
  tracker.beforeSubmit(1u);

  g_failBuffer = true;
  CHECK(!device.createBuffer(info));
  CHECK(g_host.size() == 1u);
  CHECK(!device.renameBuffer(buffer.ptr(), false));
  CHECK(!device.renameBuffer(buffer.ptr(), true));
  CHECK(g_host.size() == 1u);
  g_failBuffer = false;

  auto old = buffer->assignStorage(device.renameBuffer(buffer.ptr(), false));
  auto* impl = static_cast<MtlBufferImpl*>(buffer.ptr());
  impl->recycleStorage(buffer->assignStorage(device.renameBuffer(buffer.ptr(), false)));
  impl->recycleStorage(std::move(old));
  old = nullptr;
  tracker.serialRetired(1u);
  tracker.beforeSubmit(0u);
  tracker.releaseCommitted(1u);
  CHECK(refs(initial) == 0 && !g_host.count(ptr));
  buffer = nullptr;
  CHECK(refs(initial) == 0);
}

// hostAlloc fails, after its drain and retry: a rename that requires host memory never reaches the
// bridge; any other takes Metal's memory, which the driver must not free (VirtualFree checks that).
static void testHostAllocationFailure() {
  MtlResidencyTracker tracker(1u, 2u);
  MtlDeviceImpl device;
  device.m_residency = &tracker;
  device.profile.recycledPerBuffer = 1u;
  dxvk::MtlBufferCreateInfo info;
  info.size = 64u;
  info.cpuAccess = dxvk::MtlCpuAccess::Write;
  auto buffer = device.createBuffer(info);

  auto fails = [&] (unsigned count) { g_failHost = count; g_hostTries = g_newBuffers = device.drains = 0u; };
  for (int i = 0; i < 3; i++) {
    fails(2u);
    CHECK(!device.renameBuffer(buffer.ptr(), true));
    CHECK(g_hostTries == 2u && device.drains == 1u && g_newBuffers == 0u && g_host.size() == 1u);
  }
  fails(1u);                                 // the drain made room
  auto retried = device.renameBuffer(buffer.ptr(), true);
  CHECK(retried && g_host.count(retried->mapPtr) && device.drains == 1u && g_newBuffers == 1u);

  static_cast<MtlBufferImpl*>(buffer.ptr())->recycleStorage(std::move(retried));
  fails(2u);
  auto spare = device.renameBuffer(buffer.ptr(), true);   // a spare needs no host memory
  CHECK(spare && g_hostTries == 0u && g_newBuffers == 0u);
  spare = nullptr;

  fails(2u);
  auto metalOwned = device.renameBuffer(buffer.ptr(), false);
  CHECK(metalOwned && metalOwned->mapPtr == g_metalMemory && g_newBuffers == 1u);
  metalOwned = nullptr;
  fails(2u);
  auto created = device.createBuffer(info);
  CHECK(created && created->mapPtr(0) == g_metalMemory);
  created = nullptr;

  info.cpuAccess = dxvk::MtlCpuAccess::None;
  fails(2u);
  auto gpuOnly = device.createBuffer(info);
  auto renamed = device.renameBuffer(gpuOnly.ptr(), true);
  CHECK(gpuOnly && !gpuOnly->mapPtr(0) && renamed && !renamed->mapPtr && g_hostTries == 0u);
  g_failHost = 0u;

  // Without a device to retire through, the destructor frees by itself.
  { dxvk::Rc<MtlAllocationImpl> loose = new MtlAllocationImpl();
    loose->mapPtr = g_metalMemory; }

  gpuOnly = nullptr;
  renamed = nullptr;
  buffer = nullptr;
  tracker.beforeSubmit(1u);
  tracker.serialRetired(1u);
  tracker.beforeSubmit(0u);
  tracker.releaseCommitted(1u);
}

static void testSnapshotRetirement(bool batch) {
  MtlResidencyTracker tracker(1u, 2u, batch);
  for (auto h : { 0xe000u, 0xe001u }) {
    created(h);
    tracker.allocCreated(h, 64u);
    auto* ptr = new char[64];
    g_host.emplace(ptr, h);
    tracker.allocDestroyed(h, ptr, h == 0xe000u ? 2u : 3u, 64u);
  }
  tracker.beforeSubmit(1u);
  tracker.beforeSubmit(4u);
  tracker.serialRetired(2u);
  tracker.beforeSubmit(4u);
  tracker.releaseCommitted(2u);
  CHECK(!committed(0xe000u) && committed(0xe001u));
  CHECK(refs(0xe000u) == 1 && g_host.size() == 2u && tracker.pendingBytes() == 128u);
  CHECK(tracker.pendingRemovals() == 1u && tracker.residentBytes() == 64u);

  tracker.beforeSubmit(5u);
  tracker.serialRetired(3u);
  tracker.beforeSubmit(0u);
  tracker.releaseCommitted(3u);
  CHECK(!committed(0xe001u) && refs(0xe001u) == 1 && g_host.size() == 2u);
  CHECK(tracker.pendingRemovals() == 0u && tracker.residentBytes() == 0u);
  tracker.serialRetired(4u);
  CHECK(g_host.size() == 1u);
  CHECK(refs(0xe000u) == 0 && refs(0xe001u) == 1 && tracker.pendingBytes() == 64u);
  tracker.serialRetired(5u);
  CHECK(refs(0xe001u) == 0 && tracker.pendingBytes() == 0u && g_host.empty());
}

static void testExactFencingAndReclaim() {
  {
    MtlResidencyTracker tracker(1u, 2u, true);
    const obj_handle_t a = 0xe100u;
    created(a);
    tracker.allocCreated(a, 64u);
    auto* ptr = new char[64];
    g_host.emplace(ptr, a);
    tracker.beforeSubmit(1u);
    tracker.allocDestroyed(a, ptr, 1u, 64u);
    tracker.serialRetired(1u);
    tracker.beforeSubmit(2u);
    CHECK(!committed(a));
    tracker.releaseCommitted(1u);
    CHECK(refs(a) == 0 && !g_host.count(ptr) && tracker.pendingBytes() == 0u);
  }

  {
    MtlResidencyTracker tracker(1u, 2u, true);
    const obj_handle_t b = 0xe101u;
    created(b);
    tracker.allocCreated(b, 64u);
    auto* ptr = new char[64];
    g_host.emplace(ptr, b);
    tracker.beforeSubmit(1u);
    tracker.beforeSubmit(2u);
    tracker.allocDestroyed(b, ptr, 1u, 64u);
    tracker.serialRetired(1u);
    tracker.beforeSubmit(2u);
    tracker.releaseCommitted(1u);
    CHECK(!committed(b) && refs(b) == 1 && g_host.count(ptr) == 1u && tracker.pendingBytes() == 64u);
    tracker.releaseCommitted(2u);
    CHECK(refs(b) == 0 && !g_host.count(ptr) && tracker.pendingBytes() == 0u);
  }

  {
    MtlResidencyTracker tracker(1u, 2u, true);
    const obj_handle_t c = 0xe102u, d = 0xe103u;
    created(c); created(d);
    tracker.allocCreated(c, 64u);
    tracker.allocCreated(d, 64u);
    tracker.beforeSubmit(2u);
    tracker.allocDestroyed(c, nullptr, 2u, 64u);
    tracker.serialRetired(2u);
    CHECK(tracker.beforeSubmit(0u));
    tracker.releaseCommitted(2u);
    CHECK(refs(c) == 0 && tracker.pendingBytes() == 0u);

    tracker.beforeSubmit(3u);
    tracker.allocDestroyed(d, nullptr, 2u, 64u);
    tracker.serialRetired(2u);
    CHECK(tracker.beforeSubmit(0u));
    tracker.releaseCommitted(2u);
    CHECK(refs(d) == 1 && tracker.pendingBytes() == 64u);
    tracker.releaseCommitted(3u);
    CHECK(refs(d) == 0 && tracker.pendingBytes() == 0u);
  }

  {
    MtlResidencyTracker tracker(1u, 2u, true);
    constexpr uint32_t kCount = 8u;
    for (uint32_t i = 0u; i < kCount; i++) {
      const obj_handle_t h = 0xe200u + i;
      created(h);
      tracker.allocCreated(h, 32u);
      tracker.beforeSubmit(i + 1u);
      tracker.allocDestroyed(h, nullptr, 0u, 32u);
      tracker.serialRetired(0u);
      tracker.beforeSubmit(i + 2u);
    }
    CHECK(tracker.pendingBytes() == kCount * 32u);
    for (uint32_t i = 0u; i < kCount; i++) {
      tracker.releaseCommitted(i + 1u);
      CHECK(refs(0xe200u + i) == 0);
      if (i + 1u < kCount)
        CHECK(refs(0xe200u + i + 1u) == 1);
      CHECK(tracker.pendingBytes() == (kCount - 1u - i) * 32u);
    }
  }
}

static void testAddCommitTeardown() {
  const obj_handle_t psoA = 0xa001u, psoB = 0xa002u, buf = 0xb001u;
  created(psoA); created(psoB); created(buf);

  {
    MtlResidencyTracker tracker(0xde5u, 0x9u);

    tracker.pipelineCreated(psoA);
    CHECK(staged(psoA));
    CHECK(!committed(psoA));                 // only the next submit's commit makes it visible
    CHECK(refs(psoA) == 2);                  // the tracker's own reference
    CHECK(tracker.residentPsos() == 1u);
    CHECK(tracker.netResident() == 0);       // pipelines aren't counted as allocations

    CHECK(tracker.beforeSubmit(0u));
    CHECK(committed(psoA));

    tracker.pipelineCreated(0u);             // a failed build: nothing
    CHECK(tracker.residentPsos() == 1u);

    // The creator lets go (the PSO cache drops its entry): still alive.
    NSObject_release(psoA);
    CHECK(refs(psoA) == 1);
    CHECK(committed(psoA));

    tracker.pipelineCreated(psoB);
    tracker.allocCreated(buf, 64u);
    tracker.beforeSubmit(0u);
    CHECK(committed(psoB) && committed(buf));

    // Retiring every serial takes the buffer out, never a pipeline.
    tracker.allocDestroyed(buf, nullptr, 3u, 64u);
    tracker.serialRetired(2u);
    CHECK(staged(buf) && tracker.pendingBytes() == 64u);
    tracker.serialRetired(3u);
    CHECK(!staged(buf) && committed(buf) && tracker.pendingBytes() == 64u);
    tracker.beforeSubmit(0u);
    CHECK(!committed(buf) && refs(buf) == 1 && tracker.pendingBytes() == 64u);
    tracker.releaseCommitted(0u);
    CHECK(tracker.pendingBytes() == 0u);
    CHECK(!committed(buf));
    CHECK(refs(buf) == 0);
    CHECK(committed(psoA) && committed(psoB));
    CHECK(tracker.residentPsos() == 2u);
  }

  // Teardown: out of the set, committed, then released (NSObject_release checks the order).
  CHECK(!staged(psoA) && !staged(psoB));
  CHECK(!committed(psoA) && !committed(psoB));
  CHECK(refs(psoA) == 0);                    // creator's dropped above, tracker's at teardown
  CHECK(refs(psoB) == 1);                    // only the creator's is left
  NSObject_release(psoB);
}

static void testConcurrentAdds() {
  constexpr uint32_t kThreads = 4u, kPerThread = 500u;
  std::vector<obj_handle_t> psos;
  for (uint32_t i = 0u; i < kThreads * kPerThread; i++) {
    psos.push_back(0x100000u + i);
    created(psos.back());
  }

  {
    MtlResidencyTracker tracker(0xde5u, 0x9u);
    std::atomic<bool> stop = { false };
    std::thread submitter([&] { while (!stop.load()) tracker.beforeSubmit(0u); });
    std::vector<std::thread> workers;
    for (uint32_t t = 0u; t < kThreads; t++) {
      workers.emplace_back([&, t] {
        for (uint32_t i = 0u; i < kPerThread; i++)
          tracker.pipelineCreated(psos[t * kPerThread + i]);
      });
    }
    for (auto& w : workers)
      w.join();
    stop = true;
    submitter.join();

    tracker.beforeSubmit(0u);
    CHECK(tracker.residentPsos() == kThreads * kPerThread);
    uint32_t inSet = 0u;
    for (obj_handle_t p : psos)
      inSet += committed(p) ? 1u : 0u;
    CHECK(inSet == kThreads * kPerThread);
  }

  for (obj_handle_t p : psos) {
    CHECK(!committed(p));
    CHECK(refs(p) == 1);
    NSObject_release(p);
  }
}

static void testNoSet() {
  const obj_handle_t pso = 0xc001u;
  created(pso);
  g_setFails = true;
  {
    MtlResidencyTracker tracker(0xde5u, 0x9u);
    tracker.pipelineCreated(pso);
    CHECK(refs(pso) == 1);
    CHECK(tracker.residentPsos() == 0u);
    CHECK(tracker.beforeSubmit(0u));           // no set, nothing to commit: the queue commit goes ahead
  }
  g_setFails = false;
  CHECK(!g_errors.empty());                  // "newResidencySet failed" was logged
  NSObject_release(pso);
}

static void waitHolding() {
  std::unique_lock l(g_blockMutex);
  g_blockCond.wait(l, [] { return g_holding; });
}

static std::atomic<bool> g_detaching = { false };
static bool testDetaching() { return g_detaching.load(); }

// Not detaching: a thread that holds the lock is waited for, and the waiter's work is done.
static void testLiveOwnerWaitedFor() {
  const obj_handle_t pso = 0xd001u, buf = 0xd002u;
  created(pso); created(buf);
  {
    MtlResidencyTracker tracker(0xde5u, 0x9u);
    { std::lock_guard l(g_blockMutex); g_blockOn = pso; g_holding = g_unblock = false; }
    std::thread owner([&] { tracker.pipelineCreated(pso); });
    waitHolding();
    std::atomic<bool> done = { false };
    std::thread waiter([&] { tracker.allocCreated(buf, 16u); done = true; });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(!done.load());                     // waits for the owner
    { std::lock_guard l(g_blockMutex); g_unblock = true; g_blockOn = 0u; }
    g_blockCond.notify_all();
    owner.join();
    waiter.join();
    CHECK(done.load() && staged(pso) && staged(buf));
    tracker.allocDestroyed(buf, nullptr, 0u, 16u);
    tracker.serialRetired(1u);
    CHECK(tracker.beforeSubmit(0u));
    tracker.releaseCommitted(0u);
  }
  NSObject_release(pso);
}

// Detaching, the owner died holding the lock: nothing blocks, nothing is done.
[[maybe_unused]] static void testDeadOwnerAtDetach() {
  static constexpr obj_handle_t dying = 0xe001u, pso = 0xe002u, buf = 0xe003u, buf2 = 0xe004u;
  created(dying); created(pso); created(buf); created(buf2);
  g_layerSet = 0xe0e0u;
  created(g_layerSet);

  // Its memory is never freed: the dead owner's frame still points into it.
  alignas(MtlResidencyTracker) static unsigned char storage[sizeof(MtlResidencyTracker)];
  MtlResidencyTracker* tracker = new (storage) MtlResidencyTracker(0xde5u, 0x9u);
  tracker->allocCreated(buf2, 16u);
  CHECK(tracker->beforeSubmit(0u));

  { std::lock_guard l(g_blockMutex); g_blockOn = dying; g_holding = g_unblock = false; }
  std::thread([tracker] { tracker->pipelineCreated(dying); }).detach();  // never returns
  waitHolding();

  g_detaching = true;
  static std::atomic<const char*> step = { "start" };
  static std::atomic<bool> finished = { false };
  std::thread([tracker] {
    step = "allocCreated";     tracker->allocCreated(buf, 16u);
    step = "pipelineCreated";  tracker->pipelineCreated(pso);
    step = "allocDestroyed";   tracker->allocDestroyed(buf2, nullptr, 0u, 16u);
    step = "serialRetired";    tracker->serialRetired(~0ull);
    step = "beforeSubmit";     CHECK(!tracker->beforeSubmit(0u));   // nothing committed: no queue commit may follow
    step = "releaseCommitted"; tracker->releaseCommitted(0u);
    step = "attachLayer";      CHECK(!tracker->attachLayer(0x1a7u));
    step = "detachLayer";      CHECK(tracker->detachLayer(0x1a7u) == 0u);
    step = "~MtlResidencyTracker"; tracker->~MtlResidencyTracker();
    finished = true;
  }).detach();

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!finished.load() && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  if (!finished.load()) {
    std::printf("FAIL detach: %s blocked on the dead owner's lock (5 s)\n", step.load());
    std::fflush(stdout);
    _exit(1);                                // the blocked thread can't be joined
  }

  // Skipped, so leaked: not added, not retained, not released, not removed.
  CHECK(!staged(buf) && !staged(pso));
  CHECK(refs(pso) == 1 && refs(buf2) == 1 && refs(g_layerSet) == 1);
  CHECK(refs(kSet) == 1);                    // the tracker's set: leaked too, not released
  CHECK(committed(buf2));
  g_detaching = false;
}

int main() {
  MtlResidencyTracker::s_detaching = &testDetaching;

  testAddCommitTeardown();
  testConcurrentAdds();
  testNoSet();
  testSnapshotRetirement(true);
  testSnapshotRetirement(false);
  testExactFencingAndReclaim();
  testBufferOwnership();
  CHECK(g_host.empty());
  testHostAllocationFailure();
  CHECK(g_host.empty());
  testLiveOwnerWaitedFor();

  for (const auto& r : g_refs)
    CHECK(r.second == 0);                    // nothing leaked or over-released

#if defined(__has_feature)
#  if __has_feature(thread_sanitizer)
#    define RESIDENCY_TEST_TSAN 1
#  endif
#endif
#ifndef RESIDENCY_TEST_TSAN
  testDeadOwnerAtDetach();
#else
  std::printf("dead-owner detach test: skipped under TSan\n");
#endif
  std::printf("%s (%llu commits)\n", g_fail ? "FAIL" : "ok", (unsigned long long)g_commits);
  return g_fail ? 1 : 0;
}
