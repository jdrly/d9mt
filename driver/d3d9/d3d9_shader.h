#pragma once

#include <cstdint>
#include <vector>
#include <utility>
#include <array>
#include <string>
#include <memory>
#include <unordered_map>

#include "d3d9_include.h"
#include "d3d9_util.h"
#include "d3d9_options.h"
#include "d3d9_resource.h"
#include "d3d9_shader_analysis.h"

#include "../mtl/mtl_types.h"
#include "../mtl/mtl_context.h"
#include "../mtl/mtl_compile.h"
#include "../mtl/mtl_state_cache.h"

#include "../util/dxvk_hash.h"
#include "../util/util_unmap.h"
#include "../util/sha1/sha1_util.h"

#include "../util/rc/util_rc.h"
#include "../util/rc/util_rc_ptr.h"

namespace dxvk {

  struct D3D9MetalShaderMasks {
    uint32_t samplerMask = 0u;
    uint32_t rtMask      = 0u;
  };

  struct D3D9CbvSlotMap {
    std::array<int8_t, 8> slot;
    struct AbWord {
      uint8_t kind;
      uint8_t reg;
      uint8_t dim = 0u;   // a texture's: 0 2D, 1 cube, 2 3D
    };
    bool                 abUsed = false;
    uint8_t              abTableIndex = 21u;
    std::vector<AbWord>  abWords;
    // The kind of each argument-table texture slot the shader declares (as AbWord::dim);
    // 0xFF: none declared (#62)
    std::array<uint8_t, 16> textureDim;
    D3D9CbvSlotMap() { slot.fill(int8_t(-1)); textureDim.fill(0xFFu); }
  };

  class ID3D9MetalShaderBackend : public RcObject {

  public:

    virtual ~ID3D9MetalShaderBackend() { }

    virtual MtlShaderStage stage() const = 0;

    virtual D3D9MetalShaderMasks masks() const = 0;

    virtual const std::vector<uint8_t>& serializedIr() const = 0;

    /// A vertex shader whose IR carries the constant depth bias (k from the
    /// VS depth-bias push block, the original-frustum clip distances d6/d7).
    /// Immutable after construction. false for pixel shaders.
    virtual bool depthBiasHook() const { return false; }

    struct PairedStageIo {
      const std::vector<uint8_t>* prevStageIr    = nullptr;
      bool                        matchSemantics = true;
      /// D3DSHADE_FLAT: the PS's colour inputs are flat (the analysis's
      /// flat shading mask). Only a flat function gets the mask; a Gouraud
      /// one keeps the inputs' own interpolation.
      bool                        flat           = false;
    };

    /// Final IR (I/O lowered, linked against the previous stage if given,
    /// colour inputs flat if asked); empty on failure. Identical bytes
    /// compile to identical metallibs.
    /// Thread-safe (the backend is immutable after construction).
    virtual std::vector<uint8_t> getFinalIr(const PairedStageIo& paired) const = 0;

    virtual std::vector<uint8_t> compileMetallib(const std::vector<uint8_t>& ir,
                                                 D3D9CbvSlotMap*             outCbvMap) const = 0;
  };

  struct D3D9ShaderResourceMapping {
    enum CbvIndex : uint32_t {
      VSClipPlanes            = 0u,
      VSFixedFunction         = 1u,
      VSVertexBlendData       = 2u,
      VSStaticConstants       = 3u,
      VSDynamicConstants      = 4u,
      PSShared                = 5u,
      PSStaticConstants       = 6u,

      SpecData                = 7u,

      Count
    };

    static constexpr uint32_t computeTextureBinding(D3D9ShaderType shaderType, uint32_t index) {
      auto base = (shaderType == D3D9ShaderType::VertexShader) ? FirstVSSamplerSlot : 0u;
      return base + index;
    }

    static constexpr uint32_t getSwvpBufferIndex() {
      return caps::MaxTextures;
    }

