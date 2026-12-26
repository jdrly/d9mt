// The UP buffer and a texture's map buffer without the memory for them. The code under test is the driver's
// own, from the draws, LockImage and GetRenderTargetData down to the backend's createBuffer, renameBuffer and
// hostAlloc, with a 32-bit process's file mappings: test/native/up_texmap_oom_extract.py cuts it out into the
// .inc files. The bridge, Win32, the CS thread (its commands run when the test says so) and the GPU are fakes.
// Every allocation fails as a refused host allocation, a refused Metal buffer and a missing mapping. Checked:
//  - a draw that gets no UP memory, for the first UP buffer, a rollover or an oversized one, returns
//    D3DERR_OUTOFVIDEOMEMORY, draws nothing and keeps the UP buffer; the bound streams and index buffer still
//    draw, the UP draws before it read their own bytes, and it works once there is memory;
//  - a texture that gets no map buffer, or whose data can't be mapped, fails the Lock or the readback with a
//    null pointer and keeps its data, its readback and its state; the next one works;
//  - a constant buffer that gets no memory, for its first backing or a wrap, returns null and records nothing;
//    what it handed out before keeps its bytes, and it works once there is memory;
//  - without host memory the bridge is never asked for memory Metal would own, and nothing leaks.
//
//   scripts/run-native-tests.sh
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "../../driver/backend/wmt_handle.h"
#include "../../driver/d3d9/d3d9_fan_indices.h"
#include "../../driver/mtl/mtl_render_stats.h"
#include "../../driver/mtl/mtl_resource.h"
#include "../../driver/util/util_bit.h"
#include "../../driver/util/util_error.h"
#include "../../driver/util/util_flags.h"
#include "../../driver/util/util_image_math.h"
#include "../../driver/util/util_likely.h"

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { if (g_fail++ < 20) std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

// ---- Win32 and the bridge ----------------------------------------------------------------

#define MEM_COMMIT 0x1000u
#define MEM_RESERVE 0x2000u
#define MEM_RELEASE 0x8000u
#define SEC_COMMIT 0x8000000u
#define PAGE_READWRITE 0x04u
#define FILE_MAP_ALL_ACCESS 0xf001fu
#define STDMETHODCALLTYPE
#define CONST const
using SIZE_T = size_t;
using HANDLE = void*;
#define INVALID_HANDLE_VALUE (reinterpret_cast<HANDLE>(intptr_t(-1)))

enum class Fail { None, Host, Metal, NoMapping };
constexpr Fail kFails[] = { Fail::Host, Fail::Metal, Fail::NoMapping };
static Fail     g_inject = Fail::None;
static bool     g_failViews = false;       // MapViewOfFile
static unsigned g_refused = 0u;            // what the injected failure hit

static std::map<obj_handle_t, bool> g_gpu;
static std::map<void*, std::unique_ptr<uint8_t[]>> g_host;
static int g_views = 0;

static void* VirtualAlloc(void*, SIZE_T size, unsigned, unsigned) {
  if (g_inject == Fail::Host) {
    g_refused++;
    return nullptr;
  }
  auto memory = std::make_unique<uint8_t[]>(size);
  void* p = memory.get();
  g_host.emplace(p, std::move(memory));
  return p;
}
static int VirtualFree(void* p, size_t, unsigned) {
  CHECK(g_host.erase(p) == 1u);
  return 1;
}

struct SYSTEM_INFO { uint32_t dwAllocationGranularity; };
static void GetSystemInfo(SYSTEM_INFO* info) { info->dwAllocationGranularity = 65536u; }
static HANDLE CreateFileMappingA(HANDLE, void*, unsigned, unsigned, size_t size, const char*) {
  return new std::vector<uint8_t>(size);
}
static void CloseHandle(HANDLE h) { delete static_cast<std::vector<uint8_t>*>(h); }
static void* MapViewOfFile(HANDLE h, unsigned, unsigned, size_t offset, size_t size) {
  if (g_failViews) {
    g_refused++;
    return nullptr;
  }
  auto* file = static_cast<std::vector<uint8_t>*>(h);
  CHECK(offset + size <= file->size());
  g_views++;
  return file->data() + offset;
}
static void UnmapViewOfFile(void* p) { CHECK(p != nullptr); g_views--; }

extern "C" obj_handle_t MTLDevice_newBuffer(obj_handle_t, WMTBufferInfo* info) {
  static obj_handle_t next = 0x100u;
  CHECK(info->memory.get() != nullptr);    // never Metal's memory for the CPU to write
  if (g_inject == Fail::Metal) {
    g_refused++;
    return 0u;
  }
  info->gpu_address = uint64_t(uintptr_t(info->memory.get()));
  if (g_inject == Fail::NoMapping) {
    g_refused++;
    info->memory.set(nullptr);
  }
  g_gpu[++next] = true;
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
  using mutex = std::mutex;
  namespace env { constexpr bool is32BitHostPlatform() { return sizeof(void*) == 4u; } }
  namespace prof { const bool g_profEnabled = false; }

  #include "buffer_info.inc"

  class MtlDevice : public RcObject {
  public:
    virtual ~MtlDevice() { }
    virtual Rc<MtlBuffer> createBuffer(const MtlBufferCreateInfo& info) = 0;
    virtual Rc<MtlAllocation> renameBuffer(MtlBuffer* buffer, bool requireHostMemory) = 0;
  };
  #include "storage.inc"
}

#define DXVK_USE_UNMAPPABLE_MEMORY   // as in a 32-bit process
#include "allocator.inc"
namespace dxvk {
  #include "memory_file.inc"
}

namespace dxvk::backend {
  #include "backend_types.inc"

  class MtlBufferImpl : public MtlBuffer {
  public:
    MtlBufferCreateInfo info = { };
    void bindDevice(MtlDevice* device) { m_device = device; }
    Rc<MtlAllocation> takeRecycledStorage() { return nullptr; }
  };

  // Commands hold what they use here, so what is destroyed is freed at once.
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
    Rc<MtlAllocation> renameBuffer(MtlBuffer* buffer, bool requireHostMemory) override;
    void* hostAlloc(uint64_t size);
    void waitForIdle() { }
    Residency& residency() { return *m_residency; }
    Submissions& submissions() { return *m_tracker; }
    void memAdd(MtlMemCategory, uint64_t n) { bytes += int64_t(n); }
    void memSub(MtlMemCategory, uint64_t n) { bytes -= int64_t(n); }
    void labelResource(obj_handle_t, MtlMemCategory, const void*, uint64_t) { }

    int64_t bytes = 0;
  private:
    struct { obj_handle_t handle() const { return 1u; } } m_device;
    std::unique_ptr<Residency>   m_residency = std::make_unique<Residency>();
    std::unique_ptr<Submissions> m_tracker   = std::make_unique<Submissions>();
    bool     m_labels = false;
    uint64_t m_diagBuffersCreated = 0u, m_diagBuffersRenamed = 0u, m_diagBuffersRecycled = 0u;
  };

  static WMTResourceOptions storageOptions(MtlCpuAccess access) {
    return access == MtlCpuAccess::None ? WMTResourceStorageModePrivate : WMTResourceStorageModeShared;
  }

  #include "backend.inc"
}

