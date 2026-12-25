// The staging window (D3D9DeviceEx::ThrottleAllocation, AllocStagingBuffer, FlushBuffer, LockBuffer,
// D3D9CommonBuffer::DiscardMapSlice, EmitStagingCs, ExecuteFlush) and the uploads that take their slices from it
// (buffers, textures, compressed fills, a draw's), run against a fake CS thread and GPU. The code under
// test is the driver's own: test/native/staging_window_extract.py cuts it out into the .inc files.
// The byte sizes are the driver's divided by 1024: 4 KiB staging blocks and a 90 KiB window.
//
// The fake GPU does a submission's copies and draws when the submission completes, as late as a real
// GPU may, and only then hands renamed backings back and signals the fences (SubmissionTracker's
// RetireBatch order). So memory the CPU gets back too early shows as wrong bytes in a draw. Checked:
//  - every draw reads what the app had written when it was issued, before and after a DISCARD;
//  - a staging fence value is exactly the charged bytes recorded before the flush that signals it:
//    more is an early credit (the memory is still in use), less a stale one (a wait that's too long);
//  - the bytes in flight before a charge never exceed the window;
//  - every wait ends (a target nothing submitted would signal is a hang);
//  - a DISCARD that gets no backing fails and changes nothing: the old backing still draws;
//  - an upload that gets no staging block fails, charges nothing and stays pending; what a draw
//    uploaded before the failure isn't copied again by the next one;
//  - D9MT_PROFILE's counting changes nothing.
//
//   scripts/run-native-tests.sh
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <tuple>
#include <vector>

#include "../../driver/d3d9/d3d9_buffer_tracking.h"
#include "../../driver/d3d9/d3d9_staging_stats.h"
#include "../../driver/util/util_bit.h"
#include "../../driver/mtl/mtl_render_stats.h"
#include "../../driver/mtl/mtl_types.h"
#include "../../driver/util/util_fenced_pool.h"
#include "../../driver/util/util_flags.h"
#include "../../driver/util/util_flush.h"
#include "../../driver/util/util_image_math.h"
#include "../../driver/util/util_likely.h"

