/*
 * Derived from DXMT src/winemetal/wineunixlib.h (https://github.com/3Shain/dxmt)
 * Copyright (c) 2023-2026 Feifan He for CodeWeavers
 * Originally Wine's include/wine/unixlib.h, via DXMT.
 * SPDX-License-Identifier: LGPL-2.1-or-later (see bridge/LICENSE, bridge/COPYING.LIB)
 *
 * Changed for d9mt by:
 *   neo773 (d9mt-v2), 2026-07 to 2026-08
 *   Jan Drlý and contributors (d9mt), 2026-10
 * The changes are listed in bridge/UPSTREAM; the git history has each one with its date.
 */

#include "winternl.h"

#ifndef __WINE_WINE_UNIXLIB_H
#define __WINE_WINE_UNIXLIB_H

typedef UINT64 unixlib_handle_t;

extern NTSTATUS WINAPI __wine_unix_call(unixlib_handle_t handle,
                                        unsigned int code, void *args);

extern unixlib_handle_t __wine_unixlib_handle;
extern NTSTATUS(WINAPI *__wine_unix_call_dispatcher)(unixlib_handle_t,
                                                     unsigned int, void *);
extern NTSTATUS WINAPI __wine_init_unix_call(void);

#ifdef __arm64ec__
extern NTSTATUS __wine_unix_call_arm64ec(unixlib_handle_t handle,
                                         unsigned int code, void *args);
#define WINE_UNIX_CALL(code, args)                                             \
  __wine_unix_call_arm64ec(__wine_unixlib_handle, (code), (args))
#else
#define WINE_UNIX_CALL(code, args)                                             \
  __wine_unix_call_dispatcher(__wine_unixlib_handle, (code), (args))
#endif

#endif