// ---- the frontend ------------------------------------------------------------------------

namespace dxvk {
  using UINT = uint32_t;
  using INT = int32_t;
  using BOOL = int;
  using DWORD = uint32_t;
  using HRESULT = int32_t;
  inline bool FAILED(HRESULT hr) { return hr < 0; }
  constexpr BOOL FALSE = 0;
  constexpr HRESULT D3D_OK = 0, D3DERR_OUTOFVIDEOMEMORY = -1, D3DERR_INVALIDCALL = -2, D3DERR_WASSTILLDRAWING = -3,
                    D3DERR_DEVICELOST = -4;
  constexpr DWORD D3DLOCK_READONLY = 0x10u, D3DLOCK_NOOVERWRITE = 0x1000u, D3DLOCK_DISCARD = 0x2000u,
                  D3DLOCK_DONOTWAIT = 0x4000u, D3DLOCK_NO_DIRTY_UPDATE = 0x8000u;
  constexpr DWORD D3DUSAGE_RENDERTARGET = 0x1u, D3DUSAGE_DEPTHSTENCIL = 0x2u, D3DUSAGE_WRITEONLY = 0x8u;
  constexpr DWORD D3DSTREAMSOURCE_INSTANCEDATA = 2u << 30;
  enum D3DPOOL { D3DPOOL_DEFAULT, D3DPOOL_MANAGED, D3DPOOL_SYSTEMMEM };
  enum D3DRESOURCETYPE { D3DRTYPE_SURFACE, D3DRTYPE_TEXTURE, D3DRTYPE_CUBETEXTURE, D3DRTYPE_VOLUMETEXTURE };
  enum D3DPRIMITIVETYPE { D3DPT_TRIANGLELIST, D3DPT_TRIANGLEFAN };
  enum D3DFORMAT { D3DFMT_INDEX16, D3DFMT_INDEX32 };
  enum D3DTEXTUREFILTERTYPE { D3DTEXF_NONE, D3DTEXF_LINEAR };
  constexpr int D3DMULTISAMPLE_NONE = 0;
  enum class D3D9Format { INDEX16, INDEX32, A8R8G8B8, ATI1, ATI2 };
  struct D3DBOX { UINT Left, Top, Right, Bottom, Front, Back; };
  struct D3DLOCKED_BOX { INT RowPitch, SlicePitch; void* pBits; };
  namespace caps { constexpr uint32_t MaxStreams = 2u; }
  inline bool IsPoolManaged(D3DPOOL pool) { return pool == D3DPOOL_MANAGED; }

  namespace hitch {
    constexpr bool g_enabled = false;
    enum Cat { TexLock };
    struct Profiler { };
    struct Scope { Scope(Profiler&, Cat) { } };
  }
  namespace rstore { enum class Api { LockRect, GetRenderTargetData }; }
  namespace stats {
    enum class LockWait { Readback };
    template<typename Device, typename Count> auto lockAndCount(Device&, Count&& count) {
      count();
      struct Lock { ~Lock() { } };
      return Lock();
    }
  }

  const MtlFormatInfo* lookupFormatInfo(MtlFormat) {
    static const MtlFormatInfo info = { 4u };
    return &info;
  }

  // ---- the CS thread and the GPU
  using Vertices = std::vector<std::array<uint32_t, caps::MaxStreams>>;

  struct Image : MtlTexture { std::vector<std::vector<uint32_t>> mips; };

  struct MtlContext {
    MtlBufferSlice                       constants;   // and what each upload bound, read when the GPU gets to it
    std::vector<std::vector<uint32_t>>   constantReads;
    void bindUniformBuffer(MtlStageMask, uint32_t, MtlBufferSlice&& slice) { constants = std::move(slice); }
    void bindUniformBufferRange(MtlStageMask, uint32_t, MtlDeviceSize offset, MtlDeviceSize size) {
      auto& r = constantReads.emplace_back(size / 4u);
      for (size_t i = 0u; i < r.size(); i++)
        r[i] = read(constants, offset + 4u * i, 4u);
    }
    void uploadBuffer(const Rc<MtlBuffer>&, MtlDeviceSize, const Rc<MtlBuffer>&, MtlDeviceSize, MtlDeviceSize) { }

    struct Stream { MtlBufferSlice slice; uint32_t stride = 0u; };
    std::array<Stream, caps::MaxStreams> streams;
    MtlBufferSlice        indices;
    MtlIndexType          indexType = MtlIndexType::Uint32;
    std::vector<Vertices> draws;

    static uint32_t read(const MtlBufferSlice& slice, uint64_t offset, uint32_t size) {
      uint32_t value = 0u;
      if (slice.defined() && offset + size <= slice.length())
        std::memcpy(&value, reinterpret_cast<const void*>(uintptr_t(slice.gpuAddress(offset))), size);
      return value;
    }
    void fetch(Vertices& out, uint64_t vertex) {
      auto& v = out.emplace_back();
      for (size_t i = 0u; i < streams.size(); i++)
        v[i] = read(streams[i].slice, vertex * streams[i].stride, 4u);
    }

