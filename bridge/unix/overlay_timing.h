#pragma once

#include <stdint.h>
#include <stddef.h>
#include <math.h>

#include "../winemetal.h"

struct OverlayCommit {
  double start, end;
};

enum {
  OverlayMaxCommits = 64,
  OverlayTooMany,
  OverlaySlotBusy, /* commits of the slot's last frame are still pending: this frame can't be measured */
};

struct OverlayFrame {
  uint64_t id, number;
  unsigned count, pending, failed, reported;
  struct OverlayCommit commits[OverlayMaxCommits];
};

struct OverlayTiming {
  struct OverlayFrame frames[8];
};

static inline struct OverlayCommit*
overlay_reserve(struct OverlayFrame *frame, uint64_t id) {
  if (frame->id != id) {
    frame->id = id;
    frame->reported = 0;
    if (__atomic_load_n(&frame->pending, __ATOMIC_ACQUIRE)) {
      frame->count = OverlaySlotBusy;
      return NULL;
    }
    frame->count = 0;
    frame->failed = 0;
  }
  if (frame->count >= OverlayMaxCommits) {
    if (frame->count == OverlayMaxCommits)
      frame->count = OverlayTooMany;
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

/* before overlay_complete */
static inline void
overlay_fail(struct OverlayFrame *frame) {
  __atomic_store_n(&frame->failed, 1, __ATOMIC_RELAXED);
}

/* the milliseconds a complete frame's commits cover, 0 if they can't be known */
static inline double
overlay_active(const struct OverlayFrame *frame) {
  if (!frame->count || frame->count > OverlayMaxCommits)
    return 0;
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

/* Every frame before id that finished, once. Call it before id's overlay_reserve, which takes over
 * the slot of a frame still pending after eight: that one is reported missing here. */
static inline unsigned
overlay_take(struct OverlayTiming *timing, uint64_t id, struct WMTFrameTime out[8]) {
  unsigned n = 0;
  for (unsigned i = 0; i < 8; ++i) {
    struct OverlayFrame *frame = &timing->frames[i];
    if (!frame->id || frame->id == id || frame->reported)
      continue;
    int pending = __atomic_load_n(&frame->pending, __ATOMIC_ACQUIRE) != 0;
    if (pending && i != id % 8)
      continue;
    frame->reported = 1;
    struct WMTFrameTime *time = &out[n++];
    time->number = frame->number;
    time->ms = 0;
    time->reserved = 0;
    if (pending || frame->count == OverlaySlotBusy)
      time->status = WMTFrameTimeMissing;
    else if (__atomic_load_n(&frame->failed, __ATOMIC_RELAXED))
      time->status = WMTFrameTimeError;
    else if (frame->count == OverlayTooMany)
      time->status = WMTFrameTimeOverflow;
    else
      time->status = (time->ms = overlay_active(frame)) > 0 ? WMTFrameTimeOk : WMTFrameTimeMissing;
  }
  return n;
}

static inline double
overlay_span(const struct OverlayTiming *timing, uint64_t id) {
  for (unsigned age = 1; age < 8 && age < id; ++age) {
    const struct OverlayFrame *frame = &timing->frames[(id - age) % 8];
    if (frame->id != id - age || !frame->count || frame->count > OverlayMaxCommits)
      return 0;
    if (__atomic_load_n(&frame->pending, __ATOMIC_ACQUIRE))
      continue;
    return overlay_active(frame);
  }
  return 0;
}
