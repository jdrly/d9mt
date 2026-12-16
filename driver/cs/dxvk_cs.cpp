#include "dxvk_cs.h"

#include "../util/util_env.h"
#include "../util/util_exit_trace.h"
#include "../util/util_error.h"
#include "../util/log/log.h"

#include "../backend/mtl_profiler_scope.h"

namespace dxvk {

  DxvkCsChunk::DxvkCsChunk() {

  }


  DxvkCsChunk::~DxvkCsChunk() {
    this->reset();
  }


  void DxvkCsChunk::init(DxvkCsChunkFlags flags) {
    m_flags = flags;
  }


  void DxvkCsChunk::executeAll(MtlContext* ctx) {
    auto cmd = m_head;

    if (m_flags.test(DxvkCsChunkFlag::SingleUse)) {
      m_commandOffset = 0;

      while (cmd != nullptr) {
        auto next = cmd->next();
        cmd->exec(ctx);
        cmd->~DxvkCsCmd();
        cmd = next;
      }

      m_head = nullptr;
      m_next = &m_head;
    } else {
      while (cmd != nullptr) {
        cmd->exec(ctx);
        cmd = cmd->next();
      }
    }
  }


  void DxvkCsChunk::reset() {
    auto cmd = m_head;

    while (cmd != nullptr) {
      auto next = cmd->next();
      cmd->~DxvkCsCmd();
      cmd = next;
    }

    m_head = nullptr;
    m_next = &m_head;

    m_commandOffset = 0;
  }


  DxvkCsChunkPool::DxvkCsChunkPool() {

  }


  DxvkCsChunkPool::~DxvkCsChunkPool() {
    for (DxvkCsChunk* chunk : m_chunks)
      delete chunk;
  }


  DxvkCsChunk* DxvkCsChunkPool::allocChunk(DxvkCsChunkFlags flags) {
    DxvkCsChunk* chunk = nullptr;

    { std::lock_guard<dxvk::mutex> lock(m_mutex);

      if (m_chunks.size() != 0) {
        chunk = m_chunks.back();
        m_chunks.pop_back();
      }
    }

    if (!chunk)
      chunk = new DxvkCsChunk();

    chunk->init(flags);
    return chunk;
  }


  void DxvkCsChunkPool::freeChunk(DxvkCsChunk* chunk) {
    chunk->reset();

    std::lock_guard<dxvk::mutex> lock(m_mutex);
    m_chunks.push_back(chunk);
  }


  DxvkCsThread::DxvkCsThread(
    const Rc<MtlDevice>&   device,
    const Rc<MtlContext>&  context,
    bool                   queueWake)
  : m_device(device), m_context(context), m_queueWake(queueWake),
    m_thread([this] { threadFunc(); }) {

  }


  DxvkCsThread::~DxvkCsThread() {
    { std::unique_lock<dxvk::mutex> lock(m_mutex);
      m_stopped.store(true);
    }

    m_condOnAdd.notify_one();
    ExitScope trace("cs-join enter", "cs-join leave");
    m_thread.join();
  }


  uint64_t DxvkCsThread::dispatchChunk(DxvkCsChunkRef&& chunk) {
    uint64_t seq;

    { std::unique_lock<dxvk::mutex> lock(m_mutex);
      seq = ++m_queueOrdered.seqDispatch;

      const bool wake = shouldWake();
      auto& entry = m_queueOrdered.queue.emplace_back();
      entry.chunk = std::move(chunk);
      entry.seq = seq;

      if (wake)
        m_condOnAdd.notify_one();
    }

    return seq;
  }


  void DxvkCsThread::injectChunk(DxvkCsQueue queue, DxvkCsChunkRef&& chunk, bool synchronize) {
    uint64_t timeline = 0u;

    { std::unique_lock<dxvk::mutex> lock(m_mutex);
      auto& q = getQueue(queue);

      if (synchronize)
        timeline = ++q.seqDispatch;

      const bool wake = shouldWake();
      auto& entry = q.queue.emplace_back();
      entry.chunk = std::move(chunk);
      entry.seq = timeline;

      if (wake)
        m_condOnAdd.notify_one();

      if (queue == DxvkCsQueue::HighPriority) {
        m_hasHighPrio.store(true);
      }
    }

    if (synchronize)
      waitCounter(getCounter(queue), timeline);
  }