    void bindVertexBuffer(uint32_t i, MtlBufferSlice&& slice, uint32_t stride) { streams[i] = { std::move(slice), stride }; }
    void bindIndexBuffer(MtlBufferSlice&& slice, MtlIndexType type) { indices = std::move(slice); indexType = type; }
    void draw(uint32_t, const MtlDrawArgs* d) {
      Vertices v;
      for (uint32_t i = 0u; i < d->vertexCount; i++)
        fetch(v, d->firstVertex + i);
      draws.push_back(std::move(v));
    }
    void drawIndexed(uint32_t, const MtlDrawIndexedArgs* d) {
      const uint32_t size = indexType == MtlIndexType::Uint16 ? 2u : 4u;
      Vertices v;
      for (uint32_t i = 0u; i < d->indexCount; i++)
        fetch(v, int64_t(read(indices, uint64_t(d->firstIndex + i) * size, size)) + d->vertexOffset);
      draws.push_back(std::move(v));
    }
    void invalidateBuffer(const Rc<MtlBuffer>& buffer, Rc<MtlAllocation>&& old) {
      CHECK(buffer->storage() != nullptr && old != nullptr);
      for (auto& s : streams)        // as the backend does: what is bound now reads the new backing
        if (s.slice.buffer() == buffer)
          s.slice.refreshStorage();
      for (auto* s : { &indices, &constants })
        if (s->buffer() == buffer)
          s->refreshStorage();
    }
    void resolveTexture(const Rc<MtlTexture>&, const Rc<MtlTexture>&, const MtlResolveRegion&, MtlFormat,
                        MtlResolveMode, MtlResolveMode) { }
    void copyTextureToBuffer(const Rc<MtlBuffer>& buffer, MtlDeviceSize offset, uint32_t, uint32_t, MtlFormat,
                             const Rc<MtlTexture>& image, const MtlSubresourceLayers& layers, MtlOrigin, MtlExtent3D) {
      const auto& mip = static_cast<Image*>(image.ptr())->mips[layers.mipLevel];
      std::memcpy(buffer->mapPtr(offset), mip.data(), mip.size() * 4u);
    }
  };

  // ---- buffers and textures
  struct D3D9BufferSlice { MtlBufferSlice slice; void* mapPtr = nullptr; };
  enum { D3D9_COMMON_BUFFER_TYPE_MAPPING };

  class D3D9CommonBuffer {
  public:
    struct Description { UINT Size; D3D9Format Format; };
    D3D9CommonBuffer(const Rc<MtlDevice>& device, UINT size) : m_desc { size, D3D9Format::INDEX16 } {
      MtlBufferCreateInfo info;
      info.size      = size;
      info.cpuAccess = MtlCpuAccess::Write;
      m_buffer = device->createBuffer(info);
    }
    const Description* Desc() const { return &m_desc; }
    const Rc<MtlAllocation>& GetMappedSlice() const { return m_buffer->storage(); }
    template<int> const Rc<MtlBuffer>& GetBuffer() const { return m_buffer; }
    bool NeedsReadback() const { return false; }
    uint64_t GetMappingBufferSequenceNumber() const { return 0u; }
    bool DoPerDrawUpload() const { return perDraw; }
    bool perDraw = false;
  private:
    Description   m_desc;
    Rc<MtlBuffer> m_buffer;
  };

  struct BufferRef {                 // the state's reference to a bound buffer
    D3D9CommonBuffer* buffer = nullptr;
    D3D9CommonBuffer* ptr() const { return buffer; }
    void operator = (D3D9CommonBuffer* b) { buffer = b; }
  };
  inline D3D9CommonBuffer* GetCommonBuffer(const BufferRef& ref) { return ref.buffer; }
  inline MtlIndexType DecodeIndexType(D3D9Format f) { return f == D3D9Format::INDEX16 ? MtlIndexType::Uint16 : MtlIndexType::Uint32; }

  enum D3D9ConversionFormat { D3D9ConversionFormat_None };
  struct D3D9BumpFormat {
    static D3D9BumpFormat Get(D3D9ConversionFormat) { return { }; }
    void PackReadback(void*, MtlExtent3D) { }
  };
  struct D3D9_FORMAT_BLOCK_SIZE { UINT Width, Height; };
  inline D3D9_FORMAT_BLOCK_SIZE GetFormatAlignedBlockSize(D3D9Format) { return { 0u, 0u }; }
  inline MtlFormat GetPackedDepthStencilFormat(D3D9Format) { return MtlFormat::Invalid; }
  inline void ConvertBox(D3DBOX b, MtlOrigin& offset, MtlSize& extent) {
    offset = { int32_t(b.Left), int32_t(b.Top), int32_t(b.Front) };
    extent = { b.Right - b.Left, b.Bottom - b.Top, b.Back - b.Front };
  }
  inline uint32_t CalcImageLockOffset(uint32_t, uint32_t pitch, const MtlFormatInfo*, const D3DBOX* box) {
    return box ? box->Top * pitch + box->Left * 4u : 0u;
  }

  enum D3D9_COMMON_TEXTURE_MAP_MODE { D3D9_COMMON_TEXTURE_MAP_MODE_NONE, D3D9_COMMON_TEXTURE_MAP_MODE_BACKED,
                                      D3D9_COMMON_TEXTURE_MAP_MODE_SYSTEMMEM, D3D9_COMMON_TEXTURE_MAP_MODE_UNMAPPABLE };
  struct D3D9_COMMON_TEXTURE_DESC {
    UINT Width, Height, Depth, MipLevels;
    DWORD Usage;
    D3DPOOL Pool;
    D3D9Format Format;
    bool IsLockable = true;
    bool isSceneScaled() const { return false; }
  };

  enum class Tristate : int32_t { Auto = -1, False = 0, True = 1 };
  struct D3D9SpecData { uint32_t data[16]; };
  struct D3D9ShaderResourceMapping {
    enum class CbvIndex : uint32_t { VSClipPlanes, VSFixedFunction, VSVertexBlendData, VSStaticConstants, VSDynamicConstants,
                                     PSShared, PSStaticConstants, SpecData, Count };
  };

  class D3D9DeviceEx;
  constexpr UINT kLarge = 160u;      // its data spans several pages of a file mapping
  static UINT g_size = 16u;

  // Square and with four bytes a texel, its mips one after another.
  class D3D9CommonTexture {
  public:
    D3D9CommonTexture(D3D9DeviceEx* device, UINT size, UINT mips, D3DPOOL pool, D3D9_COMMON_TEXTURE_MAP_MODE mode,
                      DWORD usage = 0u);
    void* GetData(UINT Subresource);
    bool CreateBuffer(bool Initialize, uint32_t Size);
    MtlBufferSlice GetBufferSlice(UINT Subresource);
    #include "texture_state.inc"

