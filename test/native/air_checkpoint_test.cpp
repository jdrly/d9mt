// Native test of the AIR cache's checkpoint (bridge/unix/air_checkpoint.h): with the writer still
// open, the database file alone has every row. Run by scripts/run-native-tests.sh where sqlite3.h
// is installed, as on macOS.

#include "../../bridge/unix/air_checkpoint.h"

#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;
#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); failures++; } } while (0)

static bool run(sqlite3 *db, const char *sql) { return sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK; }

/* The rows a copy of the database file without its log has; -1 if it has no table. */
static int rows(const char *path) {
  char copy[512], cmd[1200];
  snprintf(copy, sizeof(copy), "%s.copy", path);
  snprintf(cmd, sizeof(cmd), "cp '%s' '%s'", path, copy);
  sqlite3 *db = NULL;
  sqlite3_stmt *s = NULL;
  int n = -1;
  if (!system(cmd) && sqlite3_open(copy, &db) == SQLITE_OK
      && sqlite3_prepare_v2(db, "SELECT count(*) FROM cache_7", -1, &s, NULL) == SQLITE_OK && sqlite3_step(s) == SQLITE_ROW)
    n = sqlite3_column_int(s, 0);
  sqlite3_finalize(s);
  sqlite3_close(db);
  return n;
}

int main(void) {
  char dir[] = "/tmp/d9mt-checkpoint.XXXXXX", path[256], wal[300];
  if (!mkdtemp(dir))
    return 1;
  snprintf(path, sizeof(path), "%s/air.db", dir);
  snprintf(wal, sizeof(wal), "%s-wal", path);

  CHECK(!air_checkpoint(path, 7u) && access(path, F_OK));   /* never creates one */

  sqlite3 *writer = NULL, *reader = NULL;
  CHECK(sqlite3_open(path, &writer) == SQLITE_OK);
  CHECK(run(writer, "PRAGMA journal_mode=WAL; CREATE TABLE cache_7(k INTEGER); INSERT INTO cache_7 VALUES(1),(2);"));
  CHECK(rows(path) != 2);   /* in the log only */
  CHECK(!air_checkpoint(path, 8u));   /* another cache version */
  CHECK(air_checkpoint(path, 7u) && rows(path) == 2);
  struct stat st;
  CHECK(!stat(wal, &st) && !st.st_size);

  /* A reader that never ends keeps the log: a failure after the wait, not a success. */
  CHECK(sqlite3_open(path, &reader) == SQLITE_OK && run(reader, "BEGIN; SELECT * FROM cache_7;"));
  CHECK(run(writer, "INSERT INTO cache_7 VALUES(3);"));
  CHECK(!air_checkpoint(path, 7u));
  CHECK(run(reader, "COMMIT;") && air_checkpoint(path, 7u) && rows(path) == 3);

  sqlite3_close(reader);
  sqlite3_close(writer);
  char cmd[300];
  snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
  CHECK(!system(cmd));
  printf("air_checkpoint_test: %s\n", failures ? "FAILED" : "OK");
  return failures ? 1 : 0;
}