    static constexpr std::pair<MtlStageMask, uint32_t> getTextureSlotInfo(uint32_t index) {
      return IsVSSampler(index)
        ? std::make_pair(MtlStageVertex,   index - FirstVSSamplerSlot)
        : std::make_pair(MtlStageFragment, index);
    }
  };

  static_assert(D3D9ShaderResourceMapping::CbvIndex::Count <= 8,
                "D3D9CbvSlotMap must hold every CbvIndex");

  struct D3D9ShaderOptions {
    bool isSWVP;
    D3D9FloatEmulation d3d9FloatEmulation;
    bool forceSamplerTypeSpecConstants;
  };

  static_assert(sizeof(D3D9ShaderOptions) == 3u);

  struct D3D9ShaderCreateInfo {
    D3D9ShaderOptions shaderOptions;
  };

  struct D3D9ShaderModuleKey {
    D3D9ShaderModuleKey() = default;
    D3D9ShaderModuleKey(MtlShaderStage stage, const Sha1Hash& sha)
    : m_stage(stage), m_sha(sha) { }

    MtlShaderStage stage() const { return m_stage; }

    const Sha1Hash& sha() const { return m_sha; }

    bool eq(const D3D9ShaderModuleKey& o) const {
      return m_stage == o.m_stage && m_sha == o.m_sha;
    }

    size_t hash() const {
      DxvkHashState state;
      state.add(uint32_t(m_stage));
      for (uint32_t i = 0; i < 5u; i++)
        state.add(m_sha.dword(i));
      return state;
    }

  private:
    MtlShaderStage m_stage = MtlShaderStage::Vertex;
    Sha1Hash       m_sha   = { };
  };

  /**
   * \brief Compiled form of one unique D3D9 shader
   *
   * Shared by every D3D9CommonShader copy and kept alive by the module set.
   * As a task it runs the SM3 -> IR front end (Phase A) on the compile
   * workers; Metal functions are futures (MtlShaderFunction::task) for the
   * standalone shader and, for pixel shaders, per paired vertex shader.
   * Functions whose final IR is byte-identical share one MTLLibrary, so a
   * PS linked against a compatible VS reuses the standalone compile and its
   * PSOs. All members are immutable after run() except the maps (m_mutex).
   */
  class D3D9ShaderProgram : public MtlCompileTask, public MtlStateCacheShader {
    friend class D3D9ShaderFunctionTask;
  public:

    D3D9ShaderProgram(
            MtlDevice*                pDevice,
      const std::string&              Name,
            MtlShaderStage            Stage,
      const Sha1Hash&                 Sha,
      const D3D9ShaderOptions&        Options,
      const D3D9ShaderAnalysis&       Analysis,
      const void*                     pBytecode);

    /// Function future for this shader linked against pPrev (nullptr =
    /// standalone), with flat colour inputs if Flat (D3DSHADE_FLAT). Never
    /// blocks; the first request queues the compile.
    Rc<MtlShaderFunction> GetFunction(const D3D9ShaderProgram* pPrev, bool Flat = false);

    /// State cache prewarm: the same (Gouraud) function future, but not
    /// queued (the prewarm thread runs it). pPrev is a D3D9 vertex shader
    /// program. The state cache holds no flat functions.
    Rc<MtlShaderFunction> prewarmFunction(MtlStateCacheShader* pPrev) override;

    /// The state cache identity: the module key's SHA-1.
    const MtlShaderStateId& StateId() const { return m_stateId; }

    MtlShaderStage Stage() const { return m_stage; }

    /// Whether the shader's creator queues Phase A (this task). False only for a pixel shader
    /// under the app profile's psPrefetch and psIrPrefetch both off: then its first function
    /// request runs it.
    bool PhaseAAtCreate() const { return m_phaseAAtCreate; }

  protected:

    void run() override;

  private:

    MtlDevice*                  m_device;
    std::string                 m_name;
    MtlShaderStage              m_stage;
    MtlShaderStateId            m_stateId;
    bool                        m_phaseAAtCreate = true;
    D3D9ShaderOptions           m_options;
    D3D9ShaderAnalysis          m_analysis;
    std::vector<uint8_t>        m_bytecode;

