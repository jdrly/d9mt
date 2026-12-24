/*
 * The default paths of d9mt's compiled-shader caches, under the macOS user cache folder.
 * SPDX-License-Identifier: LGPL-2.1-or-later (see bridge/LICENSE, bridge/COPYING.LIB)
 * Jan Drlý and contributors (d9mt), 2026-12.
 */
#ifndef D9MT_CACHE_PATHS_H
#define D9MT_CACHE_PATHS_H

/* An arm64 and an x86_64 bridge have different AIR codegen ids, and each removes what another id
 * left (the AIR cache's tables, the PSO archives' partitions): on one Mac they need a place each. */
#if defined(__aarch64__)
#define D9MT_AIR_CACHE_DEFAULT   "d9mt/air-cache-arm64.sqlite3"
#define D9MT_PSO_ARCHIVE_DEFAULT "d9mt/pso-arm64"
#else
#define D9MT_AIR_CACHE_DEFAULT   "d9mt/air-cache.sqlite3"
#define D9MT_PSO_ARCHIVE_DEFAULT "d9mt/pso"
#endif

#endif
