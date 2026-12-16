#include <cassert>
#include <bitset>
#include <memory>
#include <tuple>
#include "mtl_resource.h"
#include "d3d9_constant_copy.h"
#include "d3d9_draw_range.h"
namespace dxvk { struct MtlContext; }
#include "chunk.inc"

namespace dxvk {
#include "info.inc"
  namespace caps { constexpr unsigned MaxFloatConstantsVS = 256; }
  struct D3D9ShaderResourceMapping {
    enum class CbvIndex { VSStaticConstants, PSStaticConstants, VSDynamicConstants };
  };
  using CbvIndex = D3D9ShaderResourceMapping::CbvIndex;
#include "mirror.inc"

  struct Allocation : MtlAllocation {
    alignas(16) uint8_t bytes[512];
    Allocation() {
      mapPtr = bytes;
      std::memset(bytes, 0xcd, sizeof(bytes));
    }
  };

  Rc<MtlAllocation> MtlBuffer::allocateStorage() { return new Allocation; }

  struct MtlContext {
    MtlBufferSlice bound;
    std::vector<std::tuple<unsigned, size_t, std::vector<uint8_t>>> ranges;

    void bindUniformBuffer(unsigned, unsigned, MtlBufferSlice&& slice) {
      assert(!bound.buffer());
      bound = std::move(slice);
    }

    void invalidateBuffer(const Rc<MtlBuffer>& buffer, Rc<MtlAllocation>&& old) {
      assert(bound.buffer() == buffer && bound.storage() == old);
      bound.refreshStorage();
      assert(bound.storage() != old);
    }

    void bindUniformBufferRange(unsigned stage, unsigned slot, size_t offset, size_t size) {
      assert(stage == MtlStageVertex && slot == unsigned(CbvIndex::VSStaticConstants));
      assert(offset + size <= bound.length());
      auto data = static_cast<uint8_t*>(bound.mapPtr(offset));
      ranges.emplace_back(bound.buffer()->handle.generation, offset, std::vector<uint8_t>(data, data + size));
    }
  };
}

#include "buffer.inc"

namespace dxvk {
  namespace hitch { constexpr bool g_enabled = false; }
  enum class D3D9ShaderType { VertexShader, PixelShader };
  enum class D3D9FloatEmulation { Disabled, Enabled };
  enum class D3D9DeviceDirtyFlag { PushDataVs };

  struct D3D9DeviceEx {
    struct Shader {
      const D3D9ConstantBufferCopy* layout;
      auto GetConstantLayout() { return layout; }
    };
    Shader* GetCommonShader(Shader& shader) { return &shader; }
    struct Api {
      Vector4 fConsts[257];
      Vector4i iConsts[16];
      uint32_t bConsts[4] = { 7 };
    } api;
    struct { Shader vertexShader, pixelShader; Api *vsConsts, *psConsts; } m_state{{}, {}, &api, &api};
    struct { bool dirty; unsigned changedFloatCount = 8; } m_consts[2];
    struct { D3D9FloatEmulation d3d9FloatEmulation; bool csConstants; } m_d3d9Options;
    struct { void noteUpload(unsigned, unsigned, unsigned) {} } m_constCounts;
    struct { struct { unsigned floatCount = 0; } vs; } m_pushData;
    struct { void set(D3D9DeviceDirtyFlag) {} } m_dirty;
    std::unique_ptr<D3D9CsVsConstants> m_csVsConstants;
    unsigned alignment;
    D3D9ConstantBuffer buffer{this, CbvIndex::VSStaticConstants};
    D3D9ConstantBuffer& GetConstantBuffer(CbvIndex) { return buffer; }
    D3D9DeviceEx* GetDXVKDevice() { return this; }
    Rc<MtlBuffer> createBuffer(const MtlBufferCreateInfo& info) {
      Rc<MtlBuffer> b = new MtlBuffer;
      b->size = info.size;
      b->assignStorage(b->allocateStorage());
      return b;
    }

    std::vector<std::unique_ptr<DxvkCsChunk>> chunks;
    std::vector<size_t> payloads;
    void next() {
      chunks.emplace_back(std::make_unique<DxvkCsChunk>());
      chunks.back()->init(DxvkCsChunkFlag::SingleUse);
    }
    template<typename Cmd>
    void EmitCs(Cmd cmd) {
      if (!chunks.back()->push(cmd)) {
        next();
        assert(chunks.back()->push(cmd));
      }
    }
    template<typename M, typename Cmd>
    DxvkCsDataBlock* EmitCsCmd(D3D9CmdType, size_t n, Cmd cmd) {
      payloads.push_back(n);
      auto block = chunks.back()->pushCmd<M>(cmd, n);
      if (!block) {
        next();
        block = chunks.back()->pushCmd<M>(cmd, n);
      }
      assert(block);
      return block;
    }
    D3D9DeviceEx(unsigned align, bool enabled, bool canSWVP = false) : alignment(align) {
      next();
      m_d3d9Options.csConstants = enabled;
#include "init.inc"
    }
#include "invalidate.inc"
    template<D3D9ShaderType ShaderType> void UpdateShaderConstants();