    const D3D9_COMMON_TEXTURE_DESC* Desc() const { return &m_desc; }
    D3D9_COMMON_TEXTURE_MAP_MODE GetMapMode() const { return m_mapMode; }
    const Rc<MtlTexture>& GetImage() const { return m_image; }
    const Rc<MtlTexture>& GetResolveImage() const { return m_image; }
    const Rc<MtlBuffer>& GetBuffer() const { return m_buffer; }
    bool IsManaged() const { return IsPoolManaged(m_desc.Pool); }
    UINT CalcSubresource(UINT, UINT mip) const { return mip; }
    MtlExtent3D GetExtentMip(UINT i) const { return util::computeMipLevelExtent({ m_desc.Width, m_desc.Height, 1u }, i); }
    MtlDeviceSize GetMipSize(UINT i) const { return MtlDeviceSize(GetExtentMip(i).width) * GetExtentMip(i).height * 4u; }
    uint32_t GetTotalSize() const { return m_totalSize; }
    MtlSubresourceLayers GetSubresourceFromIndex(MtlAspectMask aspects, UINT i) const { return { aspects, i, 0u, 1u }; }
    D3D9DeviceEx* Device() const { return m_device; }
    D3DRESOURCETYPE GetType() const { return D3DRTYPE_TEXTURE; }
    struct Mapping {
      MtlFormat FormatColor = MtlFormat::RGBA8Unorm;
      struct { D3D9ConversionFormat FormatType = D3D9ConversionFormat_None; } ConversionFormatInfo;
      bool IsValid() const { return true; }
    };
    const Mapping& GetFormatMapping() const { return m_mapping; }
    uint64_t GetMappingBufferSequenceNumber(UINT) const { return 0u; }
    void SetLocked(UINT i, bool v) { m_locked.set(i, v); }
    bool GetLocked(UINT i) const { return m_locked.get(i); }
    void SetNeedsUpload(UINT i, bool v) { m_needsUpload.set(i, v); }
    bool NeedsUpload(UINT i) const { return m_needsUpload.get(i); }
    std::vector<uint32_t>& pixels(UINT mip) { return static_cast<Image*>(m_image.ptr())->mips[mip]; }

  private:
    D3D9DeviceEx*                m_device;
    D3D9_COMMON_TEXTURE_DESC     m_desc;
    D3D9_COMMON_TEXTURE_MAP_MODE m_mapMode;
    Mapping                      m_mapping;
    Rc<MtlTexture>               m_image;
    Rc<MtlBuffer>                m_buffer;
    MemoryFileRegion             m_data;
    uint32_t                     m_totalSize = 0u;
    std::array<uint32_t, 8>      m_memoryOffset = { };
    bit::bitset<8>               m_locked = { }, m_needsReadback = { }, m_needsUpload = { };
    std::array<D3DBOX, 1>        m_dirtyBoxes = { };
  };

  struct RECT { int32_t left, top, right, bottom; };
  using LONG = int32_t;
  struct D3DLOCKED_RECT { INT Pitch; void* pBits; };
  struct D3D9Surface {
    D3D9CommonTexture* m_texture;
    UINT               m_mipLevel;
    D3D9DeviceEx*      m_parent = nullptr;
    UINT               m_face = 0u;
    HRESULT LockRect(D3DLOCKED_RECT* pLockedRect, CONST RECT* pRect, DWORD Flags);
    UINT GetMipLevel() const { return m_mipLevel; }
    UINT GetSubresource() const { return m_mipLevel; }
    MtlExtent3D GetSurfaceExtent() const { return m_texture->GetExtentMip(m_mipLevel); }
  };
  using IDirect3DSurface9 = D3D9Surface;
  inline D3D9CommonTexture* GetCommonTexture(D3D9Surface* s) { return s->m_texture; }
  template<typename T> struct Com {
    T* p = nullptr;
    T* ptr() const { return p; }
    T** operator & () { return &p; }
    T* operator -> () const { return p; }
    bool operator != (std::nullptr_t) const { return p != nullptr; }
  };
  struct DsUse { enum class Kind { Lock, GetRenderTargetData }; };

  enum class D3D9DeviceDirtyFlag { VertexBuffers, IndexBuffer };
  enum class D3D9DeviceLostState { Ok };
  enum class D3D9CmdType { None, Draw, DrawIndexed };
  struct D3D9DeviceLock { ~D3D9DeviceLock() { } };

  struct VertexDecl {
    uint32_t GetSize(uint32_t) const { return 4u; }
    uint32_t GetStreamMask() const { return (1u << caps::MaxStreams) - 1u; }
  };

