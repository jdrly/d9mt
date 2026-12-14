#pragma once

#include <math.h>
#include <stdbool.h>

static inline double
d9mt_present_deadline(double now, double interval, bool valid, bool foreground) {
  return valid && foreground && now > 0.0 && interval > 0.0 && isfinite(interval)
    ? now + interval : 0.0;
}

static inline bool
d9mt_deadline_pending(double target, double now) {
  return now > 0.0 && target > now && isfinite(target);
}
