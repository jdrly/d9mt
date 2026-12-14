#include "../unix/pso_health.h"

#include <assert.h>
#include <errno.h>
#include <stdlib.h>

static void put(int dir, const char *name, const char *text) {
  int fd = openat(dir, name, O_CREAT | O_TRUNC | O_WRONLY, 0600);
  assert(fd >= 0);
  assert(write(fd, text, strlen(text)) == (ssize_t)strlen(text));
  assert(!close(fd));
}

static enum pso_outcome check_sum(int dir, const char *computed) {
  char buf[160];
  if (!pso_read_sum(dir, "a.sum", buf, sizeof(buf)))
    return PSO_BAD_SUM;
  return pso_sum_outcome(computed && !strcmp(buf, computed), buf, computed);
}

int main(void) {
  assert(!pso_health_enabled(NULL) && !pso_health_enabled("0"));
  assert(!pso_health_enabled("") && !pso_health_enabled("10") && pso_health_enabled("1"));
  errno = 0;
  pso_count_partition(NULL, -1, "os-other", PSO_MISMATCH_PRUNED);
  pso_count_file(NULL, -1, "a.mtl4archive", PSO_LOADED);
  assert(!errno);

  char root[] = "pso-health-XXXXXX";
  assert(mkdtemp(root));
  int dir = open(root, O_RDONLY | O_DIRECTORY);
  assert(dir >= 0);
  const char sum[] = "3 ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
  assert(check_sum(dir, sum) == PSO_BAD_SUM);
  put(dir, "a.sum", "broken");
  assert(check_sum(dir, sum) == PSO_BAD_SUM);
  put(dir, "a.sum", sum);
  assert(check_sum(dir, sum) == PSO_LOADED);
  assert(check_sum(dir, NULL) == PSO_MALFORMED);
  assert(check_sum(dir, "2 fb8e20fc2e4c3f248c60c39bd652f3c1347298bb977b8b4d5903b85055620603") == PSO_MALFORMED);
  char corrupt[sizeof(sum)];
  strcpy(corrupt, sum);
  corrupt[2] = '0';
  put(dir, "a.sum", corrupt);
  assert(check_sum(dir, sum) == PSO_BAD_SUM);

  struct pso_inventory inventory = {0};
  assert(!mkdirat(dir, "os-other", 0700));
  put(dir, "os-other/b.mtl4archive", "abcd");
  put(dir, "os-other/b.mtl4archive.sum", "ignored");
  assert(!symlinkat("os-other", dir, "os-link"));
  pso_count_partition(&inventory, dir, "os-link", PSO_MISMATCH_PRUNED);
  assert(inventory.scan_errors == 1 && !inventory.discovered.files);
  pso_count_partition(&inventory, dir, "os-other", PSO_MISMATCH_LEASE);
  assert(inventory.by_reason[PSO_MISMATCH_LEASE].bytes == 4);
  assert(!unlinkat(dir, "os-link", 0));
  put(dir, "a.mtl4archive", "abc");
  pso_count_file(&inventory, dir, "a.mtl4archive", pso_candidate(true, true, false));
  assert(inventory.by_reason[PSO_LOADED].bytes == 3);
  assert(pso_candidate(false, false, false) == PSO_MALFORMED);
  put(dir, "old.mtl4archive", "ab");
  pso_count_file(&inventory, dir, "old.mtl4archive", pso_candidate(true, false, false));
  put(dir, "limit.mtl4archive", "a");
  pso_count_file(&inventory, dir, "limit.mtl4archive", pso_candidate(true, true, true));
  assert(inventory.by_reason[PSO_RETENTION].files == 2 && inventory.by_reason[PSO_RETENTION].bytes == 3);
  assert(inventory.discovered.files == 4 && inventory.discovered.bytes == 10);

  assert(!unlinkat(dir, "a.sum", 0));
  assert(!unlinkat(dir, "a.mtl4archive", 0));
  assert(!unlinkat(dir, "old.mtl4archive", 0));
  assert(!unlinkat(dir, "limit.mtl4archive", 0));
  assert(!unlinkat(dir, "os-other/b.mtl4archive", 0));
  assert(!unlinkat(dir, "os-other/b.mtl4archive.sum", 0));
  assert(!unlinkat(dir, "os-other", AT_REMOVEDIR));
  assert(!close(dir));
  assert(!rmdir(root));
}
