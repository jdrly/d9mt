#pragma once

#include <dlfcn.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

/* WINE_HEAT_PROF_HITCH: presented frames' boundaries for Wine's hitch profiler, which exports
 * heat_prof_frame from ntdll.so. Times are CLOCK_UPTIME_RAW nanoseconds. */
#define HEAT_PROF_FRAME_DX9 1u

typedef void (*heat_prof_frame_fn)(uint64_t begin_ns, uint64_t end_ns, uint32_t flags);

/* Written once, before the bridge's first unix call. */
static heat_prof_frame_fn heat_prof_frame_hook;

static inline void
heat_prof_init(void) {
  const char *hitch = getenv("WINE_HEAT_PROF_HITCH");
  if (hitch && *hitch)
    heat_prof_frame_hook = (heat_prof_frame_fn)dlsym(RTLD_DEFAULT, "heat_prof_frame");
}

/* A device presents from its own CS thread, so the previous end is per thread: two devices never
 * mix their frames. A thread's first present has no begin yet and reports nothing. */
static __attribute__((noinline, cold)) void
heat_prof_report(void) {
  static __thread uint64_t previous_end_ns;
  const uint64_t begin_ns = previous_end_ns;
  previous_end_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  if (begin_ns)
    heat_prof_frame_hook(begin_ns, previous_end_ns, HEAT_PROF_FRAME_DX9);
}

static inline void
heat_prof_presented(void) {
  if (__builtin_expect(heat_prof_frame_hook != NULL, 0))
    heat_prof_report();
}
