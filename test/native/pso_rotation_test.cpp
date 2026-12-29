// The PSO archives' two generations (bridge/unix/pso_rotation.h) against a mock of Metal: a
// serializer that must not be written while a build uses it, and writes that take as long as the
// test wants. Runs under ASan/UBSan and, as pso_rotation_test_tsan, under ThreadSanitizer.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include "pso_rotation.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: FAIL: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

static constexpr uint64_t Second = 1000000000ull;

static void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

static void until(const std::function<bool()>& done) {
  for (int i = 0; i < 20000 && !done(); i++)
    sleepMs(1);
  CHECK(done());
}

struct Serializer {
  std::mutex mutex;
  std::vector<int> builds;
  std::atomic<int> building = { 0 };
  std::atomic<bool> writing = { false };
};

struct Bridge {
  pso_rotation rotation = PSO_ROTATION_INIT;
  std::unique_ptr<Serializer> pair[2][PSO_ROTATION_MAX_COMPILERS];
  std::vector<std::vector<int>> archives;   // the spare's owner only
  unsigned failed = 0;
  std::atomic<unsigned> writes = { 0 };
  std::atomic<bool> hold = { false }, fail = { false }, overlap = { false };
  std::thread thread;

  explicit Bridge(unsigned every, bool start = true, unsigned compilers = 1) {
    rotation.flush_every = every;
    rotation.compilers = compilers;
    for (auto& generation : pair)
      for (auto& p : generation) p = std::make_unique<Serializer>();
    if (start)
      thread = std::thread([this] {
        for (int g; (g = pso_rotation_next(&rotation)) >= 0; )
          finish(unsigned(g));
      });
  }

  ~Bridge() {
    if (thread.joinable()) {
      hold = false;
      const int g = pso_rotation_claim_exit(&rotation, 10 * Second);
      if (g >= 0) finish(unsigned(g));
      thread.join();
    }
  }

  Serializer& at(pso_seat s) { return *pair[s.generation][s.compiler]; }

  pso_seat begin() {
    const pso_seat seat = pso_rotation_lease(&rotation);
    at(seat).building++;
    if (at(seat).writing) overlap = true;
    return seat;
  }

  void end(pso_seat seat, int id) {
    Serializer& s = at(seat);
    { std::lock_guard<std::mutex> l(s.mutex); s.builds.push_back(id); }
    if (s.writing) overlap = true;
    s.building--;
    pso_rotation_release(&rotation, seat, true);
  }

  unsigned build(int id) { const pso_seat seat = begin(); end(seat, id); return seat.generation; }

  // As pso_flush_generation and pso_renew_pairs do: only the compilers that built something.
  void write(unsigned g) {
    for (unsigned c = 0; c < rotation.compilers; c++) {
      Serializer& s = *pair[g][c];
      s.writing = true;
      if (s.building) overlap = true;
      if (s.builds.size() != rotation.builds[g][c]) overlap = true;
      if (s.builds.empty()) { s.writing = false; continue; }
      writes++;
      while (hold) sleepMs(1);
      if (s.building) overlap = true;
      if (fail) failed++;
      else archives.push_back(s.builds);
      s.writing = false;
      pair[g][c] = std::make_unique<Serializer>();
    }
  }

  void finish(unsigned g) { write(g); pso_rotation_finish(&rotation); }
  void flush() { finish(pso_rotation_claim(&rotation)); }

  template<typename F> auto locked(F&& f) {
    pthread_mutex_lock(&rotation.mutex);
    auto v = f(rotation);
    pthread_mutex_unlock(&rotation.mutex);
    return v;
  }
  void idle() { until([this] { return locked([](auto& r) { return r.spare == PSO_SPARE_IDLE; }); }); }

  size_t archived() const {
    std::set<int> ids;
    size_t n = 0;
    for (auto& a : archives) { n += a.size(); ids.insert(a.begin(), a.end()); }
    CHECK(ids.size() == n);
    return n;
  }
};

