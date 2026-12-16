#include <cassert>
#include <future>
#include <unistd.h>
#include "dxvk_cs.h"
#include "util_env.h"
#include "util_exit_trace.h"
#include "log/log.h"

using namespace dxvk;

void dxvk::env::setThreadName(const std::string&) { }
void dxvk::Logger::err(const std::string&) { std::abort(); }

unsigned notifications = 0;
std::atomic<unsigned> syncNotifications = { 0 };
std::atomic<bool> joining = false;

int main() {
  alarm(60);
  DxvkCsChunkPool pool;
  auto chunk = [&](auto command) {
    DxvkCsChunkRef result(pool.allocChunk(DxvkCsChunkFlag::SingleUse), &pool);
    assert(result->push(command));
    return result;
  };

  for (bool wake : {false, true}) {
    DxvkCsThread cs(nullptr, nullptr, wake);
    for (bool highFirst : {false, true}) {
      std::promise<void> started, resume;
      cs.dispatchChunk(chunk([&](MtlContext*) {
        started.set_value();
        resume.get_future().wait();
      }));
      started.get_future().wait();
      const auto before = notifications;
      unsigned executed = 0;
      auto count = [&](MtlContext*) { ++executed; };
      if (highFirst)
        cs.injectChunk(DxvkCsQueue::HighPriority, chunk(count), false);
      else
        cs.dispatchChunk(chunk(count));
      cs.injectChunk(DxvkCsQueue::HighPriority, chunk(count), false);
      const auto seq = cs.dispatchChunk(chunk(count));
      assert(notifications - before == (wake ? 1 : 3));
      resume.set_value();
      cs.synchronize(seq);
      assert(executed == 3);
    }

    { // Unwaited chunks skip consumer notify_all when queueWake is enabled.
      const unsigned syncBefore = syncNotifications.load(std::memory_order_relaxed);
      std::promise<void> batchDone;
      constexpr unsigned batchCount = 32;
      for (unsigned i = 0; i < batchCount; i++)
        cs.dispatchChunk(chunk([](MtlContext*) { }));
      cs.dispatchChunk(chunk([&](MtlContext*) { batchDone.set_value(); }));
      batchDone.get_future().wait();
      const auto syncDelta = syncNotifications.load(std::memory_order_relaxed) - syncBefore;
      if (wake)
        assert(syncDelta == 0);
      else
        assert(syncDelta >= batchCount);
    }

    constexpr unsigned rounds = 2000;
    auto inject = [&](DxvkCsQueue queue) {
      unsigned done = 0;
      for (unsigned i = 1; i <= rounds; i++) {
        cs.injectChunk(queue, chunk([&](MtlContext*) { ++done; }), true);
        assert(done == i);
      }
    };
    inject(DxvkCsQueue::HighPriority);
    std::thread high(inject, DxvkCsQueue::HighPriority);
    std::thread ordered(inject, DxvkCsQueue::Ordered);
    unsigned done = 0;
    for (unsigned i = 1; i <= rounds; i++) {
      auto seq = cs.dispatchChunk(chunk([&](MtlContext*) { ++done; }));
      cs.synchronize(seq);
      assert(done == i);
    }
    ordered.join();
    high.join();
  }

  exitSink = [](const char*) { joining.store(true); };
  for (bool wake : {false, true}) {
    joining.store(false);
    std::promise<void> active;
    unsigned before;
    {
      DxvkCsThread cs(nullptr, nullptr, wake);
      cs.dispatchChunk(chunk([&](MtlContext*) {
        active.set_value();
        while (!joining.load())
          std::this_thread::yield();
      }));
      active.get_future().wait();
      cs.injectChunk(DxvkCsQueue::HighPriority, chunk([](MtlContext*) { }), false);
      cs.dispatchChunk(chunk([](MtlContext*) { }));
      before = notifications;
    }
    assert(notifications == before + 1);
  }
}
