#pragma once

#include <dirent.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum pso_outcome {
  PSO_LOADED, PSO_MISMATCH_PRUNED, PSO_MISMATCH_LEASE, PSO_MISMATCH_KEPT,
  PSO_RETENTION, PSO_BAD_SUM, PSO_MALFORMED, PSO_METAL_REJECTED, PSO_OUTCOMES
};

struct pso_total {
  unsigned files;
  unsigned long long bytes;
};

struct pso_inventory {
  struct pso_total discovered, by_reason[PSO_OUTCOMES];
  unsigned scan_errors;
};

static inline bool pso_health_enabled(const char *value) {
  return value && !strcmp(value, "1");
}

static inline void pso_count_file(struct pso_inventory *inventory, int fd, const char *name,
                                  enum pso_outcome outcome) {
  if (!inventory)
    return;
  struct stat st;
  unsigned long long bytes = 0;
  if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW))
    inventory->scan_errors++;
  else if (S_ISREG(st.st_mode))
    bytes = st.st_size;
  inventory->discovered.files++;
  inventory->discovered.bytes += bytes;
  inventory->by_reason[outcome].files++;
  inventory->by_reason[outcome].bytes += bytes;
}

static inline void pso_count_partition(struct pso_inventory *inventory, int basefd, const char *name,
                                       enum pso_outcome outcome) {
  if (!inventory)
    return;
  int fd = openat(basefd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  DIR *dir = fd >= 0 ? fdopendir(fd) : NULL;
  if (!dir) {
    if (fd >= 0)
      close(fd);
    inventory->scan_errors++;
    return;
  }
  const char suffix[] = ".mtl4archive";
  struct dirent *entry;
  while ((entry = readdir(dir))) {
    size_t n = strlen(entry->d_name);
    if (n >= sizeof(suffix) - 1 && !strcmp(entry->d_name + n - (sizeof(suffix) - 1), suffix))
      pso_count_file(inventory, fd, entry->d_name, outcome);
  }
  closedir(dir);
}

static inline bool pso_read_sum(int dirfd, const char *sum_name, char *buf, size_t capacity) {
  const int fd = openat(dirfd, sum_name,
                        O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0)
    return false;
  struct stat st;
  const ssize_t n = !fstat(fd, &st) && S_ISREG(st.st_mode) ? read(fd, buf, capacity - 1u) : -1;
  close(fd);
  if (n <= 0)
    return false;
  buf[n] = '\0';
  return true;
}

static inline enum pso_outcome pso_candidate(bool session, bool kept, bool full) {
  if (!session)
    return PSO_MALFORMED;
  return !kept || full ? PSO_RETENTION : PSO_LOADED;
}

static inline enum pso_outcome pso_sum_outcome(bool verified, const char *want, const char *have) {
  if (verified)
    return PSO_LOADED;
  if (!have)
    return PSO_MALFORMED;
  if (!want)
    return PSO_BAD_SUM;
  size_t digits = strspn(want, "0123456789");
  if (!digits || digits > 20 || want[digits] != ' ' || (digits > 1 && want[0] == '0') ||
      strspn(want + digits + 1, "0123456789abcdef") != 64 || want[digits + 65])
    return PSO_BAD_SUM;
  return strncmp(want, have, digits + 1) ? PSO_MALFORMED : PSO_BAD_SUM;
}
