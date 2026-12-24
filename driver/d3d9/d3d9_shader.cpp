#include "d3d9_shader.h"
#include "d3d9_shader_compiler.h"
#include "d3d9_device.h"

#include "../util/util_fatal_log.h"

namespace dxvk {

  static void ApplyCbvSlotMap(MtlShaderFunction* fn, const D3D9CbvSlotMap& map) {
    for (size_t i = 0u; i < fn->cbvSlotMap.size(); i++)
      fn->cbvSlotMap[i] = (i < map.slot.size()) ? map.slot[i] : int8_t(-1);

    fn->abTableIndex = map.abTableIndex;
    fn->textureDim   = map.textureDim;
    fn->abWords.clear();
    if (map.abUsed) {
      fn->abWords.reserve(map.abWords.size());
      for (const auto& w : map.abWords)
        fn->abWords.push_back({ MtlShaderFunction::AbWordKind(w.kind), w.reg, w.dim });
    }
  }


  static void CopyFunction(MtlShaderFunction* dst, const MtlShaderFunction* src) {
    dst->library      = src->library;
    dst->entryName    = src->entryName;
    dst->cbvSlotMap   = src->cbvSlotMap;
    dst->abTableIndex = src->abTableIndex;
    dst->textureDim   = src->textureDim;
    dst->abWords      = src->abWords;
    dst->abCbvMask    = src->abCbvMask;
    dst->depthBiasHook = src->depthBiasHook;
  }


  /**
   * \brief Compiles one function future of a program
   *
   * Holds its program, the paired program and the function until it has
   * run, then drops them (the function keeps the task, not the reverse).
   */
  class D3D9ShaderFunctionTask : public MtlCompileTask {

  public:

    D3D9ShaderFunctionTask(
            D3D9ShaderProgram*    pProgram,
      const D3D9ShaderProgram*    pPrev,
            MtlShaderFunction*    pFn)
    : m_program(pProgram)
    , m_prev(const_cast<D3D9ShaderProgram*>(pPrev))
    , m_fn(pFn)
    , m_flat(pFn->flat) { }

  protected:

    void run() override {
      Compile();

      m_fn      = nullptr;
      m_prev    = nullptr;
      m_program = nullptr;
    }

  private:

    Rc<D3D9ShaderProgram> m_program;
    Rc<D3D9ShaderProgram> m_prev;
    Rc<MtlShaderFunction> m_fn;
    bool                  m_flat;

    void Compile() {
      // Phase A of both stages; runs them here if no worker has yet.
      m_program->wait();

      if (m_prev != nullptr)
        m_prev->wait();

      const auto& backend = m_program->m_backend;

      if (backend == nullptr)
        return;

      ID3D9MetalShaderBackend::PairedStageIo paired = { };
      paired.flat = m_flat;

      if (m_prev != nullptr && m_prev->m_backend != nullptr)
        paired.prevStageIr = &m_prev->m_backend->serializedIr();

      std::vector<uint8_t> ir = backend->getFinalIr(paired);

      if (ir.empty()) {
        Fallback(nullptr);
        return;
      }

      Sha1Hash hash = Sha1Hash::compute(ir.data(), ir.size());
      Rc<MtlShaderFunction> owner = m_program->ClaimIr(hash, m_fn);

      if (owner != m_fn) {
        // Same IR as another function of this shader (typically: the PS
        // reads nothing the VS doesn't write, so linking changed nothing).
        // The owner never waits on us, so this cannot deadlock.
        owner->task->wait();
        CopyFunction(m_fn.ptr(), owner.ptr());

        if (compile_stats::g_enabled)
          compile_stats::g_shared.add(0u);

        if (!m_fn->library)
          Fallback(&hash);
        return;
      }

      const uint64_t t0 = compile_stats::g_enabled ? compile_stats::nowNs() : 0u;

      D3D9CbvSlotMap cbvMap;
      fatal::breadcrumb("AIR shader compile");
      std::vector<uint8_t> metallib = backend->compileMetallib(ir, &cbvMap);

      Rc<MtlShaderFunction> lib;

      if (!metallib.empty()) {
        lib = m_program->m_device->createShaderFunction(
          m_program->m_stage, metallib.data(), metallib.size());
      }

      if (compile_stats::g_enabled)
        compile_stats::g_shaders.add(compile_stats::nowNs() - t0);

      if (lib == nullptr) {
        Logger::err(str::format("D3D9 shader: ", metallib.empty() ? "AIR compile" : "newLibrary",
          " failed for ", m_program->m_name, m_prev != nullptr ? " (paired)" : ""));
        Fallback(&hash);
        return;
      }

      m_fn->library = lib->library;
      ApplyCbvSlotMap(m_fn.ptr(), cbvMap);
      const AppProfile& app = m_program->m_device->appProfile();
      if (app.abUsedMask || app.abSkipEqual)
        m_fn->abCbvMask = ab::cbvMask(m_fn->abWords, m_fn->cbvSlotMap.size());
      // The IR just compiled came from this backend's phase A, so it has the
      // depth-bias rewrite exactly when the backend says so.
      m_fn->depthBiasHook = backend->depthBiasHook();
    }

