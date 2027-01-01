#include "mtl_residency.h"

#include <algorithm>
#include <deque>
#include <memory>
#include <windows.h>

#include "../util/log/log.h"
#include "../util/thread.h"
#include "../util/util_exit_trace.h"
#ifdef _WIN32
#include "../util/util_env.h"
#endif

namespace dxvk::backend {

  bool (*MtlResidencyTracker::s_detaching)() = &this_thread::isInModuleDetachment;

  namespace {

    // The tracker's mutex, never waited for while the process detaches (#63). ExitProcess kills
    // every other thread before DLL detach, and a compile worker or prewarm thread killed inside
    // pipelineCreated (or the CS thread inside any other call) leaves the mutex held for good.
    // So when the lock is taken during detach, the owner is dead: the caller skips its work and
    // leaks what it would have released (the OS reclaims it at exit). Uncontended, this is one
    // try_lock, as cheap as a lock; the detach check runs only on contention.
    template<typename Mutex>
    class DetachSafeLock {
    public:
      DetachSafeLock(Mutex& mutex, bool (*detaching)())
      : m_mutex(mutex) {
        if (likely(m_mutex.try_lock()))
          m_owns = true;
        else if (!detaching()) {
          m_mutex.lock();
          m_owns = true;
        }
      }
      ~DetachSafeLock() {
        if (m_owns)
          m_mutex.unlock();
      }
      DetachSafeLock(const DetachSafeLock&) = delete;
      DetachSafeLock& operator = (const DetachSafeLock&) = delete;
      explicit operator bool () const { return m_owns; }
    private:
      Mutex& m_mutex;
      bool   m_owns = false;
    };

  }

  struct MtlResidencyTracker::AsyncReleaser {
    dxvk::mutex                             mutex;
    dxvk::condition_variable                workCond;
    dxvk::condition_variable                drainedCond;
    std::deque<std::vector<PendingRemoval>> queue;
    bool                                    busy = false;
    bool                                    stop = false;
    dxvk::thread                            thread;
  };

  MtlResidencyTracker::MtlResidencyTracker(obj_handle_t device, obj_handle_t queue, bool batchCommits)
  : m_queue(queue), m_batchCommits(batchCommits) {
    WMTResidencySetInfo info = {};
    m_set = WmtResidencySet::adopt(MTLDevice_newResidencySet(device, &info));

    if (!m_set) {
      Logger::err("MtlResidencyTracker: newResidencySet failed");
      return;
    }

    MTLResidencySet_requestResidency(m_set.handle());

    // Queue-level attach covers all command buffers committed to the queue (32-sets-per-queue limit applies).
    MTL4CommandQueue_addResidencySet(m_queue, m_set.handle());
  }

  MtlResidencyTracker::~MtlResidencyTracker() {
    ExitScope trace("residency enter", "residency leave");
    serialRetiredImpl(~0ull, false);

    // Pipelines: out of the set and committed (with the retired allocations) before they are released.
    std::vector<obj_handle_t> psos;
    if (DetachSafeLock lock(m_mutex, s_detaching); lock) {
      if (m_set) {
        for (obj_handle_t pso : m_psos)
          MTLResidencySet_removeAllocation(m_set.handle(), pso);
      }
      if (!m_psos.empty())
        m_dirty = true;
      psos.swap(m_psos);
      m_psoCount = 0u;
    }
    beforeSubmit(0u);
    releaseCommittedImpl(~0ull, false);
    drainAsyncReleases();
    stopAsyncReleaser();
    for (obj_handle_t pso : psos)
      NSObject_release(pso);

    DetachSafeLock lock(m_mutex, s_detaching);
    if (!lock) {
      // Detaching, the owner is dead: the set and the layer sets are leaked (not released by
      // m_set's destructor either).
      (void) m_set.detach();
      return;
    }
    if (m_set)
      MTL4CommandQueue_removeResidencySet(m_queue, m_set.handle());
    for (obj_handle_t set : m_attachedLayerSets) {
      MTL4CommandQueue_removeResidencySet(m_queue, set);
      NSObject_release(set);
    }
    m_attachedLayerSets.clear();
  }

  void MtlResidencyTracker::allocCreated(obj_handle_t alloc, uint64_t bytes) {
    if (!alloc || !m_set)
      return;

    DetachSafeLock lock(m_mutex, s_detaching);
    if (!lock)
      return;
    MTLResidencySet_addAllocation(m_set.handle(), alloc);
    m_dirty = true;
    m_adds++;
    m_residentBytes += bytes;
  }