#define CONST const

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { if (g_fail++ < 20) std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

namespace dxvk {
  using rstats::CsFamily;
  using rstats::CsDispatch;

  using UINT = uint32_t;
  using DWORD = uint32_t;
  using HRESULT = int32_t;
  using high_resolution_clock = std::chrono::steady_clock;
  inline bool FAILED(HRESULT hr) { return hr < 0; }
  inline bool SUCCEEDED(HRESULT hr) { return hr >= 0; }
  constexpr HRESULT D3D_OK = 0, D3DERR_OUTOFVIDEOMEMORY = -1, D3DERR_INVALIDCALL = -2, D3DERR_WASSTILLDRAWING = -3;
  constexpr DWORD D3DLOCK_READONLY = 0x10u, D3DLOCK_NOOVERWRITE = 0x1000u, D3DLOCK_DISCARD = 0x2000u,
                  D3DLOCK_DONOTWAIT = 0x4000u, D3DLOCK_NO_DIRTY_UPDATE = 0x8000u;
  constexpr DWORD D3DUSAGE_WRITEONLY = 0x8u, D3DUSAGE_DYNAMIC = 0x200u,
                  D3DUSAGE_RENDERTARGET = 0x1u, D3DUSAGE_DEPTHSTENCIL = 0x2u;
  enum : uint32_t { D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_COLORWRITEENABLE, D3DRS_SRGBWRITEENABLE, RenderStateCount };
  constexpr uint32_t ColorWriteIndex(uint32_t) { return D3DRS_COLORWRITEENABLE; }
  enum D3DPOOL { D3DPOOL_DEFAULT, D3DPOOL_MANAGED };
  inline bool IsPoolManaged(D3DPOOL pool) { return pool == D3DPOOL_MANAGED; }
  struct D3DBOX { UINT Left, Top, Right, Bottom, Front, Back; };
  enum D3DRESOURCETYPE { D3DRTYPE_TEXTURE, D3DRTYPE_CUBETEXTURE, D3DRTYPE_VERTEXBUFFER, D3DRTYPE_INDEXBUFFER };
  template<typename T> using Rc = std::shared_ptr<T>;
  class RcObject { };

  bool g_oom = false;                // an allocation failure is due: only then may the driver log one
  struct Logger {
    static void err(const std::string& s) { if (!g_oom) { std::printf("%s\n", s.c_str()); g_fail++; } }
    static void info(const std::string&) { }
  };
  namespace str { template<typename... T> std::string format(const T&...) { return { }; } }

  namespace hitch {
    bool g_enabled = false;
    enum Cat : uint32_t { Throttle, BufLock, TexLock, TexUpload };
    struct Profiler { };
    struct Scope { Scope(Profiler&, Cat) { } void addAux() { } void addBytes(uint64_t) { } void noCount() { } };
    uint64_t nowNs() { static uint64_t t = 0u; return t += 1000u; }
  }

  namespace stats {
    enum class LockWait : uint32_t { Buffer, StaticBuffer, Readback };
    enum class FlushOrigin : uint32_t { ChunkFull, RenderTarget, EndScene, Buffer, Texture, Throttle, Present, Count };
    struct FlushCounts {
      uint64_t flushed[uint32_t(FlushOrigin::Count)] = { };
      uint64_t total = 0u, refused = 0u, accepted = 0u, declined = 0u;   // the hints' verdicts say what happened
      void noteFlushed(FlushOrigin o) { flushed[uint32_t(o)]++; CHECK(accepted <= ++total); }
      void noteRefused(FlushOrigin, bool) { CHECK(++refused == declined); }
      void noteHint(FlushOrigin, const GpuFlushDecision& d) { (d.accepted() ? accepted : declined)++; }
    };
    int submitCause(FlushOrigin) { return 0; }
  }

  enum class MtlMemCategory { Staging };
  struct MtlBufferCreateInfo { MtlDeviceSize size; MtlUsage usage; MtlCpuAccess cpuAccess; MtlMemCategory category; };

  struct MtlAllocation {
    explicit MtlAllocation(size_t n) : mem(n), mapPtr(mem.data()), size(n) { }
    std::vector<uint8_t> mem;
    void*                mapPtr;
    uint64_t             handle = 1u;
    MtlDeviceSize        size;
    bool                 recycled = false;
  };

  // What an allocation runs into: hostAlloc fails after its drain and retry, Metal refuses the buffer
  // (both null: test/native/residency_pso_test.cpp), or the backing lacks a mapping or a handle.
  enum class Fail { None, Host, Metal, NoMapping, NoHandle };
  struct Failures {
    Fail                   next = Fail::None;
    uint32_t               hits = 0u;
    std::function<void ()> drain;
  };

  struct MtlBuffer {
    explicit MtlBuffer(size_t n) : storage(std::make_shared<MtlAllocation>(n)) { }
    Rc<MtlAllocation>              storage;
    std::vector<Rc<MtlAllocation>> retired;
    Failures*                      failures = nullptr;
    size_t                         maxSpares = 4u;   // the memory profile's recycledPerBuffer
    uint64_t                       handle = 1u;

    void* mapPtr(MtlDeviceSize o) const {
      return storage->mapPtr ? static_cast<uint8_t*>(storage->mapPtr) + o : nullptr;
    }

    Rc<MtlAllocation> tryAllocateStorage() {
      const Fail fail = failures ? failures->next : Fail::None;
      Rc<MtlAllocation> a;
      if (!retired.empty()) {
        a = std::move(retired.back());
        retired.pop_back();
        a->recycled = true;
      } else {
        if (fail == Fail::Host || fail == Fail::Metal) {
          failures->hits++;
          if (fail == Fail::Host)
            failures->drain();
          return nullptr;
        }
        a = std::make_shared<MtlAllocation>(size_t(storage->size));
      }
      if (fail == Fail::NoMapping || fail == Fail::NoHandle) {
        failures->hits++;
        fail == Fail::NoMapping ? void(a->mapPtr = nullptr) : void(a->handle = 0u);
      }
      return a;
    }
    Rc<MtlAllocation> assignStorage(Rc<MtlAllocation>&& next) {
      std::swap(storage, next);
      return std::move(next);
    }
  };

  class MtlBufferSlice {
  public:
    MtlBufferSlice() = default;
    MtlBufferSlice(Rc<MtlBuffer> b, MtlDeviceSize offset, MtlDeviceSize length)
    : m_buffer(std::move(b)), m_offset(offset), m_length(length) { }
    bool defined() const { return m_buffer != nullptr; }
    const Rc<MtlBuffer>& buffer() const { return m_buffer; }
    MtlDeviceSize offset() const { return m_offset; }
    MtlDeviceSize length() const { return m_length; }
    MtlBufferSlice subSlice(MtlDeviceSize offset, MtlDeviceSize length) const { return { m_buffer, m_offset + offset, length }; }
    void* mapPtr(MtlDeviceSize o) const { return m_buffer ? m_buffer->mapPtr(m_offset + o) : nullptr; }
  private:
    Rc<MtlBuffer> m_buffer;
    MtlDeviceSize m_offset = 0u, m_length = 0u;
  };

  class MtlDevice {
  public:
    struct FrontendStats {
      std::atomic<uint64_t> stagingNew = { 0u }, stagingReused = { 0u }, writeOnlyDemoted = { 0u },
        resourceGpuWaits = { 0u }, bufferLockWaits = { 0u }, bufferLockWaitUs = { 0u }, bufferLockFree = { 0u };
    };
    bool open = false;
    Failures blocks;                   // of staging blocks, until next is None again
    Rc<MtlBuffer> createBuffer(const MtlBufferCreateInfo& info) {
      const Fail fail = blocks.next;
      blocks.hits += fail != Fail::None;
      if (fail == Fail::Host)
        blocks.drain();
      if (fail == Fail::Host || fail == Fail::Metal)
        return nullptr;
      auto buffer = std::make_shared<MtlBuffer>(size_t(info.size));
      if (fail == Fail::NoMapping)
        buffer->storage->mapPtr = nullptr;
      if (fail == Fail::NoHandle)
        buffer->handle = 0u;
      return buffer;
    }
    FrontendStats& frontendStats() { return m_stats; }
    bool carryOpen() const { return open; }
  private:
    FrontendStats m_stats;
  };

#include "staging_buffer.inc"
#include "flush_tracker.inc"
#include "flush_pacer.inc"

  struct D3D9BufferSlice { MtlBufferSlice slice; void* mapPtr = nullptr; };

  // Two bytes a texel in the app's memory; the image has them too, or four where the format converts.
  const MtlFormatInfo* lookupFormatInfo(MtlFormat format) {
    static const MtlFormatInfo two = { 2u }, four = { 4u };
    return format == MtlFormat::RGBA8Unorm ? &four : &two;
  }

  struct MtlTextureView { };
  struct MtlRenderTargets { Rc<MtlTextureView> color[4], depthStencil; };
  struct MtlTexture {
    struct Info { MtlFormat format; MtlExtent3D extent; uint32_t mipLevels, numLayers, sampleCount = 1u; } m_info;
    std::vector<std::vector<uint8_t>> mem;   // per layer and mip
    MtlTexture(const Info& i) : m_info(i), mem(i.numLayers * i.mipLevels) {
      for (size_t n = 0u; n < mem.size(); n++) {
        const MtlExtent3D e = mipLevelExtent(uint32_t(n) % i.mipLevels);
        mem[n].resize(size_t(e.width) * e.height * formatInfo()->elementSize);
      }
    }
    const Info& info() const { return m_info; }
    const MtlFormatInfo* formatInfo() const { return lookupFormatInfo(m_info.format); }
    MtlExtent3D mipLevelExtent(uint32_t mip) const { return util::computeMipLevelExtent(m_info.extent, mip); }
  };

  using MtlImageInfo = MtlTexture::Info;

  struct Sim;
  namespace sync {
    struct Fence {
      Sim*     sim = nullptr;
      uint64_t v = 0u;
      uint64_t value() const { return v; }
      void wait(uint64_t target);
    };
  }

  struct MtlContext {
    Sim* sim;
    void signal(const Rc<sync::Fence>& fence, uint64_t value);
    void flushCommandList(const char*, MtlSubmitStatus*, bool deferrable, int origin);
    void copyBuffer(const Rc<MtlBuffer>& dst, MtlDeviceSize dstOffset, const Rc<MtlBuffer>& src,
                    MtlDeviceSize srcOffset, MtlDeviceSize length, uint8_t copyClass = 0u);
    void invalidateBuffer(const Rc<MtlBuffer>& buffer, Rc<MtlAllocation>&& old);
    void copyBufferToTexture(const Rc<MtlTexture>& dst, const MtlSubresourceLayers& layers, MtlOrigin offset,
                             MtlExtent3D extent, const Rc<MtlBuffer>& src, MtlDeviceSize srcOffset,
                             uint32_t, uint32_t, MtlFormat);
    void generateMipmaps(const Rc<MtlTextureView>&, int);
    void bindRenderTargets(MtlRenderTargets&&, MtlAspectMask) { }
    void draw(const Rc<MtlBuffer>& buffer, size_t offset, const std::vector<uint8_t>& expected);
    void draw(const Rc<MtlTexture>& image, uint32_t subresource, const std::vector<uint8_t>& expected);
  };

  struct DxvkCsChunk {
    size_t capacity;
    std::vector<std::function<void (MtlContext*)>> commands;
    bool empty() const { return commands.empty(); }
    void notePush(CsFamily) { }
    template<typename Cmd> bool push(Cmd& command) {
      if (commands.size() >= capacity)
        return false;
      commands.emplace_back(std::move(command));
      return true;
    }
  };
  using DxvkCsChunkRef = std::shared_ptr<DxvkCsChunk>;

  // The CS thread and the GPU: they move only when the test or a wait lets them.
  struct Sim {
    struct Signal { Rc<sync::Fence> fence; uint64_t value, recorded; };
    struct Submission {
      std::vector<std::function<void ()>> work;
      std::vector<std::pair<Rc<MtlBuffer>, Rc<MtlAllocation>>> recycles;
      std::vector<Signal> signals;
      uint64_t bytes = 0u;
    };

    std::deque<std::pair<uint64_t, DxvkCsChunkRef>> chunks;
    uint64_t               executed = 0u;
    Submission             open;
    std::deque<Submission> gpu;
    Rc<MtlDevice>          device  = std::make_shared<MtlDevice>();
    Rc<sync::Fence>        staging = std::make_shared<sync::Fence>();
    uint64_t               recorded = 0u, completed = 0u;   // charged bytes, by the commands that use them
    bool                   carry = false;
    uint64_t               copies = 0u, mipGens = 0u;
    uint8_t                copyClass = 0u;   // the last buffer copy's
    uint64_t               waits = 0u, hangs = 0u, trace = 14695981039346656037ull;

    Sim() { staging->sim = this; }

    void note(uint64_t x) { trace = (trace ^ x) * 1099511628211ull; }

    bool runCs() {
      if (chunks.empty())
        return false;
      auto [seq, chunk] = std::move(chunks.front());
      chunks.pop_front();
      MtlContext ctx = { this };
      for (auto& c : chunk->commands)
        c(&ctx);
      executed = seq;
      return true;
    }

    void submit() {
      device->open = false;
      gpu.push_back(std::move(open));
      open = Submission();
      note(1u);
    }

    bool runGpu() {
      if (gpu.empty())
        return false;
      Submission s = std::move(gpu.front());
      gpu.pop_front();
      for (auto& w : s.work)
        w();
      completed += s.bytes;
      for (auto& r : s.recycles)
        if (r.first->retired.size() < r.first->maxSpares)
          r.first->retired.push_back(std::move(r.second));
      for (auto& sig : s.signals) {
        CHECK(sig.value >= sig.fence->v);
        if (sig.fence == staging) {
          CHECK(sig.value <= sig.recorded);   // early credit
          CHECK(sig.value >= sig.recorded);   // stale credit
        }
        sig.fence->v = sig.value;
      }
      return true;
    }

    void drain() { while (runCs()) { } while (runGpu()) { } }
  };

  void sync::Fence::wait(uint64_t target) {
    if (v < target)
      sim->waits++;
    while (v < target) {
      if (!sim->runCs() && !sim->runGpu()) {
        CHECK(!"a wait on a value nothing submitted signals");
        sim->hangs++;
        v = target;
      }
    }
  }

  void MtlContext::signal(const Rc<sync::Fence>& fence, uint64_t value) {
    sim->open.signals.push_back({ fence, value, sim->recorded });
    sim->note(value);
  }

  void MtlContext::flushCommandList(const char*, MtlSubmitStatus*, bool deferrable, int) {
    if (deferrable && sim->carry)
      sim->device->open = true;
    else
      sim->submit();
  }

  void MtlContext::copyBuffer(const Rc<MtlBuffer>& dst, MtlDeviceSize dstOffset, const Rc<MtlBuffer>& src,
                              MtlDeviceSize srcOffset, MtlDeviceSize length, uint8_t copyClass) {
    sim->copyClass = copyClass;
    sim->open.work.push_back([d = dst->storage, s = src->storage, dstOffset, srcOffset, length] {
      std::memcpy(d->mem.data() + dstOffset, s->mem.data() + srcOffset, size_t(length));
    });
    sim->copies++;
    sim->open.bytes += length;
    sim->recorded   += length;
    sim->note(length);
  }

  void MtlContext::copyBufferToTexture(const Rc<MtlTexture>& dst, const MtlSubresourceLayers& layers,
                                       MtlOrigin offset, MtlExtent3D extent, const Rc<MtlBuffer>& src,
                                       MtlDeviceSize srcOffset, uint32_t, uint32_t, MtlFormat) {
    const size_t bytes = dst->formatInfo()->elementSize, row = extent.width * bytes;
    sim->open.work.push_back([=, s = src->storage] {
      const size_t pitch = dst->mipLevelExtent(layers.mipLevel).width * bytes;
      auto& mem = dst->mem[layers.baseLayer * dst->info().mipLevels + layers.mipLevel];
      for (size_t y = 0u; y < extent.height; y++)
        std::memcpy(&mem[(size_t(offset.y) + y) * pitch + size_t(offset.x) * bytes],
          s->mem.data() + srcOffset + y * row, row);
    });
    sim->copies++;
    sim->open.bytes += row * extent.height;
    sim->recorded   += row * extent.height;
  }

  void MtlContext::generateMipmaps(const Rc<MtlTextureView>&, int) { sim->mipGens++; }

  void MtlContext::invalidateBuffer(const Rc<MtlBuffer>& buffer, Rc<MtlAllocation>&& old) {
    sim->open.bytes += old->size;
    sim->recorded   += old->size;
    sim->note(old->size);
    sim->open.recycles.emplace_back(buffer, std::move(old));
  }

  void MtlContext::draw(const Rc<MtlBuffer>& buffer, size_t offset, const std::vector<uint8_t>& expected) {
    sim->open.work.push_back([a = buffer->storage, offset, expected] {
      CHECK(!std::memcmp(a->mem.data() + offset, expected.data(), expected.size()));
    });
  }

  void MtlContext::draw(const Rc<MtlTexture>& image, uint32_t subresource, const std::vector<uint8_t>& expected) {
    sim->open.work.push_back([=] { CHECK(image->mem[subresource] == expected); });
  }

  enum D3D9_COMMON_BUFFER_TYPE { D3D9_COMMON_BUFFER_TYPE_MAPPING, D3D9_COMMON_BUFFER_TYPE_REAL };
  enum D3D9_COMMON_BUFFER_MAP_MODE { D3D9_COMMON_BUFFER_MAP_MODE_BUFFER, D3D9_COMMON_BUFFER_MAP_MODE_DIRECT };
  struct D3D9_BUFFER_DESC { UINT Size; DWORD Usage; D3DPOOL Pool; D3DRESOURCETYPE Type; };

#include "range.inc"

  class D3D9DeviceEx;

  // Directly mapped (no staging copy), or with one that FlushBuffer uploads.
  class D3D9CommonBuffer {
  public:
    D3D9CommonBuffer(UINT size, bool direct, D3DPOOL pool = D3DPOOL_DEFAULT, D3D9DeviceEx* parent = nullptr,
                     D3DRESOURCETYPE type = D3DRTYPE_VERTEXBUFFER)
    : m_parent(parent), m_desc { size, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, pool, type }, m_real(std::make_shared<MtlBuffer>(size)),
      m_map(direct ? m_real : std::make_shared<MtlBuffer>(size)), m_allocation(m_map->storage),
      m_mapMode(direct ? D3D9_COMMON_BUFFER_MAP_MODE_DIRECT : D3D9_COMMON_BUFFER_MAP_MODE_BUFFER), app(size) { }

    template<D3D9_COMMON_BUFFER_TYPE Type> const Rc<MtlBuffer>& GetBuffer() const {
      return Type == D3D9_COMMON_BUFFER_TYPE_MAPPING ? m_map : m_real;
    }
    template<D3D9_COMMON_BUFFER_TYPE Type> MtlBufferSlice GetBufferSlice() const {
      return MtlBufferSlice(GetBuffer<Type>(), 0u, m_desc.Size);
    }
    const D3D9_BUFFER_DESC* Desc() const { return &m_desc; }
    Rc<MtlAllocation> GetMappedSlice() const { return m_allocation; }
#include "buffer_state.inc"
    D3D9_COMMON_BUFFER_MAP_MODE GetMapMode() const { return m_mapMode; }
    bool TracksUses() const { return m_map == m_real; }
    bool IsDemotable() const { return false; }
    void DemoteToBufferMode() { CHECK(!"no buffer here is demotable"); }
    D3D9DirectBufferTracker& Tracker() { return m_tracker; }
    uint64_t GetMappingBufferSequenceNumber() const { return m_tracker.lastUse(); }
    DWORD GetMapFlags() const { return m_mapFlags; }
    void SetMapFlags(DWORD flags) { m_mapFlags = flags; }
    uint32_t GetLockCount() const { return m_lockCount; }
    uint32_t IncrementLockCount() { return ++m_lockCount; }
    void unlock() { CHECK(m_lockCount == 1u); m_lockCount--; }
    uint32_t DecrementLockCount() { return m_lockCount ? --m_lockCount : 0u; }
    void PreLoad();
    void breakMapping() { m_allocation->mapPtr = nullptr; }
    void fixMapping() { m_allocation->mapPtr = m_allocation->mem.data(); }
    D3D9Range& DirtyRange() { return m_dirtyRange; }
    bool NeedsReadback() const { return m_readback; }
    void SetNeedsReadback(bool state) { m_readback = state; }

  private:
    const Rc<MtlBuffer>& GetMapBuffer() const { return m_map; }

    D3D9DeviceEx*     m_parent;
    D3D9_BUFFER_DESC  m_desc;
    Rc<MtlBuffer>     m_real, m_map;
    Rc<MtlAllocation> m_allocation;
    D3D9Range         m_dirtyRange;
    D3D9_COMMON_BUFFER_MAP_MODE m_mapMode;
    bool              m_uploadAtDraw = false, m_uploadPending = false, m_uploaded = false;
    D3D9DirectBufferTracker m_tracker;
    DWORD             m_mapFlags = 0u;
    uint32_t          m_lockCount = 0u;
    bool              m_readback = false;
  public:
    std::vector<uint8_t> app;   // what the app has written: what a draw issued now must read
  };

  inline D3D9CommonBuffer* GetCommonBuffer(D3D9CommonBuffer* buffer) { return buffer; }

  enum D3D9ConversionFormat { D3D9ConversionFormat_None, D3D9ConversionFormat_Doubled };
  struct D3D9BumpFormat {
    static D3D9BumpFormat Get(D3D9ConversionFormat) { return { }; }
    void PackReadback(void*, MtlExtent3D) { }
    // Each texel twice.
    void Expand(void* dst, const void* src, MtlExtent3D extent, MtlDeviceSize pitch, MtlDeviceSize) {
      for (size_t y = 0u; y < extent.height; y++)
        for (size_t x = 0u; x < 2u * extent.width; x++)
          std::memcpy(static_cast<uint8_t*>(dst) + 2u * (y * 2u * extent.width + x),
            static_cast<const uint8_t*>(src) + y * pitch + x / 2u * 2u, 2u);
    }
  };
  inline MtlFormat GetPackedDepthStencilFormat(int) { return MtlFormat::Invalid; }
  inline int DecodeFilter(int filter) { return filter; }
  enum D3D9_COMMON_TEXTURE_MAP_MODE { D3D9_COMMON_TEXTURE_MAP_MODE_BACKED };

  // Even widths, so that a row's pitch is its texels. All subresources are in one CPU buffer.
  struct D3D9_COMMON_TEXTURE_DESC { UINT Width, Height, Depth, MipLevels, ArraySize; D3DPOOL Pool; int Format; DWORD Usage; };
  class D3D9CommonTexture {
  public:
    D3D9CommonTexture(D3D9DeviceEx* device, UINT size, UINT mips, UINT faces, D3DPOOL pool,
                      bool autogen = false, bool convert = false, DWORD usage = 0u)
    : m_device(device), m_desc { size, size, 1u, mips, faces, pool, 0, usage }, m_autogen(autogen), m_convert(convert) {
      const MtlFormat format = convert ? MtlFormat::RGBA8Unorm : MtlFormat::R16Unorm;
      m_image = std::make_shared<MtlTexture>(MtlTexture::Info { format, GetExtent(), mips, faces });
      for (UINT i = 0u; i < CountSubresources(); i++) {
        m_offsets.push_back(m_total);
        m_total += GetExtentMip(i).width * GetExtentMip(i).height * 2u;
      }
      app.resize(m_total);
      m_unwritten = true;
      CreateBuffer();
      ClearDirtyBoxes();
    }

    void CreateBuffer() { if (!m_buffer) m_buffer = std::make_shared<MtlBuffer>(m_total); }
    const D3D9_COMMON_TEXTURE_DESC* Desc() const { return &m_desc; }
    const Rc<MtlTexture>& GetImage() const { return m_image; }
    const Rc<MtlBuffer>& GetBuffer() const { return m_buffer; }
    void* GetData(UINT i) const { return m_buffer ? m_buffer->mapPtr(m_offsets[i]) : nullptr; }
    size_t offset(UINT i) const { return m_offsets[i]; }
    UINT CountSubresources() const { return m_desc.MipLevels * m_desc.ArraySize; }
    UINT CalcSubresource(UINT face, UINT mip) const { return face * m_desc.MipLevels + mip; }
    MtlExtent3D GetExtent() const { return { m_desc.Width, m_desc.Height, 1u }; }
    MtlExtent3D GetExtentMip(UINT i) const { return util::computeMipLevelExtent(GetExtent(), i % m_desc.MipLevels); }
    MtlSubresourceLayers GetSubresourceFromIndex(MtlAspectMask aspects, UINT i) const {
      return { aspects, i % m_desc.MipLevels, i / m_desc.MipLevels, 1u };
    }
    struct Mapping { MtlFormat FormatColor; struct { D3D9ConversionFormat FormatType; } ConversionFormatInfo; };
    Mapping GetFormatMapping() const {
      return { MtlFormat::R16Unorm, { m_convert ? D3D9ConversionFormat_Doubled : D3D9ConversionFormat_None } };
    }
    D3DRESOURCETYPE GetType() const { return m_desc.ArraySize > 1u ? D3DRTYPE_CUBETEXTURE : D3DRTYPE_TEXTURE; }
    D3D9_COMMON_TEXTURE_MAP_MODE GetMapMode() const { return D3D9_COMMON_TEXTURE_MAP_MODE_BACKED; }
    bool IsManaged() const { return IsPoolManaged(m_desc.Pool); }
    bool IsNull() const { return false; }
    bool HasBeenTransitionedToHazardLayout() const { return false; }
    bool IsDynamic() const { return false; }
    bool IsAutomaticMip() const { return m_autogen; }
    Rc<MtlTextureView> GetSampleView(bool) const { return nullptr; }
    int GetMipFilter() const { return 0; }

    void SetLocked(UINT i, bool v) { m_locked.set(i, v); }
    bool GetLocked(UINT i) const { return m_locked.get(i); }
    bool IsAnySubresourceLocked() const { return m_locked.any(); }
    bool NeedsReadback(UINT i) const { return m_needsReadback.get(i); }
    void SetNeedsUpload(UINT i, bool v) { m_needsUpload.set(i, v); }
    bool NeedsUpload(UINT i) const { return m_needsUpload.get(i); }
    bool NeedsAnyUpload() const { return m_needsUpload.any(); }
    void ClearNeedsUpload() { m_needsUpload.clearAll(); }
    void SetNeedsMipGen(bool v) { m_needsMipGen = v; }
    bool NeedsMipGen() const { return m_needsMipGen; }
    bool IsUnwritten() const { return m_unwritten; }
    bool MarkWritten() { return std::exchange(m_unwritten, false); }
    uint64_t GetMappingBufferSequenceNumber(UINT) const { return 0u; }
    void PreLoadAll();
    void PreLoadSubresource(UINT Subresource);
#include "texture_state.inc"

  private:
    D3D9DeviceEx*        m_device;
    D3D9_COMMON_TEXTURE_DESC m_desc;
    bool                 m_autogen, m_convert, m_needsMipGen = false, m_unwritten = false;
    Rc<MtlTexture>       m_image;
    Rc<MtlBuffer>        m_buffer;
    std::vector<UINT>    m_offsets;
    UINT                 m_total = 0u;
    bit::bitset<96>      m_locked, m_needsReadback, m_needsUpload;
    std::array<D3DBOX, 6> m_dirtyBoxes;
  public:
    std::vector<uint8_t> app;   // what the app has written
  };

  inline D3D9CommonTexture* GetCommonTexture(D3D9CommonTexture* texture) { return texture; }

  using IDirect3DBaseTexture9 = D3D9CommonTexture;
  struct D3D9Surface {
    D3D9CommonTexture* texture;
    UINT               subresource;
    D3D9CommonTexture* GetCommonTexture() const { return texture; }
    D3D9CommonTexture* GetBaseTexture() const { return texture; }
    UINT GetSubresource() const { return subresource; }
    UINT GetMipLevel() const { return subresource % texture->Desc()->MipLevels; }
    Rc<MtlTextureView> GetRenderTargetView(bool) const { return nullptr; }
    Rc<MtlTextureView> GetDepthStencilView(bool) const { return nullptr; }
  };
  inline D3D9CommonTexture* GetCommonTexture(D3D9Surface* s) { return s ? s->texture : nullptr; }

  enum class D3D9DeviceDirtyFlag { Framebuffer };

  enum class D3D9CmdType { None };
  enum class D3D9DeviceLostState { Ok };
  struct D3D9DeviceLock { ~D3D9DeviceLock() { } };

  class D3D9DeviceEx {
    friend struct DxvkD3D8Bridge;
  public:
    constexpr static MtlDeviceSize StagingBufferSize = 4u << 10;

    Sim            sim;
    std::mt19937   rng;
    Failures       failures;
    uint64_t       maxInFlight = 0u;   // before a charge

    explicit D3D9DeviceEx(uint32_t seed = 1u, MtlDeviceSize window = 90u << 10, size_t chunkCommands = 8u,
                          Fail firstBlock = Fail::None)
    : rng(seed), m_chunkCommands(chunkCommands), m_stagingBufferFence(sim.staging), m_stagingPool(8u),
      m_stagingMaxInFlight(window), m_flushTracker(GpuFlushType::ImplicitWeakHint) {
      m_dxvkDevice = sim.device;
      m_csThread.sim = &sim;
      m_csChunk = AllocCsChunk();
      failures.drain = [this] { while (sim.runGpu()) { } };   // hostAlloc waits for what is submitted
      sim.device->blocks.drain = failures.drain;
      sim.device->blocks.next = firstBlock;
      m_stagingBuffer.reinit(m_dxvkDevice, StagingBufferSize);
      sim.device->blocks.next = Fail::None;
    }

    // No new staging block can be had. What is left of the current one, and the pool, still work.
    void failBlocks(Fail fail) { sim.device->blocks.next = fail; g_oom = fail != Fail::None; }

    // Leaves this much of the first block for what comes next.
    void leave(D3D9CommonBuffer& filler, size_t size) { upload(filler, 0u, StagingBufferSize - size); }

    void inject(D3D9CommonBuffer& b, size_t maxSpares = 4u) {
      const Rc<MtlBuffer>& map = b.GetBuffer<D3D9_COMMON_BUFFER_TYPE_MAPPING>();
      map->failures  = &failures;
      map->maxSpares = maxSpares;
    }

    // What the app does.

    void write(uint8_t* mem, D3D9CommonBuffer& b, size_t offset, size_t size) {
      for (size_t i = 0u; i < size; i++)
        mem[offset + i] = b.app[offset + i] = uint8_t(rng());
    }

    void discard(D3D9CommonBuffer& b, size_t size) {
      const uint64_t before = charged();
      lockWrite(b, 0u, size, D3DLOCK_DISCARD);
      checkWindow(before);
    }

    void noOverwrite(D3D9CommonBuffer& b, size_t offset, size_t size) {
      lockWrite(b, offset, size, D3DLOCK_NOOVERWRITE);
    }

    void lockWrite(D3D9CommonBuffer& b, size_t offset, size_t size, DWORD flags) {
      void* mem = nullptr;
      CHECK(LockBuffer(&b, UINT(offset), UINT(size), &mem, flags) == D3D_OK && mem);
      if (!mem)
        return;
      write(static_cast<uint8_t*>(mem) - offset, b, offset, size);
      b.unlock();
    }

    // A DISCARD whose rename fails: the error, no pointer, and everything the app or a later flush
    // could see is as before. What the throttle flushed on the way stays flushed.
    void failDiscard(D3D9CommonBuffer& b, size_t size, Fail fail) {
      auto state = [&] {
        const auto& c = m_stagingStats.counts;
        uint64_t charges = 0u;
        for (const auto& u : c.use)
          charges += u.charges;
        return std::make_tuple(b.GetMappedSlice(), b.GetMapFlags(), b.GetLockCount(), b.DirtyRange().min,
          b.DirtyRange().max, b.NeedsReadback(), b.Tracker().lastUse(), b.Tracker().inPlaceLocks(),
          m_vbSlotTracking.needsUpload, charged(), m_stagingMemoryRecorded, m_discardMemoryCounter,
          charges, c.backingNew, c.backingReused);
      };
      const auto before = state();
      const uint32_t hits = failures.hits;
      void* mem = this;
      failures.next = fail;
      CHECK(LockBuffer(&b, 0u, UINT(size), &mem, D3DLOCK_DISCARD) == D3DERR_OUTOFVIDEOMEMORY);
      failures.next = Fail::None;
      CHECK(failures.hits == hits + 1u);
      CHECK(mem == nullptr);
      CHECK(state() == before);
    }

    void bindVertexBuffer(uint32_t slot, D3D9CommonBuffer* b) {
      m_state.vertexBuffers[slot].vertexBuffer = b;
      m_vbSlotTracking.bound = b ? m_vbSlotTracking.bound | 1u << slot : m_vbSlotTracking.bound & ~(1u << slot);
    }
    uint32_t needsUpload() const { return m_vbSlotTracking.needsUpload; }
    void     clearNeedsUpload() { m_vbSlotTracking.needsUpload = 0u; }

    void upload(D3D9CommonBuffer& b, size_t offset, size_t size,
                stats::StagingUse use = stats::StagingUse::BufferUnlock) {
      const uint64_t before = charged();
      write(static_cast<uint8_t*>(b.GetMappedSlice()->mapPtr), b, offset, size);
      b.DirtyRange() = { uint32_t(offset), uint32_t(offset + size) };
      CHECK(FlushBuffer(&b, use) == D3D_OK);
      checkWindow(before);
    }

    // UpdateTextureFromBuffer's sequence (the extractor checks that it emits through EmitStagingCs).
    void uploadTexture(D3D9CommonBuffer& t, size_t size) {
      const uint64_t before = charged();
      ThrottleAllocation(stats::StagingUse::Texture);
      D3D9BufferSlice slice = AllocStagingBuffer(size);
      write(static_cast<uint8_t*>(t.GetMappedSlice()->mapPtr), t, 0u, size);
      std::memcpy(slice.mapPtr, t.GetMappedSlice()->mapPtr, size);
      EmitStagingCs(stats::StagingUse::Texture, size, [
        cDst = t.GetBuffer<D3D9_COMMON_BUFFER_TYPE_REAL>(), cSrc = slice.slice, size
      ] (MtlContext* ctx) { ctx->copyBuffer(cDst, 0u, cSrc.buffer(), cSrc.offset(), size); });
      ConsiderFlush(GpuFlushType::ImplicitWeakHint, stats::FlushOrigin::Buffer);
      checkWindow(before);
    }

    // A buffer the draws or an Unlock upload: what the app writes stays dirty until then.
    void writeDirty(D3D9CommonBuffer& b, size_t offset, size_t size) {
      write(static_cast<uint8_t*>(b.GetMappedSlice()->mapPtr), b, offset, size);
      b.DirtyRange().Conjoin(D3D9Range(uint32_t(offset), uint32_t(offset + size)));
      MarkBufferNeedsUpload(&b);
    }

    // What LockImage leaves behind: the box, the bits and the bytes, read back where the driver does.
    void lockTexture(D3D9CommonTexture& t, UINT face, UINT mip, size_t rows = ~size_t(0u)) {
      const UINT i = t.CalcSubresource(face, mip);
      CHECK(!t.GetLocked(i));
      t.CreateBuffer();
      if (readsBack(&t, i)) {
        FlushCsChunk(CsDispatch::Sync);
        while (sim.runCs()) { }
        sim.submit();
        sim.drain();
        std::memcpy(t.GetData(i), t.GetImage()->mem[i].data(), t.GetImage()->mem[i].size());
      }
      t.SetLocked(i, true);
      t.AddDirtyBox(nullptr, face);
      t.IsManaged() ? MarkTextureNeedsUpload(&t, i) : t.SetNeedsUpload(i, false);
      const size_t size = size_t(t.GetExtentMip(i).width) * std::min<size_t>(t.GetExtentMip(i).height, rows) * 2u;
      for (size_t n = 0u; n < size; n++)
        static_cast<uint8_t*>(t.GetData(i))[n] = t.app[t.offset(i) + n] = uint8_t(rng());
    }
    bool readsBack(D3D9CommonTexture* pResource, UINT Subresource) {
      const auto& desc = *pResource->Desc();
      const DWORD Flags = 0u;
#include "lock_readback.inc"
      pResource->SetNeedsReadback(Subresource, false);
      return needsReadback;
    }

    void bindTarget(D3D9Surface* s, bool depth) {
      m_state.renderTargets[0].surface = depth ? nullptr : s;
      m_state.depthStencil.surface     = depth ? s : nullptr;
      m_dirty.set(D3D9DeviceDirtyFlag::Framebuffer);
    }
    // A draw or a Clear that covers the bound target.
    void render(const D3D9Surface& s, uint8_t value) {
      if (m_dirty.test(D3D9DeviceDirtyFlag::Framebuffer))
        BindFramebuffer();
      auto& t = *s.texture;
      const MtlExtent3D e = t.GetExtentMip(s.subresource);
      std::fill_n(t.app.begin() + t.offset(s.subresource), e.width * e.height * 2u, value);
      EmitCs<CsFamily::Draw>([cImage = t.GetImage(), i = s.subresource, value] (MtlContext* ctx) {
        ctx->sim->open.work.push_back([=] { std::fill(cImage->mem[i].begin(), cImage->mem[i].end(), value); });
      });
    }

    HRESULT unlockTexture(D3D9CommonTexture& t, UINT face, UINT mip) { return balanced(UnlockImage(&t, face, mip)); }

    HRESULT updateTexture(D3D9CommonTexture* dstTexInfo, D3D9CommonTexture* srcTexInfo) {
      const uint32_t srcMipOffset = 0u, arraySlices = dstTexInfo->Desc()->ArraySize;
      const uint32_t dstMipLevels = dstTexInfo->IsAutomaticMip() ? 1u : dstTexInfo->Desc()->MipLevels;
      auto run = [&] () -> HRESULT {
#include "update_texture.inc"
        return D3D_OK;
      };
      const HRESULT hr = balanced(run());
      if (SUCCEEDED(hr))
        dstTexInfo->app = srcTexInfo->app;
      return hr;
    }

    // A fill of whole blocks from (0, 0), a texel each here.
    HRESULT colorFill(Rc<MtlTexture> image, uint32_t bx1, uint32_t by1, const uint8_t* block, uint32_t blockBytes) {
      const MtlExtent3D blockSize = { 1u, 1u, 1u }, mipExtent = image->info().extent;
      const MtlSubresourceLayers subresource = { };
      const uint32_t bx0 = 0u, by0 = 0u, blocks = bx1 * by1;
#include "color_fill.inc"
      return D3D_OK;
    }

    void bindTexture(uint32_t slot, D3D9CommonTexture* t) {
      m_state.textures[slot] = t;
      m_textureSlotTracking.bound |= 1u << slot;
      m_textureSlotTracking.needsUpload |= t->NeedsAnyUpload() ? 1u << slot : 0u;
      m_textureSlotTracking.needsMipGen |= t->NeedsMipGen() ? 1u << slot : 0u;
    }
    void bindIndexBuffer(D3D9CommonBuffer* b) { m_state.indices = b; }
    uint32_t texturesToUpload() const { return m_textureSlotTracking.needsUpload; }
    uint32_t texturesToGenerate() const { return m_textureSlotTracking.needsMipGen; }

    HRESULT prepareDraw() { return balanced(PrepareDraw(true, true)); }

    // A draw that reads every bound buffer and texture, if its uploads succeed.
    HRESULT drawBound() {
      const HRESULT hr = prepareDraw();
      if (FAILED(hr))
        return hr;
      for (uint32_t i : bit::BitMask(m_vbSlotTracking.bound))
        draw(*m_state.vertexBuffers[i].vertexBuffer, 0u, m_state.vertexBuffers[i].vertexBuffer->app.size());
      if (m_state.indices)
        draw(*m_state.indices, 0u, m_state.indices->app.size());
      for (uint32_t i : bit::BitMask(m_textureSlotTracking.bound))
        drawTexture(*m_state.textures[i]);
      return hr;
    }

    void drawTexture(D3D9CommonTexture& t) {
      for (uint32_t i = 0u; i < (t.IsAutomaticMip() ? 1u : t.CountSubresources()); i++) {
        const MtlExtent3D e = t.GetExtentMip(i);
        std::vector<uint8_t> expected(t.app.begin() + t.offset(i), t.app.begin() + t.offset(i) + e.width * e.height * 2u);
        if (t.GetFormatMapping().ConversionFormatInfo.FormatType != D3D9ConversionFormat_None) {
          std::vector<uint8_t> doubled(2u * expected.size());
          D3D9BumpFormat().Expand(doubled.data(), expected.data(), e, e.width * 2u, 0u);
          expected = doubled;
        }
        EmitCs<CsFamily::Draw>([cImage = t.GetImage(), i, expected] (MtlContext* ctx) { ctx->draw(cImage, i, expected); });
      }
    }

    // Runs what was recorded, so that the backend's counts are up to date.
    uint64_t copies() { FlushCsChunk(CsDispatch::Sync); while (sim.runCs()) { } return sim.copies; }
    uint8_t  copyClass() { copies(); return sim.copyClass; }
    uint64_t mipGens() { copies(); return sim.mipGens; }
    uint64_t recorded() const { return m_stagingMemoryRecorded; }
    uint64_t newBlocks() { return m_dxvkDevice->frontendStats().stagingNew; }

    D3D9DeviceLock LockDevice() { return { }; }
    HRESULT UnlockBuffer(D3D9CommonBuffer* pResource);
    void MarkBufferNeedsUpload(D3D9CommonBuffer* pResource);
    HRESULT FlushBuffer(D3D9CommonBuffer* pResource, stats::StagingUse Use);
    HRESULT EmitGenerateMips(D3D9CommonTexture* pResource);
    HRESULT FlushImage(D3D9CommonTexture* pResource, UINT Subresource);
    HRESULT UploadManagedTexture(D3D9CommonTexture* pResource);
    void MarkTextureUploaded(D3D9CommonTexture* pResource);

    void draw(D3D9CommonBuffer& b, size_t offset, size_t size) {
      std::vector<uint8_t> expected(b.app.begin() + offset, b.app.begin() + offset + size);
      EmitCs<CsFamily::Draw>([cBuffer = b.GetBuffer<D3D9_COMMON_BUFFER_TYPE_REAL>(), offset, cExpected = std::move(expected)]
        (MtlContext* ctx) { ctx->draw(cBuffer, offset, cExpected); });
      if (b.TracksUses())
        b.Tracker().onUse(GetCurrentSequenceNumber());
    }

    void nop() { EmitCs<CsFamily::Other>([] (MtlContext*) { }); }
    void present() { ExecuteFlush(stats::FlushOrigin::Present, false); }

    void finish() {
      present();
      sim.drain();
      CHECK(sim.staging->value() == charged());   // everything charged was credited
      CHECK(sim.completed == charged());
      CHECK(sim.hangs == 0u);
    }

    uint64_t charged() const { return GetStagingMemoryStatistics().allocated; }
    uint64_t flushes(stats::FlushOrigin o) const { return m_flushCounts.flushed[uint32_t(o)]; }
    uint64_t submissions() const { return m_submissionId; }
    stats::StagingCounts& counts() { return m_stagingStats.counts; }

  private:
    struct CsThread { Sim* sim; uint64_t lastSequenceNumber() const { return sim->executed; } };
    struct Initializer { void NotifyContextFlush() { } } m_init;

    // The window holds before a charge, whatever the charge's own size.
    void checkWindow(uint64_t before) {
      maxInFlight = std::max(maxInFlight, before - std::min(before, sim.completed));
      CHECK(before - std::min(before, sim.completed) <= m_stagingMaxInFlight);
    }

    const Rc<MtlDevice>& GetDXVKDevice() { return m_dxvkDevice; }
    void TrackBufferMappingBufferSequenceNumber(D3D9CommonBuffer*) { }
    bool m_mapped = false;
    void* MapTexture(D3D9CommonTexture* t, UINT i) { m_mapped = true; return t->GetData(i); }
    void UnmapTextures() { m_mapped = false; }
    HRESULT balanced(HRESULT hr) { CHECK(!m_mapped); return hr; }
    void TrackTextureMappingBufferSequenceNumber(D3D9CommonTexture*, UINT) { }
    bool IsTextureBoundAsAttachment(D3D9CommonTexture*) const { return false; }
    struct Masks { uint32_t samplerMask = ~0u, rtMask = 1u; };
    Masks PSShaderMasks() const { return { }; }
    Masks VSShaderMasks() const { return { }; }
    HRESULT PrepareDraw(bool UploadVBOs, bool UploadIBO) {
#include "prepare_draw.inc"
      return D3D_OK;
    }
    HRESULT UnlockImage(D3D9CommonTexture* pResource, UINT Face, UINT MipLevel);
    void BindFramebuffer();
    D3D9Surface* SceneSurface(D3D9Surface* s) const { return s; }
    bool HasRenderTargetBound(uint32_t i) const { return m_state.renderTargets[i] != nullptr; }
    HRESULT UpdateTextureFromBuffer(D3D9CommonTexture* pDestTexture, D3D9CommonTexture* pSrcTexture,
      UINT DestSubresource, UINT SrcSubresource, MtlOrigin SrcOffset, MtlExtent3D SrcExtent, MtlOrigin DestOffset);
    HRESULT UploadManagedTextures(uint32_t mask);
    HRESULT GenerateTextureMips(uint32_t mask);
    void MarkTextureMipsDirty(D3D9CommonTexture* pResource);
    void MarkTextureNeedsUpload(D3D9CommonTexture* pResource, UINT Subresource);
    void MarkTextureWritten(D3D9CommonTexture* pResource);
    GpuFlushType GetMaxFlushType() const { return GpuFlushType::ImplicitWeakHint; }
    uint64_t GetCurrentSequenceNumber() { return m_csSeqNum + (m_csChunk->empty() ? 0u : 1u); }

    DxvkCsChunkRef AllocCsChunk() { return std::make_shared<DxvkCsChunk>(DxvkCsChunk { m_chunkCommands, { } }); }
    void EmitCsChunk(DxvkCsChunkRef&& chunk, CsDispatch) { sim.chunks.emplace_back(++m_csSeqNum, std::move(chunk)); }

    D3D9BufferSlice AllocStagingBuffer(MtlDeviceSize size);
    void ThrottleAllocation(stats::StagingUse Use);
    void WaitStagingProfiled(stats::StagingUse Use, uint64_t Prior, uint64_t Target);
    MtlStagingBufferStats GetStagingMemoryStatistics() const;
    bool CanOnlySWVP() const { return false; }
    bool WaitForResource(const MtlBuffer&, uint64_t, DWORD, stats::LockWait) { sim.drain(); return true; }
    HRESULT LockBuffer(D3D9CommonBuffer* pResource, UINT OffsetToLock, UINT SizeToLock, void** ppbData, DWORD Flags);
    void ConsiderFlush(GpuFlushType FlushType, stats::FlushOrigin Origin, bool AllowDefer = false);
    void ExecuteFlush(stats::FlushOrigin Origin, bool Synchronize9On12, bool Deferrable = false);

    size_t                    m_chunkCommands;
    Rc<MtlDevice>             m_dxvkDevice;
    MtlStagingBuffer          m_stagingBuffer;
    Rc<sync::Fence>           m_stagingBufferFence;
    MtlDeviceSize             m_stagingMemoryRecorded = 0u, m_stagingMemorySignaled = 0u, m_stagingAllocatedBase = 0u;
    FencedPool<Rc<MtlBuffer>> m_stagingPool;
    MtlDeviceSize             m_stagingMaxInFlight;
    MtlDeviceSize             m_discardMemoryCounter = 0u;
    hitch::Profiler           m_hitch;
    stats::FlushCounts        m_flushCounts;
    stats::StagingStats       m_stagingStats;
    CsThread                  m_csThread;
    DxvkCsChunkRef            m_csChunk;
    uint64_t                  m_csSeqNum = 0u, m_flushSeqNum = 0u, m_submissionId = 0u;
    D3D9CmdType m_csDataType = D3D9CmdType::None;
    void*                     m_csData = nullptr;
    Rc<sync::Fence>           m_submissionFence = std::make_shared<sync::Fence>();
    MtlSubmitStatus           m_submitStatus;
    std::atomic<bool>         m_flushDeferPending = { false };
    GpuFlushTracker           m_flushTracker;
    FlushPacer                m_flushPacer;
    Initializer*              m_initializer = &m_init;
    struct { bool allowDiscard = true, ignoreDefaultBufferLockRange = false; uint32_t writeOnlyDemoteLocks = 0u;
             bool forceDrawTimeBufferUpload = false; } m_d3d9Options;
    struct Decl { uint32_t GetStreamMask() const { return ~0u; } } m_decl;
    struct Target {
      D3D9Surface* surface = nullptr;
      D3D9Surface* ptr() const { return surface; }
      D3D9Surface* operator -> () const { return surface; }
      bool operator == (std::nullptr_t) const { return surface == nullptr; }
      bool operator != (std::nullptr_t) const { return surface != nullptr; }
    };
    struct {
      std::array<Target, 4> renderTargets;
      Target             depthStencil;
      uint32_t           renderStates[RenderStateCount] = { 1u, 1u, 15u, 0u };
      struct { D3D9CommonBuffer* vertexBuffer = nullptr; } vertexBuffers[16];
      D3D9CommonBuffer*  indices = nullptr;
      D3D9CommonTexture* textures[16] = { };
      Decl*              vertexDecl = nullptr;
    } m_state;
    struct { uint32_t bound = 0u, needsUpload = 0u, needsMipGen = 0u, textureDirty = 0u,
             hazardRT = 0u, hazardDS = 0u, unresolvableHazardRT = 0u, unresolvableHazardDS = 0u; } m_textureSlotTracking;
    struct { uint32_t bound = 0u, needsUpload = 0u; } m_vbSlotTracking;
    struct { uint32_t demoted = 0u; } m_lockWaits;
    Flags<D3D9DeviceDirtyFlag> m_dirty;
    D3D9DeviceLostState       m_deviceLostState = D3D9DeviceLostState::Ok;
    bool                      m_memStats = false;

#include "device_inline.inc"
  };

#include "device.inc"
#include "preload.inc"

  struct RECT { int left, top, right, bottom; };
  struct POINT { int x, y; };
  using IDirect3DSurface9 = D3D9Surface;
  struct DxvkD3D8Bridge {
    D3D9DeviceEx* m_device;
    HRESULT UpdateTextureFromBuffer(IDirect3DSurface9*, IDirect3DSurface9*, const RECT*, const POINT*);
  };
#include "bridge.inc"

}

using namespace dxvk;
using stats::FlushOrigin;
using stats::StagingUse;

constexpr size_t K = 1024u;

// A full CS chunk makes EmitCs flush between a slice's allocation and its copy. The slice is the last of
// its staging block: crediting it to that flush hands the block out again while its copy is still to run.
static void flushBeforeTheCopy(bool carry) {
  uint32_t hits = 0u, reused = 0u;
  hitch::g_enabled = true;           // counts flushes by origin
  for (uint32_t nops = 0u; nops < 80u; nops++) {
    D3D9DeviceEx dev(nops + 1u);
    dev.sim.carry = carry;
    D3D9CommonBuffer a(4u * K, false), b(4u * K, false);
    for (uint32_t i = 0u; i < 3u; i++)
      dev.upload(a, i * K, K);
    for (uint32_t i = 0u; i < nops; i++)
      dev.nop();
    const uint64_t chunkFlushes = dev.flushes(FlushOrigin::ChunkFull);
    dev.upload(a, 3u * K, K);
    hits += dev.flushes(FlushOrigin::ChunkFull) != chunkFlushes;
    dev.draw(a, 0u, 4u * K);
    dev.sim.drain();                 // everything submitted completes; the open submission doesn't
    for (uint32_t i = 0u; i < 8u; i++)
      dev.upload(b, 0u, 4u * K);     // new blocks: one still to be copied from must not be among them
    dev.draw(b, 0u, 4u * K);
    dev.finish();
    dev.upload(b, 0u, 4u * K);       // all of them are done now
    dev.finish();
    reused += uint32_t(dev.sim.device->frontendStats().stagingReused);
  }
  hitch::g_enabled = false;
  CHECK(hits > 0u && reused > 0u);
}

// The throttle's flush comes before the DISCARD's rename: it must not signal the renamed backing.
static void discardChargesItsOwnSubmission() {
  D3D9DeviceEx dev(7u);
  D3D9CommonBuffer vb(40u * K, true), small(1u * K, true);
  for (uint32_t i = 0u; i < 12u; i++) {
    dev.discard(vb, 64u);
    dev.draw(vb, 0u, 64u);
    dev.discard(small, 0u);
  }
  dev.finish();

  // A window that is full but not over: neither producer waits, submitted by the throttle or not.
  for (bool texture : { false, true }) {
    D3D9DeviceEx full(8u);
    D3D9CommonBuffer v(30u * K, true), t(30u * K, false);
    for (uint32_t i = 0u; i < 3u; i++) {
      full.discard(v, 0u);
      full.present();
    }
    CHECK(full.sim.waits == 0u);
    texture ? full.uploadTexture(t, 30u * K) : full.discard(v, 0u);
    CHECK(full.sim.waits == 0u);
    texture ? full.uploadTexture(t, 30u * K) : full.discard(v, 0u);
    CHECK(full.sim.waits == 1u);
    full.finish();
  }
}

// Small DISCARD, NOOVERWRITE appends, wrap; a vertex and an index buffer, with the GPU far behind.
static void ringWrap() {
  D3D9DeviceEx dev(3u);
  D3D9CommonBuffer vb(8u * K, true), ib(4u * K, true);
  size_t vAt = 8u * K, iAt = 4u * K;
  for (uint32_t i = 0u; i < 4000u; i++) {
    const size_t v = 64u + dev.rng() % 900u, x = 32u + dev.rng() % 300u;
    if (vAt + v > 8u * K) { dev.discard(vb, v); vAt = 0u; } else dev.noOverwrite(vb, vAt, v);
    if (iAt + x > 4u * K) { dev.discard(ib, x); iAt = 0u; } else dev.noOverwrite(ib, iAt, x);
    dev.draw(vb, vAt, v);
    dev.draw(ib, iAt, x);
    vAt += v; iAt += x;
    if (i % 200u == 199u)
      dev.present();
  }
  CHECK(dev.sim.waits > 0u);         // only the throttle let the GPU run
  dev.finish();
}

// One DISCARD larger than the window, first with nothing recorded since a completed flush (the hang of
// test/code_throttle_flush.c), then back to back.
static void largerThanTheWindow() {
  D3D9DeviceEx dev(5u);
  D3D9CommonBuffer vb(100u * K, true);
  for (uint32_t i = 0u; i < 6u; i++) {
    dev.present();
    dev.sim.drain();
    const uint64_t submissions = dev.submissions();
    dev.discard(vb, 64u);
    CHECK(dev.submissions() == submissions);   // nothing in flight: no empty flush, no wait
    dev.draw(vb, 0u, 64u);
  }
  CHECK(dev.sim.waits == 0u);
  for (uint32_t i = 0u; i < 6u; i++) {
    dev.discard(vb, 128u);
    dev.draw(vb, 0u, 128u);
  }
  CHECK(dev.sim.waits > 0u);
  dev.finish();
}

// The last flush kept a pass open (G1): its fence value comes only once a real submit completes the
// carry, which the throttle must ask for before it waits.
static void carriedFlush() {
  hitch::g_enabled = true;
  D3D9DeviceEx dev(11u);
  dev.sim.carry = true;
  D3D9CommonBuffer vb(20u * K, true);
  for (uint32_t i = 0u; i < 40u; i++) {
    dev.discard(vb, K);
    dev.draw(vb, 0u, K);
    for (uint32_t j = 0u; j < 60u; j++)
      dev.nop();
  }
  CHECK(dev.counts().carried > 0u && dev.sim.waits > 0u);
  hitch::g_enabled = false;
  dev.finish();
}

// Less than a third of the window per frame: the throttle neither flushes nor waits.
static void belowTheWindow() {
  hitch::g_enabled = true;
  D3D9DeviceEx dev(9u);
  D3D9CommonBuffer vb(4u * K, true), t(4u * K, false);
  for (uint32_t i = 0u; i < 200u; i++) {
    for (uint32_t j = 0u; j < 3u; j++) {
      dev.discard(vb, K);
      dev.draw(vb, 0u, K);
      dev.uploadTexture(t, 4u * K);
      dev.draw(t, 0u, 4u * K);
    }
    dev.present();
    dev.sim.drain();
  }
  CHECK(dev.flushes(FlushOrigin::Throttle) == 0u && dev.sim.waits == 0u);
  hitch::g_enabled = false;
  dev.finish();
}

// The rename's allocation fails: the Lock reports it, the old backing keeps its bytes and its draws, and
// the next DISCARD that gets a backing works. For a vertex buffer bound to two streams and an index buffer.
static void failedRename(Fail fail, bool carry, bool readback) {
  hitch::g_enabled = true;           // the profile's counts must not see the failed rename either
  D3D9DeviceEx dev(13u + uint32_t(fail));
  dev.sim.carry = carry;
  // With a spare there is no allocation to fail; a spare can be the backing that is no good.
  const size_t spares = fail == Fail::Host || fail == Fail::Metal ? 0u : 4u;
  D3D9CommonBuffer vb(16u * K, true), ib(8u * K, true);
  dev.bindVertexBuffer(0u, &vb);
  dev.bindVertexBuffer(3u, &vb);
  for (D3D9CommonBuffer* b : { &vb, &ib }) {
    dev.inject(*b, spares);
    const size_t size = b->Desc()->Size;

    dev.clearNeedsUpload();

    // Nothing locked yet: the dirty range and the streams' upload bits must stay clear.
    dev.failDiscard(*b, 64u, fail);
    CHECK(b->DirtyRange().IsDegenerate() && dev.needsUpload() == 0u);

    // Every fill of the CS chunk, so one failure comes right before the command that would flush it.
    for (uint32_t nops = 0u; nops < 10u; nops++) {
      dev.discard(*b, 256u);
      dev.noOverwrite(*b, 256u, 512u);
      dev.draw(*b, 0u, 768u);
      dev.clearNeedsUpload();
      for (uint32_t i = 0u; i < nops; i++)
        dev.nop();
      b->SetNeedsReadback(readback);
      dev.failDiscard(*b, 64u, fail);
      dev.failDiscard(*b, 0u, fail);
      dev.draw(*b, 0u, 768u);        // the prior bytes, before and after the failures
      b->SetNeedsReadback(false);
      dev.noOverwrite(*b, 768u, 256u);
      dev.draw(*b, 0u, 1024u);
      dev.clearNeedsUpload();
      b->SetNeedsReadback(readback);
      dev.discard(*b, 128u);         // recovers, and does what the failures did not
      CHECK(!b->NeedsReadback() && b->Tracker().lastUse() == 0u);
      CHECK(b->DirtyRange().min == 0u && b->DirtyRange().max == size);
      CHECK(dev.needsUpload() == (b == &vb ? 0x9u : 0u));
      dev.noOverwrite(*b, 128u, 128u);
      dev.draw(*b, 0u, 256u);
    }
  }

  // Past the window: the throttle flushes and waits for valid work, then the rename fails.
  D3D9CommonBuffer big(64u * K, true);
  dev.inject(big, spares);
  dev.discard(big, K);
  dev.draw(big, 0u, K);
  dev.discard(big, K);
  dev.draw(big, 0u, K);
  const uint64_t waits = dev.sim.waits;
  dev.failDiscard(big, K, fail);
  dev.discard(big, 2u * K);
  dev.draw(big, 0u, 2u * K);
  CHECK(dev.sim.waits > waits);
  hitch::g_enabled = false;
  dev.finish();
}

// A backing that came back needs no allocation: it is reused while fresh ones fail.
static void spareSurvivesFailure() {
  D3D9DeviceEx dev(17u);
  D3D9CommonBuffer vb(4u * K, true);
  dev.inject(vb);
  dev.discard(vb, K);
  dev.draw(vb, 0u, K);
  dev.present();
  dev.sim.drain();                   // the first backing is a spare now
  dev.failures.next = Fail::Metal;
  dev.discard(vb, K);
  CHECK(vb.GetMappedSlice()->recycled && dev.failures.hits == 0u);
  dev.draw(vb, 0u, K);
  dev.failDiscard(vb, K, Fail::Metal);   // no spare left
  dev.draw(vb, 0u, K);
  dev.finish();
}

// The buffer goes away right after failures, with its draws still to run, and a new one takes over.
static void releaseAfterFailure() {
  D3D9DeviceEx dev(19u);
  for (uint32_t i = 0u; i < 20u; i++) {
    D3D9CommonBuffer vb(16u * K, true);
    dev.inject(vb);
    dev.bindVertexBuffer(0u, &vb);
    dev.discard(vb, K);
    dev.draw(vb, 0u, K);
    dev.failDiscard(vb, K, i & 1u ? Fail::Metal : Fail::NoMapping);
    dev.draw(vb, 0u, K);
    dev.bindVertexBuffer(0u, nullptr);
    if (i % 5u == 4u)
      dev.present();
  }
  dev.finish();
}

// A DISCARD is charged its whole backing whatever it locks: a small one with NOOVERWRITE appends up to
// the buffer's end costs the window exactly what one full-size DISCARD does.
static void equalFillsEqualCharges() {
  constexpr size_t size = 12u * K, piece = K;
  struct Result { uint64_t charged, maxInFlight, waits, trace; };
  auto run = [&] (bool appends, uint32_t gpuEvery) {
    D3D9DeviceEx dev(23u);
    D3D9CommonBuffer vb(size, true);
    for (uint32_t i = 0u; i < 300u; i++) {
      dev.discard(vb, appends ? piece : size);
      if (appends)
        for (size_t at = piece; at < size; at += piece)
          dev.noOverwrite(vb, at, piece);
      dev.draw(vb, 0u, size);
      if (gpuEvery && i % gpuEvery == 0u) {
        dev.sim.runCs();
        dev.sim.runGpu();
      }
      if (i % 50u == 49u)
        dev.present();
    }
    dev.finish();
    CHECK(dev.charged() == 300u * size);
    return Result { dev.charged(), dev.maxInFlight, dev.sim.waits, dev.sim.trace };
  };
  for (uint32_t gpuEvery : { 0u, 1u, 7u }) {
    const Result a = run(true, gpuEvery), b = run(false, gpuEvery);
    CHECK(a.charged == b.charged && a.maxInFlight == b.maxInFlight && a.waits == b.waits && a.trace == b.trace);
    CHECK(gpuEvery || a.waits > 0u);
    CHECK(a.maxInFlight > 0u && a.maxInFlight <= 90u * K);
  }
}

constexpr Fail kFails[] = { Fail::Host, Fail::Metal, Fail::NoMapping, Fail::NoHandle };

// An upload larger than a block, which can't be created. Its bytes must not turn up in the next upload's
// charge, however often it fails, and nothing already signaled is lost.
static void failedBlockChargesNothing(Fail fail, bool carry) {
  hitch::g_enabled = true;
  D3D9DeviceEx dev(29u);
  dev.sim.carry = carry;
  D3D9CommonBuffer a(8u * K, false), b(1u * K, false);
  dev.writeDirty(a, 0u, 8u * K);
  dev.writeDirty(b, 0u, 1u * K);
  dev.failBlocks(fail);
  for (uint32_t i = 0u; i < 50u; i++) {
    CHECK(dev.FlushBuffer(&a, StagingUse::BufferUnlock) == D3DERR_OUTOFVIDEOMEMORY);
    CHECK(dev.charged() == 0u && dev.recorded() == 0u && dev.newBlocks() == 0u && dev.submissions() == 0u);
    CHECK(a.DirtyRange().min == 0u && a.DirtyRange().max == 8u * K);
  }
  dev.failBlocks(Fail::None);
  CHECK(dev.FlushBuffer(&b, StagingUse::BufferUnlock) == D3D_OK);
  CHECK(dev.charged() == 1u * K && dev.recorded() == 1u * K && dev.newBlocks() == 0u);   // the pool's first block
  dev.draw(b, 0u, 1u * K);
  dev.present();

  // With that submission still to run: what it signals stays what it was.
  dev.failBlocks(fail);
  for (uint32_t i = 0u; i < 3u; i++) {
    CHECK(dev.FlushBuffer(&a, StagingUse::BufferUnlock) == D3DERR_OUTOFVIDEOMEMORY);
    dev.present();
  }
  CHECK(dev.charged() == 1u * K && dev.recorded() == 1u * K);
  dev.failBlocks(Fail::None);
  CHECK(dev.FlushBuffer(&a, StagingUse::BufferUnlock) == D3D_OK);
  CHECK(dev.charged() == 9u * K && a.DirtyRange().IsDegenerate() && dev.newBlocks() == 1u);
  dev.draw(a, 0u, 8u * K);
  uint64_t charged = 0u;
  for (const auto& u : dev.counts().use) {
    CHECK(u.requested == u.charged);
    charged += u.charged;
  }
  CHECK(charged == 9u * K);
  hitch::g_enabled = false;
  dev.finish();
}

// The full block a failure retires is folded into the total once and comes back from the pool once the GPU
// is done with it, not before; the failed one never does.
static void failedBlockAfterAFullOne(Fail fail) {
  for (uint32_t nops = 0u; nops < 10u; nops++) {   // every fill of the CS chunk
    D3D9DeviceEx dev(31u + nops);
    D3D9CommonBuffer a(4u * K, false), b(4u * K, false);
    dev.upload(a, 0u, 4u * K);
    dev.draw(a, 0u, 4u * K);
    for (uint32_t i = 0u; i < nops; i++)
      dev.nop();
    dev.writeDirty(b, 0u, 4u * K);
    dev.failBlocks(fail);
    for (uint32_t i = 0u; i < 3u; i++) {
      CHECK(dev.FlushBuffer(&b, StagingUse::BufferUnlock) == D3DERR_OUTOFVIDEOMEMORY);
      CHECK(dev.charged() == 4u * K && dev.recorded() == 4u * K);
    }
    dev.present();
    dev.sim.drain();                 // the first block is back: no new one is needed
    CHECK(dev.FlushBuffer(&b, StagingUse::BufferUnlock) == D3D_OK);
    CHECK(dev.newBlocks() == 0u && dev.sim.device->frontendStats().stagingReused == 1u);
    CHECK(dev.charged() == 8u * K);
    dev.draw(b, 0u, 4u * K);
    dev.failBlocks(Fail::None);
    dev.finish();
  }
}

// The device's first block can't be had: the device works from the first one that can.
static void failedFirstBlock(Fail fail) {
  D3D9DeviceEx dev(37u, 90u * K, 8u, fail);
  D3D9CommonBuffer a(1u * K, false);
  CHECK(dev.charged() == 0u);
  dev.upload(a, 0u, 1u * K);
  CHECK(dev.newBlocks() == 1u && dev.charged() == 1u * K);
  dev.draw(a, 0u, 1u * K);
  dev.finish();
}

// Unlock reports the failure. Called again, or after another Lock, it uploads all that is dirty; if it
// isn't, a draw does, but not under a Lock that is still open.
static void failedUnlockBuffer() {
  D3D9DeviceEx dev(41u);
  D3D9CommonBuffer a(8u * K, false), filler(4u * K, false);
  dev.upload(filler, 0u, 4u * K);
  dev.writeDirty(a, 0u, 4u * K);
  a.IncrementLockCount();
  dev.failBlocks(Fail::Metal);
  for (uint32_t i = 0u; i < 2u; i++)
    CHECK(dev.UnlockBuffer(&a) == D3DERR_OUTOFVIDEOMEMORY && a.GetLockCount() == 0u);
  dev.failBlocks(Fail::None);
  dev.writeDirty(a, 6u * K, 2u * K);
  a.IncrementLockCount();
  CHECK(dev.UnlockBuffer(&a) == D3D_OK && dev.charged() == 12u * K);
  dev.draw(a, 0u, 4u * K);
  dev.draw(a, 6u * K, 2u * K);

  // Nothing to copy from: no slice is taken.
  dev.writeDirty(a, 0u, 1u * K);
  a.breakMapping();
  g_oom = true;
  CHECK(dev.UnlockBuffer(&a) == D3DERR_OUTOFVIDEOMEMORY && dev.charged() == 12u * K);
  g_oom = false;
  a.fixMapping();
  CHECK(dev.UnlockBuffer(&a) == D3D_OK && dev.charged() == 13u * K);

  // A draw's upload ends the pending state too: what a refused Lock then marks isn't uploaded.
  dev.bindVertexBuffer(3u, &a);
  dev.upload(filler, 0u, 4u * K);
  dev.writeDirty(a, 0u, 1u * K);
  a.IncrementLockCount();
  dev.failBlocks(Fail::Metal);
  CHECK(dev.UnlockBuffer(&a) == D3DERR_OUTOFVIDEOMEMORY && a.NeedsUpload());
  dev.failBlocks(Fail::None);
  CHECK(dev.prepareDraw() == D3D_OK && a.DirtyRange().IsDegenerate());
  dev.writeDirty(a, 0u, 1u * K);
  CHECK(!a.NeedsUpload());
  a.IncrementLockCount();
  CHECK(dev.UnlockBuffer(&a) == D3D_OK);

  for (bool index : { false, true }) {
    D3D9CommonBuffer b(4u * K, false);
    index ? dev.bindIndexBuffer(&b) : dev.bindVertexBuffer(3u, &b);
    b.IncrementLockCount();
    dev.writeDirty(b, 0u, 4u * K);
    dev.clearNeedsUpload();          // as a draw under the Lock leaves them
    dev.failBlocks(Fail::Metal);
    CHECK(dev.UnlockBuffer(&b) == D3DERR_OUTOFVIDEOMEMORY);
    CHECK(dev.needsUpload() == (index ? 0u : 1u << 3u));
    CHECK(dev.drawBound() == D3DERR_OUTOFVIDEOMEMORY);
    b.IncrementLockCount();
    CHECK(dev.prepareDraw() == D3D_OK && !b.DirtyRange().IsDegenerate());
    b.unlock();
    dev.MarkBufferNeedsUpload(&b);
    dev.failBlocks(Fail::None);
    CHECK(dev.drawBound() == D3D_OK && b.DirtyRange().IsDegenerate() && dev.needsUpload() == 0u);
    index ? dev.bindIndexBuffer(nullptr) : dev.bindVertexBuffer(3u, nullptr);
  }
  dev.finish();
}

// What FlushBuffer says of its copy (rstats::CopyClass). A failed upload isn't the buffer's first.
static void copyClasses() {
  for (bool index : { false, true }) {
    for (bool managed : { false, true }) {
      D3D9DeviceEx dev(44u);
      D3D9CommonBuffer filler(4u * K, false);
      dev.leave(filler, 0u);
      D3D9CommonBuffer b(4u * K, false, managed ? D3DPOOL_MANAGED : D3DPOOL_DEFAULT, nullptr,
        index ? D3DRTYPE_INDEXBUFFER : D3DRTYPE_VERTEXBUFFER);
      const uint32_t what = rstats::CopyImmutable | (managed ? rstats::CopyManaged : 0u)
        | (index ? rstats::CopyIndex : rstats::CopyVertex);
      dev.writeDirty(b, 0u, 4u * K);
      dev.failBlocks(Fail::Metal);
      CHECK(dev.FlushBuffer(&b, StagingUse::BufferUnlock) == D3DERR_OUTOFVIDEOMEMORY);
      dev.failBlocks(Fail::None);
      dev.upload(b, 0u, 4u * K);
      CHECK(dev.copyClass() == (what | rstats::CopyFirst | rstats::CopyFull));
      dev.upload(b, 1u * K, 3u * K);
      CHECK(dev.copyClass() == what);
      dev.upload(b, 0u, 3u * K);
      CHECK(dev.copyClass() == what);
      dev.upload(b, 0u, 4u * K);
      CHECK(dev.copyClass() == (what | rstats::CopyFull));
      dev.finish();
    }
  }
}

// A draw whose second vertex buffer, or whose index buffer, can't be uploaded. The first one, bound twice, is
// uploaded once in all; the next draw needs no rebinding.
static void failedDrawBuffers(Fail fail, bool index) {
  D3D9DeviceEx dev(43u);
  D3D9CommonBuffer v0(3u * K, false, D3DPOOL_MANAGED), v1(3u * K, false, D3DPOOL_MANAGED), clean(1u * K, false);
  dev.bindVertexBuffer(0u, &v0);
  dev.bindVertexBuffer(2u, &v0);
  dev.bindVertexBuffer(5u, index ? &clean : &v1);
  if (index)
    dev.bindIndexBuffer(&v1);
  dev.writeDirty(v0, 0u, 3u * K);
  dev.writeDirty(v1, 0u, 3u * K);
  dev.failBlocks(fail);
  for (uint32_t i = 0u; i < 3u; i++) {
    CHECK(dev.drawBound() == D3DERR_OUTOFVIDEOMEMORY);
    CHECK(!v0.NeedsUpload() && v1.NeedsUpload() && dev.copies() == 1u && dev.charged() == 3u * K);
    CHECK(index || (dev.needsUpload() & 1u << 5u));
  }
  dev.failBlocks(Fail::None);
  CHECK(dev.drawBound() == D3D_OK && dev.copies() == 2u && dev.needsUpload() == 0u);
  CHECK(dev.drawBound() == D3D_OK && dev.copies() == 2u && dev.charged() == 6u * K);

  // The first stream fails: the ones after it stay pending, bound or bound again.
  dev.writeDirty(v0, 0u, 3u * K);
  dev.writeDirty(v1, 0u, 1u * K);
  dev.failBlocks(fail);
  CHECK(dev.drawBound() == D3DERR_OUTOFVIDEOMEMORY && v0.NeedsUpload() && v1.NeedsUpload());
  CHECK(dev.needsUpload() == (index ? 0x5u : 0x25u));
  dev.bindVertexBuffer(2u, &clean);
  dev.failBlocks(Fail::None);
  CHECK(dev.drawBound() == D3D_OK && dev.copies() == 4u && dev.needsUpload() == 0u);
  dev.finish();
}

static void failedPreLoad() {
  D3D9DeviceEx dev(47u);
  D3D9CommonBuffer b(1u * K, false, D3DPOOL_MANAGED, &dev), filler(4u * K, false);
  D3D9CommonTexture t(&dev, 16u, 2u, 1u, D3DPOOL_MANAGED);   // 512 and 128 bytes
  dev.bindVertexBuffer(0u, &b);
  dev.bindTexture(3u, &t);
  dev.writeDirty(b, 0u, 1u * K);
  for (UINT mip = 0u; mip < 2u; mip++) {
    dev.lockTexture(t, 0u, mip);
    CHECK(dev.unlockTexture(t, 0u, mip) == D3D_OK);
  }
  dev.leave(filler, 512u);
  dev.failBlocks(Fail::Metal);
  b.PreLoad();
  CHECK(b.NeedsUpload() && b.DirtyRange().max == 1u * K && dev.needsUpload() == 1u);
  dev.failBlocks(Fail::None);
  b.PreLoad();
  CHECK(!b.NeedsUpload());

  dev.leave(filler, 512u);           // room for mip 0 only
  const uint64_t copies = dev.copies();
  dev.failBlocks(Fail::Metal);
  for (uint32_t i = 0u; i < 2u; i++) {
    t.PreLoadAll();
    CHECK(!t.NeedsUpload(0u) && t.NeedsUpload(1u) && t.GetDirtyBox(0u).Right == 16u);
    t.PreLoadSubresource(1u);
    CHECK(t.NeedsUpload(1u) && dev.texturesToUpload() == 1u << 3u && dev.copies() == copies + 1u);
  }
  dev.failBlocks(Fail::None);
  t.PreLoadSubresource(1u);
  CHECK(!t.NeedsAnyUpload() && dev.texturesToUpload() == 0u && dev.copies() == copies + 2u);
  CHECK(dev.drawBound() == D3D_OK);
  dev.finish();
}

// Managed textures a draw uploads: a mip chain and a cube, one of them converted, bound twice. The failure
// comes at each subresource in turn; those before it are copied once.
static void failedManagedTexture(bool cube, bool convert, bool autogen) {
  const UINT mips = cube || autogen ? 1u : 3u, faces = cube ? 6u : 1u, count = mips * faces;
  for (UINT failAt = 0u; failAt < count; failAt++) {
    D3D9DeviceEx dev(53u + failAt);
    D3D9CommonBuffer filler(4u * K, false);
    D3D9CommonTexture t(&dev, 8u, mips, faces, D3DPOOL_MANAGED, autogen, convert);
    D3D9CommonTexture after(&dev, 8u, 1u, 1u, D3DPOOL_MANAGED);
    dev.bindTexture(1u, &t);
    dev.bindTexture(4u, &t);
    dev.bindTexture(6u, &after);
    for (UINT i = 0u; i < count; i++) {
      dev.lockTexture(t, i / mips, i % mips);
      CHECK(dev.unlockTexture(t, i / mips, i % mips) == D3D_OK);
    }
    dev.lockTexture(after, 0u, 0u);
    CHECK(dev.unlockTexture(after, 0u, 0u) == D3D_OK);
    failAt ? dev.leave(filler, 256u * failAt) : dev.upload(filler, 0u, 4u * K);   // slices are 256 apart
    dev.failBlocks(Fail::Metal);
    for (uint32_t n = 0u; n < 2u; n++) {
      CHECK(dev.drawBound() == D3DERR_OUTOFVIDEOMEMORY);
      CHECK(dev.copies() == 1u + failAt && dev.mipGens() == 0u);
      for (UINT i = 0u; i < count; i++) {
        CHECK(t.NeedsUpload(i) == (i >= failAt));
        CHECK(t.GetDirtyBox(i / mips).Right == 8u);
      }
      CHECK(t.IsUnwritten() == (failAt == 0u) && dev.texturesToUpload() == 0x52u);
      CHECK(!autogen || (!t.NeedsMipGen() && dev.texturesToGenerate() == 0u));
    }
    CHECK(FAILED(dev.EmitGenerateMips(&t)) && dev.mipGens() == 0u);
    dev.failBlocks(Fail::None);
    CHECK(dev.drawBound() == D3D_OK && dev.copies() == 2u + count && dev.texturesToUpload() == 0u);
    CHECK(!t.NeedsAnyUpload() && t.GetDirtyBox(0u).Right == 0u && dev.mipGens() == (autogen ? 1u : 0u));
    dev.finish();
  }
}

// A texture whose Unlock uploads. A failed one keeps the only copy of the bytes through another mip's
// successful Unlock, until it is called again, locked again, drawn, or a GPU write supersedes it.
static void failedUnlockTexture(uint32_t retry, bool convert, bool cube) {
  D3D9DeviceEx dev(59u + retry);
  D3D9CommonTexture t(&dev, 16u, 2u, cube ? 6u : 1u, D3DPOOL_DEFAULT, false, convert);
  for (UINT i = 0u; i < t.CountSubresources(); i++) {
    dev.lockTexture(t, i / 2u, i % 2u);
    CHECK(dev.unlockTexture(t, i / 2u, i % 2u) == D3D_OK);
    CHECK(convert || t.GetBuffer() == nullptr);
  }
  dev.bindTexture(0u, &t);
  dev.sim.drain();
  dev.present();
  dev.sim.drain();
  const uint64_t charged = dev.charged(), copies = dev.copies();
  std::vector<uint8_t> old = t.app;
  dev.failBlocks(Fail::NoMapping);
  while (dev.sim.device->blocks.hits == 0u) {   // past the blocks that come back from the pool
    D3D9CommonBuffer eat(4u * K, false);
    dev.writeDirty(eat, 0u, 4u * K);
    dev.FlushBuffer(&eat, StagingUse::BufferUnlock);
  }
  const uint64_t eaten = dev.copies() - copies;
  CHECK(dev.charged() == charged + eaten * 4u * K);
  dev.lockTexture(t, 0u, 0u);
  CHECK(dev.unlockTexture(t, 0u, 0u) == D3DERR_OUTOFVIDEOMEMORY);
  CHECK(!t.GetLocked(0u) && t.NeedsUpload(0u) && t.GetBuffer() != nullptr && t.GetDirtyBox(0u).Right == 16u);
  CHECK(dev.texturesToUpload() == 1u && dev.copies() == copies + eaten);
  CHECK(dev.drawBound() == D3DERR_OUTOFVIDEOMEMORY);
  dev.lockTexture(t, 0u, 1u);
  dev.failBlocks(Fail::None);
  CHECK(dev.unlockTexture(t, 0u, 1u) == D3D_OK);
  CHECK(t.NeedsUpload(0u) && t.GetBuffer() != nullptr && t.GetDirtyBox(0u).Right == 16u);
  switch (retry) {
    case 0u:
      CHECK(dev.unlockTexture(t, 0u, 0u) == D3D_OK);
      break;
    case 1u:
      dev.lockTexture(t, 0u, 0u);
      CHECK(dev.unlockTexture(t, 0u, 0u) == D3D_OK);
      break;
    case 2u:                         // a draw, with a Lock open on the other mip: its box stays
      dev.lockTexture(t, 0u, 1u);
      CHECK(dev.prepareDraw() == D3D_OK && t.GetDirtyBox(0u).Right == 16u);
      CHECK(dev.unlockTexture(t, 0u, 1u) == D3D_OK);
      break;
    default:                         // as UpdateSurface: what it wrote is newer than the pending bytes
      t.SetNeedsReadback(0u, true);
      std::copy(old.begin(), old.begin() + t.offset(1u), t.app.begin());
      break;
  }
  CHECK(!t.NeedsAnyUpload());
  CHECK(dev.unlockTexture(t, 0u, 0u) == (cube ? D3DERR_INVALIDCALL : D3D_OK));   // nothing to unlock
  CHECK(dev.copies() == copies + eaten + (retry == 2u ? 3u : retry == 3u ? 1u : 2u));
  CHECK(retry > 1u || convert || (t.GetBuffer() == nullptr && t.GetDirtyBox(0u).Right == 0u));
  CHECK(dev.drawBound() == D3D_OK && dev.texturesToUpload() == 0u);
  dev.finish();
}

// A lockable render target or depth-stencil whose Unlock failed. A partial Lock keeps the pending bytes, which
// the image doesn't have; rendering to it, bound before or after the failure, replaces them.
static void failedUnlockTarget(bool depth, bool boundBefore, bool rendered) {
  D3D9DeviceEx dev(67u);
  D3D9CommonTexture t(&dev, 16u, 2u, 1u, D3DPOOL_DEFAULT, false, false,
    depth ? D3DUSAGE_DEPTHSTENCIL : D3DUSAGE_RENDERTARGET);
  D3D9CommonBuffer filler(4u * K, false);
  D3D9Surface target = { &t, 1u };
  for (UINT mip = 0u; mip < 2u; mip++) {
    dev.lockTexture(t, 0u, mip);
    CHECK(dev.unlockTexture(t, 0u, mip) == D3D_OK);
  }
  dev.bindTexture(0u, &t);
  if (boundBefore) {
    dev.bindTarget(&target, depth);
    dev.render(target, 0x11u);
  }
  dev.upload(filler, 0u, 4u * K);
  dev.failBlocks(Fail::Metal);
  for (UINT mip = 0u; mip < 2u; mip++) {
    dev.lockTexture(t, 0u, mip);
    CHECK(dev.unlockTexture(t, 0u, mip) == D3DERR_OUTOFVIDEOMEMORY && t.NeedsUpload(mip));
  }
  dev.failBlocks(Fail::None);
  if (rendered) {
    if (!boundBefore)
      dev.bindTarget(&target, depth);
    dev.render(target, 0x22u);
    CHECK(!t.NeedsUpload(1u) && t.NeedsUpload(0u));
    CHECK(dev.unlockTexture(t, 0u, 1u) == D3D_OK);   // nothing to unlock
  }
  dev.lockTexture(t, 0u, 1u, 2u);
  CHECK(dev.unlockTexture(t, 0u, 1u) == D3D_OK);
  CHECK(dev.drawBound() == D3D_OK && !t.NeedsAnyUpload());
  dev.finish();
}

// UpdateTexture fails at the second face or mip: the source keeps every box, the destination counts as written
// only where it is, and no mipmaps are generated. Another call copies everything.
static void failedUpdateTexture(bool cube, bool convert, bool autogen) {
  D3D9DeviceEx dev(61u);
  const UINT mips = cube || autogen ? 1u : 3u, faces = cube ? 6u : 1u, count = mips * faces;
  D3D9CommonBuffer filler(4u * K, false);
  D3D9CommonTexture src(&dev, 8u, mips, faces, D3DPOOL_MANAGED, autogen, convert);
  D3D9CommonTexture dst(&dev, 8u, autogen ? 3u : mips, faces, D3DPOOL_DEFAULT, autogen, convert);
  dev.bindTexture(0u, &dst);
  for (UINT i = 0u; i < count; i++) {
    dev.lockTexture(src, i / mips, i % mips);
    src.SetLocked(i, false);
  }
  const UINT done = count > 1u ? 1u : 0u;
  done ? dev.leave(filler, 256u) : dev.upload(filler, 0u, 4u * K);
  dev.failBlocks(Fail::Host);
  CHECK(dev.updateTexture(&dst, &src) == D3DERR_OUTOFVIDEOMEMORY);
  CHECK(dev.copies() == 1u + done && dst.IsUnwritten() == !done && !dst.NeedsMipGen());
  for (UINT i = 0u; i < count; i++)
    CHECK(dst.NeedsReadback(i) == (i < done) && src.GetDirtyBox(i / mips).Right == 8u);
  dev.failBlocks(Fail::None);

  auto map = src.GetBuffer()->storage;
  const uint64_t charged = dev.charged();
  map->mapPtr = nullptr;             // nothing to read from: no slice is taken
  CHECK(dev.updateTexture(&dst, &src) == D3DERR_OUTOFVIDEOMEMORY && dev.charged() == charged);
  map->mapPtr = map->mem.data();

  CHECK(dev.updateTexture(&dst, &src) == D3D_OK && dev.copies() == 1u + done + count);
  CHECK(src.GetDirtyBox(0u).Right == 0u && dst.NeedsMipGen() == autogen);
  CHECK(dev.drawBound() == D3D_OK && dev.mipGens() == (autogen ? 1u : 0u));
  dev.finish();
}

// The D3D8 bridge copies from the source's CPU copy into the destination's image, not the other way round.
static void bridgeUpdate() {
  D3D9DeviceEx dev(83u);
  D3D9CommonTexture src(&dev, 16u, 1u, 1u, D3DPOOL_MANAGED), dst(&dev, 32u, 2u, 1u, D3DPOOL_DEFAULT);
  dev.lockTexture(src, 0u, 0u);
  CHECK(dev.unlockTexture(src, 0u, 0u) == D3D_OK);
  D3D9Surface from = { &src, 0u }, to = { &dst, 1u };   // 16x16 both, at different subresources
  const RECT rect = { 4, 8, 12, 16 };
  const POINT point = { 2, 0 };
  CHECK(DxvkD3D8Bridge { &dev }.UpdateTextureFromBuffer(&to, &from, &rect, &point) == D3D_OK);
  dev.finish();
  std::vector<uint8_t> expected(16u * 16u * 2u);
  for (size_t y = 0u; y < 8u; y++)
    std::copy_n(&src.app[((y + 8u) * 16u + 4u) * 2u], 16u, &expected[(y * 16u + 2u) * 2u]);
  CHECK(dst.GetImage()->mem[1] == expected && dst.NeedsReadback(1u));
  CHECK(src.GetImage()->mem[0] == std::vector<uint8_t>(16u * 16u * 2u) && !src.NeedsReadback(0u));
}

static void failedColorFill(Fail fail) {
  D3D9DeviceEx dev(67u);
  D3D9CommonBuffer filler(4u * K, false);
  auto image = std::make_shared<MtlTexture>(MtlTexture::Info { MtlFormat::RGBA8Unorm, { 40u, 40u, 1u }, 1u, 1u });
  const uint8_t block[4] = { 1u, 2u, 3u, 4u };
  dev.upload(filler, 0u, 4u * K);
  dev.failBlocks(fail);
  CHECK(dev.colorFill(image, 40u, 40u, block, 4u) == D3DERR_OUTOFVIDEOMEMORY);
  CHECK(dev.charged() == 4u * K && dev.copies() == 1u);
  dev.failBlocks(Fail::None);
  CHECK(dev.colorFill(image, 40u, 40u, block, 4u) == D3D_OK && dev.charged() == 4u * K + 6400u);
  dev.finish();
  for (size_t i = 0u; i < image->mem[0].size(); i++)
    CHECK(image->mem[0][i] == block[i % 4u]);
}

// Everything at once, in any order the CS thread and the GPU can take. Returns the trace of what the
// backend was given.
static uint64_t soak(uint32_t seed, bool profiled) {
  hitch::g_enabled = profiled;
  D3D9DeviceEx dev(seed, (seed % 3u ? 90u : 30u) * K, 4u + seed % 7u);
  std::mt19937 rng(seed * 7919u);
  D3D9CommonBuffer vb(16u * K, true), ib(4u * K, true), big(64u * K, true);
  D3D9CommonBuffer managed(12u * K, false), texture(20u * K, false), readback(8u * K, true);
  uint64_t renames = 0u;
  for (uint32_t i = 0u; i < 3000u; i++) {
    const uint32_t action = rng() % 100u;
    const size_t n = 1u + rng() % (2u * K), at = rng() % (2u * K);
    if (action < 20u)       { dev.discard(vb, n); dev.draw(vb, 0u, n); renames++; }
    else if (action < 30u)  { dev.discard(ib, n); dev.draw(ib, 0u, n); renames++; }
    else if (action < 31u)  { dev.discard(big, n); dev.draw(big, 0u, n); renames++; }
    else if (action < 45u)  { dev.upload(managed, at, n, n & 1u ? StagingUse::BufferUnlock : StagingUse::BufferDraw); dev.draw(managed, at, n); }
    else if (action < 55u)  { const size_t s = 1u + rng() % (20u * K); dev.uploadTexture(texture, s); dev.draw(texture, 0u, s); }
    else if (action < 58u)  { readback.SetNeedsReadback(true); dev.discard(readback, n); CHECK(!readback.NeedsReadback()); dev.draw(readback, 0u, n); renames++; }
    else if (action < 76u)  dev.nop();
    else if (action < 78u)  dev.present();
    else if (action < 79u)  dev.sim.drain();
    else if (action < 81u)  dev.sim.carry = !dev.sim.carry;
    else if (action < 92u)  dev.sim.runCs();
    else                    dev.sim.runGpu();
  }
  dev.finish();
  if (profiled) {
    const auto& c = dev.counts();
    uint64_t charged = 0u, waits = 0u;
    for (const auto& u : c.use) {
      charged += u.charged;
      waits   += u.waits;
      CHECK(u.requested <= u.charged);
    }
    CHECK(charged == dev.charged());
    CHECK(waits == c.waits && c.waits == dev.sim.waits && c.waits > 0u);
    CHECK(c.backingReused + c.backingNew == renames && c.backingReused > 0u);
    CHECK(c.use[uint32_t(StagingUse::DiscardReadback)].charges > 0u);
    CHECK(c.afterMax <= (seed % 3u ? 90u : 30u) * K && c.beforeMax > c.afterMax);
    CHECK(c.ownFlush <= c.waits);
  } else {
    CHECK(!dev.counts().any());
  }
  hitch::g_enabled = false;
  return dev.sim.trace;
}

static void line() {
  constexpr uint64_t MiB = 1u << 20;
  stats::StagingStats s;
  stats::StagingTotals totals;
  auto take = [&] (double t) { return s.take(t, [] { return D3D9DeviceLock(); }, [&] { return totals; }); };
  CHECK(take(1.0).empty());

  s.counts.noteCharge(StagingUse::Discard, MiB / 2u, 4u * MiB);
  s.counts.noteCharge(StagingUse::Texture, 2u * MiB, 2u * MiB);
  s.counts.noteBacking(true);
  s.counts.noteBacking(false);
  s.counts.noteFlush(false, true);
  s.counts.noteFlush(false, false);
  s.counts.noteFlush(true, true);
  s.counts.noteWait(StagingUse::Discard, { 100u * MiB, 105u * MiB, 100u * MiB, 195u * MiB, 812u, 12500000u }, 191u * MiB);
  s.counts.noteWait(StagingUse::Texture, { 110u * MiB, 106u * MiB, 105u * MiB, 196u * MiB, 813u, 500000u }, 106u * MiB);
  totals = { 200u * MiB, 191u * MiB, 814u, 812u, 5u, 2u };
  const std::string l = take(2.0);
  if (l != "STAGING t=2 | discard=1/0.5/4.0/1/12.50ms discardRb=0/0.0/0.0/0/0.00ms tex=1/2.0/2.0/1/0.50ms"
           " fill=0/0.0/0.0/0/0.00ms bufUnlock=0/0.0/0.0/0/0.00ms bufDraw=0/0.0/0.0/0/0.00ms bufPreload=0/0.0/0.0/0/0.00ms"
           " | hint=1/1 forced=1 carry=0 | wait=2/13.00ms own=1 before=93.0/95.0 after=47.0/90.0"
           " | worst=discard/12.50ms prior=100.0 target=105.0 done=100.0 total=195.0 sub=812"
           " | backing=1/1 block=5/2 | inflight=9.0 sub=814/812") {
    std::printf("FAIL line: %s\n", l.c_str());
    g_fail++;
  }
  CHECK(take(3.0).empty());          // the next window starts at zero
  s.counts.carried++;                // a carry completed whose wait was over by then
  CHECK(take(3.5).find(" forced=0 carry=1 | wait=0/") != std::string::npos);
  s.counts.noteCharge(StagingUse::Fill, MiB, MiB);
  totals.blocksNew++;
  const std::string next = take(4.0);
  CHECK(next.find(" fill=1/1.0/1.0/0/0.00ms") != std::string::npos);
  CHECK(next.find(" before=0.0/0.0 after=0.0/0.0 | backing=0/0 block=0/1 ") != std::string::npos);
}

int main() {
  flushBeforeTheCopy(false);
  flushBeforeTheCopy(true);
  discardChargesItsOwnSubmission();
  ringWrap();
  largerThanTheWindow();
  carriedFlush();
  belowTheWindow();
  for (Fail fail : kFails)
    for (bool carry : { false, true })
      for (bool readback : { false, true })
        failedRename(fail, carry, readback);
  spareSurvivesFailure();
  releaseAfterFailure();
  equalFillsEqualCharges();
  for (Fail fail : kFails) {
    for (bool carry : { false, true })
      failedBlockChargesNothing(fail, carry);
    failedBlockAfterAFullOne(fail);
    failedFirstBlock(fail);
    failedDrawBuffers(fail, false);
    failedDrawBuffers(fail, true);
    failedColorFill(fail);
  }
  failedUnlockBuffer();
  copyClasses();
  for (uint32_t i = 0u; i < 8u; i++)
    failedUnlockTarget(i & 1u, i & 2u, i & 4u);
  failedPreLoad();
  bridgeUpdate();
  for (bool convert : { false, true }) {
    failedManagedTexture(false, convert, false);
    failedManagedTexture(true, convert, false);
    failedManagedTexture(false, convert, true);
    failedUpdateTexture(false, convert, false);
    failedUpdateTexture(true, convert, false);
    failedUpdateTexture(false, convert, true);
    for (uint32_t retry = 0u; retry < 4u; retry++)
      for (bool cube : { false, true })
        failedUnlockTexture(retry, convert, cube);
  }
  for (uint32_t seed = 1u; seed <= 9u; seed++)
    CHECK(soak(seed, false) == soak(seed, true));
  line();
  std::printf("%s (%d failures)\n", g_fail ? "FAILED" : "OK", g_fail);
  return g_fail ? 1 : 0;
}