  class D3D9DeviceEx {
    Rc<MtlDevice> m_dxvkDevice = new backend::MtlDeviceImpl();   // outlives all that has its memory
  public:
    HRESULT DrawPrimitive(D3DPRIMITIVETYPE, UINT, UINT);
    HRESULT DrawIndexedPrimitive(D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
    HRESULT DrawPrimitiveUP(D3DPRIMITIVETYPE, UINT, const void*, UINT);
    HRESULT DrawIndexedPrimitiveUP(D3DPRIMITIVETYPE, UINT, UINT, UINT, const void*, D3DFORMAT, const void*, UINT);
    HRESULT GetRenderTargetData(IDirect3DSurface9*, IDirect3DSurface9*);
    HRESULT LockImage(D3D9CommonTexture*, UINT, UINT, D3DLOCKED_BOX*, const D3DBOX*, DWORD);
    HRESULT UploadPerDrawData(UINT&, UINT, UINT&, UINT, INT&, bool*, bool*, fan::Source*);
    fan::Source GetIndexedFan(UINT, UINT) const;
    void BindFanList(fan::Source&, MtlBufferSlice&&, void*);
    HRESULT BindIndexedFanAsList(fan::Source&);
    D3D9BufferSlice AllocUPBuffer(MtlDeviceSize size);

    const Rc<MtlDevice>& GetDXVKDevice() const { return m_dxvkDevice; }
    backend::MtlDeviceImpl& Backend() { return static_cast<backend::MtlDeviceImpl&>(*m_dxvkDevice.ptr()); }
    MemoryFilePool* GetAllocator() { return &m_memoryAllocator; }
    bool IsD3D8Compatible() const { return false; }

    void run() {
      auto commands = std::move(m_commands);
      m_commands.clear();
      for (auto& c : commands)
        c(&context);
    }
    size_t recorded() const { return m_commands.size(); }

    void bind(D3D9CommonBuffer* v0, D3D9CommonBuffer* v1, D3D9CommonBuffer* ib) {
      m_state.vertexBuffers[0] = { { v0 }, 0u, v0->Desc()->Size, 4u };
      m_state.vertexBuffers[1] = { { v1 }, 0u, v1->Desc()->Size, 4u };
      m_state.indices = ib;
      m_vbSlotTracking.bound = 0x3u;
      m_vbSlotTracking.uploadPerDraw = v0->perDraw ? 0x3u : 0u;
      m_dirty.set(D3D9DeviceDirtyFlag::VertexBuffers);
      m_dirty.set(D3D9DeviceDirtyFlag::IndexBuffer);
    }
    void setPerDraw(bool v) {
      for (auto& b : m_state.vertexBuffers)
        b.vertexBuffer.buffer->perDraw = v;
      m_state.indices.buffer->perDraw = v;
      m_vbSlotTracking.uploadPerDraw = v ? 0x3u : 0u;
    }

    // All that a failed draw must leave alone.
    struct State {
      const void *upBuffer, *upStorage, *upMapping, *v0, *v1, *indices;
      uint64_t upOffset;
      size_t commands, gpu, host;
      int64_t bytes;
      bool operator == (const State& o) const {
        return upBuffer == o.upBuffer && upStorage == o.upStorage && upMapping == o.upMapping && v0 == o.v0
          && v1 == o.v1 && indices == o.indices && upOffset == o.upOffset && commands == o.commands && gpu == o.gpu
          && host == o.host && bytes == o.bytes;
      }
    };
    State state() {
      return { m_upBuffer.ptr(), m_upBufferAllocation.ptr(), m_upBufferMapPtr, m_state.vertexBuffers[0].vertexBuffer.ptr(),
        m_state.vertexBuffers[1].vertexBuffer.ptr(), m_state.indices.ptr(), m_upBufferOffset, recorded(), g_gpu.size(),
        g_host.size(), Backend().bytes };
    }
    uint64_t upLeft() const { return m_upBuffer != nullptr ? (1u << 20) - m_upBufferOffset : 1u << 20; }

    MtlContext context;
    unsigned   uploadsMarked = 0u;

    template<CsFamily, typename Cmd> void EmitCs(Cmd&& command) {
      m_commands.push_back([c = std::make_shared<std::decay_t<Cmd>>(std::move(command))] (MtlContext* ctx) { (*c)(ctx); });
    }
    struct CsData { alignas(8) uint8_t args[32]; void* first() { return args; } };
    template<CsFamily, typename M, typename Cmd> CsData* EmitCsCmd(D3D9CmdType, size_t, Cmd&& command) {
      auto data = std::make_shared<CsData>();
      m_csData = data.get();
      m_commands.push_back([data, c = std::move(command)] (MtlContext* ctx) mutable {
        c(ctx, reinterpret_cast<M*>(data->args), 1u);
      });
      return m_csData;
    }
    struct Options { bool constUploadAlign16 = false; Tristate deviceLocalConstantBuffers = Tristate::Auto; } options;
    const Options* GetOptions() const { return &options; }

  private:
    #include "up_fill.inc"

    struct CsChunk { void* pushData(CsData*, uint32_t) { return nullptr; } void notePush(CsFamily, uint32_t) { } } m_chunk;

    D3D9DeviceLock LockDevice() { return { }; }
    HRESULT PrepareDraw(D3DPRIMITIVETYPE, bool UploadVBOs, bool UploadIBO, bool = false) {
      #include "bind_dirty.inc"
      return D3D_OK;
    }
    void BindVertexBuffer(uint32_t i, D3D9CommonBuffer* b, UINT offset, UINT length, UINT stride) {
      EmitCs<CsFamily::Geometry>([slice = b ? MtlBufferSlice(b->GetBuffer<0>(), offset, length) : MtlBufferSlice(), i, stride]
        (MtlContext* ctx) mutable { ctx->bindVertexBuffer(i, std::move(slice), stride); });
    }
    void BindIndices() {
      auto* b = m_state.indices.ptr();
      EmitCs<CsFamily::Geometry>([slice = b ? MtlBufferSlice(b->GetBuffer<0>(), 0u, b->Desc()->Size) : MtlBufferSlice()]
        (MtlContext* ctx) mutable { ctx->bindIndexBuffer(std::move(slice), MtlIndexType::Uint16); });
    }
    static uint32_t GetVertexCount(D3DPRIMITIVETYPE type, UINT count) { return type == D3DPT_TRIANGLEFAN ? count + 2u : 3u * count; }
    static MtlDrawArgs GenerateDrawInfo(D3DPRIMITIVETYPE type, UINT count, UINT instances) {
      return { GetVertexCount(type, count), instances };
    }
    uint32_t GetInstanceCount() const { return 1u; }
    void TrackDirectBufferUses(bool) { }
    void DebugOnDraw(D3DPRIMITIVETYPE, UINT, const char*, UINT) { }
    bool CanOnlySWVP() const { return false; }
    bool WaitForResource(const MtlBuffer&, uint64_t, DWORD, stats::LockWait) { run(); return true; }

    void ProfApi(rstore::Api) { }
    void NoteDsUse(DsUse::Kind) { }
    void UnmapTextures() { }
    const MtlFormatInfo* UnsupportedFormatInfo(D3D9Format) const { return lookupFormatInfo(MtlFormat::Invalid); }
    void TrackTextureMappingBufferSequenceNumber(D3D9CommonTexture*, UINT) { }
    void MarkTextureNeedsUpload(D3D9CommonTexture* t, UINT i) { t->SetNeedsUpload(i, true); uploadsMarked++; }
    bool IsDeviceLost() const { return false; }
    HRESULT StretchRect(IDirect3DSurface9*, const void*, IDirect3DSurface9*, const void*, D3DTEXTUREFILTERTYPE) { return D3DERR_INVALIDCALL; }
    HRESULT CreateRenderTarget(UINT, UINT, D3DFORMAT, int, DWORD, BOOL, IDirect3DSurface9**, HANDLE*) { return D3DERR_INVALIDCALL; }

    MemoryFilePool     m_memoryAllocator;
    std::vector<std::function<void (MtlContext*)>> m_commands;
    CsChunk*           m_csChunk = &m_chunk;
    CsData*            m_csData = nullptr;
    D3D9CmdType        m_csDataType = D3D9CmdType::None;
    Rc<MtlBuffer>      m_upBuffer;
    Rc<MtlAllocation>  m_upBufferAllocation;
    MtlDeviceSize      m_upBufferOffset = 0ull;
    void*              m_upBufferMapPtr = nullptr;
    VertexDecl         m_decl;
    struct {
      VertexDecl* vertexDecl;
      struct { BufferRef vertexBuffer; UINT offset, length, stride; } vertexBuffers[caps::MaxStreams];
      BufferRef   indices;
      DWORD       streamFreq[caps::MaxStreams] = { 1u, 1u };
    } m_state = { &m_decl, { }, { } };
    using D3D9VBO = std::remove_reference_t<decltype(m_state.vertexBuffers[0])>;
    struct { uint32_t bound = 0u, uploadPerDraw = 0u; } m_vbSlotTracking;
    struct { uint32_t streamsInstanced = 0u, streamsUsed = 0u; } m_iaState;
    struct { struct { uint64_t drawCalls = 0u; } frontend; } m_statsWindow;
    struct { bool hooks = false; } m_dbg;
    Flags<D3D9DeviceDirtyFlag> m_dirty;
    hitch::Profiler    m_hitch;
    struct { bool watching() const { return false; } } m_dsGuard;
    struct { bool inScene() const { return false; } } m_scene;
    struct AutoDs { D3D9CommonTexture* GetCommonTexture() const { return nullptr; } };
    struct AutoDsRef : Com<D3D9Surface> { AutoDs ds; const AutoDs* operator -> () const { return &ds; } } m_autoDepthStencil;
    D3D9Surface*       m_nativeBB = nullptr;
    D3D9DeviceLostState m_deviceLostState = D3D9DeviceLostState::Ok;
  };

