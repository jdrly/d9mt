// Native unit test for MtlResidencyTracker bulk async release (driver/backend/mtl_residency.cpp,
// compiled as is against stubbed bridge/Win32 calls):
//  - <= 128 items execute synchronously inline on the calling thread without waking a worker;
//  - 10,000 items with a simulated 50 us NSObject_release delay return on the calling thread
//    in < 5 ms while freeing all 10,000 in strict checkRelease -> NSObject_release -> VirtualFree
//    order on the background worker thread;
//  - drainAsyncReleases() blocks until queued and in-flight batches finish (hostAlloc OOM retry);
//  - s_detaching() == true never deadlocks drainAsyncReleases() or ~MtlResidencyTracker() when
//    the worker is stalled/gone (#63);
//  - ~MtlResidencyTracker() joins cleanly and releases 100% of queued items with zero leaks/races.
// Run by scripts/run-native-tests.sh (ASan+UBSan and TSan).
#include "mtl_residency.h"
#include "../util/log/log.h"

#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <vector>

using namespace dxvk::backend;

static std::atomic<int> g_fail{0};
#define CHECK(c) do { if (!(c)) { if (g_fail.fetch_add(1) < 30) std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

#if defined(__has_feature)
#  if __has_feature(thread_sanitizer)
#    define RESIDENCY_ASYNC_TSAN 1
#  endif
#endif

// SFINAE helper so the same test compiles on base (pre-drainAsyncReleases) for Base-vs-Head proof.
template<typename T, typename = void>
struct HasDrainAsyncReleases : std::false_type { };

template<typename T>
struct HasDrainAsyncReleases<T, std::void_t<decltype(std::declval<T&>().drainAsyncReleases())>>
: std::true_type { };

template<typename T>
static void callDrain(T& tracker) {
  if constexpr (HasDrainAsyncReleases<T>::value)
    tracker.drainAsyncReleases();
}

// ---- stubbed bridge, lifetime check, and Win32 VirtualFree --------------------------------

struct ObjRecord {
  uint8_t       stage = 0u;        // 0=live, 1=checkRelease, 2=NSObject_release, 3=VirtualFree
  void*         hostMem = nullptr;
  std::thread::id releaseThread{};
};

static constexpr obj_handle_t kSet = 0x5e7u;
static std::mutex g_model;
static std::set<obj_handle_t> g_staged;
static std::set<obj_handle_t> g_committed;
static std::unordered_map<obj_handle_t, ObjRecord> g_objs;
static std::unordered_map<void*, obj_handle_t> g_hostToObj;
static std::atomic<uint64_t> g_checkedCount{0u};
static std::atomic<uint64_t> g_releasedCount{0u};
static std::atomic<uint64_t> g_freedCount{0u};
static std::atomic<uint32_t> g_releaseDelayUs{0u};

// Optional gate inside NSObject_release to hold the worker thread deterministically.
static std::mutex g_gateMutex;
static std::condition_variable g_gateCond;
static std::atomic<bool> g_gateArmed{false};
static std::thread::id g_gateCaller{};
static bool g_gateEntered = false;
static bool g_gateOpen = false;

static void resetModel() {
  std::lock_guard l(g_model);
  g_staged.clear();
  g_committed.clear();
  g_objs.clear();
  g_hostToObj.clear();
  g_checkedCount.store(0u);
  g_releasedCount.store(0u);
  g_freedCount.store(0u);
  g_releaseDelayUs.store(0u);
  g_gateArmed.store(false);
  { std::lock_guard gl(g_gateMutex);
    g_gateEntered = false;
    g_gateOpen = false;
  }
}

static void* allocHostFor(obj_handle_t h) {
  auto* p = new char[64];
  std::lock_guard l(g_model);
  ObjRecord& r = g_objs[h];
  r.stage = 0u;
  r.hostMem = p;
  g_hostToObj[p] = h;
  return p;
}

