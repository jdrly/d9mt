#pragma once

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

enum { EXIT_LINES = 128, EXIT_WIDTH = 96 };

struct exit_trace {
  char (*lines)[EXIT_WIDTH];
  unsigned next;
  unsigned tags[EXIT_LINES];
};

static inline int exit_trace_open(struct exit_trace *trace, char *path) {
  if (trace->lines)
    return 0;
  int fd = mkstemp(path);
  if (fd < 0)
    return -1;
  char blank[EXIT_LINES][EXIT_WIDTH];
  memset(blank, ' ', sizeof(blank));
  for (unsigned i = 0; i < EXIT_LINES; i++)
    blank[i][EXIT_WIDTH - 1] = '\n';
  void *mapping = MAP_FAILED;
  if (write(fd, blank, sizeof(blank)) == sizeof(blank))
    mapping = mmap(NULL, sizeof(blank), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  if (mapping == MAP_FAILED) {
    unlink(path);
    return -1;
  }
  trace->lines = (char (*)[EXIT_WIDTH])mapping;
  return 0;
}

static inline char *exit_number(char *out, uint64_t n, unsigned width) {
  for (unsigned i = width; i; i--) {
    out[i - 1] = '0' + n % 10;
    n /= 10;
  }
  out[width] = ' ';
  return out + width + 1;
}

static inline void exit_record(struct exit_trace *trace, uint64_t ns, unsigned pid,
                               unsigned tid, const char *event) {
  if (!trace->lines)
    return;
  unsigned seq = __atomic_fetch_add(&trace->next, 1u, __ATOMIC_RELAXED);
  unsigned slot = seq % EXIT_LINES;
  unsigned tag = __atomic_load_n(&trace->tags[slot], __ATOMIC_RELAXED);
  unsigned version = (seq / EXIT_LINES + 1) * 2;
  if ((tag & 1) || tag >= version ||
      !__atomic_compare_exchange_n(&trace->tags[slot], &tag, version - 1, 0,
                                   __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
    return;
  char *line = trace->lines[slot];
  __atomic_store_n(line, ' ', __ATOMIC_SEQ_CST);
  char *p = exit_number(line + 1, seq, 10);
  p = exit_number(p, ns, 20);
  p = exit_number(p, pid, 10);
  p = exit_number(p, tid, 10);
  while (p < line + EXIT_WIDTH - 1)
    *p++ = *event ? *event++ : ' ';
  __atomic_store_n(line, '#', __ATOMIC_RELEASE);
  __atomic_store_n(&trace->tags[slot], version, __ATOMIC_RELEASE);
}

enum exit_flush { EXIT_SKIPPED, EXIT_BUSY, EXIT_COMPLETED, EXIT_FAILED,
                  EXIT_ASYNC, EXIT_DISABLED, EXIT_EMPTY, EXIT_ATTEMPTED,
                  EXIT_START_FAILED, EXIT_DONE, EXIT_TIMEOUT };

static inline const char *exit_flush_result(enum exit_flush result) {
  switch (result) {
    case EXIT_SKIPPED: return "archive leave skipped";
    case EXIT_BUSY: return "archive leave busy";
    case EXIT_COMPLETED: return "archive leave completed";
    case EXIT_FAILED: return "archive leave failed";
    case EXIT_ASYNC: return "archive async";
    case EXIT_DISABLED: return "archive skipped disabled";
    case EXIT_EMPTY: return "archive skipped empty";
    case EXIT_ATTEMPTED: return "archive enter attempted";
    case EXIT_START_FAILED: return "archive leave failed start";
    case EXIT_DONE: return "archive-wait done";
    case EXIT_TIMEOUT: return "archive-wait timeout";
  }
  return "archive leave unknown";
}