  D3D9CommonTexture::D3D9CommonTexture(D3D9DeviceEx* device, UINT size, UINT mips, D3DPOOL pool,
                                       D3D9_COMMON_TEXTURE_MAP_MODE mode, DWORD usage)
  : m_device(device), m_desc { size, size, 1u, mips, usage, pool, D3D9Format::A8R8G8B8 }, m_mapMode(mode) {
    for (UINT i = 0u; i < mips; i++) {
      m_memoryOffset[i] = m_totalSize;
      m_totalSize += uint32_t(GetMipSize(i));
    }
    if (pool != D3DPOOL_SYSTEMMEM) {
      Image* image = new Image();
      image->m_info.extent = { size, size, 1u };
      image->m_info.mipLevels = mips;
      for (UINT i = 0u; i < mips; i++)
        image->mips.emplace_back(GetMipSize(i) / 4u);
      m_image = image;
    }
    if (mode == D3D9_COMMON_TEXTURE_MAP_MODE_UNMAPPABLE)
      m_data = MemoryFileRegion(*device->GetAllocator(), m_totalSize);
    else if (pool != D3DPOOL_DEFAULT)
      CreateBuffer(false, m_totalSize);
  }

  class D3D9Initializer {
  public:
    void InitTexture(D3D9CommonTexture* pTexture, void* pInitialData);
    unsigned device = 0u, host = 0u;
  private:
    void InitDeviceLocalTexture(D3D9CommonTexture*) { device++; }
    void InitHostVisibleTexture(D3D9CommonTexture*, void*, void* p) { CHECK(p != nullptr); host++; }
    void SyncSharedTexture(D3D9CommonTexture*) { }
  };

}

#include "constants.inc"

namespace dxvk {
  #include "texture.inc"
  #include "init_texture.inc"
  #include "device.inc"
  #include "lock_rect.inc"
}

// ---- the UP draws ------------------------------------------------------------------------

using namespace dxvk;

// Up: the app's memory. Bound: the bound buffers, of which PerDraw ones are copied into the UP buffer by each draw.
enum Kind { ListUp, IndexedUp, FanUp, FanBound, ListPerDraw, IndexedPerDraw, FanPerDraw };
constexpr Kind kKinds[] = { ListUp, IndexedUp, FanUp, FanBound, ListPerDraw, IndexedPerDraw, FanPerDraw };
constexpr UINT kFew = 100u, kMany = 180000u;    // triangles; many don't fit an UP buffer
constexpr UINT kIndexed = 256u;                 // vertices an index reaches

static bool isPerDraw(Kind k) { return k >= ListPerDraw; }
static bool isIndexed(Kind k) { return k != ListUp && k != ListPerDraw; }
static bool isFan(Kind k) { return k == FanUp || k == FanBound || k == FanPerDraw; }
static uint16_t indexAt(UINT i) { return uint16_t(i * 7u % kIndexed); }

struct App {
  std::vector<uint32_t> up;
  std::vector<uint16_t> indices;
  D3D9CommonBuffer v0, v1, ib;
  App(D3D9DeviceEx& dev)
  : up(3u * kMany), indices(3u * kMany), v0(dev.GetDXVKDevice(), 12u * kMany), v1(dev.GetDXVKDevice(), 12u * kMany),
    ib(dev.GetDXVKDevice(), 6u * kMany) {
    for (UINT i = 0u; i < 3u * kMany; i++) {
      up[i] = 5000000u + i;
      indices[i] = indexAt(i);
      static_cast<uint32_t*>(v0.GetMappedSlice()->mapPtr)[i] = 1000000u + i;
      static_cast<uint32_t*>(v1.GetMappedSlice()->mapPtr)[i] = 2000000u + i;
      static_cast<uint16_t*>(ib.GetMappedSlice()->mapPtr)[i] = indexAt(i);
    }
  }
};

static HRESULT draw(D3D9DeviceEx& dev, const App& app, Kind kind, UINT triangles) {
  const auto type = isFan(kind) ? D3DPT_TRIANGLEFAN : D3DPT_TRIANGLELIST;
  switch (kind) {
    case ListUp:      return dev.DrawPrimitiveUP(type, triangles, app.up.data(), 4u);
    case IndexedUp:
    case FanUp:       return dev.DrawIndexedPrimitiveUP(type, 0u, kIndexed, triangles, app.indices.data(), D3DFMT_INDEX16, app.up.data(), 4u);
    case ListPerDraw: return dev.DrawPrimitive(type, 0u, triangles);
    default:          return dev.DrawIndexedPrimitive(type, 0, 0u, kIndexed, 0u, triangles);
  }
}

static Vertices expected(Kind kind, UINT triangles) {
  Vertices v;
  for (UINT i = 0u; i < 3u * triangles; i++) {
    const UINT corner = i % 3u, at = isFan(kind) ? (corner ? i / 3u + corner : 0u) : i;
    const uint32_t vertex = isIndexed(kind) ? indexAt(at) : at;
    v.push_back({ (kind <= FanUp ? 5000000u : 1000000u) + vertex, 2000000u + vertex });
  }
  return v;
}

struct Script {                      // the draws the GPU has to see
  D3D9DeviceEx& dev;
  const App& app;
  std::vector<Vertices> want;
  void draws(Kind kind, UINT triangles) {
    CHECK(draw(dev, app, kind, triangles) == D3D_OK);
    want.push_back(expected(kind, triangles));
  }
  void check() {
    dev.run();
    CHECK(dev.context.draws == want);
    dev.context.draws.clear();
    want.clear();
  }
};

static UINT bytesOf(Kind kind) {     // of a small draw's UP allocation; a per-draw fan's without its list
  switch (kind) {
    case ListUp:         return 12u * kFew;
    case IndexedUp:
    case FanUp:          return 4u * kIndexed + 6u * kFew;
    case FanBound:       return 6u * kFew;
    case ListPerDraw:    return 24u * kFew;
    case IndexedPerDraw: return 8u * kIndexed + 6u * kFew;
    default:             return 8u * kIndexed;
  }
}

enum Phase { First, Rollover, Oversized, FanRollover };

// Fail::None: the draws alone, the first of which starts at the phase's boundary.
static void failedDraw(Kind kind, Phase phase, Fail fail) {
  {
    D3D9DeviceEx dev;
    App app(dev);
    Script script = { dev, app, { } };
    dev.bind(&app.v0, &app.v1, &app.ib);
    dev.setPerDraw(isPerDraw(kind));
    const UINT triangles = phase == Oversized ? kMany : kFew;

    // The bound buffers' own draws, before and after the failures: they need no UP memory.
    auto drawBound = [&] {
      dev.setPerDraw(false);
      CHECK(dev.DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0u, kIndexed, 0u, kFew) == D3D_OK);
      script.want.push_back(expected(IndexedPerDraw, kFew));
      script.draws(ListPerDraw, kFew);
      dev.setPerDraw(isPerDraw(kind));
    };
    drawBound();

    if (phase != First) {
      // UP draws that are still to run. A rollover starts with less left than the allocation that fails needs;
      // FanRollover with room for the vertex copies alone, which must not stay behind in the old backing.
      const UINT leave = phase == Rollover ? 64u : phase == FanRollover ? align(bytesOf(kind), 64u) + 64u : (1u << 20) - 65536u;
      do {
        const UINT size = std::min<UINT>(65536u, UINT(dev.upLeft()) - leave) / 4u;
        CHECK(dev.DrawPrimitiveUP(D3DPT_TRIANGLEFAN, size - 2u, app.up.data(), 4u) == D3D_OK);
        script.want.emplace_back();
        for (UINT i = 0u; i < size; i++)
          script.want.back().push_back({ 5000000u + i, 2000000u + i });
      } while (dev.upLeft() > leave);
      CHECK(dev.upLeft() == leave);
      dev.bind(&app.v0, &app.v1, &app.ib);
      drawBound();
    }

    g_inject = fail;
    for (int i = 0; fail != Fail::None && i < 3; i++) {
      const auto before = dev.state();
      const unsigned refused = g_refused;
      CHECK(draw(dev, app, kind, triangles) == D3DERR_OUTOFVIDEOMEMORY);
      CHECK(g_refused > refused);
      CHECK(dev.state() == before);
      drawBound();
    }
    g_inject = Fail::None;

    for (UINT count : { triangles, kFew }) {
      script.draws(kind, count);
      if (kind <= FanUp)             // which unbinds what it replaced
        dev.bind(&app.v0, &app.v1, &app.ib);
      drawBound();
    }
    script.check();
  }
  CHECK(g_gpu.empty() && g_host.empty());
}