extern "C" obj_handle_t MTLDevice_newResidencySet(obj_handle_t, const WMTResidencySetInfo*) {
  return kSet;
}
extern "C" void MTLResidencySet_requestResidency(obj_handle_t) { }
extern "C" void MTL4CommandQueue_addResidencySet(obj_handle_t, obj_handle_t) { }
extern "C" void MTL4CommandQueue_removeResidencySet(obj_handle_t, obj_handle_t) { }
extern "C" obj_handle_t MetalLayer_residencySet(obj_handle_t) { return 0u; }

extern "C" void MTLResidencySet_addAllocation(obj_handle_t set, obj_handle_t a) {
  std::lock_guard l(g_model);
  CHECK(set == kSet);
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
}

extern "C" void NSObject_retain(obj_handle_t) { }

namespace dxvk::backend::lifetime {
  const int g_mode = 1;
  void checkReleaseSlow(obj_handle_t h, const char* what) {
    if (h == kSet)
      return;
    CHECK(what && std::strcmp(what, "texture") == 0);
    std::lock_guard l(g_model);
    auto it = g_objs.find(h);
    CHECK(it != g_objs.end());
    if (it != g_objs.end()) {
      CHECK(it->second.stage == 0u);
      it->second.stage = 1u;
    }
    g_checkedCount.fetch_add(1u, std::memory_order_relaxed);
  }
}

extern "C" void NSObject_release(obj_handle_t h) {
  if (h == kSet)
    return;

  if (g_gateArmed.load(std::memory_order_acquire)) {
    std::unique_lock gl(g_gateMutex);
    if (g_gateArmed.load(std::memory_order_relaxed) && std::this_thread::get_id() != g_gateCaller) {
      g_gateEntered = true;
      g_gateCond.notify_all();
      g_gateCond.wait(gl, [] { return g_gateOpen; });
    }
  }

  const uint32_t delayUs = g_releaseDelayUs.load(std::memory_order_relaxed);
  if (delayUs)
    std::this_thread::sleep_for(std::chrono::microseconds(delayUs));

  { std::lock_guard l(g_model);
    CHECK(g_committed.count(h) == 0u);
    auto it = g_objs.find(h);
    CHECK(it != g_objs.end());
    if (it != g_objs.end()) {
      CHECK(it->second.stage == 1u);  // checkRelease must precede NSObject_release
      it->second.stage = 2u;
      it->second.releaseThread = std::this_thread::get_id();
    }
  }
  g_releasedCount.fetch_add(1u, std::memory_order_relaxed);
}

extern "C" int VirtualFree(void* ptr, size_t size, unsigned type) {
  CHECK(size == 0u && type == MEM_RELEASE);
  { std::lock_guard l(g_model);
    auto hit = g_hostToObj.find(ptr);
    CHECK(hit != g_hostToObj.end());
    if (hit != g_hostToObj.end()) {
      auto oit = g_objs.find(hit->second);
      CHECK(oit != g_objs.end());
      if (oit != g_objs.end()) {
        CHECK(oit->second.stage == 2u);  // NSObject_release must precede VirtualFree
        oit->second.stage = 3u;
      }
      g_hostToObj.erase(hit);
    }
  }
  delete[] static_cast<char*>(ptr);
  g_freedCount.fetch_add(1u, std::memory_order_relaxed);
  return 1;
}

namespace dxvk {
  void Logger::warn(const std::string&) { }
  void Logger::err(const std::string&) { }
}

static std::atomic<bool> g_detaching{false};
static bool testDetaching() { return g_detaching.load(std::memory_order_acquire); }

// Helper: stages `count` allocations, destroys them at `serial`, commits removal, and leaves
// them in m_committed ready for releaseCommitted(serial).
static void stageAndCommitRemovals(MtlResidencyTracker& tracker, obj_handle_t baseHandle,
                                   size_t count, uint64_t serial, uint64_t bytesEach = 64u) {
  for (size_t i = 0u; i < count; i++) {
    const obj_handle_t h = baseHandle + obj_handle_t(i);
    void* host = allocHostFor(h);
    tracker.allocCreated(h, bytesEach);
    tracker.allocDestroyed(h, host, serial, bytesEach);
  }
  tracker.beforeSubmit(serial);
  tracker.serialRetired(serial);
  CHECK(tracker.beforeSubmit(serial));
}

// ---- tests --------------------------------------------------------------------------------

