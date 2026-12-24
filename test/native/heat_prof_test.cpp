// Native test of the bridge's hitch-profiler hook (bridge/unix/heat_prof.h, the production code):
// dlsym and the clock are counted, and heat_prof_frame below stands in for ntdll.so's.
#include <dlfcn.h>
#include <time.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

static int g_dlsyms = 0, g_clocks = 0;
static const char* g_symbol = nullptr;
static uint64_t g_now = 1000;

static void* countedDlsym(void* handle, const char* name) {
  g_dlsyms++;
  return dlsym(handle, g_symbol ? g_symbol : name);
}

static uint64_t countedClock() {
  g_clocks++;
  return g_now += 10;
}

#undef CLOCK_UPTIME_RAW
#define CLOCK_UPTIME_RAW
#define clock_gettime_nsec_np countedClock
#define dlsym countedDlsym
#include "heat_prof.h"
#undef dlsym

struct Frame { uint64_t begin, end; uint32_t flags; };
static std::vector<Frame> g_frames;

extern "C" __attribute__((visibility("default"), used))
void heat_prof_frame(uint64_t begin_ns, uint64_t end_ns, uint32_t flags) {
  g_frames.push_back({ begin_ns, end_ns, flags });
}

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

static void present(int n) {
  while (n--)
    heat_prof_presented();
}

int main() {
  // Unset or empty: no lookup, no clock, no call
  unsetenv("WINE_HEAT_PROF_HITCH");
  heat_prof_init();
  present(3);
  setenv("WINE_HEAT_PROF_HITCH", "", 1);
  heat_prof_init();
  present(3);
  CHECK(g_dlsyms == 0 && g_clocks == 0 && g_frames.empty());

  // Set, on a Wine without the profiler
  setenv("WINE_HEAT_PROF_HITCH", "1", 1);
  g_symbol = "heat_prof_frame_absent";
  heat_prof_init();
  present(3);
  CHECK(g_dlsyms == 1 && g_clocks == 0 && g_frames.empty());

  // Set: each present after the first reports the frame since the previous one
  g_symbol = nullptr;
  heat_prof_init();
  present(3);
  CHECK(g_dlsyms == 2 && g_clocks == 3 && g_frames.size() == 2);
  for (const Frame& f : g_frames)
    CHECK(f.begin < f.end && f.flags == 1u);
  CHECK(g_frames.size() == 2 && g_frames[0].end == g_frames[1].begin);

  // Another device's thread starts its own frames
  std::thread([] { present(2); }).join();
  CHECK(g_frames.size() == 3 && g_frames[2].begin > g_frames[1].end);
  present(1);
  CHECK(g_frames.size() == 4 && g_frames[3].begin == g_frames[1].end);

  if (!g_fail)
    std::printf("heat_prof_test: ok\n");
  return g_fail != 0;
}
