#pragma once

#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

/* Which of the two PSO archive generations builds use, and when the other one may be written.
 *
 * Builds lease the active generation. When it has flush_every builds and the spare is idle, the two
 * swap, and the retired one belongs to a single writer from the moment its last lease ends until
 * pso_rotation_finish. So a generation is never built on and written at once, a build never waits
 * for a write, and there is never a third generation: a flush that falls due during a write is
 * coalesced into the next one. The spare is also the writers' lock: whatever only a writer touches
 * (the archive's sequence number, the flush counters) needs no other.
 *
 * A generation has `compilers` compilers, each with a serializer of its own. A lease takes the one
 * with the fewest builds running; the generation is retired, drained and written as a whole. */

#define PSO_ROTATION_MAX_COMPILERS 4u

enum pso_spare {
  PSO_SPARE_IDLE,
  PSO_SPARE_QUEUED,  /* for the flush thread (pso_rotation_next) */
  PSO_SPARE_CLAIMED, /* by the thread that writes it itself */
};

struct pso_rotation {
  pthread_mutex_t mutex;
  pthread_cond_t cond;
  unsigned flush_every; /* builds of a generation, over all its compilers */
  unsigned compilers;
  unsigned active;
  unsigned users[2][PSO_ROTATION_MAX_COMPILERS], builds[2][PSO_ROTATION_MAX_COMPILERS];
  enum pso_spare spare;
  unsigned claims;    /* threads waiting in pso_rotation_claim: the next swap is theirs */
  bool closed;        /* the process exits: no flush falls due any more */
  unsigned pending;   /* builds in no archive yet; atomic */
  unsigned coalesced; /* flushes that fell due while the spare was busy; atomic */
  uint64_t wait_ns;   /* writers' waits for a retired generation's last builds */
};

#define PSO_ROTATION_INIT { .mutex = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER, .compilers = 1u }

/* flush_every for D9MT_PSO_FLUSH_EVERY's value (NULL: unset), which counts per compiler. */
static inline unsigned
pso_rotation_flush_every(const char *value, unsigned fallback, unsigned compilers) {
  const long n = value ? strtol(value, NULL, 10) : 0;
  const unsigned long every = n > 0 ? (unsigned long)n : fallback, most = UINT_MAX / compilers;
  return (unsigned)(every < most ? every : most) * compilers;
}

struct pso_seat {
  unsigned generation, compiler;
};

/* A generation's builds or users. The caller holds the mutex, or owns the retired generation. */
static inline unsigned
pso_rotation_sum(const unsigned counts[PSO_ROTATION_MAX_COMPILERS]) {
  unsigned sum = 0u;
  for (unsigned i = 0u; i < PSO_ROTATION_MAX_COMPILERS; i++)
    sum += counts[i];
  return sum;
}