// 1. <= 128 items execute synchronously inline on the calling thread, both before and after
//    the async worker has ever been started.
static void testInlineFastPath() {
  resetModel();
  const std::thread::id caller = std::this_thread::get_id();

  {
    MtlResidencyTracker tracker(1u, 2u);
    stageAndCommitRemovals(tracker, 0x10000u, 128u, 1u);
    tracker.releaseCommitted(1u);

    CHECK(g_checkedCount.load() == 128u);
    CHECK(g_releasedCount.load() == 128u);
    CHECK(g_freedCount.load() == 128u);
    CHECK(tracker.pendingBytes() == 0u);
    { std::lock_guard l(g_model);
      CHECK(g_hostToObj.empty());
      for (size_t i = 0u; i < 128u; i++) {
        const auto& r = g_objs.at(0x10000u + obj_handle_t(i));
        CHECK(r.stage == 3u);
        CHECK(r.releaseThread == caller);
      }
    }

    // Start the worker with a 129-item batch, then verify a follow-up 128-item batch still
    // executes synchronously inline on the calling thread.
    stageAndCommitRemovals(tracker, 0x20000u, 129u, 2u);
    tracker.releaseCommitted(2u);
    callDrain(tracker);
    CHECK(g_freedCount.load() == 128u + 129u);
    { std::lock_guard l(g_model);
      for (size_t i = 0u; i < 129u; i++)
        CHECK(g_objs.at(0x20000u + obj_handle_t(i)).releaseThread != caller);
    }

    stageAndCommitRemovals(tracker, 0x30000u, 128u, 3u);
    tracker.releaseCommitted(3u);
    CHECK(g_freedCount.load() == 128u + 129u + 128u);
    CHECK(tracker.pendingBytes() == 0u);
    { std::lock_guard l(g_model);
      for (size_t i = 0u; i < 128u; i++)
        CHECK(g_objs.at(0x30000u + obj_handle_t(i)).releaseThread == caller);
    }
  }
}

// 2. 10,000 objects with 50 us simulated NSObject_release delay: calling thread returns in
//    < 5 ms while all 10,000 objects finish releasing in strict order on the worker thread.
static void testBulk10kOffloadAndStrictOrder() {
  resetModel();
  constexpr size_t kCount = 10000u;
  const std::thread::id caller = std::this_thread::get_id();

  {
    MtlResidencyTracker tracker(1u, 2u);
    stageAndCommitRemovals(tracker, 0x100000u, kCount, 1u, 4096u);
    CHECK(tracker.pendingBytes() == kCount * 4096u);

    g_releaseDelayUs.store(50u, std::memory_order_release);
    const auto t0 = std::chrono::steady_clock::now();
    tracker.releaseCommitted(1u);
    const auto elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now() - t0).count();

    if (elapsedUs >= 5000) {
      std::printf("FAIL bulk_10k: releaseCommitted stalled caller for %.2f ms (limit 5.00 ms)\n",
        double(elapsedUs) / 1000.0);
      g_fail.fetch_add(1);
    }

    // Drain and verify all 10,000 completed in strict checkRelease -> NSObject_release -> VirtualFree order.
    callDrain(tracker);
    g_releaseDelayUs.store(0u, std::memory_order_release);

    CHECK(g_checkedCount.load() == kCount);
    CHECK(g_releasedCount.load() == kCount);
    CHECK(g_freedCount.load() == kCount);
    CHECK(tracker.pendingBytes() == 0u);

    { std::lock_guard l(g_model);
      CHECK(g_hostToObj.empty());
      for (size_t i = 0u; i < kCount; i++) {
        const auto& r = g_objs.at(0x100000u + obj_handle_t(i));
        CHECK(r.stage == 3u);
        CHECK(r.releaseThread != caller);
      }
    }
    std::printf("bulk_10k: caller returned in %.3f ms, freed %zu/10000\n",
      double(elapsedUs) / 1000.0, size_t(g_freedCount.load()));
  }
}