// ---- the constant buffers ----------------------------------------------------------------

static void failedConstants(Fail fail, bool wrap) {
  {
    D3D9DeviceEx dev;
    D3D9ConstantBuffer ring(&dev, D3D9ShaderResourceMapping::CbvIndex::VSStaticConstants);
    std::vector<std::vector<uint32_t>> want;
    auto upload = [&] {
      auto* data = ring.AllocTyped<uint32_t>(16384u);
      CHECK(data != nullptr);
      if (!data)
        return;
      want.emplace_back();
      for (uint32_t i = 0u; i < 16384u; i++)
        want.back().push_back(data[i] = 1000000u * uint32_t(want.size()) + i);
    };
    if (wrap)
      while (want.size() < 16u)      // 16 times 64 KiB: the next one has to rename
        upload();

    g_inject = fail;
    for (int i = 0; i < 3; i++) {
      const auto before = dev.state();
      const unsigned refused = g_refused;
      CHECK(ring.Alloc(65536u) == nullptr);
      CHECK(g_refused > refused && dev.state() == before && ring.GetWrapCount() == 0u);
    }
    g_inject = Fail::None;
    dev.run();                       // the recorded uploads still read their own bytes
    for (int i = 0; i < 2; i++)
      upload();
    CHECK(ring.GetWrapCount() == uint64_t(wrap));
    dev.run();
    CHECK(dev.context.constantReads == want);
  }
  CHECK(g_gpu.empty() && g_host.empty());
}

// ---- textures ----------------------------------------------------------------------------

struct TextureState {
  const void* buffer;
  bool locked, readback, upload;
  D3DBOX box;
  size_t commands, gpu, host;
  TextureState(D3D9DeviceEx& dev, D3D9CommonTexture& t, UINT mip)
  : buffer(t.GetBuffer().ptr()), locked(t.GetLocked(mip)), readback(t.NeedsReadback(mip)), upload(t.NeedsUpload(mip)),
    box(t.GetDirtyBox(0u)), commands(dev.recorded()), gpu(g_gpu.size()), host(g_host.size()) { }
  bool operator == (const TextureState& o) const {
    return buffer == o.buffer && locked == o.locked && readback == o.readback && upload == o.upload
      && !std::memcmp(&box, &o.box, sizeof(box)) && commands == o.commands && gpu == o.gpu && host == o.host;
  }
};

static void failLock(D3D9DeviceEx& dev, D3D9CommonTexture& t, UINT mip, DWORD flags) {
  const TextureState before(dev, t, mip);
  const unsigned refused = g_refused;
  D3DLOCKED_BOX box = { 1, 1, &box };
  CHECK(dev.LockImage(&t, 0u, mip, &box, nullptr, flags) == D3DERR_OUTOFVIDEOMEMORY);
  CHECK(box.pBits == nullptr && g_refused > refused);
  D3DLOCKED_RECT rect = { 1, &rect };
  D3D9Surface surface = { &t, mip, &dev };
  CHECK(surface.LockRect(&rect, nullptr, flags) == D3DERR_OUTOFVIDEOMEMORY && rect.pBits == nullptr);
  CHECK(TextureState(dev, t, mip) == before);
}