// Builds go on while the other generation is written, however long that takes; flushes that fall
// due meanwhile become one, and no third generation exists.
static void slowWrite() {
  Bridge b(4);
  b.hold = true;
  unsigned first = 0;
  for (int i = 0; i < 4; i++) first = b.build(i);
  until([&] { return b.writes == 1; });
  for (int i = 4; i < 17; i++)
    CHECK(b.build(i) != first);
  CHECK(b.writes == 1 && pso_rotation_coalesced(&b.rotation) == 1);
  CHECK(pso_rotation_pending(&b.rotation) == 17);
  b.hold = false;
  until([&] { return b.writes == 2; });
  b.idle();
  CHECK(b.archives.size() == 2 && b.archives[0].size() == 4 && b.archives[1].size() == 13);
  CHECK(b.archived() == 17 && !pso_rotation_pending(&b.rotation) && !b.overlap);

  // Control: under the lock this replaces, a build has to wait for the write.
  pthread_rwlock_t lock = PTHREAD_RWLOCK_INITIALIZER;
  pthread_rwlock_wrlock(&lock);
  std::thread([&] { CHECK(pthread_rwlock_tryrdlock(&lock)); }).join();
  pthread_rwlock_unlock(&lock);
}

// A retired generation is written only after its last build, which is in the archive.
static void drain() {
  Bridge b(4);
  const pso_seat slow = b.begin();
  for (int i = 0; i < 4; i++) b.build(i);
  CHECK(b.locked([](auto& r) { return r.spare; }) == PSO_SPARE_QUEUED);
  CHECK(b.build(4) != slow.generation);
  sleepMs(20);
  CHECK(!b.writes);
  b.end(slow, 5);
  until([&] { return b.writes == 1; });
  b.idle();
  CHECK(b.archives[0].size() == 5 && !b.overlap && b.rotation.wait_ns);

  // Control: the mock sees a writer that doesn't wait.
  Bridge broken(4, false);
  const pso_seat seat = broken.begin();
  broken.write(seat.generation);
  CHECK(broken.overlap);
}

static void failure() {
  Bridge b(4);
  b.fail = true;
  for (int i = 0; i < 4; i++) b.build(i);
  until([&] { return b.writes == 1; });
  b.idle();
  CHECK(b.failed == 1 && b.archives.empty() && !pso_rotation_pending(&b.rotation));
  b.fail = false;
  for (int i = 4; i < 8; i++) b.build(i);
  until([&] { return b.writes == 2; });
  b.idle();
  CHECK(b.archived() == 4 && b.failed == 1);
}

// A synchronous flush returns with everything built before it written, and goes ahead of the
// flushes that fall due while it waits.
static void synchronous() {
  Bridge b(4);
  b.flush();
  CHECK(b.archives.empty());
  b.hold = true;
  for (int i = 0; i < 4; i++) b.build(i);
  until([&] { return b.writes == 1; });
  for (int i = 4; i < 10; i++) b.build(i);
  const pso_seat late = b.begin();
  std::thread flusher([&] { b.flush(); CHECK(b.archived() == 11); });
  until([&] { return b.locked([](auto& r) { return r.claims; }) == 1; });
  b.hold = false;
  until([&] { return b.locked([](auto& r) { return r.spare; }) == PSO_SPARE_CLAIMED; });
  CHECK(b.writes == 1);
  b.end(late, 10);
  flusher.join();
  CHECK(b.writes == 2 && !pso_rotation_pending(&b.rotation) && !b.overlap);
}

static uint64_t elapsed(const std::function<void()>& f) {
  const uint64_t start = pso_rotation_now();
  f();
  return pso_rotation_now() - start;
}

