// What buffer_create_test.cpp and up_texmap_oom_test.cpp share: CHECK and fakes of Win32's host memory, the
// bridge and the backend's residency and submissions. Included right after the test's g_gpu, the live Metal
// buffers by handle.
#pragma once

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { if (g_fail++ < 20) std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

#define MEM_COMMIT 0x1000u
#define MEM_RESERVE 0x2000u
#define MEM_RELEASE 0x8000u
#define PAGE_READWRITE 0x04u
#define STDMETHODCALLTYPE
using SIZE_T = size_t;

static std::map<void*, std::unique_ptr<uint8_t[]>> g_host;
static unsigned g_asyncDrains = 0u;

static int VirtualFree(void* p, size_t, unsigned) {
  CHECK(g_host.erase(p) == 1u);
  return 1;
}

extern "C" void NSObject_retain(obj_handle_t) { CHECK(!"nothing here takes a second reference"); }
extern "C" void NSObject_release(obj_handle_t h) { CHECK(g_gpu.erase(h) == 1u); }

namespace dxvk::backend::lifetime {
  const int g_mode = 0;
  void checkReleaseSlow(obj_handle_t, const char*) { }
}

namespace dxvk {
  struct Logger {
    static void warn(const std::string&) { }
    static void err(const std::string&) { }
  };
  using mutex = std::mutex;
}

namespace dxvk::backend {
  // Nothing is in flight: what is destroyed is freed at once.
  struct Residency {
    unsigned asyncDrains = 0u;
    void allocCreated(obj_handle_t, uint64_t) { }
    void allocDestroyed(obj_handle_t h, void* hostMem, uint64_t, uint64_t) {
      NSObject_release(h);
      if (hostMem)
        VirtualFree(hostMem, 0, MEM_RELEASE);
    }
    void serialRetired(uint64_t) { }
    bool beforeSubmit(uint64_t) { return true; }
    void releaseCommitted(uint64_t) { }
    void drainAsyncReleases() { asyncDrains++; g_asyncDrains++; }
  };

  struct Submissions {
    void processRetirements() { }
    uint64_t completedSerial() { return 0u; }
    uint64_t nextSerial() { return 1u; }
  };

  static WMTResourceOptions storageOptions(MtlCpuAccess access) {
    return access == MtlCpuAccess::None ? WMTResourceStorageModePrivate : WMTResourceStorageModeShared;
  }
}