static uint32_t* lock(D3D9DeviceEx& dev, D3D9CommonTexture& t, UINT mip, DWORD flags = 0u) {
  D3DLOCKED_BOX box = { };
  CHECK(dev.LockImage(&t, 0u, mip, &box, nullptr, flags) == D3D_OK);
  CHECK(box.pBits != nullptr && t.GetLocked(mip));
  t.SetLocked(mip, false);
  static uint32_t none[kLarge * kLarge];
  return box.pBits ? static_cast<uint32_t*>(box.pBits) : none;
}

static void fill(uint32_t* p, UINT mip, uint32_t base) {
  for (UINT i = 0u; i < (g_size >> mip) * (g_size >> mip); i++)
    p[i] = base + i;
}
static bool holds(const uint32_t* p, UINT mip, uint32_t base) {
  for (UINT i = 0u; i < (g_size >> mip) * (g_size >> mip); i++)
    if (p[i] != base + i)
      return false;
  return true;
}

// The image holds the only copy: the map buffer went away after an Unlock.
static void failedLock(Fail fail, DWORD usage, DWORD flags) {
  D3D9DeviceEx dev;
  D3D9CommonTexture t(&dev, g_size, 2u, D3DPOOL_DEFAULT, D3D9_COMMON_TEXTURE_MAP_MODE_BACKED, usage);
  for (UINT mip = 0u; mip < 2u; mip++)
    fill(t.pixels(mip).data(), mip, 100u * (mip + 1u));
  t.DestroyBuffer();
  for (int i = 0; i < 3; i++) {
    g_inject = fail;
    for (UINT mip = 0u; mip < 2u; mip++) {
      failLock(dev, t, mip, flags);
      CHECK(t.NeedsReadback(mip) && t.GetBuffer() == nullptr);
    }
    g_inject = Fail::None;
    if (i == 1) {                    // one mip's Lock brought the buffer: the other needs no memory
      CHECK(holds(lock(dev, t, 1u, flags), 1u, 200u));
      g_inject = fail;
    }
    CHECK(holds(lock(dev, t, 0u, flags), 0u, 100u));
    g_inject = Fail::None;
    CHECK(holds(lock(dev, t, 1u, flags), 1u, 200u));
    t.DestroyBuffer();
  }
}

// A readback into a system memory texture whose other mip holds the app's data. In a 32-bit process that data
// is in a file mapping, which the new buffer replaces.
static void failedReadback(Fail fail, bool failView, bool notFirst) {
  {
    D3D9DeviceEx dev;
    D3D9CommonTexture other(&dev, g_size, 1u, D3DPOOL_SYSTEMMEM, notFirst ? D3D9_COMMON_TEXTURE_MAP_MODE_UNMAPPABLE
                                                                         : D3D9_COMMON_TEXTURE_MAP_MODE_SYSTEMMEM);
    D3D9CommonTexture rt(&dev, g_size, 1u, D3DPOOL_DEFAULT, D3D9_COMMON_TEXTURE_MAP_MODE_BACKED, D3DUSAGE_RENDERTARGET);
    D3D9CommonTexture t(&dev, g_size, 2u, D3DPOOL_SYSTEMMEM, D3D9_COMMON_TEXTURE_MAP_MODE_UNMAPPABLE);
    fill(rt.pixels(0u).data(), 0u, 700u);
    fill(lock(dev, t, 0u), 0u, 100u);
    fill(lock(dev, t, 1u), 1u, 200u);
    D3D9Surface src = { &rt, 0u }, dst = { &t, 0u };

    for (int i = 0; i < 3; i++) {
      if (failView)
        t.UnmapData();
      const TextureState before(dev, t, 0u);
      const unsigned refused = g_refused;
      g_failViews = failView;
      g_inject = fail;
      CHECK(dev.GetRenderTargetData(&src, &dst) == D3DERR_OUTOFVIDEOMEMORY);
      CHECK(g_refused > refused && t.GetBuffer() == nullptr);
      CHECK(TextureState(dev, t, 0u) == before);
      if (failView)                  // the data can't be locked either, and isn't lost
        failLock(dev, t, 1u, 0u);
      g_failViews = false;
      CHECK(holds(lock(dev, t, 0u), 0u, 100u) && holds(lock(dev, t, 1u), 1u, 200u));
      g_inject = Fail::None;
    }
    CHECK(dev.GetRenderTargetData(&src, &dst) == D3D_OK);
    CHECK(t.NeedsReadback(0u) && t.GetBuffer() != nullptr);
    CHECK(holds(lock(dev, t, 0u), 0u, 700u) && holds(lock(dev, t, 1u), 1u, 200u));
  }
  CHECK(g_views == 0);
}

// A new managed or system memory texture without its buffer: creating it throws before anything is recorded.
static void failedCreate(Fail fail, D3DPOOL pool) {
  D3D9DeviceEx dev;
  D3D9Initializer init;
  const auto mode = pool == D3DPOOL_MANAGED ? D3D9_COMMON_TEXTURE_MAP_MODE_BACKED : D3D9_COMMON_TEXTURE_MAP_MODE_SYSTEMMEM;
  auto create = [&] {
    try {
      D3D9CommonTexture t(&dev, g_size, 1u, pool, mode);
      init.InitTexture(&t, nullptr);
      return true;
    } catch (const DxvkError&) {
      return false;
    }
  };
  g_inject = fail;
  CHECK(!create() && init.device == 0u && init.host == 0u);
  g_inject = Fail::None;
  CHECK(create() && init.host == 1u);
}

int main() {
  for (Fail fail : kFails) {
    for (Kind kind : kKinds)
      for (Phase phase : { First, Rollover, Oversized })
        failedDraw(kind, phase, fail);
    failedDraw(FanPerDraw, FanRollover, fail);
    failedConstants(fail, false);
    failedConstants(fail, true);

    for (DWORD flags : { DWORD(0u), D3DLOCK_READONLY })
      for (DWORD usage : { DWORD(0u), D3DUSAGE_RENDERTARGET })
        failedLock(fail, usage, flags);
    for (bool notFirst : { false, true })
      failedReadback(fail, false, notFirst);
    failedCreate(fail, D3DPOOL_MANAGED);
    failedCreate(fail, D3DPOOL_SYSTEMMEM);
  }
  failedDraw(FanPerDraw, FanRollover, Fail::None);
  for (UINT size : { 16u, kLarge }) {
    g_size = size;
    for (bool notFirst : { false, true })
      failedReadback(Fail::None, true, notFirst);
  }
  CHECK(g_gpu.empty() && g_host.empty());
  std::printf(g_fail ? "%d checks FAILED\n" : "up_texmap_oom_test: OK\n", g_fail);
  return g_fail != 0;
}
