// Creating a vertex or index buffer without the memory for it. The code under test is the driver's own,
// from CreateVertexBuffer and CreateIndexBuffer through D3D9CommonBuffer and InitBuffer down to the
// backend's createBuffer and hostAlloc: test/native/buffer_create_extract.py cuts it out into the .inc
// files. The bridge, VirtualAlloc and the residency tracker are fakes. Checked, for every mapping mode
// and either buffer (real and staging):
//  - a failed host allocation, a refused Metal buffer and a mapping out of the process's reach return
//    D3DERR_OUTOFVIDEOMEMORY with a null pointer; an invalid request still returns D3DERR_INVALIDCALL;
//  - a failure leaves nothing: no init command, losable resource, device reference, Metal buffer, host
//    memory or counted byte, so Reset isn't refused;
//  - without host memory the bridge is never asked for memory Metal would own;
//  - a GPU-only buffer is fine without a CPU mapping;
//  - after any number of failures a create succeeds and its draw reads what the app wrote.
//
//   scripts/run-native-tests.sh
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "../../driver/backend/wmt_handle.h"
#include "../../driver/d3d9/d3d9_buffer_tracking.h"
#include "../../driver/mtl/mtl_render_stats.h"
#include "../../driver/mtl/mtl_resource.h"
#include "../../driver/util/util_error.h"
#include "../../driver/util/util_likely.h"

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { if (g_fail++ < 20) std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

// ---- Win32 and the bridge ----------------------------------------------------------------

#define MEM_COMMIT 0x1000u
#define MEM_RESERVE 0x2000u
#define MEM_RELEASE 0x8000u
#define PAGE_READWRITE 0x04u
#define STDMETHODCALLTYPE
using SIZE_T = size_t;

// What goes wrong in one creation; `at` is the Metal buffer it hits (0: the first one asked for).
enum class Fail { None, Host, HostOnce, Metal, NoMapping };
static struct { Fail kind = Fail::None; unsigned at = 0u, hostTries = 0u, newBuffers = 0u; } g_inject;

struct GpuBuffer { std::vector<uint8_t> owned; void* memory; };   // owned: what Metal allocated
static std::map<obj_handle_t, GpuBuffer> g_gpu;
static std::map<void*, std::unique_ptr<uint8_t[]>> g_host;

static void* VirtualAlloc(void*, SIZE_T size, unsigned, unsigned) {
  const unsigned attempt = g_inject.hostTries++;
  if (g_inject.kind == Fail::Host || (g_inject.kind == Fail::HostOnce && attempt == 0u))
    return nullptr;
  auto memory = std::make_unique<uint8_t[]>(size);
  void* p = memory.get();
  g_host.emplace(p, std::move(memory));
  return p;
}

static int VirtualFree(void* p, size_t, unsigned) {
  CHECK(g_host.erase(p) == 1u);
  return 1;
}

extern "C" obj_handle_t MTLDevice_newBuffer(obj_handle_t, WMTBufferInfo* info) {
  static obj_handle_t next = 0x100u;
  const bool hit = g_inject.newBuffers++ == g_inject.at;
  if (hit && g_inject.kind == Fail::Metal)
    return 0u;
  GpuBuffer& b = g_gpu[++next];
  b.memory = info->memory.get();
  if (!b.memory) {
    CHECK(info->options == WMTResourceStorageModePrivate);   // never Metal's memory for the CPU to write
    b.owned.resize(info->length);
    b.memory = b.owned.data();
    if (info->options != WMTResourceStorageModePrivate)
      info->memory.set(b.memory);
  }
  info->gpu_address = uint64_t(uintptr_t(b.memory));
  if (hit && g_inject.kind == Fail::NoMapping)
    info->memory.set(nullptr);
  return next;
}

extern "C" void NSObject_retain(obj_handle_t) { CHECK(!"nothing here takes a second reference"); }
extern "C" void NSObject_release(obj_handle_t h) { CHECK(g_gpu.erase(h) == 1u); }

namespace dxvk::backend::lifetime {
  const int g_mode = 0;
  void checkReleaseSlow(obj_handle_t, const char*) { }
}

// ---- the backend -------------------------------------------------------------------------

namespace dxvk {
  using rstats::CsFamily;
  struct Logger {
    static void warn(const std::string&) { }
    static void err(const std::string&) { }
  };
  namespace str { template<typename... T> std::string format(const T&...) { return { }; } }
  using mutex = std::mutex;

  #include "buffer_info.inc"

  class MtlDevice : public RcObject {
  public:
    virtual ~MtlDevice() { }
    virtual Rc<MtlBuffer> createBuffer(const MtlBufferCreateInfo& info) = 0;
  };
  Rc<MtlAllocation> MtlBuffer::tryAllocateStorage() { return nullptr; }   // nothing here locks with DISCARD
}

namespace dxvk::backend {
  #include "backend_types.inc"

  class MtlBufferImpl : public MtlBuffer {
  public:
    MtlBufferCreateInfo info = { };
    void bindDevice(MtlDevice* device) { m_device = device; }
  };

  // Nothing is in flight: what is destroyed is freed at once.
  struct Residency {
    void allocCreated(obj_handle_t, uint64_t) { }
    void allocDestroyed(obj_handle_t h, void* hostMem, uint64_t, uint64_t) {
      NSObject_release(h);
      if (hostMem)
        VirtualFree(hostMem, 0, MEM_RELEASE);
    }
    void serialRetired(uint64_t) { }
    bool beforeSubmit(uint64_t) { return true; }
    void releaseCommitted(uint64_t) { }
  };

  struct Submissions {
    void processRetirements() { }
    uint64_t completedSerial() { return 0u; }
    uint64_t nextSerial() { return 1u; }
  };

  class MtlDeviceImpl : public MtlDevice {
  public:
    Rc<MtlBuffer> createBuffer(const MtlBufferCreateInfo& info) override;
    void* hostAlloc(uint64_t size);
    void waitForIdle() { drains++; }
    Residency& residency() { return *m_residency; }
    Submissions& submissions() { return *m_tracker; }
    void memAdd(MtlMemCategory, uint64_t n) { bytes += int64_t(n); }
    void memSub(MtlMemCategory, uint64_t n) { bytes -= int64_t(n); }
    void labelResource(obj_handle_t, MtlMemCategory, const void*, uint64_t) { }

    int64_t  bytes = 0;
    unsigned drains = 0u;
  private:
    struct { obj_handle_t handle() const { return 1u; } } m_device;
    std::unique_ptr<Residency>   m_residency = std::make_unique<Residency>();
    std::unique_ptr<Submissions> m_tracker   = std::make_unique<Submissions>();
    bool     m_labels = false;
    uint64_t m_diagBuffersCreated = 0u;
  };

  static WMTResourceOptions storageOptions(MtlCpuAccess access) {
    return access == MtlCpuAccess::None ? WMTResourceStorageModePrivate : WMTResourceStorageModeShared;
  }

  #include "backend.inc"
}

// ---- the frontend ------------------------------------------------------------------------

namespace dxvk {
  using UINT = uint32_t;
  using DWORD = uint32_t;
  using HRESULT = int32_t;
  using HANDLE = void*;
  inline bool FAILED(HRESULT hr) { return hr < 0; }
  constexpr HRESULT D3D_OK = 0, D3DERR_OUTOFVIDEOMEMORY = -1, D3DERR_INVALIDCALL = -2, D3DERR_NOTAVAILABLE = -3,
                    E_INVALIDARG = -4, D3DERR_DEVICELOST = -5;
  constexpr DWORD D3DUSAGE_RENDERTARGET = 0x1u, D3DUSAGE_DEPTHSTENCIL = 0x2u, D3DUSAGE_WRITEONLY = 0x8u,
                  D3DUSAGE_DYNAMIC = 0x200u, D3DUSAGE_AUTOGENMIPMAP = 0x400u;
  enum D3DPOOL { D3DPOOL_DEFAULT, D3DPOOL_MANAGED, D3DPOOL_SYSTEMMEM, D3DPOOL_SCRATCH };
  enum D3DRESOURCETYPE { D3DRTYPE_VERTEXBUFFER, D3DRTYPE_INDEXBUFFER };
  enum D3DFORMAT { D3DFMT_INDEX16 };
  enum class D3D9Format { VERTEXDATA, INDEX16 };
  inline D3D9Format EnumerateFormat(D3DFORMAT) { return D3D9Format::INDEX16; }
  inline bool IsPoolManaged(D3DPOOL pool) { return pool == D3DPOOL_MANAGED; }
  template<typename T> void InitReturnPtr(T** p) { if (p) *p = nullptr; }

  struct DxvkCsThread { static constexpr uint64_t SynchronizeAll = ~0ull; };
  namespace stats { enum class StagingUse { BufferPreload }; }
  namespace hitch {
    enum Cat { BufCreate };
    struct Profiler { };
    struct Scope { Scope(Profiler&, Cat, bool) { } void addBytes(uint64_t) { } };
  }

  struct D3D9Options {
    bool     forceDrawTimeBufferUpload = false, trackDirectBufferUses = true, allowDirectBufferMapping = true,
             writeOnlyDirectMapping = true, cachedWriteOnlyBuffers = false, countLosableResources = true;
    uint32_t writeOnlyDemoteLocks = 8u;
  };

  class D3D9CommonBuffer;
  class D3D9Initializer;
  struct IDirect3DVertexBuffer9;
  struct IDirect3DIndexBuffer9;

  class D3D9DeviceEx {
  public:
    D3D9DeviceEx();
    ~D3D9DeviceEx();
    HRESULT CreateVertexBuffer(UINT, DWORD, DWORD, D3DPOOL, IDirect3DVertexBuffer9**, HANDLE*);
    HRESULT CreateIndexBuffer(UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DIndexBuffer9**, HANDLE*);
    HRESULT Reset() {
      #include "reset.inc"
      return D3D_OK;
    }

    const D3D9Options* GetOptions() const { return &m_d3d9Options; }
    const Rc<MtlDevice>& GetDXVKDevice() const { return m_dxvkDevice; }
    backend::MtlDeviceImpl& Backend() { return static_cast<backend::MtlDeviceImpl&>(*m_dxvkDevice.ptr()); }
    bool IsExtended() const { return false; }
    bool CanOnlySWVP() const { return false; }
    bool ValidateSharedBuffer(HANDLE, const struct D3D9_BUFFER_DESC&) { return true; }
    void DecrementLosableCounter() { m_losableResourceCounter--; }
    int LockDevice() { return 0; }
    HRESULT LockBuffer(D3D9CommonBuffer*, UINT, UINT, void**, DWORD) { return D3DERR_INVALIDCALL; }
    HRESULT UnlockBuffer(D3D9CommonBuffer*) { return D3DERR_INVALIDCALL; }
    HRESULT FlushBuffer(D3D9CommonBuffer*, stats::StagingUse) { return D3DERR_INVALIDCALL; }

    unsigned m_refs = 0u;             // the live buffers' references
    std::atomic<uint32_t> m_losableResourceCounter = { 0u };
    std::unique_ptr<D3D9Initializer> m_initializer;
  private:
    enum class D3D9DeviceLostState { Ok, NotReset } m_deviceLostState = D3D9DeviceLostState::Ok;
    bool             m_isD3D8Compatible = false;
    D3D9Options      m_d3d9Options;
    hitch::Profiler  m_hitch;
    Rc<MtlDevice>    m_dxvkDevice = new backend::MtlDeviceImpl();
  };

  struct IDirect3DVertexBuffer9 {
    virtual ~IDirect3DVertexBuffer9() { }
    virtual HRESULT Lock(UINT, UINT, void**, DWORD) = 0;
    virtual HRESULT Unlock() = 0;
    virtual void PreLoad() = 0;
    virtual void Release() = 0;
    virtual D3D9CommonBuffer* Common() = 0;
  };
  struct IDirect3DIndexBuffer9 : IDirect3DVertexBuffer9 { };

  // D3D9DeviceChild's rule: the first reference takes one of the device, the last gives it back.
  template<typename Base>
  class D3D9Resource : public Base {
  public:
    D3D9Resource(D3D9DeviceEx* device, D3DPOOL, bool) : m_owner(device) { }
    void AddRef() { if (!m_refs++) m_owner->m_refs++; }
    void Release() override {
      if (--m_refs)
        return;
      m_owner->m_refs--;
      delete this;
    }
  private:
    D3D9DeviceEx* m_owner;
    unsigned      m_refs = 0u;
  };

  template<typename T>
  class Com {
  public:
    Com(T* p) : m_ptr(p) { p->AddRef(); }
    Com(const Com&) = delete;
    ~Com() { m_ptr->Release(); }
    T* operator -> () const { return m_ptr; }
    T* ref() const { m_ptr->AddRef(); return m_ptr; }
  private:
    T* m_ptr;
  };
}

#include "common_buffer.inc"

namespace dxvk {
  template<typename Base>
  class TestBuffer final : public D3D9Buffer<Base> {
  public:
    using D3D9Buffer<Base>::D3D9Buffer;
    D3D9CommonBuffer* Common() override { return this->GetCommonBuffer(); }
  };
  using D3D9VertexBuffer = TestBuffer<IDirect3DVertexBuffer9>;
  using D3D9IndexBuffer  = TestBuffer<IDirect3DIndexBuffer9>;

  struct MtlContext { std::vector<obj_handle_t> inits; void initBuffer(const Rc<MtlBuffer>& b) { inits.push_back(b->handle.buf); } };

  class D3D9Initializer {
  public:
    void InitBuffer(D3D9CommonBuffer* pBuffer);
    MtlContext context;
    unsigned   calls = 0u;
    bool       refuses = false;      // any other DxvkError than a failed allocation
  private:
    void InitDeviceLocalBuffer(MtlBufferSlice Slice);
    void InitHostVisibleBuffer(MtlBufferSlice Slice);
    void ThrottleAllocationLocked() { }
    template<CsFamily, typename Cmd> void EmitCs(Cmd&& command) {
      if (refuses)
        throw DxvkError("refused");
      calls++;
      command(&context);
    }
    dxvk::mutex m_mutex;
    size_t      m_transferCommands = 0u;
  };

  #include "initializer.inc"
  #include "device.inc"

  D3D9DeviceEx::D3D9DeviceEx() : m_initializer(std::make_unique<D3D9Initializer>()) { }
  D3D9DeviceEx::~D3D9DeviceEx() { }
}

// ---- tests -------------------------------------------------------------------------------

using namespace dxvk;

struct Config { DWORD usage; D3DPOOL pool; bool staged; };
static const Config kConfigs[] = {
  { D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, D3DPOOL_DEFAULT,   false },
  { D3DUSAGE_DYNAMIC,                      D3DPOOL_DEFAULT,   false },
  { D3DUSAGE_WRITEONLY,                    D3DPOOL_DEFAULT,   false },
  { 0u,                                    D3DPOOL_DEFAULT,   true  },
  { D3DUSAGE_WRITEONLY,                    D3DPOOL_MANAGED,   true  },
  { D3DUSAGE_DYNAMIC,                      D3DPOOL_SYSTEMMEM, true  },
};
constexpr UINT kSize = 64u;

static HRESULT create(D3D9DeviceEx& device, bool index, UINT size, DWORD usage, D3DPOOL pool, IDirect3DVertexBuffer9** out) {
  if (!index)
    return device.CreateVertexBuffer(size, usage, 0u, pool, out, nullptr);
  auto* ib = reinterpret_cast<IDirect3DIndexBuffer9*>(uintptr_t(1u));   // the driver has to clear it
  const HRESULT hr = device.CreateIndexBuffer(size, usage, D3DFMT_INDEX16, pool, &ib, nullptr);
  *out = ib;
  return hr;
}

struct Snapshot {
  size_t gpu, host, inits;
  int64_t bytes;
  uint32_t losable;
  unsigned refs;
  explicit Snapshot(D3D9DeviceEx& d)
  : gpu(g_gpu.size()), host(g_host.size()), inits(d.m_initializer->calls), bytes(d.Backend().bytes),
    losable(d.m_losableResourceCounter), refs(d.m_refs) { }
  bool operator == (const Snapshot& o) const {
    return gpu == o.gpu && host == o.host && inits == o.inits && bytes == o.bytes && losable == o.losable && refs == o.refs;
  }
};

static void inject(Fail kind, unsigned at = 0u) { g_inject = { kind, at, 0u, 0u }; }

static void fails(D3D9DeviceEx& device, bool index, const Config& c, HRESULT expected, UINT size = kSize) {
  const Snapshot before(device);
  auto* buffer = reinterpret_cast<IDirect3DVertexBuffer9*>(uintptr_t(1u));
  CHECK(create(device, index, size, c.usage, c.pool, &buffer) == expected);
  CHECK(buffer == nullptr);
  CHECK(Snapshot(device) == before);
}

// Creates a buffer, writes it as an app does, uploads it if it is staged, and reads it back at the
// address a draw would use.
static IDirect3DVertexBuffer9* createAndDraw(D3D9DeviceEx& device, bool index, const Config& c, uint8_t value) {
  const unsigned calls = device.m_initializer->calls;
  IDirect3DVertexBuffer9* buffer = nullptr;
  CHECK(create(device, index, kSize, c.usage, c.pool, &buffer) == D3D_OK);
  if (!buffer)
    return nullptr;
  D3D9CommonBuffer* common = buffer->Common();
  const auto real = common->GetBufferSlice<D3D9_COMMON_BUFFER_TYPE_REAL>();
  CHECK((common->GetMapMode() == D3D9_COMMON_BUFFER_MAP_MODE_BUFFER) == c.staged);
  CHECK((real.mapPtr(0) == nullptr) == c.staged);
  CHECK(device.m_initializer->calls == calls + c.staged);   // only GPU-only memory needs a clear
  if (c.staged)
    CHECK(device.m_initializer->context.inits.back() == real.buffer()->handle.buf);
  uint8_t* drawn = reinterpret_cast<uint8_t*>(uintptr_t(real.gpuAddress()));
  std::memset(common->GetMappedSlice()->mapPtr, value, kSize);
  if (c.staged)
    std::memcpy(drawn, common->GetMappedSlice()->mapPtr, kSize);
  CHECK(std::all_of(drawn, drawn + kSize, [value] (uint8_t b) { return b == value; }));
  return buffer;
}

static void testFailures(bool index, const Config& c) {
  D3D9DeviceEx device;
  auto* survivor = createAndDraw(device, index, kConfigs[0], 1u);   // a live buffer the failures must not touch
  const unsigned buffers = c.staged ? 2u : 1u;

  for (int cycle = 0; cycle < 3; cycle++) {
    inject(Fail::Host);
    const unsigned drains = device.Backend().drains;
    fails(device, index, c, D3DERR_OUTOFVIDEOMEMORY);
    CHECK(g_inject.hostTries == 2u && device.Backend().drains == drains + 1u);
    CHECK(g_inject.newBuffers == buffers - 1u);             // the real buffer of a staged one

    for (unsigned at = 0u; at < buffers; at++) {
      inject(Fail::Metal, at);
      fails(device, index, c, D3DERR_OUTOFVIDEOMEMORY);
      CHECK(g_inject.newBuffers == at + 1u);                // nothing is created after a failure
    }
    inject(Fail::NoMapping, buffers - 1u);
    fails(device, index, c, D3DERR_OUTOFVIDEOMEMORY);
    CHECK(g_inject.newBuffers == buffers);

    inject(Fail::HostOnce);                                 // the drain makes room
    auto* buffer = createAndDraw(device, index, c, uint8_t(2 + cycle));
    CHECK(g_inject.hostTries == 2u);
    inject(Fail::None);

    CHECK(device.m_losableResourceCounter == 1u + (c.pool == D3DPOOL_DEFAULT));
    if (buffer)
      buffer->Release();
    CHECK(device.Reset() == D3DERR_INVALIDCALL);            // the survivor is alive
  }

  CHECK(static_cast<uint8_t*>(survivor->Common()->GetMappedSlice()->mapPtr)[kSize - 1u] == 1u);
  survivor->Release();
  CHECK(device.m_losableResourceCounter == 0u && device.m_refs == 0u);
  CHECK(device.Reset() == D3D_OK);
  CHECK(g_gpu.empty() && g_host.empty() && device.Backend().bytes == 0);
  if (auto* buffer = createAndDraw(device, index, c, 9u))   // and the device still works after it
    buffer->Release();
  CHECK(g_gpu.empty() && g_host.empty());
}

// An invalid request is refused before any allocation, also when that would fail.
static void testInvalid(bool index) {
  D3D9DeviceEx device;
  for (Fail kind : { Fail::None, Fail::Host }) {
    inject(kind);
    fails(device, index, kConfigs[0], D3DERR_INVALIDCALL, 0u);
    fails(device, index, { 0u, D3DPOOL_SCRATCH, true }, D3DERR_INVALIDCALL);
    fails(device, index, { D3DUSAGE_DYNAMIC, D3DPOOL_MANAGED, true }, D3DERR_INVALIDCALL);
    fails(device, index, { D3DUSAGE_RENDERTARGET, D3DPOOL_DEFAULT, true }, D3DERR_INVALIDCALL);
    CHECK(g_inject.hostTries == 0u && g_inject.newBuffers == 0u);
  }
  inject(Fail::None);
  device.m_initializer->refuses = true;
  fails(device, index, { 0u, D3DPOOL_MANAGED, true }, D3DERR_INVALIDCALL);
}

int main() {
  for (bool index : { false, true }) {
    for (const Config& c : kConfigs)
      testFailures(index, c);
    testInvalid(index);
  }
  CHECK(g_gpu.empty() && g_host.empty());
  std::printf(g_fail ? "%d checks failed\n" : "ok\n", g_fail);
  std::fflush(stdout);   // LeakSanitizer may exit before stdio does it
  return g_fail ? 1 : 0;
}