    Rc<ID3D9MetalShaderBackend> m_backend;

    dxvk::mutex                 m_mutex;
    // One function per (paired VS, flat).
    struct FunctionKey {
      const D3D9ShaderProgram* prev;
      bool                     flat;
      bool operator == (const FunctionKey& o) const { return prev == o.prev && flat == o.flat; }
    };
    struct FunctionKeyHash {
      size_t operator () (const FunctionKey& k) const {
        return std::hash<const void*>()(k.prev) ^ size_t(k.flat);
      }
    };
    std::unordered_map<FunctionKey, Rc<MtlShaderFunction>, FunctionKeyHash> m_functions;
    struct IrHash {
      size_t operator () (const Sha1Hash& h) const { return h.dword(0); }
    };

    std::unordered_map<Sha1Hash, Rc<MtlShaderFunction>, IrHash> m_byIr;
    Rc<MtlCompileTask>          m_prefetch;

    Rc<MtlShaderFunction> CreateFunction(const D3D9ShaderProgram* pPrev, bool Flat);

    Rc<MtlShaderFunction> ClaimIr(const Sha1Hash& Hash, const Rc<MtlShaderFunction>& Fn);

  };

  class D3D9CommonShader {

  public:

    D3D9CommonShader() = default;

    D3D9CommonShader(
            D3D9DeviceEx*             pDevice,
      const D3D9ShaderModuleKey&      ShaderKey,
            D3D9ShaderAnalysis&&      Analysis,
      const D3D9ShaderCreateInfo&     ModuleInfo,
      const void*                     pShaderBytecode);

    Rc<MtlShaderFunction> GetShader() const {
      return m_program != nullptr ? m_program->GetFunction(nullptr) : nullptr;
    }

    Rc<MtlShaderFunction> GetShaderForLinkage(const D3D9CommonShader* pPrevStage, bool Flat = false) const {
      return m_program != nullptr
        ? m_program->GetFunction(pPrevStage ? pPrevStage->GetProgram() : nullptr, Flat)
        : nullptr;
    }

    /// A pixel shader that writes depth: its draws keep the hardware
    /// constant depth bias (#163).
    bool WritesDepth() const {
      return m_analysis.WritesDepth();
    }

    /// A pixel shader that reads a COLOR input, the only inputs
    /// D3DSHADE_FLAT makes flat (the analysis's flat shading mask).
    bool ReadsColorInput() const {
      return m_analysis.GetFlatShadingMask() != 0u;
    }

    const D3D9ShaderProgram* GetProgram() const {
      return m_program.ptr();
    }

    /// Tells the state cache this shader exists (new modules only).
    void AnnounceToStateCache(MtlStateCache* pStateCache) const {
      if (m_program != nullptr)
        pStateCache->announce(m_program->Stage(), m_program->StateId(), m_program.ptr());
    }

    /// The state cache's shader store (D9MT_STATE_CACHE_SHADER_STORE): new modules only.
    void StoreBytecode(MtlStateCache* pStateCache, const void* pBytecode) const {
      if (m_program != nullptr)
        pStateCache->storeShader(m_program->Stage(), m_program->StateId(), pBytecode, m_analysis.GetLength());
    }

    std::string GetName() const {
      return m_name;
    }

    const D3D9InputSignature& GetInputSignature() const {
      return m_analysis.GetInputSignature();
    }

    const D3D9ShaderConstantsInfo& GetConstantsInfo() const { return m_analysis.GetConstantsInfo(); }
    const D3D9ImmediateConstantsInfo& GetImmediateConstants() const { return m_analysis.GetImmediateConstants(); }

    const D3D9ConstantBufferCopy* GetConstantLayout() const {
      return m_analysis.GetConstantLayout();
    }

    D3D9ShaderMasks GetShaderMask() const { return D3D9ShaderMasks{ m_analysis.GetSamplerMask(), m_analysis.GetRenderTargetMask() }; }