    // A failed linked PS falls back to the standalone PS with the same
    // flat, unless that is the very IR that just failed (whose owner may be
    // waiting on us).
    void Fallback(const Sha1Hash* pFailedHash) {
      if (m_prev == nullptr)
        return;

      if (pFailedHash != nullptr) {
        ID3D9MetalShaderBackend::PairedStageIo standaloneIo = { };
        standaloneIo.flat = m_flat;
        std::vector<uint8_t> ir = m_program->m_backend->getFinalIr(standaloneIo);

        if (ir.empty() || Sha1Hash::compute(ir.data(), ir.size()) == *pFailedHash)
          return;
      }

      Rc<MtlShaderFunction> standalone = m_program->GetFunction(nullptr, m_flat);
      standalone->task->wait();
      CopyFunction(m_fn.ptr(), standalone.ptr());
    }

  };


  D3D9ShaderProgram::D3D9ShaderProgram(
          MtlDevice*                pDevice,
    const std::string&              Name,
          MtlShaderStage            Stage,
    const Sha1Hash&                 Sha,
    const D3D9ShaderOptions&        Options,
    const D3D9ShaderAnalysis&       Analysis,
    const void*                     pBytecode)
  : m_device(pDevice), m_name(Name), m_stage(Stage), m_options(Options), m_analysis(Analysis)
  , m_bytecode(reinterpret_cast<const uint8_t*>(pBytecode),
               reinterpret_cast<const uint8_t*>(pBytecode) + Analysis.GetLength()) {
    m_stateId.origin = uint8_t(statecache::Origin::D3D9);
    std::memcpy(m_stateId.sha, Sha.digest(), sizeof(m_stateId.sha));

    // The app profile's psPrefetch (D9MT_PS_PREFETCH): a pixel shader's standalone function is
    // queued right after Phase A, like a vertex shader's, since a PS linked against a compatible
    // VS reuses the standalone library. Off, it is made once a draw (or the state cache's
    // prewarm) asks for it. psIrPrefetch off, with it, defers Phase A to that moment too: the
    // shader's creator doesn't submit this task, and the first function task runs it (C5).
    const AppProfile& app = pDevice->appProfile();
    m_phaseAAtCreate = Stage == MtlShaderStage::Vertex || app.psPrefetch || app.psIrPrefetch;

    if (Stage == MtlShaderStage::Vertex || app.psPrefetch) {
      Rc<MtlShaderFunction> fn = CreateFunction(nullptr, false);
      m_functions.emplace(FunctionKey { nullptr, false }, fn);
      m_prefetch = fn->task;
    }
  }


  Rc<MtlShaderFunction> D3D9ShaderProgram::GetFunction(const D3D9ShaderProgram* pPrev, bool Flat) {
    Rc<MtlShaderFunction> fn;

    // Only pixel shaders have a flat variant.
    Flat &= m_stage == MtlShaderStage::Fragment;

    { std::lock_guard lock(m_mutex);
      auto& slot = m_functions[FunctionKey { pPrev, Flat }];

      if (slot != nullptr)
        return slot;

      slot = fn = CreateFunction(pPrev, Flat);
    }

    m_device->submitCompile(fn->task, true);
    return fn;
  }


  Rc<MtlShaderFunction> D3D9ShaderProgram::prewarmFunction(MtlStateCacheShader* pPrev) {
    // The state cache only links against D3D9 vertex shader programs.
    const D3D9ShaderProgram* prev = static_cast<D3D9ShaderProgram*>(pPrev);

    std::lock_guard lock(m_mutex);
    auto& slot = m_functions[FunctionKey { prev, false }];

    if (slot == nullptr)
      slot = CreateFunction(prev, false);

    return slot;
  }