  void DxvkCsThread::waitCounter(std::atomic<uint64_t>& counter, uint64_t target) {
    if (m_queueWake) {
      if (counter.load(std::memory_order_acquire) >= target)
        return;
      m_syncWaiters.fetch_add(1u, std::memory_order_seq_cst);
      { std::unique_lock<dxvk::mutex> lock(m_counterMutex);
        m_condOnSync.wait(lock, [&] {
          return counter.load(std::memory_order_seq_cst) >= target;
        });
      }
      m_syncWaiters.fetch_sub(1u, std::memory_order_release);
    } else {
      std::unique_lock<dxvk::mutex> lock(m_counterMutex);
      m_condOnSync.wait(lock, [&] {
        return counter.load() >= target;
      });
    }
  }


  void DxvkCsThread::synchronize(uint64_t seq) {
    if (seq > m_seqOrdered.load(std::memory_order_acquire)) {
      if (seq == SynchronizeAll)
        seq = m_queueOrdered.seqDispatch;

      waitCounter(m_seqOrdered, seq);
    }
  }


  void DxvkCsThread::threadFunc() {
    env::setThreadName("dxvk-cs");

    std::vector<DxvkCsQueuedChunk> ordered;
    std::vector<DxvkCsQueuedChunk> highPrio;

    try {
      while (!m_stopped.load()) {
        { std::unique_lock<dxvk::mutex> lock(m_mutex);

          auto pred = [this] { return
              !m_queueOrdered.queue.empty()
              || !m_queueHighPrio.queue.empty()
              || m_stopped.load();
          };

          if (unlikely(!pred())) {
            backend::prof::bump(backend::prof::CntCsSleep);
            m_condOnAdd.wait(lock, [&] {
              return pred();
            });
          }

          std::swap(ordered, m_queueOrdered.queue);
          std::swap(highPrio, m_queueHighPrio.queue);

          m_hasHighPrio.store(false);
        }

        size_t orderedIndex = 0u;
        size_t highPrioIndex = 0u;

        while (highPrioIndex < highPrio.size() || orderedIndex < ordered.size()) {
          if (highPrioIndex >= highPrio.size() && m_hasHighPrio.load()) {
            highPrio.clear();
            highPrioIndex = 0u;

            std::unique_lock<dxvk::mutex> lock(m_mutex);
            std::swap(highPrio, m_queueHighPrio.queue);

            m_hasHighPrio.store(false);
          }

          bool isHighPrio = highPrioIndex < highPrio.size();
          auto& entry = isHighPrio ? highPrio[highPrioIndex++] : ordered[orderedIndex++];

          if (unlikely(backend::prof::g_profEnabled))
            backend::prof::countCsChunk(isHighPrio, entry.chunk->commandCount(), entry.chunk->byteCount());

          // D9MT_PROFILE: PROF csExec. Per chunk, so the chunk that rolls PROF's window over
          // is the only time that lands in the next window.
          { backend::prof::Scope execScope(backend::prof::CsExec);
            entry.chunk->executeAll(m_context.ptr());
          }

          if (entry.seq) {
            auto& counter = isHighPrio ? m_seqHighPrio : m_seqOrdered;
            if (m_queueWake) {
              counter.store(entry.seq, std::memory_order_seq_cst);
              if (unlikely(m_syncWaiters.load(std::memory_order_seq_cst) != 0u)) {
                std::lock_guard lock(m_counterMutex);
                m_condOnSync.notify_all();
              }
            } else {
              std::lock_guard lock(m_counterMutex);
              counter.store(entry.seq);
              m_condOnSync.notify_all();
            }
          }

          entry.chunk = DxvkCsChunkRef();
        }

        ordered.clear();
        highPrio.clear();
      }
    } catch (const DxvkError& e) {
      Logger::err("Exception on CS thread!");
      Logger::err(e.message());
    }
  }

}