    void write(unsigned reg, Vector4 value) {
      if (m_csVsConstants)
        m_csVsConstants->Track(api.fConsts, reg, value.data, 1);
      api.fConsts[reg] = value;
    }
    void draw(const D3D9ConstantBufferCopy& layout) {
      m_state.vertexShader.layout = &layout;
      m_consts[0].dirty = true;
      UpdateShaderConstants<D3D9ShaderType::VertexShader>();
      assert(!m_consts[0].dirty);
    }
  };

  D3D9ConstantBuffer::D3D9ConstantBuffer(D3D9DeviceEx* d, Kind k)
  : m_device(d), m_kind(k), m_size(512), m_stages(MtlStageVertex), m_align(d->alignment) {}
  D3D9ConstantBuffer::~D3D9ConstantBuffer() = default;
  void D3D9ConstantBuffer::SetupStreamCommand(MtlDeviceSize, MtlDeviceSize, bool) { assert(!UsesDma()); }
#include "alloc.inc"
  template<D3D9ShaderType ShaderType>
#include "update.inc"
}

using namespace dxvk;

int main() {
  const uint32_t mask[8] = { 5, 0, 0, 0, 0, 0, 0, 0x80000000 };
  D3D9ConstantBufferCopy sparse({8, mask}, {}, {});
  const uint32_t highMask[9] = { 0, 0, 0, 0, 0, 0, 0, 0x80000000, 1 };
  D3D9ConstantBufferCopy high({9, highMask}, {}, {});
  D3D9ConstantBufferCopy dense({8}, {}, {});
  D3D9ConstantBufferCopy ints({1}, {1}, {});
  D3D9ConstantBufferCopy bools({1}, {}, {4});
  D3D9ImmediateFloatConstant def{1, Vector4(42.f)};
  D3D9ConstantBufferCopy dynamic({8, 1, mask, 1, &def}, {}, {});
  for (auto alignment : {16u, 256u})
  for (auto flush : {D3D9FloatEmulation::Enabled, D3D9FloatEmulation::Disabled}) {
    D3D9DeviceEx sync(alignment, false), cs(alignment, true), swvp(alignment, true, true);
    assert(!swvp.m_csVsConstants && !sync.m_csVsConstants && cs.m_csVsConstants);
    swvp.m_d3d9Options.d3d9FloatEmulation = flush;
    swvp.draw(dense);
    assert(swvp.payloads.empty());
    assert(!cs.m_csVsConstants->CanDefer({16}, dense.getLayout(D3D9ConstantType::Float), true));
    assert(!cs.m_csVsConstants->CanDefer({}, {}, false));
    MtlContext a, b;
    for (auto d : {&sync, &cs}) {
      d->m_d3d9Options.d3d9FloatEmulation = flush;
      d->write(255, Vector4(13.f));
      d->draw(dense);
      for (int i = 0; i < 100; i++)
        d->write(2, Vector4(float(i)));
      uint32_t bits[] = {0x7fc01234, 0xffc05678, 0x80000000, 0};
      Vector4 special;
      std::memcpy(special.data, bits, sizeof(bits));
      d->write(2, special);
      d->draw(sparse);
      d->draw(dense);
      int fallbackIdx = 1;
      for (auto layout : {&ints, &bools, &dynamic, &high}) {
        d->write(0, Vector4(float(fallbackIdx++)));
        d->draw(*layout);
        d->draw(sparse);
      }
      for (int i = 0; i < 65; i++)
        d->write(i, Vector4(float(i + 2)));
      d->draw(dense);
      d->draw(sparse);
      for (int i = 0; i < 2; i++) {
        d->InvalidateCsVsConstants();
        for (int j = 0; j < 65; j++)
          d->write(j, Vector4(float(i + 100)));
        d->api.fConsts[255] = Vector4(float(i));
        d->draw(sparse);
      }
      for (int i = 0; i < 64; i++)
        d->write(i, Vector4(float(i + 3)));
      d->draw(dense);
    }
    assert(sync.payloads.empty());
    assert((cs.payloads == std::vector<size_t>{4096, 17, 0, 17, 17, 17, 17, 4096, 4096, 4096, 64*17}));
    assert(cs.chunks.size() > 1 && cs.buffer.GetWrapCount() > 0);
    std::thread replay([&] {
      for (auto& chunk : cs.chunks)
        chunk->executeAll(&b);
    });
    for (int i = 0; i < 256; i++)
      cs.write(i, Vector4(-1.f));
    for (auto& chunk : sync.chunks)
      chunk->executeAll(&a);
    replay.join();
    assert(a.ranges.size() == 16 && a.ranges == b.ranges);
    auto count = cs.payloads.size();
    cs.m_state.pixelShader.layout = &dense;
    cs.m_consts[1].dirty = true;
    cs.UpdateShaderConstants<D3D9ShaderType::PixelShader>();
    assert(!cs.m_consts[1].dirty && cs.payloads.size() == count);
  }
}
