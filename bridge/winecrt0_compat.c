#include <windows.h>
typedef LONG NTSTATUS;

typedef UINT64 unixlib_handle_t;

#define MemoryWineUnixFuncs 1000

extern NTSTATUS WINAPI __wine_unix_call(unixlib_handle_t handle,
                                        unsigned int code, void *args);
extern NTSTATUS WINAPI NtQueryVirtualMemory(HANDLE process, LPCVOID addr,
                                            int info_class, PVOID info,
                                            SIZE_T size, SIZE_T *ret_size);

extern IMAGE_DOS_HEADER __ImageBase;

unixlib_handle_t __wine_unixlib_handle = 0;

#ifndef __arm64ec__

static NTSTATUS WINAPI
compat_dispatcher(unixlib_handle_t handle, unsigned int code, void *args) {
  return __wine_unix_call(handle, code, args);
}

NTSTATUS (WINAPI *__wine_unix_call_dispatcher)(unixlib_handle_t,
                                               unsigned int, void *) =
    compat_dispatcher;

#else

/* An arm64 Wine's ntdll exports only a pointer to its dispatcher, no __wine_unix_call. As Wine's
 * own winecrt0 does (dlls/winecrt0/unix_lib.c), branch to it from a naked function: a C call
 * through the pointer would go through the ARM64EC indirect-call check. */
typedef struct _UNICODE_STRING {
  USHORT Length;
  USHORT MaximumLength;
  PWSTR Buffer;
} UNICODE_STRING;
extern NTSTATUS WINAPI LdrGetDllHandle(LPCWSTR load_path, ULONG flags,
                                       const UNICODE_STRING *name,
                                       HMODULE *base);
extern void *WINAPI RtlFindExportedRoutineByName(HMODULE module,
                                                 const char *name);

/* Set by __wine_init_unix_call, which DllMain calls before any thunk can run. */
static __attribute__((used)) void *unix_call_dispatcher_arm64ec;

NTSTATUS __attribute__((naked))
__wine_unix_call_arm64ec(unixlib_handle_t handle, unsigned int code, void *args) {
  __asm__(".seh_proc \"#__wine_unix_call_arm64ec\"\n\t"
          ".seh_endprologue\n\t"
          "adrp x16, unix_call_dispatcher_arm64ec\n\t"
          "ldr x16, [x16, #:lo12:unix_call_dispatcher_arm64ec]\n\t"
          "br x16\n\t"
          ".seh_endproc");
}

static NTSTATUS
init_dispatcher_arm64ec(void) {
  static WCHAR ntdll_name[] = L"ntdll.dll";
  UNICODE_STRING name = {sizeof(ntdll_name) - sizeof(WCHAR), sizeof(ntdll_name),
                         ntdll_name};
  HMODULE module = NULL;
  void **dispatcher;
  NTSTATUS status = LdrGetDllHandle(NULL, 0, &name, &module);
  if (status)
    return status;
  dispatcher = RtlFindExportedRoutineByName(module, "__wine_unix_call_dispatcher");
  if (!dispatcher || !*dispatcher)
    return 0xc0000139; /* STATUS_ENTRYPOINT_NOT_FOUND */
  unix_call_dispatcher_arm64ec = *dispatcher;
  return 0;
}

#endif

NTSTATUS WINAPI
__wine_init_unix_call(void) {
  SIZE_T ret_size = 0;
#ifdef __arm64ec__
  NTSTATUS status = init_dispatcher_arm64ec();
  if (status)
    return status;
#endif
  return NtQueryVirtualMemory(GetCurrentProcess(), &__ImageBase,
                              MemoryWineUnixFuncs, &__wine_unixlib_handle,
                              sizeof(__wine_unixlib_handle), &ret_size);
}
