#pragma once

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#define D9MT_METAL_USAGE_TRIM_BYTES (768ll << 10)

struct metal_cache {
  int dir, lock;
  long long trimmed;
  char **stale;
  size_t stale_count;
};

static inline bool
metal_cache_remove_at(int parentfd, const char *name, unsigned depth) {
  struct stat st;
  if (fstatat(parentfd, name, &st, AT_SYMLINK_NOFOLLOW))
    return false;
  if (!S_ISDIR(st.st_mode))
    return !unlinkat(parentfd, name, 0);
  if (depth > 8u)
    return false;
  const int fd = openat(parentfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  DIR *dir = fd >= 0 ? fdopendir(fd) : NULL;
  if (!dir) {
    if (fd >= 0)
      close(fd);
    return false;
  }
  bool removed;
  do {
    removed = false;
    rewinddir(dir);
    struct dirent *entry;
    while ((entry = readdir(dir)))
      if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, ".."))
        removed |= metal_cache_remove_at(dirfd(dir), entry->d_name, depth + 1u);
  } while (removed);
  closedir(dir);
  return !unlinkat(parentfd, name, AT_REMOVEDIR);
}

static inline void
metal_cache_collect_stale(struct metal_cache *cache) {
  const char prefix[] = "gpuarchiver-";
  const int fd = openat(cache->dir, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  DIR *dir = fd >= 0 ? fdopendir(fd) : NULL;
  if (!dir) {
    if (fd >= 0)
      close(fd);
    return;
  }
  struct dirent *entry;
  while ((entry = readdir(dir))) {
    if (strncmp(entry->d_name, prefix, sizeof(prefix) - 1u))
      continue;
    char **grown = (char **)realloc(cache->stale, (cache->stale_count + 1u) * sizeof(*grown));
    if (!grown)
      break;
    cache->stale = grown;
    if (!(cache->stale[cache->stale_count] = strdup(entry->d_name)))
      break;
    cache->stale_count++;
  }
  closedir(dir);
}

static inline void
metal_cache_trim_usage(struct metal_cache *cache) {
  const int db = openat(cache->dir, "archiveUsage.db", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (db < 0)
    return;
  struct stat st;
  const bool full = !fstatat(db, "data.mdb", &st, AT_SYMLINK_NOFOLLOW) && S_ISREG(st.st_mode) &&
                    st.st_size >= D9MT_METAL_USAGE_TRIM_BYTES;
  close(db);
  if (full && metal_cache_remove_at(cache->dir, "archiveUsage.db", 0u))
    cache->trimmed = st.st_size;
}

static inline bool
metal_cache_open(const char *path, struct metal_cache *cache) {
  memset(cache, 0, sizeof(*cache));
  cache->lock = -1;
  cache->dir = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (cache->dir < 0)
    return false;
  cache->lock = openat(cache->dir, "d9mt.lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0666);
  struct stat st;
  if (cache->lock < 0 || fstat(cache->lock, &st) || !S_ISREG(st.st_mode)) {
    if (cache->lock >= 0)
      close(cache->lock);
    close(cache->dir);
    cache->dir = cache->lock = -1;
    return false;
  }
  if (!flock(cache->lock, LOCK_EX | LOCK_NB)) {
    metal_cache_collect_stale(cache);
    metal_cache_trim_usage(cache);
  }
  while (flock(cache->lock, LOCK_SH) && errno == EINTR)
    ;
  return true;
}

static inline void
metal_cache_finish(struct metal_cache *cache) {
  for (size_t i = 0u; i < cache->stale_count; i++) {
    metal_cache_remove_at(cache->dir, cache->stale[i], 0u);
    free(cache->stale[i]);
  }
  free(cache->stale);
  close(cache->dir);
  cache->stale = NULL;
  cache->stale_count = 0u;
  cache->dir = -1;
}