  void MtlResidencyTracker::pipelineCreated(obj_handle_t pso) {
    if (!pso || !m_set)
      return;

    DetachSafeLock lock(m_mutex, s_detaching);
    if (!lock)
      return;
    NSObject_retain(pso);
    MTLResidencySet_addAllocation(m_set.handle(), pso);
    m_psos.push_back(pso);
    m_dirty = true;
    m_psoCount++;
  }

  void MtlResidencyTracker::allocDestroyed(obj_handle_t alloc, void* hostMem, uint64_t lastUseSerial, uint64_t bytes) {
    if (!alloc) {
      if (hostMem)
        VirtualFree(hostMem, 0, MEM_RELEASE);
      return;
    }

    DetachSafeLock lock(m_mutex, s_detaching);
    if (!lock)
      return;  // detaching: alloc and hostMem are leaked
    m_pending.push_back({ alloc, hostMem, lastUseSerial, bytes });
    m_pendingCount = m_pending.size();
    m_pendingBytes += bytes;
  }

  bool MtlResidencyTracker::beforeSubmit(uint64_t commitSerial) {
    if (!m_set)
      return true;

    DetachSafeLock lock(m_mutex, s_detaching);
    if (!lock)
      return false;
    if (m_dirty)
      commitLocked(m_lastSubmitSerial);
    m_lastSubmitSerial = std::max(m_lastSubmitSerial, commitSerial);
    return true;
  }

  void MtlResidencyTracker::releaseBatch(const std::vector<PendingRemoval>& batch) {
    // Order matters: set removal + commit (beforeSubmit) -> object release ->
    // host free, so the Metal buffer dies before its bytesNoCopy memory.
    for (const PendingRemoval& p : batch) {
      lifetime::checkRelease(p.alloc, "texture");
      NSObject_release(p.alloc);
      if (p.hostMem)
        VirtualFree(p.hostMem, 0, MEM_RELEASE);
      m_pendingBytes -= p.bytes;
    }
  }

  void MtlResidencyTracker::asyncReleaseLoop(AsyncReleaser* async) {
#ifdef _WIN32
    env::setThreadName("d9mt-release");
#endif
    std::unique_lock<dxvk::mutex> lock(async->mutex);
    for (;;) {
      async->workCond.wait(lock, [async] {
        return async->stop || !async->queue.empty();
      });
      if (async->queue.empty()) {
        if (async->stop)
          return;
        continue;
      }
      { std::vector<PendingRemoval> batch = std::move(async->queue.front());
        async->queue.pop_front();
        async->busy = true;
        lock.unlock();

        releaseBatch(batch);
      }

      lock.lock();
      async->busy = false;
      if (async->queue.empty())
        async->drainedCond.notify_all();
    }
  }

  void MtlResidencyTracker::drainAsyncReleases() {
    AsyncReleaser* async = m_async.load(std::memory_order_acquire);
    if (!async || s_detaching())
      return;

    std::unique_lock<dxvk::mutex> lock(async->mutex, std::defer_lock);
    if (!lock.try_lock()) {
      if (s_detaching())
        return;
      lock.lock();
    }
    async->drainedCond.wait(lock, [async] {
      return (async->queue.empty() && !async->busy) || s_detaching();
    });
  }

  void MtlResidencyTracker::stopAsyncReleaser() {
    AsyncReleaser* async = m_async.exchange(nullptr, std::memory_order_acq_rel);
    if (!async)
      return;

    // Process exit (#63): ExitProcess may have killed the worker while holding
    // async->mutex or mid-batch; detach and leak so teardown never deadlocks.
    if (s_detaching()) {
      if (async->thread.joinable())
        async->thread.detach();
      return;
    }

    { std::lock_guard<dxvk::mutex> lock(async->mutex);
      async->stop = true;
    }
    async->workCond.notify_all();
    if (async->thread.joinable())
      async->thread.join();
    delete async;
  }

  void MtlResidencyTracker::releaseCommitted(uint64_t completedSerial) {
    releaseCommittedImpl(completedSerial, true);
  }

