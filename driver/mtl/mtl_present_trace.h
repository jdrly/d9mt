#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

namespace dxvk::screen {

  enum class TraceMode { Off, On, Invalid };

  inline TraceMode parseTrace(const char* value) {
    if (!value || (value[0] == '0' && !value[1]))
      return TraceMode::Off;
    return value[0] == '1' && !value[1] ? TraceMode::On : TraceMode::Invalid;
  }

  class PresentTrace {
  public:

    static uint64_t now() {
      return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    struct App {
      uint64_t frameId, enter, returned;
    };

    struct Task {
      uint64_t frameId, dequeue, waitNs, submit, outstanding, seq;
      bool hidden;
    };

    static constexpr uint32_t Capacity = 2048;

    void returned(uint64_t frameId, uint64_t enter, uint64_t end) {
      m_app[frameId % Capacity] = { frameId, enter, end };
    }

    void dequeue(uint64_t frameId, uint64_t time) {
      m_task = { frameId, time, 0, 0, 0, 0, false };
    }

    void acquired(uint64_t ns) {
      m_task.waitNs = ns;
    }

    void skipped(bool hidden) {
      m_task.hidden = hidden;
      publish();
    }

    void submitted(bool marker, uint64_t time, uint64_t serial, uint64_t completed) {
      m_task.submit = time;
      m_task.outstanding = serial > completed ? serial - completed : 0;
      m_seq += marker ? 2 : 1;
      m_task.seq = m_seq;
      publish();
    }

    template<typename Add>
    void retire(uint64_t count, Add add) {
      m_retired += count;
      uint32_t read = m_read.load(std::memory_order_relaxed);
      const uint32_t end = m_written.load(std::memory_order_acquire);
      while (read != end) {
        const auto& task = m_tasks[read % Capacity];
        if (task.seq > m_retired)
          break;
        const auto& app = m_app[task.frameId % Capacity];
        add(task, app.frameId == task.frameId ? &app : nullptr);
        ++read;
      }
      m_read.store(read, std::memory_order_release);
    }

    uint32_t takeOverflow() {
      return m_overflow.exchange(0);
    }

  private:

    void publish() {
      const uint32_t pos = m_written.load(std::memory_order_relaxed);
      if (pos - m_read.load(std::memory_order_acquire) == Capacity) {
        m_overflow.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      m_tasks[pos % Capacity] = m_task;
      m_written.store(pos + 1, std::memory_order_release);
    }

    App m_app[Capacity] = {};
    Task m_tasks[Capacity];
    Task m_task;
    uint64_t m_seq = 0;
    uint64_t m_retired = 0;
    std::atomic<uint32_t> m_read{0}, m_written{0}, m_overflow{0};

  };

}
