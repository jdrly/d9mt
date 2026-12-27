// The last reference to a COM object dropped during DLL_PROCESS_DETACH (#164). ExitProcess has
// ended every other thread by then, wherever it was, so a lock one of them held is never released
// and a job one of them ran never finishes. A parked thread stands in for an ended one.
// Hangs (alarm) without the detach checks in com_object.h and dxvk_cs.cpp.
//   test/native/cs_chunk/run.sh
#include <cstdio>
#include <future>
#include <unistd.h>
#include "dxvk_cs.h"
#include "mtl_compile.h"
#include "com/com_object.h"
#include "log/log.h"

using namespace dxvk;

void dxvk::env::setThreadName(const std::string&) { }
void dxvk::Logger::err(const std::string&) { std::abort(); }

#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d: %s\n", __LINE__, #x); std::_Exit(1); } } while (0)

struct Base { virtual ~Base() { } };

static unsigned destroyed = 0;

struct Device : ComObject<Base> {
  ~Device() { destroyed++; }
  DxvkCsChunkPool   pool;
  DxvkCsThread      cs = { nullptr, nullptr };
  MtlCompileWorkers workers = MtlCompileWorkers(1);

  template<typename F>
  DxvkCsChunkRef chunk(F&& command) {
    DxvkCsChunkRef result(pool.allocChunk(DxvkCsChunkFlag::SingleUse), &pool);
    CHECK(result->push(command));
    return result;
  }
};

struct Job : MtlCompileTask {
  std::function<void()> fn;
  explicit Job(std::function<void()> f) : fn(std::move(f)) { }
  void run() override { fn(); }
};

[[noreturn]] static void park(std::promise<void>& parked) {
  parked.set_value();
  for (;;)
    pause();
}

static Device* create() {
  auto* device = new Device();
  device->AddRef();
  return device;
}

int main() {
  alarm(20);
  std::promise<void> ended[3];  // until _Exit: a parked thread may still be inside set_value()

  create()->Release();
  CHECK(destroyed == 1);

  { // the CS thread ended inside a command
    auto* device = create();
    device->cs.dispatchChunk(device->chunk([&](MtlContext*) { park(ended[0]); }));
    ended[0].get_future().wait();
    this_thread::g_moduleDetachment = true;
    device->cs.synchronize(DxvkCsThread::SynchronizeAll);
    device->cs.injectChunk(DxvkCsQueue::HighPriority, device->chunk([](MtlContext*) { }), true);
    CHECK(device->Release() == 0);
    this_thread::g_moduleDetachment = false;
  }

  { // the CS thread ended holding its queue's lock
    auto* device = create();
    device->cs.dispatchChunk(device->chunk([&](MtlContext*) {
      device->cs.m_mutex.lock();
      park(ended[1]);
    }));
    ended[1].get_future().wait();
    this_thread::g_moduleDetachment = true;
    CHECK(device->Release() == 0);
    this_thread::g_moduleDetachment = false;
  }

  { // a compile worker ended inside a build
    auto* device = create();
    device->workers.submit(new Job([&] { park(ended[2]); }), true);
    ended[2].get_future().wait();
    this_thread::g_moduleDetachment = true;
    CHECK(device->Release() == 0);
  }

  CHECK(destroyed == 1);
  std::puts("detach_test: ok");
  std::fflush(stdout);
  std::_Exit(0);
}