  void MtlResidencyTracker::releaseCommittedImpl(uint64_t completedSerial, bool allowAsync) {
    std::vector<PendingRemoval> released;
    AsyncReleaser* wakeAsync = nullptr;

    { DetachSafeLock lock(m_mutex, s_detaching);
      if (!lock || m_committedHead >= m_committed.size() || m_committed[m_committedHead].commitSerial > completedSerial)
        return;
      if (m_committed.back().commitSerial <= completedSerial) {
        if (m_committedHead == 0u) {
          released.swap(m_committed);
        } else {
          released.assign(m_committed.begin() + m_committedHead, m_committed.end());
          m_committed.clear();
          m_committedHead = 0u;
        }
      } else {
        auto begin = m_committed.begin() + m_committedHead;
        auto end = std::upper_bound(begin, m_committed.end(), completedSerial,
          [] (uint64_t serial, const PendingRemoval& p) { return serial < p.commitSerial; });
        released.assign(begin, end);
        m_committedHead = size_t(end - m_committed.begin());
        if (m_committedHead * 2u >= m_committed.size()) {
          m_committed.erase(m_committed.begin(), m_committed.begin() + m_committedHead);
          m_committedHead = 0u;
        }
      }

      if (allowAsync && released.size() > kAsyncReleaseThreshold && !s_detaching()) {
        AsyncReleaser* async = m_async.load(std::memory_order_relaxed);
        if (!async) {
          try {
            auto created = std::make_unique<AsyncReleaser>();
            created->thread = dxvk::thread([this, ptr = created.get()] { asyncReleaseLoop(ptr); });
            async = created.release();
            m_async.store(async, std::memory_order_release);
          } catch (...) {
            // Fall back to inline release if worker creation fails.
          }
        }
        if (async) {
          DetachSafeLock asyncLock(async->mutex, s_detaching);
          if (asyncLock && !async->stop) {
            async->queue.push_back(std::move(released));
            wakeAsync = async;
          }
        }
      }
    }

    if (wakeAsync) {
      wakeAsync->workCond.notify_one();
      return;
    }

    releaseBatch(released);
  }

  void MtlResidencyTracker::serialRetired(uint64_t completedSerial) {
    serialRetiredImpl(completedSerial, true);
  }

  void MtlResidencyTracker::serialRetiredImpl(uint64_t completedSerial, bool allowAsync) {
    if (!m_set)
      return;

    releaseCommittedImpl(completedSerial, allowAsync);

    { DetachSafeLock lock(m_mutex, s_detaching);
      if (!lock || !retireLocked(completedSerial) || m_batchCommits)
        return;
      // Legacy: commit the removals right away, as before batching.
      commitLocked(m_lastSubmitSerial);
    }
    releaseCommittedImpl(completedSerial, allowAsync);
  }

  bool MtlResidencyTracker::retireLocked(uint64_t completedSerial) {
    if (m_pending.empty())
      return false;

    size_t write = 0u, due = 0u;
    for (size_t i = 0u; i < m_pending.size(); i++) {
      const PendingRemoval& p = m_pending[i];
      if (p.serial <= completedSerial) {
        MTLResidencySet_removeAllocation(m_set.handle(), p.alloc);
        m_residentBytes -= p.bytes;
        m_removed.push_back(p);
        due++;
      } else {
        if (write != i)
          m_pending[write] = p;
        write++;
      }
    }
    m_pending.resize(write);
    m_pendingCount = write;

    if (due) {
      m_dirty = true;
      m_removes += due;
    }
    return due != 0u;
  }

  void MtlResidencyTracker::commitLocked(uint64_t commitSerial) {
    MTLResidencySet_commit(m_set.handle());
    m_dirty = false;
    m_commits++;
    for (auto& p : m_removed)
      p.commitSerial = commitSerial;
    m_committed.insert(m_committed.end(), m_removed.begin(), m_removed.end());
    m_removed.clear();
  }

  bool MtlResidencyTracker::attachLayer(obj_handle_t layer) {
    if (!layer)
      return false;

    obj_handle_t set = MetalLayer_residencySet(layer);
    if (!set)
      return false;

    DetachSafeLock lock(m_mutex, s_detaching);
    if (!lock)
      return false;
    for (obj_handle_t s : m_attachedLayerSets) {
      if (s == set)
        return true;
    }
    // (the layer owns it: retained, so it outlives the layer until the queue lets go of it)
    NSObject_retain(set);
    MTL4CommandQueue_addResidencySet(m_queue, set);
    m_attachedLayerSets.push_back(set);
    return true;
  }

  obj_handle_t MtlResidencyTracker::detachLayer(obj_handle_t layer) {
    if (!layer)
      return 0u;

    obj_handle_t set = MetalLayer_residencySet(layer);
    if (!set)
      return 0u;

    DetachSafeLock lock(m_mutex, s_detaching);
    if (!lock)
      return 0u;
    for (size_t i = 0u; i < m_attachedLayerSets.size(); i++) {
      if (m_attachedLayerSets[i] == set) {
        m_attachedLayerSets.erase(m_attachedLayerSets.begin() + i);
        return set;
      }
    }
    return 0u;
  }

  void MtlResidencyTracker::removeLayerSet(obj_handle_t set) {
    if (!set)
      return;
    MTL4CommandQueue_removeResidencySet(m_queue, set);
    NSObject_release(set);
  }

}
