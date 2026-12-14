#pragma once

#include "../mtl/mtl_types.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>

namespace dxvk {

  class FrameLead {
    explicit FrameLead(uint32_t limit) : m_limit(limit) { }

  public:
    static std::shared_ptr<FrameLead> create(uint32_t limit) {
      return limit && limit <= 3 ? std::shared_ptr<FrameLead>(new FrameLead(limit)) : nullptr;
    }

    uint64_t tryReserve() {
      std::lock_guard lock(m_mutex);
      if (m_closed || m_count == m_limit)
        return 0;
      m_frames[m_count++] = { ++m_id, 0 };
      return m_id;
    }

    void resolve(uint64_t id, uint64_t submitted) {
      std::lock_guard lock(m_mutex);
      for (uint32_t i = 0; i < m_count; ++i) {
        if (m_frames[i].id == id) {
          if (submitted)
            m_frames[i].serial = submitted;
          else
            remove(i);
          m_changed.notify_all();
          return;
        }
      }
    }

    void reset(bool close = false) {
      std::lock_guard lock(m_mutex);
      m_closed = close;
      m_count = 0;
      m_changed.notify_all();
    }

    template<typename Wait, typename Stop>
    FrameWait waitForRoom(Wait waitSlice, Stop stop,
                          std::chrono::milliseconds budget = std::chrono::seconds(10)) {
      using Clock = std::chrono::steady_clock;
      const auto deadline = Clock::now() + budget;
      std::unique_lock lock(m_mutex);
      while (!m_closed && m_count == m_limit) {
        if (stop())
          return FrameWait::Cancelled;
        if (Clock::now() >= deadline)
          return FrameWait::Pending;
        const auto oldest = m_frames[0];
        if (!oldest.serial) {
          m_changed.wait_for(lock, std::chrono::milliseconds(16));
          continue;
        }
        lock.unlock();
        const auto result = waitSlice(oldest.serial);
        if (result == FrameWait::Cancelled)
          return result;
        lock.lock();
        if (result == FrameWait::Complete && m_count && m_frames[0].id == oldest.id) {
          remove(0);
          m_changed.notify_all();
        }
      }
      return m_closed ? FrameWait::Cancelled : FrameWait::Complete;
    }

  private:
    struct Frame {
      uint64_t id;
      uint64_t serial;
    };

    void remove(uint32_t index) {
      for (uint32_t i = index + 1; i < m_count; ++i)
        m_frames[i - 1] = m_frames[i];
      --m_count;
    }

    const uint32_t m_limit;
    std::mutex m_mutex;
    std::condition_variable m_changed;
    Frame m_frames[3];
    uint32_t m_count = 0;
    uint64_t m_id = 0;
    bool m_closed = false;
  };

}