    dxbc_spv::sm3::ShaderInfo GetInfo() const { return m_analysis.GetShaderInfo(); }

  private:

    D3D9ShaderAnalysis          m_analysis;
    std::string                 m_name;
    Rc<D3D9ShaderProgram>       m_program;

  };

  template <typename Base>
  class D3D9Shader : public D3D9DeviceChild<Base> {

  public:

    D3D9Shader(
            D3D9DeviceEx*        pDevice,
            MemoryFilePool*      pAllocator,
      const D3D9CommonShader&    CommonShader,
      const void*                pShaderBytecode,
            uint32_t             BytecodeLength)
      : D3D9DeviceChild<Base>( pDevice )
      , m_shader             ( CommonShader )
      , m_bytecode           ( *pAllocator, BytecodeLength )
      , m_bytecodeLength     ( BytecodeLength ) {
      std::memcpy(m_bytecode.map(), pShaderBytecode, BytecodeLength);
      m_bytecode.unmap();
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) {
      if (ppvObject == nullptr)
        return E_POINTER;

      *ppvObject = nullptr;

      if (riid == __uuidof(IUnknown)
       || riid == __uuidof(Base)) {
        *ppvObject = ref(this);
        return S_OK;
      }

      if (logQueryInterfaceError(__uuidof(Base), riid)) {
        Logger::warn("D3D9Shader::QueryInterface: Unknown interface query");
        Logger::warn(str::format(riid));
      }

      return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE GetFunction(void* pOut, UINT* pSizeOfData) {
      if (pSizeOfData == nullptr)
        return D3DERR_INVALIDCALL;

      if (pOut == nullptr) {
        *pSizeOfData = m_bytecodeLength;
        return D3D_OK;
      }

      uint32_t copyAmount = std::min(*pSizeOfData, m_bytecodeLength);
      std::memcpy(pOut, m_bytecode.map(), copyAmount);
      m_bytecode.unmap();
      return D3D_OK;
    }

    const D3D9CommonShader* GetCommonShader() const {
      return &m_shader;
    }

  private:

    D3D9CommonShader m_shader;

    MemoryFileRegion m_bytecode;
    uint32_t         m_bytecodeLength;

  };

  class D3D9VertexShader final : public D3D9Shader<IDirect3DVertexShader9> {

  public:

    D3D9VertexShader(
            D3D9DeviceEx*        pDevice,
            MemoryFilePool*      pAllocator,
      const D3D9CommonShader&    CommonShader,
      const void*                pShaderBytecode,
            uint32_t             BytecodeLength)
      : D3D9Shader<IDirect3DVertexShader9>( pDevice, pAllocator, CommonShader, pShaderBytecode, BytecodeLength ) { }

  };

  class D3D9PixelShader final : public D3D9Shader<IDirect3DPixelShader9> {

  public:

    D3D9PixelShader(
            D3D9DeviceEx*        pDevice,
            MemoryFilePool*      pAllocator,
      const D3D9CommonShader&    CommonShader,
      const void*                pShaderBytecode,
            uint32_t             BytecodeLength)
      : D3D9Shader<IDirect3DPixelShader9>( pDevice, pAllocator, CommonShader, pShaderBytecode, BytecodeLength ) { }

  };

  class D3D9ShaderModuleSet : public RcObject {

  public:

    HRESULT GetShaderModule(
            D3D9DeviceEx*           pDevice,
      const D3D9ShaderModuleKey&    ShaderKey,
            D3D9ShaderAnalysis&&    ShaderAnalysis,
      const D3D9ShaderCreateInfo&   ModuleInfo,
      const void*                   pShaderBytecode,
            D3D9CommonShader*       pShader);

  private:

    dxvk::mutex m_mutex;

    std::unordered_map<
      D3D9ShaderModuleKey,
      D3D9CommonShader,
      DxvkHash, DxvkEq> m_modules;

  };

  template<typename T>
  const D3D9CommonShader* GetCommonShader(const T& pShader) {
    return pShader != nullptr ? pShader->GetCommonShader() : nullptr;
  }

}