  Rc<MtlShaderFunction> D3D9ShaderProgram::CreateFunction(const D3D9ShaderProgram* pPrev, bool Flat) {
    Rc<MtlShaderFunction> fn = new MtlShaderFunction();
    fn->stage   = m_stage;
    fn->flat    = Flat;
    fn->writesDepth = m_stage == MtlShaderStage::Fragment && m_analysis.WritesDepth();
    fn->task    = new D3D9ShaderFunctionTask(this, pPrev, fn.ptr());
    fn->stateId = m_stateId;
    fn->stateId.linked = pPrev != nullptr ? 1u : 0u;
    return fn;
  }


  Rc<MtlShaderFunction> D3D9ShaderProgram::ClaimIr(const Sha1Hash& Hash, const Rc<MtlShaderFunction>& Fn) {
    std::lock_guard lock(m_mutex);
    return m_byIr.emplace(Hash, Fn).first->second;
  }


  void D3D9ShaderProgram::run() {
    Logger::debug(str::format("Compiling shader ", m_name));

    const uint64_t t0 = compile_stats::g_enabled ? compile_stats::nowNs() : 0u;

    m_backend = createD3D9MetalShader(m_name, m_stage, m_options, m_analysis, m_bytecode.data());

    if (compile_stats::g_enabled)
      compile_stats::g_phaseA.add(compile_stats::nowNs() - t0);

    if (m_backend == nullptr)
      Logger::err(str::format("D3D9 shader: Phase-A build failed for ", m_name));

    m_bytecode = std::vector<uint8_t>();

    // Queue (not run) the standalone compile: it waits on this task.
    if (m_prefetch != nullptr)
      m_device->submitCompile(std::exchange(m_prefetch, nullptr), false);
  }


  D3D9CommonShader::D3D9CommonShader(
          D3D9DeviceEx*             pDevice,
    const D3D9ShaderModuleKey&      ShaderKey,
          D3D9ShaderAnalysis&&      Analysis,
    const D3D9ShaderCreateInfo&     ModuleInfo,
    const void*                     pShaderBytecode)
  : m_analysis(std::move(Analysis)) {
    const MtlShaderStage stage = ShaderKey.stage();

    m_name = str::format(stage == MtlShaderStage::Vertex ? "vs_" : "ps_", ShaderKey.hash());

    // Once per distinct shader: patterns dxbc-spirv's sm3 converter aborted on
    // or miscompiled before patches/dxbc-spirv (issue #8), so logs show
    // whether a game uses them.
    if (unlikely(!m_analysis.GetConverterHazards().empty())) {
      Logger::warn(str::format("D3D9 SM3 hazard: ", m_name, " ",
        stage == MtlShaderStage::Vertex ? "VS" : "PS", " ", m_analysis.GetConverterHazards()));
    }

    // The game may free the bytecode once Create*Shader returns; the
    // program keeps its own copy until Phase A has run.
    m_program = new D3D9ShaderProgram(pDevice->GetDXVKDevice().ptr(),
      m_name, stage, ShaderKey.sha(), ModuleInfo.shaderOptions, m_analysis, pShaderBytecode);

    // Not submitted: Phase A runs at the program's first wait(), which the
    // first function task of a draw or of the prewarm makes.
    if (m_program->PhaseAAtCreate())
      pDevice->GetDXVKDevice()->submitCompile(m_program, false);
  }


  HRESULT D3D9ShaderModuleSet::GetShaderModule(
          D3D9DeviceEx*           pDevice,
    const D3D9ShaderModuleKey&    ShaderKey,
          D3D9ShaderAnalysis&&    ShaderAnalysis,
    const D3D9ShaderCreateInfo&   ModuleInfo,
    const void*                   pShaderBytecode,
          D3D9CommonShader*       pShader) {
    std::lock_guard lock(m_mutex);

    auto entry = m_modules.find(ShaderKey);
    if (entry != m_modules.end()) {
      if (pShader)
        *pShader = entry->second;
      return D3D_OK;
    }

    D3D9CommonShader module(pDevice, ShaderKey, std::move(ShaderAnalysis), ModuleInfo, pShaderBytecode);

    auto result = m_modules.emplace(ShaderKey, std::move(module));
    if (pShader)
      *pShader = result.first->second;

    if (MtlStateCache* stateCache = pDevice->GetDXVKDevice()->stateCache()) {
      if (unlikely(stateCache->storesShaders()))
        result.first->second.StoreBytecode(stateCache, pShaderBytecode);

      result.first->second.AnnounceToStateCache(stateCache);
    }

    return D3D_OK;
  }

}