static void processExit() {
  { // The flush thread's write is waited for, then the rest is written; the thread ends.
    Bridge b(4);
    b.hold = true;
    for (int i = 0; i < 6; i++) b.build(i);
    until([&] { return b.writes == 1; });
    std::thread open([&] {
      until([&] { return b.locked([](auto& r) { return r.closed; }); });
      b.hold = false;
    });
    const int g = pso_rotation_claim_exit(&b.rotation, 10 * Second);
    CHECK(g >= 0);
    b.finish(unsigned(g));
    open.join();
    b.thread.join();
    CHECK(b.archived() == 6 && !b.overlap);
    // Builds after it neither wait nor make a flush fall due.
    for (int i = 6; i < 16; i++) b.build(i);
    CHECK(b.rotation.spare == PSO_SPARE_IDLE && b.writes == 2);
  }
  { // It ends while the flush is queued behind a build, and the thread still writes that one.
    Bridge b(4);
    const pso_seat slow = b.begin();
    for (int i = 0; i < 4; i++) b.build(i);
    CHECK(elapsed([&] { CHECK(pso_rotation_claim_exit(&b.rotation, 10 * Second) == -1); }) < 5 * Second);
    b.end(slow, 4);
    b.thread.join();
    CHECK(b.archived() == 5);
  }
  { // A thread killed in a build of the active generation; the idle flush thread ends.
    Bridge b(4);
    b.begin();
    CHECK(elapsed([&] { CHECK(pso_rotation_claim_exit(&b.rotation, 10 * Second) == -1); }) < 5 * Second);
    b.thread.join();
  }
  { // A thread killed in a synchronous flush.
    Bridge b(4, false);
    pso_rotation_claim(&b.rotation);
    CHECK(elapsed([&] { CHECK(pso_rotation_claim_exit(&b.rotation, 10 * Second) == -1); }) < 5 * Second);
  }
  { // A write that never ends, and a thread killed with the mutex.
    Bridge b(4, false);
    for (int i = 0; i < 4; i++) b.build(i);
    CHECK(pso_rotation_claim_exit(&b.rotation, Second / 50) == -1);
    pthread_mutex_lock(&b.rotation.mutex);
    std::thread([&] { CHECK(pso_rotation_claim_exit(&b.rotation, Second / 50) == -1); }).join();
    pthread_mutex_unlock(&b.rotation.mutex);
  }
}

// Several compilers: builds spread over them, and a generation is written only once none of them
// builds, one archive for each that built something.
static void compilers() {
  Bridge b(16, true, 4);
  std::vector<pso_seat> seats;
  unsigned perCompiler[4] = { };
  for (int i = 0; i < 16; i++) {
    seats.push_back(b.begin());
    CHECK(seats[i].generation == seats[0].generation);
    perCompiler[seats[i].compiler]++;
  }
  for (unsigned n : perCompiler) CHECK(n == 4);
  for (int i = 0; i < 15; i++) b.end(seats[i], i);
  const pso_seat slow = b.begin();                  // 15 builds: not due yet
  CHECK(slow.generation == seats[0].generation);
  b.end(seats[15], 15);
  CHECK(b.build(16) != slow.generation);            // due and retired, waiting for the slow one
  sleepMs(20);
  CHECK(!b.writes);
  b.end(slow, 17);
  until([&] { return b.writes == 4; });
  b.idle();
  CHECK(b.archives.size() == 4 && b.archived() == 17 && pso_rotation_pending(&b.rotation) == 1);

  b.flush();   // one compiler built one pipeline: one more archive, none for the idle three
  CHECK(b.archives.size() == 5 && b.archived() == 18 && !pso_rotation_pending(&b.rotation) && !b.overlap);
}

static void flushEvery() {
  CHECK(pso_rotation_flush_every(nullptr, 256, 4) == 1024);
  CHECK(pso_rotation_flush_every("0", 256, 1) == 256 && pso_rotation_flush_every("-1", 256, 1) == 256);
  CHECK(pso_rotation_flush_every("5", 256, 4) == 20);
  for (const char* huge : { "1073741824", "2147483648", "4294967296", "99999999999999999999" })
    CHECK(pso_rotation_flush_every(huge, 256, 4) >= 1u << 31);
}

static void stress(int Threads, unsigned compilerCount) {
  constexpr int Builds = 5000;
  Bridge b(16 * compilerCount, true, compilerCount);
  std::vector<std::thread> threads;
  for (int t = 0; t < Threads; t++)
    threads.emplace_back([&, t] { for (int i = 0; i < Builds; i++) b.build(t * Builds + i); });
  threads.emplace_back([&] { for (int i = 0; i < 100; i++) b.flush(); });
  for (auto& t : threads) t.join();
  const int g = pso_rotation_claim_exit(&b.rotation, 10 * Second);
  CHECK(g >= 0);
  b.finish(unsigned(g));
  b.thread.join();
  CHECK(b.archived() == size_t(Threads * Builds) && !b.overlap && !pso_rotation_pending(&b.rotation));
}

int main() {
  slowWrite();
  drain();
  failure();
  synchronous();
  processExit();
  compilers();
  flushEvery();
  stress(4, 1);
  stress(16, 4);
  printf("pso_rotation_test: ok\n");
}
