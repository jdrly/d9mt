#pragma once

// Stubs for test/native/fps_limiter_test.cpp: the driver's limiter and sleep compile as they do for
// Windows, against the test's own clock and ntdll.

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

// After the standard headers, which must stay the host's.
#define _WIN32 1
#define NTAPI

using LONG    = int32_t;
using ULONG   = uint32_t;
using BOOLEAN = unsigned char;
using HMODULE = void*;
using FARPROC = void (*)();
struct LARGE_INTEGER { int64_t QuadPart; };
#define FALSE 0
#define TRUE  1

HMODULE GetModuleHandleW(const wchar_t*);
FARPROC GetProcAddress(HMODULE, const char*);

namespace dxvk {
  using mutex = std::mutex;
}
