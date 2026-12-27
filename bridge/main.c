/*
 * Derived from DXMT src/winemetal/main.c (https://github.com/3Shain/dxmt)
 * Copyright (c) 2023-2026 Feifan He for CodeWeavers
 * SPDX-License-Identifier: LGPL-2.1-or-later (see bridge/LICENSE, bridge/COPYING.LIB)
 *
 * Changed for d9mt by:
 *   neo773 (d9mt-v2), 2026-07 to 2026-08
 *   Jan Drlý and contributors (d9mt), 2026-10
 * The changes are listed in bridge/UPSTREAM; the git history has each one with its date.
 */

#include "windef.h"
#include "winbase.h"
#include "wineunixlib.h"

static BOOL unix_ready;
static BOOL exit_trace;

static void exit_mark(const char *event) {
  WINE_UNIX_CALL(219, (void *)event);
}

typedef void (*D9MTExitSink)(const char*);
__declspec(dllexport) D9MTExitSink D9MT_getExitTrace(void) {
  return exit_trace ? exit_mark : NULL;
}

BOOL WINAPI
DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
  /* the process exits (reserved non-NULL): the PSO archive's exit flush, before wineserver's
   * exit kill can start (unix call 218, _D9MT_processDetach; #191) */
  if (reason == DLL_PROCESS_DETACH && reserved && unix_ready) {
    if (exit_trace)
      exit_mark("dll-detach enter");
    WINE_UNIX_CALL(218, NULL);
    if (exit_trace)
      exit_mark("dll-detach leave");
  }
  if (reason != DLL_PROCESS_ATTACH)
    return TRUE;

  DisableThreadLibraryCalls(instance);
  unix_ready = !__wine_init_unix_call();
  WCHAR value[2];
  if (unix_ready && GetEnvironmentVariableW(L"D9MT_EXIT_TRACE", value, 2) == 1 && value[0] == L'1')
    exit_trace = !WINE_UNIX_CALL(219, NULL);
  return unix_ready;
}

extern BOOL WINAPI DllMainCRTStartup(HANDLE hDllHandle, DWORD dwReason, LPVOID lpreserved);