static inline uint64_t
pso_rotation_now(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Safe without the mutex, which a thread killed at exit may hold. */
static inline unsigned
pso_rotation_pending(const struct pso_rotation *r) {
  return __atomic_load_n(&r->pending, __ATOMIC_RELAXED);
}

static inline unsigned
pso_rotation_coalesced(const struct pso_rotation *r) {
  return __atomic_load_n(&r->coalesced, __ATOMIC_RELAXED);
}

/* Caller holds the mutex and the spare is idle. */
static inline unsigned
pso_rotation_retire(struct pso_rotation *r, enum pso_spare owner) {
  const unsigned retired = r->active;
  r->active = !retired;
  r->spare = owner;
  pthread_cond_broadcast(&r->cond);
  return retired;
}

/* Caller holds the mutex. */
static inline void
pso_rotation_retire_due(struct pso_rotation *r) {
  if (r->spare == PSO_SPARE_IDLE && !r->claims && !r->closed
   && pso_rotation_sum(r->builds[r->active]) >= r->flush_every)
    pso_rotation_retire(r, PSO_SPARE_QUEUED);
}

/* Caller holds the mutex and owns the spare. */
static inline unsigned
pso_rotation_drain(struct pso_rotation *r) {
  const unsigned retired = !r->active;
  if (pso_rotation_sum(r->users[retired])) {
    const uint64_t start = pso_rotation_now();
    while (pso_rotation_sum(r->users[retired]))
      pthread_cond_wait(&r->cond, &r->mutex);
    r->wait_ns += pso_rotation_now() - start;
  }
  return retired;
}

/* The generation and its compiler to build on, until pso_rotation_release. */
static inline struct pso_seat
pso_rotation_lease(struct pso_rotation *r) {
  pthread_mutex_lock(&r->mutex);
  struct pso_seat seat = { r->active, 0u };
  unsigned *users = r->users[seat.generation];
  for (unsigned i = 1u; i < r->compilers; i++) {
    if (users[i] < users[seat.compiler])
      seat.compiler = i;
  }
  users[seat.compiler]++;
  pthread_mutex_unlock(&r->mutex);
  return seat;
}

static inline void
pso_rotation_release(struct pso_rotation *r, struct pso_seat seat, bool built) {
  const unsigned generation = seat.generation;
  pthread_mutex_lock(&r->mutex);
  if (built) {
    r->builds[generation][seat.compiler]++;
    __atomic_fetch_add(&r->pending, 1u, __ATOMIC_RELAXED);
  }
  if (!--r->users[generation][seat.compiler] && generation != r->active)
    pthread_cond_broadcast(&r->cond);
  if (built && generation == r->active) {
    const bool due = pso_rotation_sum(r->builds[generation]) == r->flush_every;
    pso_rotation_retire_due(r);
    if (due && generation == r->active && !r->closed)
      __atomic_fetch_add(&r->coalesced, 1u, __ATOMIC_RELAXED);
  }
  pthread_mutex_unlock(&r->mutex);
}

/* The flush thread: the next retired generation once nothing builds on it, or -1 when the rotation
 * is closed and none is left. The caller writes it and calls pso_rotation_finish. */
static inline int
pso_rotation_next(struct pso_rotation *r) {
  int retired = -1;
  pthread_mutex_lock(&r->mutex);
  while (r->spare != PSO_SPARE_QUEUED && !r->closed)
    pthread_cond_wait(&r->cond, &r->mutex);
  if (r->spare == PSO_SPARE_QUEUED)
    retired = (int)pso_rotation_drain(r);
  pthread_mutex_unlock(&r->mutex);
  return retired;
}

/* A synchronous flush: waits for the write in progress, then retires the active generation, however
 * few builds it has. The caller writes it and calls pso_rotation_finish. */
static inline unsigned
pso_rotation_claim(struct pso_rotation *r) {
  pthread_mutex_lock(&r->mutex);
  r->claims++;
  while (r->spare != PSO_SPARE_IDLE)
    pthread_cond_wait(&r->cond, &r->mutex);
  r->claims--;
  pso_rotation_retire(r, PSO_SPARE_CLAIMED);
  const unsigned retired = pso_rotation_drain(r);
  pthread_mutex_unlock(&r->mutex);
  return retired;
}

/* The exit's claim, which closes the rotation: -1 when a build or another claim stands in the way.
 * Its thread may have been killed, so only the flush thread's write is waited for, and never past
 * timeout_ns. */
static inline int
pso_rotation_claim_exit(struct pso_rotation *r, uint64_t timeout_ns) {
  const uint64_t end = pso_rotation_now() + timeout_ns;
  for (;;) {
    if (!pthread_mutex_trylock(&r->mutex)) {
      int retired = -1;
      if (!r->closed) {
        r->closed = true;
        pthread_cond_broadcast(&r->cond);
      }
      const bool writing = r->spare == PSO_SPARE_QUEUED && !pso_rotation_sum(r->users[!r->active]);
      if (r->spare == PSO_SPARE_IDLE && !pso_rotation_sum(r->users[r->active]))
        retired = (int)pso_rotation_retire(r, PSO_SPARE_CLAIMED);
      pthread_mutex_unlock(&r->mutex);
      if (!writing)
        return retired;
    }
    if (pso_rotation_now() >= end)
      return -1;
    usleep(1000);
  }
}

/* The retired generation is written, or its write failed, and is empty again. */
static inline void
pso_rotation_finish(struct pso_rotation *r) {
  pthread_mutex_lock(&r->mutex);
  const unsigned retired = !r->active;
  __atomic_fetch_sub(&r->pending, pso_rotation_sum(r->builds[retired]), __ATOMIC_RELAXED);
  for (unsigned i = 0u; i < PSO_ROTATION_MAX_COMPILERS; i++)
    r->builds[retired][i] = 0u;
  r->spare = PSO_SPARE_IDLE;
  pso_rotation_retire_due(r);
  pthread_cond_broadcast(&r->cond);
  pthread_mutex_unlock(&r->mutex);
}
