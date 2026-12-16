#pragma once

#include <stdint.h>
#include <stddef.h>
#include <math.h>

struct OverlayCommit {
  double start, end;
};

enum { OverlayMaxCommits = 64 };

struct OverlayFrame {
  uint64_t id;
  unsigned count, pending;
  struct OverlayCommit commits[OverlayMaxCommits];
};

struct OverlayTiming {
  struct OverlayFrame frames[8];
};

static inline struct OverlayCommit*
overlay_reserve(struct OverlayFrame *frame, uint64_t id) {
  if (frame->id != id) {
    if (__atomic_load_n(&frame->pending, __ATOMIC_ACQUIRE)) {
      frame->id = id;
      frame->count = OverlayMaxCommits + 1;
      return NULL;
    }
    frame->id = id;
    frame->count = 0;
  }
  if (frame->count >= OverlayMaxCommits) {
    frame->count = OverlayMaxCommits + 1;
    return NULL;
  }
  __atomic_fetch_add(&frame->pending, 1, __ATOMIC_RELAXED);
  return &frame->commits[frame->count++];
}

static inline void
overlay_complete(struct OverlayFrame *frame, struct OverlayCommit *commit, double start, double end) {
  commit->start = start;
  commit->end = end;
  __atomic_fetch_sub(&frame->pending, 1, __ATOMIC_RELEASE);
}

static inline double
overlay_span(const struct OverlayTiming *timing, uint64_t id) {
  for (unsigned age = 1; age < 8 && age < id; ++age) {
    const struct OverlayFrame *frame = &timing->frames[(id - age) % 8];
    if (frame->id != id - age || !frame->count || frame->count > OverlayMaxCommits)
      return 0;
    if (__atomic_load_n(&frame->pending, __ATOMIC_ACQUIRE))
      continue;
    struct OverlayCommit sorted[OverlayMaxCommits];
    for (unsigned i = 0; i < frame->count; ++i) {
      struct OverlayCommit c = frame->commits[i];
      if (!(c.start > 0 && c.end > c.start && isfinite(c.end)))
        return 0;
      unsigned j = i;
      while (j && sorted[j - 1].start > c.start) {
        sorted[j] = sorted[j - 1];
        --j;
      }
      sorted[j] = c;
    }
    double active = 0, end = 0;
    for (unsigned i = 0; i < frame->count; ++i) {
      struct OverlayCommit c = sorted[i];
      if (c.end > end) {
        active += c.end - (c.start > end ? c.start : end);
        end = c.end;
      }
    }
    return active * 1000;
  }
  return 0;
}