// 3. drainAsyncReleases() blocks until both an in-flight batch and queued batches finish
//    (simulates hostAlloc() OOM retry reclaiming 32-bit VA space).
static void testDrainBlocksUntilComplete() {
  resetModel();
  CHECK(HasDrainAsyncReleases<MtlResidencyTracker>::value);
  if constexpr (!HasDrainAsyncReleases<MtlResidencyTracker>::value)
    return;

  {
    MtlResidencyTracker tracker(1u, 2u);
    constexpr size_t kBatch = 200u;
    stageAndCommitRemovals(tracker, 0x200000u, kBatch, 1u, 1024u);

    // Arm gate so batch 1 stays in-flight on the worker while batch 2 is queued behind it.
    { std::lock_guard gl(g_gateMutex); g_gateCaller = std::this_thread::get_id(); }
    g_gateArmed.store(true, std::memory_order_release);
    tracker.releaseCommitted(1u);

    { std::unique_lock gl(g_gateMutex);
      const bool entered = g_gateCond.wait_for(gl, std::chrono::seconds(2), [] { return g_gateEntered; });
      CHECK(entered);
      if (!entered)
        return;
    }

    stageAndCommitRemovals(tracker, 0x210000u, kBatch, 2u, 1024u);
    tracker.releaseCommitted(2u);

    std::atomic<bool> drainDone{false};
    std::thread drainer([&] {
      callDrain(tracker);
      drainDone.store(true, std::memory_order_release);
    });

    // While worker is held inside batch 1, drainAsyncReleases() must remain blocked.
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    CHECK(!drainDone.load(std::memory_order_acquire));
    CHECK(g_freedCount.load() < 2u * kBatch);

    // Unblock worker: drainAsyncReleases() must only return after all 400 items are freed.
    { std::lock_guard gl(g_gateMutex);
      g_gateArmed.store(false, std::memory_order_release);
      g_gateOpen = true;
    }
    g_gateCond.notify_all();
    drainer.join();

    CHECK(drainDone.load(std::memory_order_acquire));
    CHECK(g_checkedCount.load() == 2u * kBatch);
    CHECK(g_releasedCount.load() == 2u * kBatch);
    CHECK(g_freedCount.load() == 2u * kBatch);
    CHECK(tracker.pendingBytes() == 0u);
    { std::lock_guard l(g_model);
      CHECK(g_hostToObj.empty());
    }
  }
}

// 4. s_detaching() == true: drainAsyncReleases() returns immediately even while the worker
//    is stalled mid-batch (in-process, then unblocked and cleaned up so LSan/TSan stay 100% clean).
static void testDetachDrainNoDeadlock() {
  resetModel();
  if constexpr (!HasDrainAsyncReleases<MtlResidencyTracker>::value)
    return;
  {
    MtlResidencyTracker tracker(1u, 2u);
    stageAndCommitRemovals(tracker, 0x300000u, 150u, 1u);

    { std::lock_guard gl(g_gateMutex); g_gateCaller = std::this_thread::get_id(); }
    g_gateArmed.store(true, std::memory_order_release);
    tracker.releaseCommitted(1u);
    { std::unique_lock gl(g_gateMutex);
      const bool entered = g_gateCond.wait_for(gl, std::chrono::seconds(2), [] { return g_gateEntered; });
      CHECK(entered);
      if (!entered)
        return;
    }

    g_detaching.store(true, std::memory_order_release);
    const auto t0 = std::chrono::steady_clock::now();
    callDrain(tracker);
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - t0).count();
    CHECK(elapsedMs < 100);
    g_detaching.store(false, std::memory_order_release);

    // Unblock worker so normal teardown joins cleanly with zero leaks.
    { std::lock_guard gl(g_gateMutex);
      g_gateArmed.store(false, std::memory_order_release);
      g_gateOpen = true;
    }
    g_gateCond.notify_all();
  }
  CHECK(g_freedCount.load() == 150u);
}

