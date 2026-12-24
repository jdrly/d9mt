// The staging window (D3D9DeviceEx::ThrottleAllocation, AllocStagingBuffer, FlushBuffer, LockBuffer,
// D3D9CommonBuffer::DiscardMapSlice, EmitStagingCs, ExecuteFlush), run against a fake CS thread and GPU. The code under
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
#include "../../driver/util/util_fenced_pool.h"
#include "../../driver/util/util_flush.h"
#include "../../driver/util/util_likely.h"

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { if (g_fail++ < 20) std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

namespace dxvk {

  using UINT = uint32_t;
  using DWORD = uint32_t;
  using HRESULT = int32_t;
  using high_resolution_clock = std::chrono::steady_clock;
  constexpr HRESULT D3D_OK = 0, D3DERR_OUTOFVIDEOMEMORY = -1, D3DERR_INVALIDCALL = -2, D3DERR_WASSTILLDRAWING = -3;
  constexpr DWORD D3DLOCK_READONLY = 0x10u, D3DLOCK_NOOVERWRITE = 0x1000u, D3DLOCK_DISCARD = 0x2000u,
                  D3DLOCK_DONOTWAIT = 0x4000u, D3DLOCK_NO_DIRTY_UPDATE = 0x8000u;
  constexpr DWORD D3DUSAGE_WRITEONLY = 0x8u, D3DUSAGE_DYNAMIC = 0x200u;
  enum D3DPOOL { D3DPOOL_DEFAULT, D3DPOOL_MANAGED };
  inline bool IsPoolManaged(D3DPOOL pool) { return pool == D3DPOOL_MANAGED; }
  using MtlDeviceSize = uint64_t;
  template<typename T> using Rc = std::shared_ptr<T>;
  class RcObject { };

  struct Logger { static void err(const std::string& s) { std::printf("%s\n", s.c_str()); g_fail++; } };

  namespace hitch {
    bool g_enabled = false;
    enum Cat : uint32_t { Throttle, BufLock };
    struct Profiler { };
    struct Scope { Scope(Profiler&, Cat) { } void addAux() { } };
    uint64_t nowNs() { static uint64_t t = 0u; return t += 1000u; }
  }

  namespace stats {
    enum class LockWait : uint32_t { Buffer, StaticBuffer };
    enum class FlushOrigin : uint32_t { ChunkFull, RenderTarget, EndScene, Buffer, Throttle, Present, Count };
    struct FlushCounts {
      uint64_t flushed[uint32_t(FlushOrigin::Count)] = { };
      void noteFlushed(FlushOrigin o) { flushed[uint32_t(o)]++; }
      void noteRefused(FlushOrigin, bool) { }
    };
  }

  enum class MtlUsage { Staging };
  enum class MtlCpuAccess { Write };
  enum class MtlMemCategory { Staging };
  struct MtlBufferCreateInfo { MtlDeviceSize size; MtlUsage usage; MtlCpuAccess cpuAccess; MtlMemCategory category; };
  struct MtlStagingBufferStats { uint64_t allocated = 0u, used = 0u; };
  struct MtlSubmitStatus { };

  struct MtlAllocation {
    explicit MtlAllocation(size_t n) : mem(n), mapPtr(mem.data()), size(n) { }
    std::vector<uint8_t> mem;
    void*                mapPtr;
    uint64_t             handle = 1u;
    MtlDeviceSize        size;
    bool                 recycled = false;
  };

  // What a rename's allocation runs into: hostAlloc fails after its drain and retry, Metal refuses the
  // buffer (both null: test/native/residency_pso_test.cpp), or the backing lacks a mapping or a handle.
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
    MtlBufferSlice(Rc<MtlBuffer> b, MtlDeviceSize offset, MtlDeviceSize)
    : m_buffer(std::move(b)), m_offset(offset) { }
    bool defined() const { return m_buffer != nullptr; }
    const Rc<MtlBuffer>& buffer() const { return m_buffer; }
    MtlDeviceSize offset() const { return m_offset; }
    void* mapPtr(MtlDeviceSize o) const { return m_buffer->storage->mem.data() + m_offset + o; }
  private:
    Rc<MtlBuffer> m_buffer;
    MtlDeviceSize m_offset = 0u;
  };

  class MtlDevice {
  public:
    struct FrontendStats {
      std::atomic<uint64_t> stagingNew = { 0u }, stagingReused = { 0u }, writeOnlyDemoted = { 0u },
        resourceGpuWaits = { 0u }, bufferLockWaits = { 0u }, bufferLockWaitUs = { 0u }, bufferLockFree = { 0u };
    };
    bool open = false;
    Rc<MtlBuffer> createBuffer(const MtlBufferCreateInfo& info) { return std::make_shared<MtlBuffer>(size_t(info.size)); }
    FrontendStats& frontendStats() { return m_stats; }
    bool carryOpen() const { return open; }
  private:
    FrontendStats m_stats;
  };

#include "staging_buffer.inc"
#include "flush_tracker.inc"
#include "flush_pacer.inc"

  struct D3D9BufferSlice { MtlBufferSlice slice; void* mapPtr = nullptr; };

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
    void flushCommandList(const char*, MtlSubmitStatus*, bool deferrable);
    void copyBuffer(const Rc<MtlBuffer>& dst, MtlDeviceSize dstOffset, const Rc<MtlBuffer>& src,
                    MtlDeviceSize srcOffset, MtlDeviceSize length);
    void invalidateBuffer(const Rc<MtlBuffer>& buffer, Rc<MtlAllocation>&& old);
    void draw(const Rc<MtlBuffer>& buffer, size_t offset, const std::vector<uint8_t>& expected);
  };

  struct DxvkCsChunk {
    size_t capacity;
    std::vector<std::function<void (MtlContext*)>> commands;
    bool empty() const { return commands.empty(); }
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

  void MtlContext::flushCommandList(const char*, MtlSubmitStatus*, bool deferrable) {
    if (deferrable && sim->carry)
      sim->device->open = true;
    else
      sim->submit();
  }

  void MtlContext::copyBuffer(const Rc<MtlBuffer>& dst, MtlDeviceSize dstOffset, const Rc<MtlBuffer>& src,
                              MtlDeviceSize srcOffset, MtlDeviceSize length) {
    sim->open.work.push_back([d = dst->storage, s = src->storage, dstOffset, srcOffset, length] {
      std::memcpy(d->mem.data() + dstOffset, s->mem.data() + srcOffset, size_t(length));
    });
    sim->open.bytes += length;
    sim->recorded   += length;
    sim->note(length);
  }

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

  enum D3D9_COMMON_BUFFER_TYPE { D3D9_COMMON_BUFFER_TYPE_MAPPING, D3D9_COMMON_BUFFER_TYPE_REAL };
  enum D3D9_COMMON_BUFFER_MAP_MODE { D3D9_COMMON_BUFFER_MAP_MODE_BUFFER, D3D9_COMMON_BUFFER_MAP_MODE_DIRECT };
  struct D3D9_BUFFER_DESC { UINT Size; DWORD Usage; D3DPOOL Pool; };

#include "range.inc"

  // Directly mapped (no staging copy), or with one that FlushBuffer uploads.
  class D3D9CommonBuffer {
  public:
    D3D9CommonBuffer(UINT size, bool direct)
    : m_desc { size, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, D3DPOOL_DEFAULT }, m_real(std::make_shared<MtlBuffer>(size)),
      m_map(direct ? m_real : std::make_shared<MtlBuffer>(size)), m_allocation(m_map->storage), app(size) { }

    template<D3D9_COMMON_BUFFER_TYPE Type> const Rc<MtlBuffer>& GetBuffer() const {
      return Type == D3D9_COMMON_BUFFER_TYPE_MAPPING ? m_map : m_real;
    }
    template<D3D9_COMMON_BUFFER_TYPE Type> MtlBufferSlice GetBufferSlice() const {
      return MtlBufferSlice(GetBuffer<Type>(), 0u, m_desc.Size);
    }
    const D3D9_BUFFER_DESC* Desc() const { return &m_desc; }
    Rc<MtlAllocation> GetMappedSlice() const { return m_allocation; }
#include "discard_slice.inc"
    D3D9_COMMON_BUFFER_MAP_MODE GetMapMode() const {
      return m_map == m_real ? D3D9_COMMON_BUFFER_MAP_MODE_DIRECT : D3D9_COMMON_BUFFER_MAP_MODE_BUFFER;
    }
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
    D3D9Range& DirtyRange() { return m_range; }
    bool NeedsReadback() const { return m_readback; }
    void SetNeedsReadback(bool state) { m_readback = state; }

  private:
    const Rc<MtlBuffer>& GetMapBuffer() const { return m_map; }

    D3D9_BUFFER_DESC  m_desc;
    Rc<MtlBuffer>     m_real, m_map;
    Rc<MtlAllocation> m_allocation;
    D3D9Range         m_range;
    D3D9DirectBufferTracker m_tracker;
    DWORD             m_mapFlags = 0u;
    uint32_t          m_lockCount = 0u;
    bool              m_readback = false;
  public:
    std::vector<uint8_t> app;   // what the app has written: what a draw issued now must read
  };

  inline D3D9CommonBuffer* GetCommonBuffer(D3D9CommonBuffer* buffer) { return buffer; }

  enum class D3D9CmdType { None };
  enum class D3D9DeviceLostState { Ok };
  struct D3D9DeviceLock { ~D3D9DeviceLock() { } };

  class D3D9DeviceEx {
  public:
    constexpr static MtlDeviceSize StagingBufferSize = 4u << 10;

    Sim            sim;
    std::mt19937   rng;
    Failures       failures;
    uint64_t       maxInFlight = 0u;   // before a charge

    explicit D3D9DeviceEx(uint32_t seed = 1u, MtlDeviceSize window = 90u << 10, size_t chunkCommands = 8u)
    : rng(seed), m_chunkCommands(chunkCommands), m_stagingBufferFence(sim.staging), m_stagingPool(8u),
      m_stagingMaxInFlight(window), m_flushTracker(GpuFlushType::ImplicitWeakHint) {
      m_dxvkDevice = sim.device;
      m_csThread.sim = &sim;
      m_csChunk = AllocCsChunk();
      m_stagingBuffer.reinit(m_dxvkDevice, StagingBufferSize);
      failures.drain = [this] { while (sim.runGpu()) { } };   // hostAlloc waits for what is submitted
    }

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

    void draw(D3D9CommonBuffer& b, size_t offset, size_t size) {
      std::vector<uint8_t> expected(b.app.begin() + offset, b.app.begin() + offset + size);
      EmitCs([cBuffer = b.GetBuffer<D3D9_COMMON_BUFFER_TYPE_REAL>(), offset, cExpected = std::move(expected)]
        (MtlContext* ctx) { ctx->draw(cBuffer, offset, cExpected); });
      if (b.TracksUses())
        b.Tracker().onUse(GetCurrentSequenceNumber());
    }

    void nop() { EmitCs([] (MtlContext*) { }); }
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

    D3D9DeviceLock LockDevice() { return { }; }
    const Rc<MtlDevice>& GetDXVKDevice() { return m_dxvkDevice; }
    void TrackBufferMappingBufferSequenceNumber(D3D9CommonBuffer*) { }
    void UnmapTextures() { }
    GpuFlushType GetMaxFlushType() const { return GpuFlushType::ImplicitWeakHint; }
    uint64_t GetCurrentSequenceNumber() { return m_csSeqNum + (m_csChunk->empty() ? 0u : 1u); }

    DxvkCsChunkRef AllocCsChunk() { return std::make_shared<DxvkCsChunk>(DxvkCsChunk { m_chunkCommands, { } }); }
    void EmitCsChunk(DxvkCsChunkRef&& chunk) { sim.chunks.emplace_back(++m_csSeqNum, std::move(chunk)); }

    D3D9BufferSlice AllocStagingBuffer(MtlDeviceSize size);
    void ThrottleAllocation(stats::StagingUse Use);
    void WaitStagingProfiled(stats::StagingUse Use, uint64_t Prior, uint64_t Target);
    MtlStagingBufferStats GetStagingMemoryStatistics() const;
    bool CanOnlySWVP() const { return false; }
    bool WaitForResource(const MtlBuffer&, uint64_t, DWORD, stats::LockWait) { sim.drain(); return true; }
    HRESULT LockBuffer(D3D9CommonBuffer* pResource, UINT OffsetToLock, UINT SizeToLock, void** ppbData, DWORD Flags);
    HRESULT FlushBuffer(D3D9CommonBuffer* pResource, stats::StagingUse Use);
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
    struct { bool allowDiscard = true, ignoreDefaultBufferLockRange = false; uint32_t writeOnlyDemoteLocks = 0u; } m_d3d9Options;
    struct { struct { D3D9CommonBuffer* vertexBuffer = nullptr; } vertexBuffers[16]; } m_state;
    struct { uint32_t bound = 0u, needsUpload = 0u; } m_vbSlotTracking;
    struct { uint32_t demoted = 0u; } m_lockWaits;
    D3D9DeviceLostState       m_deviceLostState = D3D9DeviceLostState::Ok;
    bool                      m_memStats = false;

#include "device_inline.inc"
  };

#include "device.inc"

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
  for (Fail fail : { Fail::Host, Fail::Metal, Fail::NoMapping, Fail::NoHandle })
    for (bool carry : { false, true })
      for (bool readback : { false, true })
        failedRename(fail, carry, readback);
  spareSurvivesFailure();
  releaseAfterFailure();
  equalFillsEqualCharges();
  for (uint32_t seed = 1u; seed <= 9u; seed++)
    CHECK(soak(seed, false) == soak(seed, true));
  line();
  std::printf("%s (%d failures)\n", g_fail ? "FAILED" : "OK", g_fail);
  return g_fail ? 1 : 0;
}
