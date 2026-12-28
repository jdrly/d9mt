/*
 * Moves the AIR cache's committed rows from its write-ahead log into the database file.
 * SPDX-License-Identifier: LGPL-2.1-or-later (see bridge/LICENSE, bridge/COPYING.LIB)
 * Jan Drlý and contributors (d9mt), 2026-12.
 */
#ifndef D9MT_AIR_CHECKPOINT_H
#define D9MT_AIR_CHECKPOINT_H

#include <sqlite3.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define D9MT_AIR_CHECKPOINT_WAIT_MS 5000

/* On a connection of its own: air_cache.c's are in the AIR codegen id (ADR-0006). False when the
 * file or cache_<version> doesn't exist, or when another process kept the log busy. */
static inline bool air_checkpoint(const char *path, uint64_t version) {
  sqlite3 *db = NULL;
  char sql[64];
  snprintf(sql, sizeof(sql), "SELECT 1 FROM cache_%llu LIMIT 1;", (unsigned long long)version);
  bool ok = sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX, NULL) == SQLITE_OK
         && sqlite3_busy_timeout(db, D9MT_AIR_CHECKPOINT_WAIT_MS) == SQLITE_OK
         && sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK
         && sqlite3_wal_checkpoint_v2(db, NULL, SQLITE_CHECKPOINT_TRUNCATE, NULL, NULL) == SQLITE_OK;
  sqlite3_close(db);
  return ok;
}

#endif