// 5. Destructor without prior drainAsyncReleases() cleanly joins and frees 100% of queued items.
static void testDestructorJoinsCleanly() {
  resetModel();
  constexpr size_t kBatch = 500u;
  {
    MtlResidencyTracker tracker(1u, 2u);
    stageAndCommitRemovals(tracker, 0x400000u, kBatch, 1u, 512u);
    stageAndCommitRemovals(tracker, 0x410000u, kBatch, 2u, 512u);
    g_releaseDelayUs.store(20u, std::memory_order_release);
    tracker.releaseCommitted(1u);
    tracker.releaseCommitted(2u);
    // Destroy tracker directly while both batches are still running/queued.
  }
  g_releaseDelayUs.store(0u, std::memory_order_release);
  CHECK(g_checkedCount.load() == 2u * kBatch);
  CHECK(g_releasedCount.load() == 2u * kBatch);
  CHECK(g_freedCount.load() == 2u * kBatch);
  { std::lock_guard l(g_model);
    CHECK(g_hostToObj.empty());
  }
}

// 6. Concurrent allocCreated/allocDestroyed/pendingBytes/releaseCommitted/drainAsyncReleases
//    under TSan: byte accounting settles to zero with zero races.
static void testConcurrentAccounting() {
  resetModel();
  {
    MtlResidencyTracker tracker(1u, 2u);
    std::atomic<bool> stopReader{false};
    std::thread reader([&] {
      while (!stopReader.load(std::memory_order_acquire))
        (void) tracker.pendingBytes();
    });

    for (uint64_t round = 1u; round <= 4u; round++) {
      stageAndCommitRemovals(tracker, 0x600000u + obj_handle_t(round * 1000u), 200u, round, 256u);
      tracker.releaseCommitted(round);
    }
    callDrain(tracker);
    stopReader.store(true, std::memory_order_release);
    reader.join();

    CHECK(g_checkedCount.load() == 800u);
    CHECK(g_releasedCount.load() == 800u);
    CHECK(g_freedCount.load() == 800u);
    CHECK(tracker.pendingBytes() == 0u);
  }
}

// 7. s_detaching() == true at ~MtlResidencyTracker() with a stalled/dead worker: must detach
//    and return immediately without deadlock or std::terminate(). Run in a forked child before
//    the parent spawns any threads so the intentional detach leak does not interfere with the
//    parent's ASan/LSan leak check.
[[maybe_unused]] static void testDetachDestructorInChild() {
  if constexpr (!HasDrainAsyncReleases<MtlResidencyTracker>::value)
    return;
  const pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid < 0)
    return;

  if (pid == 0) {
    MtlResidencyTracker::s_detaching = &testDetaching;
    resetModel();

    alignas(MtlResidencyTracker) static unsigned char storage[sizeof(MtlResidencyTracker)];
    auto* tracker = new (storage) MtlResidencyTracker(1u, 2u);
    stageAndCommitRemovals(*tracker, 0x500000u, 150u, 1u);

    { std::lock_guard gl(g_gateMutex); g_gateCaller = std::this_thread::get_id(); }
    g_gateArmed.store(true, std::memory_order_release);
    tracker->releaseCommitted(1u);
    { std::unique_lock gl(g_gateMutex);
      if (!g_gateCond.wait_for(gl, std::chrono::seconds(2), [] { return g_gateEntered; }))
        _exit(2);
    }

    g_detaching.store(true, std::memory_order_release);
    std::atomic<bool> done{false};
    std::thread([tracker, &done] {
      callDrain(*tracker);
      tracker->~MtlResidencyTracker();
      done.store(true, std::memory_order_release);
    }).detach();

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!done.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(std::chrono::milliseconds(5));

    _exit(done.load(std::memory_order_acquire) ? 0 : 1);
  }

  int status = 0;
  CHECK(waitpid(pid, &status, 0) == pid);
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

int main() {
  MtlResidencyTracker::s_detaching = &testDetaching;

#ifndef RESIDENCY_ASYNC_TSAN
  // Fork while strictly single-threaded so the child can test the intentional detach leak
  // without disabling LSan in the parent process.
  testDetachDestructorInChild();
#endif

  testInlineFastPath();
  testBulk10kOffloadAndStrictOrder();
  testDrainBlocksUntilComplete();
  testDetachDrainNoDeadlock();
  testDestructorJoinsCleanly();
  testConcurrentAccounting();

  const int fails = g_fail.load();
  std::printf("residency_async_release_test: %s (%d failures)\n", fails ? "FAIL" : "ok", fails);
  return fails ? 1 : 0;
}
