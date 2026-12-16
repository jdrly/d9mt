#include "d3d9_shader_compiler.h"

#include "d3d9_caps.h"
#include "d3d9_state.h"
#include "d3d9_constant_copy.h"
#include "d3d9_util.h"

#include "../util/util_math.h"
#include "../util/util_profile.h"
#include "../util/util_small_vector.h"
#include "../util/log/log.h"

#include <sm3/sm3_parser.h>
#include <sm3/sm3_converter.h>
#include <sm3/sm3_types.h>

#include <ir/ir.h>
#include <ir/ir_builder.h>
#include <ir/ir_legalize.h>
#include <ir/ir_serialize.h>
#include <ir/passes/ir_pass_lower_io.h>

#include "d9mtair.h"

#include <array>
#include <limits>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <sstream>
#include <unordered_map>

extern "C" uint32_t D9MTAirCompile(struct d9mt_air_compile_params* params);
extern "C" void     D9MTAirFree   (struct d9mt_air_free_params*    params);

namespace dxvk {

  bool D3D9DepthBiasVsEnabled() {
    static const bool s_on = [] {
      const bool on = env::getEnvVar("D9MT_DEPTH_BIAS_VS") == "1";
      Logger::info(on
        ? "D9MT: depth bias: the constant term in the vertex shader on float depth formats (D9MT_DEPTH_BIAS_VS=1)"
        : "D9MT: depth bias: the constant term in hardware (default; D9MT_DEPTH_BIAS_VS=1 moves it into the vertex shader)");
      return on;
    } ();
    return s_on;
  }

  class D3D9ShaderLowerLegacyInputPass {

  public:

    D3D9ShaderLowerLegacyInputPass(
            dxbc_spv::ir::Builder&  builder,
      const D3D9ShaderOptions&      options,
      const D3D9ShaderAnalysis&     analysis)
    : m_builder(builder), m_options(options), m_analysis(analysis) { }

    void run() {
      using namespace dxbc_spv;

      std::tie(m_entryPoint, m_shaderStage) = findEntryPoint();
      dxbc_spv_assert(m_entryPoint);

      setupSharedPushData();

      if (m_shaderStage == ir::ShaderStage::eVertex)
        setupVsPushData();

      setupStaticCbv();
      setupDynamicCbv();

      dxvk::small_vector<ir::SsaDef, 32u> inputs;

      for (auto iter = m_builder.getDeclarations().first;
                iter != m_builder.getDeclarations().second; iter++) {
        if (iter->getOpCode() == ir::OpCode::eDclInputBuiltIn)
          inputs.push_back(iter->getDef());
      }

      for (auto input : inputs) {
        const auto& inputOp = m_builder.getOp(input);

        auto builtIn = ir::BuiltIn(inputOp.getOperand(inputOp.getFirstLiteralOperandIndex()));

        switch (builtIn) {
          case ir::BuiltIn::eLegacyConstFloat:
          case ir::BuiltIn::eLegacyConstInt:
            lowerLegacyConstInput(inputOp, builtIn);
            break;

          case ir::BuiltIn::eLegacyConstBool:
            lowerLegacyConstBoolInput(inputOp);
            break;

          case ir::BuiltIn::eLegacyAlphaTest:
          case ir::BuiltIn::eLegacyFog:
          case ir::BuiltIn::eLegacyClipPlanes:
          case ir::BuiltIn::eLegacyPointArgs:
          case ir::BuiltIn::eLegacySamplerState:
          case ir::BuiltIn::eLegacyTextureStage:
            lowerLegacyRenderStateInput(inputOp, builtIn);
            break;

          default:
            break;
        }
      }

      if (m_shaderStage == ir::ShaderStage::eVertex && m_depthBiasRequested)
        m_depthBiasHook = emitDepthBias();
    }

    /// D9MT_DEPTH_BIAS_VS=1 only: run() applies the depth-bias rewrite to
    /// this VS. Not requested (the default): run() leaves the IR exactly as
    /// it is without the feature, and depthBiasHook() stays false.
    void requestDepthBias() {
      m_depthBiasRequested = true;
    }

    /// The VS: whether phase A biased this shader's position (DESIGN: the
    /// "hook"). false = the shader's IR is unchanged; the backend keeps the
    /// hardware constant for it (fail-closed).
    bool depthBiasHook() const {
      return m_depthBiasHook;
    }

    /// The VS: why emitDepthBias left the shader alone, for the log.
    const std::string& depthBiasProblem() const {
      return m_depthBiasProblem;
    }

    /// Tests (D9MT_DEPTH_BIAS_TEST_UNHOOK): leave this VS unhooked.
    void disableDepthBias() {
      m_depthBiasEnabled = false;
    }

  private:

    bool                      m_depthBiasRequested = false;
    bool                      m_depthBiasEnabled = true;
    bool                      m_depthBiasHook = false;
    std::string               m_depthBiasProblem;

    /// The constant depth bias in the vertex shader (#163; docs/configuration.md,
    /// D9MT_DEPTH_BIAS_VS). D3D9's D3DRS_DEPTHBIAS is
    /// absolute, in depth-buffer units; Metal's constant bias on Depth32Float
    /// (which backs D24) scales with z's exponent, so it shrinks below 0.5.
    /// With k = DEPTHBIAS / the viewport's depth range from the VS depth-bias
    /// push block (0 = off, the default):
    ///
    ///   z'  = (k != 0 && inDomain) ? z + k*w : z
    ///   d6  = (k != 0 && finite)   ? z               : 0   (near:  z >= 0)
    ///   d7  = (k != 0 && finite)   ? 0.5*w - 0.5*z   : 0   (far:   w - z >= 0)
    ///
    /// from the original z and w; inDomain = |z| <= 2^126 && 2^-100 <= |w| <=
    /// 2^126 (z + k*w can't overflow for |k| <= 2^-6), finite = both finite.
    /// d6/d7 are the original near/far planes, so with the device's depth
    /// clip mode at clamp (while k != 0) coverage stays the original frustum
    /// and the bias clips nothing. The biased depth isn't clamped to the
    /// viewport's range (docs/configuration.md). The half scale is the same
    /// at every vertex (the plane and its interpolation are unchanged) and
    /// can't overflow for finite inputs. With k = 0 the stored z is the
    /// original and d6 = d7 = 0 (never clips): a hooked shader's unbiased
    /// draws are unchanged. Only run with D9MT_DEPTH_BIAS_VS=1
    /// (requestDepthBias).
    ///
    /// It runs in phase A before legalizeIr, so it sees the converter's
    /// pre-SSA IR. The position stores are dxbc-spirv's IoMap::flushOutputs:
    /// one OutputStore per component of a TmpLoad of that component's scalar
    /// temporary, z before w, at the top level of main after all of main's
    /// code. The z store moves after the w store; d6/d7 follow it, on main's
    /// only exit. The clip-distance output grows from f32[6] (the D3D9 user
    /// planes d0..d5, which read the unbiased temps) to f32[8] in the IR only.
    /// Any other shape: nothing is changed, false (unhooked).
    bool emitDepthBias() {
      using namespace dxbc_spv;

      auto fail = [this] (std::string what) {
        m_depthBiasProblem = std::move(what);
        return false;
      };

      if (!m_depthBiasEnabled)
        return fail("left unhooked by D9MT_DEPTH_BIAS_TEST_UNHOOK");

      ir::SsaDef posDecl = {};
      ir::SsaDef clipDecl = {};

      for (auto iter = m_builder.getDeclarations().first;
                iter != m_builder.getDeclarations().second; iter++) {
        if (iter->getOpCode() != ir::OpCode::eDclOutputBuiltIn)
          continue;

        auto builtIn = ir::BuiltIn(iter->getOperand(iter->getFirstLiteralOperandIndex()));

        if (builtIn == ir::BuiltIn::ePosition)
          posDecl = iter->getDef();
        else if (builtIn == ir::BuiltIn::eClipDistance)
          clipDecl = iter->getDef();
      }

      if (!posDecl)
        return fail("no position output");

      if (!clipDecl)
        return fail("no clip-distance output");

      const auto& clipType = m_builder.getOp(clipDecl).getType();

      if (!clipType.isArrayType() || clipType.getArrayDimensions() != 1u
       || clipType.getArraySize(0u) != 6u
       || clipType.getBaseType(0u).getBaseType() != ir::ScalarType::eF32
       || clipType.getBaseType(0u).getVectorSize() != 1u)
        return fail("the clip-distance output isn't f32[6]");

      // The position stores
      ir::SsaDef zStore = {};
      ir::SsaDef wStore = {};
      uint32_t zCount = 0u, wCount = 0u, otherCount = 0u;

      for (auto iter = m_builder.getCode().first;
                iter != m_builder.getCode().second; iter++) {
        if (iter->getOpCode() != ir::OpCode::eOutputStore
         || ir::SsaDef(iter->getOperand(0u)) != posDecl)
          continue;

        const auto& addressOp = m_builder.getOpForOperand(*iter, 1u);

        if (!addressOp || !addressOp.isConstant() || !addressOp.getType().isScalarType()) {
          otherCount++;
          continue;
        }

        switch (uint32_t(addressOp.getOperand(0u))) {
          case 2u: zStore = iter->getDef(); zCount++; break;
          case 3u: wStore = iter->getDef(); wCount++; break;
          default: break;
        }
      }

      if (zCount != 1u || wCount != 1u || otherCount) {
        return fail(str::format("not one z and one w position store (z ", zCount,
          ", w ", wCount, ", other ", otherCount, ")"));
      }

      // This runs before legalizeIr: control flow is still scoped
      // (ScopedIf/Loop/Switch; Label/Branch come from ConvertControlFlowPass)
      // and an SM3 `ret` moves the converter's code into main_wrapped, so the
      // entry function normally has no Return. Required: both stores in main
      // at scope depth 0, z before w, no control flow from the z store to
      // main's end, and at most one return, after the w store. The stores
      // added after the w store then run on main's only exit.
      auto mainFn = ir::SsaDef(m_builder.getOp(m_entryPoint).getOperand(0u));

      if (!mainFn || m_builder.getOp(mainFn).getOpCode() != ir::OpCode::eFunction)
        return fail("no main function");

      enum class Seen { None, Z, W };
      Seen seen = Seen::None;
      uint32_t returns = 0u;
      uint32_t depth = 0u;

      for (auto def = m_builder.getNext(mainFn); ; def = m_builder.getNext(def)) {
        if (!def)
          return fail("main has no end");

        const auto& op = m_builder.getOp(def);

        if (op.getOpCode() == ir::OpCode::eFunctionEnd)
          break;

        if (def == zStore || def == wStore) {
          if (depth)
            return fail("a position store is inside a scoped construct");

          if (def == wStore && seen != Seen::Z)
            return fail("the w store doesn't follow the z store in main");

          seen = def == zStore ? Seen::Z : Seen::W;
          continue;
        }

        switch (op.getOpCode()) {
          case ir::OpCode::eScopedIf:
          case ir::OpCode::eScopedLoop:
          case ir::OpCode::eScopedSwitch:
            if (seen != Seen::None)
              return fail("control flow after the position stores");
            depth++;
            break;

          case ir::OpCode::eScopedEndIf:
          case ir::OpCode::eScopedEndLoop:
          case ir::OpCode::eScopedEndSwitch:
            if (seen != Seen::None || !depth)
              return fail("control flow after the position stores");
            depth--;
            break;

          case ir::OpCode::eScopedElse:
          case ir::OpCode::eScopedLoopBreak:
          case ir::OpCode::eScopedLoopContinue:
          case ir::OpCode::eScopedSwitchCase:
          case ir::OpCode::eScopedSwitchDefault:
          case ir::OpCode::eScopedSwitchBreak:
          case ir::OpCode::eLabel:
          case ir::OpCode::eBranch:
          case ir::OpCode::eBranchConditional:
          case ir::OpCode::eSwitch:
          case ir::OpCode::eUnreachable:
            if (seen != Seen::None)
              return fail("control flow after the position stores");
            break;

          case ir::OpCode::eReturn:
            if (seen != Seen::W || depth)
              return fail("main returns before the position stores");
            returns++;
            break;

          case ir::OpCode::eFunction:
            return fail("main has no end");

          default:
            break;
        }
      }

      if (seen != Seen::W || returns > 1u)
        return fail("the position stores aren't on main's only exit");

      // The stored values. Before SSA construction, flushOutputs stores
      // TmpLoad(<the output's vector type>, <scalar f32 DclTmp>) per component
      // (dxbc-spirv sm3_io_map.cpp flushOutputs): the load carries the
      // vector type of the whole output although its temporary is scalar.
      // SsaConstructionPass later replaces each load with the temporary's
      // reaching scalar definition (rewriteDef), so the load's own type never
      // reaches the final IR. The new arithmetic needs a scalar f32 operand
      // now: such a load is accepted and retyped to f32 below (only after
      // every check passed). A value that is already scalar f32 (an SSA
      // form) is used as it is. Anything else: unhooked.
      auto zValue = ir::SsaDef(m_builder.getOp(zStore).getOperand(2u));
      auto wValue = ir::SsaDef(m_builder.getOp(wStore).getOperand(2u));

      auto isScalarF32 = [] (const ir::Type& type) {
        return type.isScalarType() && type.getBaseType(0u).getBaseType() == ir::ScalarType::eF32;
      };

      // 1: scalar f32 already; 2: a pre-SSA load of a scalar f32 temporary
      // that needs its type normalised; 0: not in the expected form.
      auto classifyValue = [&] (ir::SsaDef value) -> uint32_t {
        const auto& op = m_builder.getOp(value);

        if (isScalarF32(op.getType()))
          return 1u;

        if (op.getOpCode() != ir::OpCode::eTmpLoad)
          return 0u;

        const auto& type = op.getType();

        if (!type.isBasicType() || type.getBaseType(0u).getBaseType() != ir::ScalarType::eF32)
          return 0u;

        const auto& tmp = m_builder.getOpForOperand(op, 0u);

        if (!tmp || tmp.getOpCode() != ir::OpCode::eDclTmp || !isScalarF32(tmp.getType()))
          return 0u;

        return 2u;
      };

      uint32_t zForm = classifyValue(zValue);
      uint32_t wForm = classifyValue(wValue);

      if (!zForm || !wForm)
        return fail("the z or w value isn't a 32-bit float (or a load of a scalar f32 temporary)");

      // Everything checked: rewrite.
      constexpr auto f32 = ir::ScalarType::eF32;
      constexpr auto b1  = ir::ScalarType::eBool;

      if (zForm == 2u)
        m_builder.rewriteOp(zValue, ir::Op(m_builder.getOp(zValue)).setType(f32));

      if (wForm == 2u)
        m_builder.rewriteOp(wValue, ir::Op(m_builder.getOp(wValue)).setType(f32));

      auto pushType = ir::Type().addStructMember(f32);

      auto pushData = m_builder.add(ir::Op::DclPushData(pushType, m_entryPoint,
        D3D9VsDepthBiasPushData::Offset, getPushDataStage(D3D9VsDepthBiasPushData::Stages)));
      m_builder.add(ir::Op::DebugName(pushData, "vsDepthBias"));
      m_builder.add(ir::Op::DebugMemberName(pushData, 0u, "depthBias"));

      auto zero = m_builder.makeConstant(0.0f);
      auto half = m_builder.makeConstant(0.5f);

      ir::SsaDef cursor = wStore;

      auto emit = [&] (ir::Op op) {
        cursor = m_builder.addAfter(cursor, std::move(op));
        return cursor;
      };

      auto k        = emit(ir::Op::PushDataLoad(f32, pushData, m_builder.makeConstant(0u)));
      auto kOn      = emit(ir::Op::FNe(b1, k, zero));
      auto absZ     = emit(ir::Op::FAbs(f32, zValue));
      auto absW     = emit(ir::Op::FAbs(f32, wValue));

      auto zInDom   = emit(ir::Op::FLe(b1, absZ, m_builder.makeConstant(0x1p126f)));
      auto wInDomHi = emit(ir::Op::FLe(b1, absW, m_builder.makeConstant(0x1p126f)));
      auto wInDomLo = emit(ir::Op::FGe(b1, absW, m_builder.makeConstant(0x1p-100f)));
      auto inDomain = emit(ir::Op::BAnd(b1, zInDom, emit(ir::Op::BAnd(b1, wInDomHi, wInDomLo))));
      auto biasOn   = emit(ir::Op::BAnd(b1, kOn, inDomain));

      auto kw       = emit(ir::Op::FMul(f32, k, wValue).setFlags(ir::OpFlag::ePrecise));
      auto biased   = emit(ir::Op::FAdd(f32, zValue, kw).setFlags(ir::OpFlag::ePrecise));
      auto zOut     = emit(ir::Op::Select(f32, biasOn, biased, zValue));
      emit(ir::Op::OutputStore(posDecl, m_builder.makeConstant(2u), zOut));

      auto zFinite  = emit(ir::Op::FLe(b1, absZ, m_builder.makeConstant(std::numeric_limits<float>::max())));
      auto wFinite  = emit(ir::Op::FLe(b1, absW, m_builder.makeConstant(std::numeric_limits<float>::max())));
      auto clipOn   = emit(ir::Op::BAnd(b1, kOn, emit(ir::Op::BAnd(b1, zFinite, wFinite))));

      auto halfW    = emit(ir::Op::FMul(f32, wValue, half).setFlags(ir::OpFlag::ePrecise));
      auto halfZ    = emit(ir::Op::FMul(f32, zValue, half).setFlags(ir::OpFlag::ePrecise));
      auto farDist  = emit(ir::Op::FSub(f32, halfW, halfZ).setFlags(ir::OpFlag::ePrecise));
      auto d6       = emit(ir::Op::Select(f32, clipOn, zValue, zero));
      auto d7       = emit(ir::Op::Select(f32, clipOn, farDist, zero));
      emit(ir::Op::OutputStore(clipDecl, m_builder.makeConstant(6u), d6));
      emit(ir::Op::OutputStore(clipDecl, m_builder.makeConstant(7u), d7));

      m_builder.remove(zStore);

      m_builder.rewriteOp(clipDecl, ir::Op(m_builder.getOp(clipDecl))
        .setType(ir::Type(f32).addArrayDimension(8u)));
      return true;
    }

    struct SpecFunction {
      uint8_t specId   = 0u;
      uint8_t bitIndex = 0u;
      uint8_t bitCount = 0u;
      bool    isIndexed = false;
      dxbc_spv::ir::ScalarType type = {};
      dxbc_spv::ir::SsaDef function = {};

      bool matchesKey(const SpecFunction& other) const {
        return specId == other.specId
            && bitIndex == other.bitIndex
            && bitCount == other.bitCount
            && isIndexed == other.isIndexed
            && type == other.type;
      }
    };

    dxbc_spv::ir::Builder&    m_builder;
    D3D9ShaderOptions         m_options;
    const D3D9ShaderAnalysis& m_analysis;

    dxbc_spv::ir::ShaderStage m_shaderStage = {};
    dxbc_spv::ir::SsaDef      m_entryPoint = {};
    dxbc_spv::ir::SsaDef      m_clipPlaneCbv = {};
    dxbc_spv::ir::SsaDef      m_textureStageCbv = {};

    dxbc_spv::ir::SsaDef      m_mergedCbv = {};

    dxbc_spv::ir::SsaDef      m_staticCbv = {};
    dxbc_spv::ir::SsaDef      m_dynamicCbv = {};

    uint32_t                  m_firstConstInt  = 0u;
    uint32_t                  m_firstConstBool = 0u;

    dxbc_spv::ir::SsaDef      m_sharedPushData = {};
    dxbc_spv::ir::SsaDef      m_vsPushData = {};

    dxbc_spv::ir::SsaDef      m_specCbv = {};
    small_vector<SpecFunction, 32u>                       m_specFunctions;

    std::pair<dxbc_spv::ir::SsaDef, dxbc_spv::ir::ShaderStage> findEntryPoint() {
      using namespace dxbc_spv;

      auto [a, b] = m_builder.getDeclarations();

      for (auto iter = a; iter != b; iter++) {
        if (iter->getOpCode() == ir::OpCode::eEntryPoint)
          return std::make_pair(iter->getDef(), ir::ShaderStage(iter->getOperand(iter->getFirstLiteralOperandIndex())));
      }

      return {};
    }

    dxbc_spv::ir::SsaDef findDeclarationForBuiltIn(dxbc_spv::ir::BuiltIn builtIn) {
      using namespace dxbc_spv;

      for (auto iter = m_builder.getDeclarations().first;
                iter != m_builder.getDeclarations().second; iter++) {
        if (iter->getOpCode() == ir::OpCode::eDclInputBuiltIn
         && builtIn == ir::BuiltIn(iter->getOperand(iter->getFirstLiteralOperandIndex())))
          return iter->getDef();
      }

      return ir::SsaDef();
    }

    void emitStaticConstantRanges(
            dxbc_spv::ir::BuiltIn     builtIn,
            dxbc_spv::ir::SsaDef      cbv,
            dxbc_spv::ir::Type&       cbvType,
      const D3D9ConstantBufferLayout& layout) {
      using namespace dxbc_spv;

      auto decl = m_builder.getOp(findDeclarationForBuiltIn(builtIn));

      if (!decl)
        return;

      auto type = decl.getType().getBaseType(0u);

      for (uint32_t i = 0u; i < layout.getRangeCount(); i++) {
        const auto& range = layout.getRange(i);

        for (uint32_t n = 0u; n < range.count; n++) {
          uint32_t memberIndex = cbvType.getStructMemberCount();
          cbvType.addStructMember(type);

          const auto& debugName = m_builder.getOp(getDebugName(decl, range.srcIndex + n));

          std::stringstream name;

          switch (builtIn) {
            case ir::BuiltIn::eLegacyConstBool: name << "b"; break;
            case ir::BuiltIn::eLegacyConstInt: name << "i"; break;
            default: name << "c";
          }

          name << range.srcIndex + n;

          if (debugName)
            name << "_" << debugName.getLiteralString(2u);

          m_builder.add(ir::Op::DebugMemberName(cbv, memberIndex, name.str().c_str()));
        }
      }
    }

    void fixupStaticCbvDebugName() {
      using namespace dxbc_spv;

      const auto& op = m_builder.getOp(m_staticCbv);

      if (op.getType().getStructMemberCount() != 1u)
        return;

      ir::Op debugName = {};

      small_vector<ir::SsaDef, 4u> uses;
      m_builder.getUses(op.getDef(), uses);

      for (auto use : uses) {
        const auto& useOp = m_builder.getOp(use);

        switch (useOp.getOpCode()) {
          case ir::OpCode::eDebugName:
            m_builder.remove(use);
            break;

          case ir::OpCode::eDebugMemberName: {
            if (!uint32_t(useOp.getOperand(1u)))
              debugName = useOp;

            m_builder.remove(use);
          } break;

          default:
            break;
        }
      }

      if (debugName) {
        auto name = debugName.getLiteralString(2u);
        m_builder.add(ir::Op::DebugName(m_staticCbv, name.c_str()));
      }
    }

    void setupSharedPushData() {
      using namespace dxbc_spv;

      auto type = ir::Type()
        .addStructMember(ir::ScalarType::eU8, 3u)
        .addStructMember(ir::ScalarType::eU8)
        .addStructMember(ir::ScalarType::eF32)
        .addStructMember(ir::ScalarType::eF32)
        .addStructMember(ir::ScalarType::eF32);

      m_sharedPushData = m_builder.add(ir::Op::DclPushData(type, m_entryPoint,
        D3D9SharedPushData::Offset, getPushDataStage(D3D9SharedPushData::Stages)));

      m_builder.add(ir::Op::DebugName(m_sharedPushData, "global"));
      m_builder.add(ir::Op::DebugMemberName(m_sharedPushData, 0u, "fogColor"));
      m_builder.add(ir::Op::DebugMemberName(m_sharedPushData, 1u, "alphaRef"));
      m_builder.add(ir::Op::DebugMemberName(m_sharedPushData, 2u, "fogDistanceScale"));
      m_builder.add(ir::Op::DebugMemberName(m_sharedPushData, 3u, "fogDistanceEnd"));
      m_builder.add(ir::Op::DebugMemberName(m_sharedPushData, 4u, "fogDensity"));
    }

    void setupVsPushData() {
      using namespace dxbc_spv;

      auto type = ir::Type()
        .addStructMember(ir::ScalarType::eU16)
        .addStructMember(ir::ScalarType::eU16)
        .addStructMember(ir::ScalarType::eU16)
        .addStructMember(ir::ScalarType::eU16);

      m_vsPushData = m_builder.add(ir::Op::DclPushData(type, m_entryPoint,
        D3D9VsPushData::Offset, getPushDataStage(D3D9VsPushData::Stages)));

      m_builder.add(ir::Op::DebugName(m_vsPushData, "vs"));
      m_builder.add(ir::Op::DebugMemberName(m_vsPushData, 0u, "cFSize"));
      m_builder.add(ir::Op::DebugMemberName(m_vsPushData, 1u, "pointSize"));
      m_builder.add(ir::Op::DebugMemberName(m_vsPushData, 2u, "pointSizeMin"));
      m_builder.add(ir::Op::DebugMemberName(m_vsPushData, 3u, "pointSizeMax"));
    }

    void setupStaticCbv() {
      using namespace dxbc_spv;

      const auto& layoutB = m_analysis.GetConstantLayout()->getLayout(D3D9ConstantType::Bool);
      const auto& layoutI = m_analysis.GetConstantLayout()->getLayout(D3D9ConstantType::Int);
      const auto& layoutF = m_analysis.GetConstantLayout()->getLayout(D3D9ConstantType::Float);

      auto constantCountF = 0u;
      auto constantCountI = layoutI.computeConstantCount(0u);
      auto constantCountB = layoutB.computeConstantCount(0u);

      if (!layoutF.isDynamicallyIndexed())
        constantCountF = layoutF.computeConstantCount(0u);

      uint32_t totalCount = constantCountF + constantCountI + constantCountB;

      if (!totalCount)
        return;

      uint32_t regIndex = m_shaderStage == ir::ShaderStage::eVertex
        ? D3D9ShaderResourceMapping::CbvIndex::VSStaticConstants
        : D3D9ShaderResourceMapping::CbvIndex::PSStaticConstants;

      m_firstConstInt = constantCountF;
      m_firstConstBool = constantCountF + constantCountI;

      if (totalCount <= ir::Type::MaxStructMembers && !constantCountB) {
        auto cbvType = ir::Type();

        m_staticCbv = m_builder.add(ir::Op::DclCbv(cbvType, m_entryPoint,
          0u, regIndex, 1u).setFlags(ir::OpFlag::eInBounds));

        if (!layoutF.isDynamicallyIndexed())
          emitStaticConstantRanges(ir::BuiltIn::eLegacyConstFloat, m_staticCbv, cbvType, layoutF);

        emitStaticConstantRanges(ir::BuiltIn::eLegacyConstInt, m_staticCbv, cbvType, layoutI);
        emitStaticConstantRanges(ir::BuiltIn::eLegacyConstBool, m_staticCbv, cbvType, layoutB);

        m_builder.rewriteOp(m_staticCbv, ir::Op(m_builder.getOp(m_staticCbv)).setType(std::move(cbvType)));
        m_builder.add(ir::Op::DebugName(m_staticCbv, "c"));

        fixupStaticCbvDebugName();
      } else {
        uint32_t boolCount = layoutB.computeConstantCount(0u);
        uint32_t vec4Count = layoutI.computeConstantCount(0u) + align(boolCount, 4u) / 4u;

        if (!layoutF.isDynamicallyIndexed())
          vec4Count += layoutF.computeConstantCount(0u);

        auto cbvType = ir::Type(ir::ScalarType::eU32, 4u).addArrayDimension(vec4Count);

        m_staticCbv = m_builder.add(ir::Op::DclCbv(cbvType, m_entryPoint,
          0u, regIndex, 1u).setFlags(ir::OpFlag::eInBounds));
        m_builder.add(ir::Op::DebugName(m_staticCbv, "c"));
      }
    }

    void setupDynamicCbv() {
      using namespace dxbc_spv;

      const auto& layout = m_analysis.GetConstantLayout()->getLayout(D3D9ConstantType::Float);

      if (!layout.isDynamicallyIndexed())
        return;

      auto cbvSize = layout.computeConstantCount(-1u) + 1u;
      auto cbvType = ir::Type(ir::ScalarType::eF32, 4u).addArrayDimension(cbvSize);

      m_dynamicCbv = m_builder.add(ir::Op::DclCbv(cbvType, m_entryPoint, 0u,
        D3D9ShaderResourceMapping::CbvIndex::VSDynamicConstants, 1u).setFlags(ir::OpFlag::eInBounds));
      m_builder.add(ir::Op::DebugName(m_dynamicCbv, "cF"));
    }

    void lowerLegacyConstInput(const dxbc_spv::ir::Op& decl, dxbc_spv::ir::BuiltIn builtIn) {
      using namespace dxbc_spv;

      bool isFloat = builtIn == ir::BuiltIn::eLegacyConstFloat;

      const auto& layout = m_analysis.GetConstantLayout()->getLayout(
        isFloat ? D3D9ConstantType::Float : D3D9ConstantType::Int);

      dxvk::small_vector<ir::SsaDef, 256u> uses;
      m_builder.getUses(decl.getDef(), uses);

      for (auto use : uses) {
        const auto& useOp = m_builder.getOp(use);

        if (useOp.getOpCode() == ir::OpCode::eInputLoad) {
          const auto& addressOp = m_builder.getOpForOperand(useOp, 1u);

          if (layout.isDynamicallyIndexed()) {
            dxbc_spv_assert(isFloat);
            dxbc_spv_assert(m_dynamicCbv);

            auto cbvDescriptor = m_builder.addBefore(use, ir::Op::DescriptorLoad(
              ir::ScalarType::eCbv, m_dynamicCbv, m_builder.makeConstant(0u)));

            auto addressDef = addressOp.getDef();

            if (!addressOp.isConstant()) {
              auto cursor = m_builder.setCursor(m_builder.getPrev(use));

              auto count = m_builder.add(ir::Op::PushDataLoad(ir::ScalarType::eU16,
                m_vsPushData, m_builder.makeConstant(0u)));
              count = m_builder.add(ir::Op::ConvertItoI(ir::ScalarType::eU32, count));

              auto index = ir::extractFromVector(m_builder, addressDef, 0u);
              index = m_builder.add(ir::Op::UMin(ir::ScalarType::eU32, index, count));
              addressDef = ir::insertIntoVector(m_builder, addressDef, 0u, index);

              m_builder.setCursor(cursor);
            }

            m_builder.rewriteOp(use, ir::Op::BufferLoad(useOp.getType(), cbvDescriptor,
              addressDef, useOp.getType().byteSize()).setFlags(ir::OpFlag::eInBounds));
          } else {
            dxbc_spv_assert(addressOp.isConstant());
            dxbc_spv_assert(m_staticCbv);

            auto cbvDescriptor = m_builder.addBefore(use, ir::Op::DescriptorLoad(
              ir::ScalarType::eCbv, m_staticCbv, m_builder.makeConstant(0u)));

            auto srcIndex = uint32_t(addressOp.getOperand(0u));
            auto dstIndex = layout.findConstant(srcIndex);

            dxbc_spv_assert(dstIndex);

            auto cbvType = m_builder.getOp(m_staticCbv).getType();

            auto memberIndex = dstIndex.value_or(0u) + (isFloat ? 0u : m_firstConstInt);
            auto memberType = cbvType.getBaseType(cbvType.isStructType() ? memberIndex : 0u);

            if (addressOp.getOperandCount() > 1u)
              memberType = memberType.getBaseType();

            auto newAddress = m_builder.add(ir::Op(addressOp).setOperand(0u, memberIndex));

            auto bufferLoad = m_builder.addBefore(use, ir::Op::BufferLoad(memberType,
              cbvDescriptor, newAddress, useOp.getType().byteSize()).setFlags(ir::OpFlag::eInBounds));
            m_builder.rewriteOp(use, ir::Op::ConsumeAs(useOp.getType(), bufferLoad));
          }
        }
      }
    }

    void lowerLegacyConstBoolInput(const dxbc_spv::ir::Op& decl) {
      using namespace dxbc_spv;

      const auto& layout = m_analysis.GetConstantLayout()->getLayout(D3D9ConstantType::Bool);

      ir::SsaDef loadFn = {};

      if (!layout.computeConstantCount(0u)) {
        uint32_t offset = m_shaderStage == ir::ShaderStage::eVertex
          ? offsetof(D3D9SpecData, vsBoolConstants)
          : offsetof(D3D9SpecData, psBoolConstants);

        SpecFunction fn = {};
        fn.specId = offset / 4u;
        fn.bitIndex = (offset % 4u) * 8u;
        fn.bitCount = 1u;
        fn.isIndexed = true;
        fn.type = ir::ScalarType::eBool;

        loadFn = getSpecConstantFunction(fn, "loadBoolConstant");
      } else {
        dxbc_spv_assert(m_staticCbv);
        auto ref = m_builder.getCode().first->getDef();

        auto loadArg = m_builder.add(ir::Op::DclParam(ir::ScalarType::eU32));
        m_builder.add(ir::Op::DebugName(loadArg, "index"));

        loadFn = m_builder.addBefore(ref, ir::Op::Function(ir::ScalarType::eBool).addParam(loadArg));
        m_builder.add(ir::Op::DebugName(loadFn, "loadBoolConstant"));

        auto cursor = m_builder.setCursor(loadFn);

        auto constIndex = m_builder.add(ir::Op::ParamLoad(ir::ScalarType::eU32, loadFn, loadArg));

        auto cbvType = m_builder.getOp(m_staticCbv).getType().getBaseType(0u);
        auto cbvDescriptor = m_builder.add(ir::Op::DescriptorLoad(ir::ScalarType::eCbv, m_staticCbv, m_builder.makeConstant(0u)));

        auto vectorIndex = m_builder.add(ir::Op::UShr(ir::ScalarType::eU32, constIndex, m_builder.makeConstant(7u)));
        vectorIndex = m_builder.add(ir::Op::IAdd(ir::ScalarType::eU32, vectorIndex, m_builder.makeConstant(m_firstConstBool)));

        auto vectorLoad = m_builder.add(ir::Op::BufferLoad(cbvType,
          cbvDescriptor, vectorIndex, 16u).setFlags(ir::OpFlag::eInBounds));
        vectorLoad = m_builder.add(ir::Op::ConsumeAs(ir::BasicType(ir::ScalarType::eU32, 4u), vectorLoad));

        auto dwordIndex = m_builder.add(ir::Op::UBitExtract(ir::ScalarType::eU32,
          constIndex, m_builder.makeConstant(5u), m_builder.makeConstant(2u)));

        auto dword = m_builder.add(ir::Op::CompositeExtract(ir::ScalarType::eU32, vectorLoad, m_builder.makeConstant(0u)));

        for (uint32_t i = 1u; i < 4u; i++) {
          dword = m_builder.add(ir::Op::Select(ir::ScalarType::eU32,
            m_builder.add(ir::Op::IEq(ir::ScalarType::eBool, dwordIndex, m_builder.makeConstant(i))),
            m_builder.add(ir::Op::CompositeExtract(ir::ScalarType::eU32, vectorLoad, m_builder.makeConstant(i))),
            dword));
        }

        auto bitIndex = m_builder.add(ir::Op::UBitExtract(ir::ScalarType::eU32,
          constIndex, m_builder.makeConstant(0u), m_builder.makeConstant(5u)));

        auto dwordMask = m_builder.add(ir::Op::IShl(ir::ScalarType::eU32, m_builder.makeConstant(1u), bitIndex));

        auto result = m_builder.add(ir::Op::IAnd(ir::ScalarType::eU32, dword, dwordMask));
        result = m_builder.add(ir::Op::INe(ir::ScalarType::eBool, result, m_builder.makeConstant(0u)));

        m_builder.add(ir::Op::Return(ir::ScalarType::eBool, result));
        m_builder.add(ir::Op::FunctionEnd());
        m_builder.setCursor(cursor);
      }

      dxvk::small_vector<ir::SsaDef, 256u> uses;
      m_builder.getUses(decl.getDef(), uses);

      for (auto use : uses) {
        const auto& useOp = m_builder.getOp(use);

        if (useOp.getOpCode() == ir::OpCode::eInputLoad) {
          const auto& addressOp = m_builder.getOpForOperand(useOp, 1u);
          dxbc_spv_assert(addressOp.getType().isScalarType());

          auto address = m_builder.addBefore(use, ir::Op::ConsumeAs(ir::ScalarType::eU32, addressOp.getDef()));
          m_builder.rewriteOp(use, ir::Op::FunctionCall(useOp.getType(), loadFn).addOperand(address));
        }
      }
    }

    void lowerLegacyRenderStateInput(
      const dxbc_spv::ir::Op&           decl,
            dxbc_spv::ir::BuiltIn       builtIn) {
      using namespace dxbc_spv;

      dxvk::small_vector<ir::SsaDef, 256u> uses;
      m_builder.getUses(decl.getDef(), uses);

      for (auto use : uses) {
        const auto& useOp = m_builder.getOp(use);

        switch (useOp.getOpCode()) {
          case ir::OpCode::eInputLoad: {
            const auto& addressOp = m_builder.getOpForOperand(useOp, 1u);
            auto addressType = addressOp.getType().getBaseType(0u);

            ir::SsaDef index = { };
            ir::SsaDef member = addressOp.getDef();

            if (decl.getType().isArrayType()) {
              if (addressOp.getType().isScalarType()) {
                index = addressOp.getDef();
                member = ir::SsaDef();
              } else {
                index = m_builder.addBefore(use, ir::Op::CompositeExtract(
                  addressType.getBaseType(), addressOp.getDef(), m_builder.makeConstant(0u)));

                ir::Op composite(ir::OpCode::eCompositeConstruct,
                  ir::BasicType(addressType.getBaseType(), addressType.getVectorSize() - 1u));

                for (uint32_t i = 1u; i < addressType.getVectorSize(); i++) {
                  composite.addOperand(m_builder.addBefore(use, ir::Op::CompositeExtract(
                    addressType.getBaseType(), addressOp.getDef(), m_builder.makeConstant(i))));
                }

                if (composite.getOperandCount() > 1u)
                  member = m_builder.addBefore(use, std::move(composite));
                else
                  member = ir::SsaDef(composite.getOperand(0u));
              }
            }

            auto result = [this, builtIn, use, index] {
              switch (builtIn) {
                case dxbc_spv::ir::BuiltIn::eLegacyAlphaTest:
                  return loadAlphaTestArgs(use);
                case dxbc_spv::ir::BuiltIn::eLegacyFog:
                  return loadFogArgs(use);
                case dxbc_spv::ir::BuiltIn::eLegacyClipPlanes:
                  return loadClippingArgs(use);
                case dxbc_spv::ir::BuiltIn::eLegacyPointArgs:
                  return loadPointArgs(use);
                case dxbc_spv::ir::BuiltIn::eLegacySamplerState:
                  return loadSamplerStateArgs(use, index);
                case dxbc_spv::ir::BuiltIn::eLegacyTextureStage:
                  return loadTextureStageArgs(use, index);
                default:
                  dxbc_spv_unreachable();
                  return ir::SsaDef();
              }
            } ();

            if (member) {
              result = m_builder.addBefore(use, ir::Op::CompositeExtract(
                useOp.getType(), result, member));
            }

            m_builder.rewriteDef(use, result);
          } break;

          case ir::OpCode::eDebugName:
          case ir::OpCode::eDebugMemberName: {
            m_builder.remove(use);
          } break;

          default:
            dxbc_spv_unreachable();
            break;
        }
      }

    }

    // Spec state is read from the SpecData CBV the device re-uploads on every
    // change: the AIR backend has no function-constant PSO variants, and folding
    // to defaults froze bool constants, alpha test, sampler modes and fog.
    dxbc_spv::ir::SsaDef emitSpecConstant(uint32_t specId) {
      using namespace dxbc_spv;

      static_assert(sizeof(D3D9SpecData) % 16u == 0u);
      auto specCbvType = ir::Type(ir::ScalarType::eU32, 4u)
        .addArrayDimension(sizeof(D3D9SpecData) / 16u);

      if (!m_specCbv) {
        m_specCbv = m_builder.add(ir::Op::DclCbv(specCbvType, m_entryPoint, 0u,
          D3D9ShaderResourceMapping::CbvIndex::SpecData, 1u).setFlags(ir::OpFlag::eInBounds));
        m_builder.add(ir::Op::DebugName(m_specCbv, "spec"));
      }

      auto descriptor = m_builder.add(ir::Op::DescriptorLoad(
        ir::ScalarType::eCbv, m_specCbv, m_builder.makeConstant(0u)));
      auto vector = m_builder.add(ir::Op::BufferLoad(specCbvType.getSubType(0u),
        descriptor, m_builder.makeConstant(specId / 4u), 16u).setFlags(ir::OpFlag::eInBounds));
      return m_builder.add(ir::Op::CompositeExtract(ir::ScalarType::eU32,
        vector, m_builder.makeConstant(specId % 4u)));
    }

    dxbc_spv::ir::SsaDef buildSpecConstantFunction(SpecFunction fn, const char* name) {
      using namespace dxbc_spv;

      auto codeStart = m_builder.getCode().first->getDef();

      auto funcArg = ir::SsaDef();
      auto funcOp = ir::Op::Function(fn.type);

      if (fn.isIndexed) {
        funcArg = m_builder.add(ir::Op::DclParam(ir::ScalarType::eU32));
        m_builder.add(ir::Op::DebugName(funcArg, "index"));
        funcOp.addOperand(funcArg);
      }

      fn.function = m_builder.addBefore(codeStart, std::move(funcOp));

      if (name)
        m_builder.add(ir::Op::DebugName(fn.function, name));

      auto cursor = m_builder.setCursor(fn.function);
      auto result = emitSpecConstant(fn.specId);

      if (fn.bitCount < 32u) {
        auto bitIndexDef = m_builder.makeConstant(uint32_t(fn.bitIndex));
        auto bitCountDef = m_builder.makeConstant(uint32_t(fn.bitCount));

        if (fn.isIndexed) {
          auto indexValue = m_builder.add(ir::Op::ParamLoad(ir::ScalarType::eU32, fn.function, funcArg));
          indexValue = m_builder.add(ir::Op::IMul(ir::ScalarType::eU32, indexValue, bitCountDef));
          bitIndexDef = m_builder.add(ir::Op::IAdd(ir::ScalarType::eU32, bitIndexDef, indexValue));
        }

        result = m_builder.add(ir::Op::UBitExtract(ir::ScalarType::eU32, result, bitIndexDef, bitCountDef));
      }

      if (fn.type == ir::ScalarType::eBool)
        result = m_builder.add(ir::Op::INe(ir::ScalarType::eBool, result, m_builder.makeConstant(0u)));
      else
        result = m_builder.add(ir::Op::ConsumeAs(fn.type, result));

      m_builder.add(ir::Op::Return(fn.type, result));
      m_builder.add(ir::Op::FunctionEnd());
      m_builder.setCursor(cursor);
      return fn.function;
    }

    dxbc_spv::ir::SsaDef getSpecConstantFunction(SpecFunction fn, const char* name) {
      for (auto& e : m_specFunctions) {
        if (e.matchesKey(fn))
          return e.function;
      }

      fn.function = buildSpecConstantFunction(fn, name);
      m_specFunctions.push_back(fn);
      return fn.function;
    }

    dxbc_spv::ir::SsaDef emitSpecConstantLoad(
            uint32_t                    byteOffset,
            uint32_t                    bitIndex,
            uint32_t                    bitCount,
      const char*                       name,
            dxbc_spv::ir::SsaDef        ref,
            dxbc_spv::ir::ScalarType    type,
            dxbc_spv::ir::SsaDef        index) {
      using namespace dxbc_spv;

      SpecFunction fn = {};
      fn.specId = byteOffset / 4u;
      fn.bitIndex = bitIndex + 8u * (byteOffset % 4u);
      fn.bitCount = bitCount;
      fn.isIndexed = bool(index);
      fn.type = type;

      auto result = ir::Op::FunctionCall(type, getSpecConstantFunction(fn, name));

      if (index)
        result.addOperand(index);

      return m_builder.addBefore(ref, std::move(result));
    }

    dxbc_spv::ir::SsaDef loadAlphaTestArgs(dxbc_spv::ir::SsaDef ref) {
      using namespace dxbc_spv;

      ir::Op resultOp = ir::Op(ir::OpCode::eCompositeConstruct, ir::makeLegacyAlphaTestType());

      for (uint32_t i = 0u; i < resultOp.getType().getStructMemberCount(); i++) {
        switch (ir::LegacyAlphaTestLayout(i)) {
          case ir::LegacyAlphaTestLayout::eAlphaCompareOp: {
            resultOp.addOperand(emitSpecConstantLoad(offsetof(D3D9SpecData, alphaTest),
              0u, 3u, "alphaCompareOp", ref, ir::ScalarType::eU32, ir::SsaDef()));
          } break;

          case ir::LegacyAlphaTestLayout::eAlphaPrecision: {
            resultOp.addOperand(emitSpecConstantLoad(offsetof(D3D9SpecData, alphaTest),
              4u, 4u, "alphaPrecisionBits", ref, ir::ScalarType::eU32, ir::SsaDef()));
          } break;

          case ir::LegacyAlphaTestLayout::eAlphaRef: {
            auto alphaRef = m_builder.addBefore(ref, ir::Op::PushDataLoad(
              ir::ScalarType::eU8, m_sharedPushData, m_builder.makeConstant(1u)));
            alphaRef = m_builder.addBefore(ref, ir::Op::ConvertItoI(ir::ScalarType::eU32, alphaRef));
            resultOp.addOperand(alphaRef);
          } break;
        }
      }

      return m_builder.addBefore(ref, std::move(resultOp));
    }

    dxbc_spv::ir::SsaDef loadFogArgs(dxbc_spv::ir::SsaDef ref) {
      using namespace dxbc_spv;

      ir::Op resultOp = ir::Op(ir::OpCode::eCompositeConstruct, ir::makeLegacyFogType());

      for (uint32_t i = 0u; i < resultOp.getType().getStructMemberCount(); i++) {
        switch (ir::LegacyFogLayout(i)) {
          case ir::LegacyFogLayout::eFogEnable: {
            resultOp.addOperand(emitSpecConstantLoad(offsetof(D3D9SpecData, fogEnable),
              0u, 1u, "fogEnable", ref, ir::ScalarType::eBool, ir::SsaDef()));
          } break;

          case ir::LegacyFogLayout::eFogUseZ: {
            resultOp.addOperand(emitSpecConstantLoad(offsetof(D3D9SpecData, fogUseZ),
              0u, 1u, "fogUseZ", ref, ir::ScalarType::eBool, ir::SsaDef()));
          } break;

          case ir::LegacyFogLayout::eFogMode: {
            auto offset = m_shaderStage == ir::ShaderStage::eVertex
              ? offsetof(D3D9SpecData, fogModeVertex)
              : offsetof(D3D9SpecData, fogModePixel);

            resultOp.addOperand(emitSpecConstantLoad(offset,
              0u, 2u, "fogMode", ref, ir::ScalarType::eU32, ir::SsaDef()));
          } break;

          case ir::LegacyFogLayout::eFogColor: {
            auto fogColor = m_builder.addBefore(ref, ir::Op::PushDataLoad(
              ir::BasicType(ir::ScalarType::eU8, 3u), m_sharedPushData, m_builder.makeConstant(0u)));

            ir::Op op(ir::OpCode::eCompositeConstruct, resultOp.getType().getSubType(i));

            for (uint32_t i = 0u; i < 3u; i++) {
              auto scalar = m_builder.addBefore(ref, ir::Op::CompositeExtract(ir::ScalarType::eU8, fogColor, m_builder.makeConstant(2u - i)));
              scalar = m_builder.addBefore(ref, ir::Op::ConvertItoF(ir::ScalarType::eF32, scalar));
              scalar = m_builder.addBefore(ref, ir::Op::FDiv(ir::ScalarType::eF32, scalar, m_builder.makeConstant(255.0f)));
              op.addOperand(scalar);
            }

            resultOp.addOperand(m_builder.addBefore(ref, std::move(op)));
          } break;

          case ir::LegacyFogLayout::eFogScale: {
            resultOp.addOperand(m_builder.addBefore(ref, ir::Op::PushDataLoad(
              resultOp.getType().getSubType(i), m_sharedPushData, m_builder.makeConstant(2u))));
          } break;

          case ir::LegacyFogLayout::eFogEnd: {
            resultOp.addOperand(m_builder.addBefore(ref, ir::Op::PushDataLoad(
              resultOp.getType().getSubType(i), m_sharedPushData, m_builder.makeConstant(3u))));
          } break;

          case ir::LegacyFogLayout::eFogDensity: {
            resultOp.addOperand(m_builder.addBefore(ref, ir::Op::PushDataLoad(
              resultOp.getType().getSubType(i), m_sharedPushData, m_builder.makeConstant(4u))));
          } break;
        }
      }

      return m_builder.addBefore(ref, std::move(resultOp));
    }

    dxbc_spv::ir::SsaDef loadClippingArgs(dxbc_spv::ir::SsaDef ref) {
      using namespace dxbc_spv;

      auto clipCbvType = ir::Type(ir::ScalarType::eF32, 4u)
        .addArrayDimension(caps::MaxClipPlanes);

      if (!m_clipPlaneCbv) {
        m_clipPlaneCbv = m_builder.add(ir::Op::DclCbv(clipCbvType,
          m_entryPoint, 0u, D3D9ShaderResourceMapping::CbvIndex::VSClipPlanes, 1u)
          .setFlags(ir::OpFlag::eInBounds));
        m_builder.add(ir::Op::DebugName(m_clipPlaneCbv, "clipPlanes"));
      }

      ir::Op resultOp = ir::Op(ir::OpCode::eCompositeConstruct, ir::makeLegacyClipPlaneType());

      for (uint32_t i = 0u; i < resultOp.getType().getStructMemberCount(); i++) {
        switch (ir::LegacyClipPlaneLayout(i)) {
          case ir::LegacyClipPlaneLayout::eClipPlaneCount: {
            resultOp.addOperand(emitSpecConstantLoad(offsetof(D3D9SpecData, clipPlaneCount),
              0u, 3u, "clipPlaneCount", ref, ir::ScalarType::eU32, ir::SsaDef()));
          } break;

          case ir::LegacyClipPlaneLayout::eClipPlane0:
          case ir::LegacyClipPlaneLayout::eClipPlane1:
          case ir::LegacyClipPlaneLayout::eClipPlane2:
          case ir::LegacyClipPlaneLayout::eClipPlane3:
          case ir::LegacyClipPlaneLayout::eClipPlane4:
          case ir::LegacyClipPlaneLayout::eClipPlane5: {
            auto descriptor = m_builder.addBefore(ref, ir::Op::DescriptorLoad(
              ir::ScalarType::eCbv, m_clipPlaneCbv, m_builder.makeConstant(0u)));
            auto index = m_builder.makeConstant(i - uint32_t(ir::LegacyClipPlaneLayout::eClipPlane0));

            resultOp.addOperand(m_builder.addBefore(ref, ir::Op::BufferLoad(clipCbvType.getSubType(0u),
              descriptor, index, 16u).setFlags(ir::OpFlag::eInBounds)));
          } break;
        }
      }

      return m_builder.addBefore(ref, std::move(resultOp));
    }

    dxbc_spv::ir::SsaDef loadPointArgs(dxbc_spv::ir::SsaDef ref) {
      using namespace dxbc_spv;

      ir::Op resultOp = ir::Op(ir::OpCode::eCompositeConstruct, ir::makeLegacyPointArgsType());

      for (uint32_t i = 0u; i < resultOp.getType().getStructMemberCount(); i++) {
        switch (ir::LegacyPointArgsLayout(i)) {
          case ir::LegacyPointArgsLayout::eIsPointSprite: {
            resultOp.addOperand(emitSpecConstantLoad(offsetof(D3D9SpecData, enablePointSprite),
              0u, 1u, "enablePointSprite", ref, ir::ScalarType::eBool, ir::SsaDef()));
          } break;

          case ir::LegacyPointArgsLayout::ePointSize: {
            auto size = m_builder.addBefore(ref, ir::Op::PushDataLoad(
              ir::ScalarType::eU16, m_vsPushData, m_builder.makeConstant(1u)));
            resultOp.addOperand(emitDecodePointSize(ref, size));
          } break;

          case ir::LegacyPointArgsLayout::ePointSizeMin: {
            auto size = m_builder.addBefore(ref, ir::Op::PushDataLoad(
              ir::ScalarType::eU16, m_vsPushData, m_builder.makeConstant(2u)));
            resultOp.addOperand(emitDecodePointSize(ref, size));
          } break;

          case ir::LegacyPointArgsLayout::ePointSizeMax: {
            auto size = m_builder.addBefore(ref, ir::Op::PushDataLoad(
              ir::ScalarType::eU16, m_vsPushData, m_builder.makeConstant(3u)));
            resultOp.addOperand(emitDecodePointSize(ref, size));
          } break;
        }
      }

      return m_builder.addBefore(ref, std::move(resultOp));
    }

    dxbc_spv::ir::SsaDef loadSamplerStateArgs(dxbc_spv::ir::SsaDef ref, dxbc_spv::ir::SsaDef index) {
      using namespace dxbc_spv;
      dxbc_spv_assert(index);

      bool isVs = m_shaderStage == ir::ShaderStage::eVertex;

      auto samplerTypeOffset = isVs
        ? offsetof(D3D9SpecData, vsSamplerTypes)
        : offsetof(D3D9SpecData, psSamplerTypes);

      auto samplerModeOffset = isVs
        ? offsetof(D3D9SpecData, vsSamplerModes)
        : offsetof(D3D9SpecData, psSamplerModes);

      auto samplerMode = emitSpecConstantLoad(samplerModeOffset,
        0u, 2u, "samplerMode", ref, ir::ScalarType::eU32, index);

      auto samplerType = emitSpecConstantLoad(samplerTypeOffset,
        0u, 2u, "samplerType", ref, ir::ScalarType::eU32, index);

      ir::Op resultOp = ir::Op(ir::OpCode::eCompositeConstruct,
        ir::makeLegacySamplerStateType(0u));

      for (uint32_t i = 0u; i < resultOp.getType().getStructMemberCount(); i++) {
        switch (ir::LegacySamplerStateLayout(i)) {
          case ir::LegacySamplerStateLayout::eTextureType: {
            resultOp.addOperand(samplerType);
          } break;

          case ir::LegacySamplerStateLayout::eUseDepthCompare: {
            resultOp.addOperand(m_builder.addBefore(ref, ir::Op::UGe(ir::ScalarType::eBool,
              samplerMode, m_builder.makeConstant(uint32_t(D3D9SamplerMode::Dref)))));
          } break;

          case ir::LegacySamplerStateLayout::eUseProjection: {
            if (isVs) {
              resultOp.addOperand(m_builder.makeConstant(false));
            } else {
              auto proj = emitSpecConstantLoad(offsetof(D3D9SpecData, samplerProjMask),
                0u, 1u, "samplerProjection", ref, ir::ScalarType::eBool, index);
              auto cond = m_builder.addBefore(ref, ir::Op::ULt(ir::ScalarType::eBool, index, m_builder.makeConstant(8u)));
              resultOp.addOperand(m_builder.addBefore(ref, ir::Op::BAnd(ir::ScalarType::eBool, cond, proj)));
            }
          } break;

          case ir::LegacySamplerStateLayout::eIsNull: {
            resultOp.addOperand(m_builder.addBefore(ref, ir::Op::IEq(
              ir::ScalarType::eBool, samplerType, m_builder.makeConstant(3u))));
          } break;

          case ir::LegacySamplerStateLayout::eUseGather: {
            if (isVs) {
              resultOp.addOperand(m_builder.makeConstant(false));
            } else {
              resultOp.addOperand(m_builder.addBefore(ref, ir::Op::IEq(ir::ScalarType::eBool,
                samplerMode, m_builder.makeConstant(uint32_t(D3D9SamplerMode::Fetch4)))));
            }
          } break;

          case ir::LegacySamplerStateLayout::eDrefClamp: {
            resultOp.addOperand(m_builder.addBefore(ref, ir::Op::IEq(ir::ScalarType::eBool,
              samplerMode, m_builder.makeConstant(uint32_t(D3D9SamplerMode::DrefClamp)))));
          } break;

          case ir::LegacySamplerStateLayout::eDrefScale: {
            auto drefShift = emitSpecConstantLoad(offsetof(D3D9SpecData, drefScale),
              0u, 8u, "samplerDrefScaleBits", ref, ir::ScalarType::eU32, ir::SsaDef());
            drefShift = m_builder.addBefore(ref, ir::Op::UMax(ir::ScalarType::eU32, drefShift, m_builder.makeConstant(1u)));

            auto scale = m_builder.addBefore(ref, ir::Op::IBitInsert(ir::ScalarType::eU32,
              m_builder.makeConstant(0u), m_builder.makeConstant(-1u),
              m_builder.makeConstant(0u), drefShift));

            scale = m_builder.addBefore(ref, ir::Op::ConvertItoF(ir::ScalarType::eF32, scale));
            scale = m_builder.addBefore(ref, ir::Op::FRcp(ir::ScalarType::eF32, scale));

            resultOp.addOperand(scale);
          } break;
        }
      }

      return m_builder.addBefore(ref, std::move(resultOp));
    }

    dxbc_spv::ir::SsaDef loadTextureStageArgs(dxbc_spv::ir::SsaDef ref, dxbc_spv::ir::SsaDef index) {
      using namespace dxbc_spv;
      dxbc_spv_assert(index);

      auto textureStageCbvType = ir::Type()
        .addStructMember(ir::ScalarType::eU32)
        .addStructMember(ir::ScalarType::eU32)
        .addStructMember(ir::ScalarType::eF32, 2u)
        .addStructMember(ir::ScalarType::eF32, 2u)
        .addStructMember(ir::ScalarType::eF32)
        .addStructMember(ir::ScalarType::eF32)
        .addArrayDimension(caps::TextureStageCount);

      if (!m_textureStageCbv) {
        m_textureStageCbv = m_builder.add(ir::Op::DclCbv(textureStageCbvType,
          m_entryPoint, 0u, D3D9ShaderResourceMapping::CbvIndex::PSShared, 1u)
          .setFlags(ir::OpFlag::eInBounds));

        m_builder.add(ir::Op::DebugName(m_textureStageCbv, "textureStages"));
        m_builder.add(ir::Op::DebugMemberName(m_textureStageCbv, 0u, "constant"));
        m_builder.add(ir::Op::DebugMemberName(m_textureStageCbv, 1u, "reserved"));
        m_builder.add(ir::Op::DebugMemberName(m_textureStageCbv, 2u, "bumpMat0"));
        m_builder.add(ir::Op::DebugMemberName(m_textureStageCbv, 3u, "bumpMat1"));
        m_builder.add(ir::Op::DebugMemberName(m_textureStageCbv, 4u, "bumpLScale"));
        m_builder.add(ir::Op::DebugMemberName(m_textureStageCbv, 5u, "bumpLOffset"));
      }

      ir::Op resultOp = ir::Op(ir::OpCode::eCompositeConstruct,
        ir::makeLegacyTextureStageType(0u));

      for (uint32_t i = 0u; i < resultOp.getType().getStructMemberCount(); i++) {
        auto member = [i] {
          switch (ir::LegacyTextureStageLayout(i)) {
            case ir::LegacyTextureStageLayout::eBumpMat0: return 2u;
            case ir::LegacyTextureStageLayout::eBumpMat1: return 3u;
            case ir::LegacyTextureStageLayout::eBumpScale: return 4u;
            case ir::LegacyTextureStageLayout::eBumpOffset: return 5u;
          }

          dxbc_spv_unreachable();
          return -1u;
        } ();

        auto descriptor = m_builder.addBefore(ref, ir::Op::DescriptorLoad(
          ir::ScalarType::eCbv, m_textureStageCbv, m_builder.makeConstant(0u)));
        auto address = m_builder.addBefore(ref, ir::Op::CompositeConstruct(
          ir::BasicType(ir::ScalarType::eU32, 2u), index, m_builder.makeConstant(member)));

        resultOp.addOperand(m_builder.addBefore(ref, ir::Op::BufferLoad(
          textureStageCbvType.getBaseType(member), descriptor, address,
          textureStageCbvType.getBaseType(member).byteSize())
          .setFlags(ir::OpFlag::eInBounds)));
      }

      return m_builder.addBefore(ref, std::move(resultOp));
    }

    dxbc_spv::ir::SsaDef emitDecodePointSize(dxbc_spv::ir::SsaDef ref, dxbc_spv::ir::SsaDef size) {
      using namespace dxbc_spv;

      auto value = m_builder.addBefore(ref, ir::Op::ConvertItoF(ir::ScalarType::eF32, size));
      return m_builder.addBefore(ref, ir::Op::FDiv(ir::ScalarType::eF32, value, m_builder.makeConstant(8.0f)));
    }

    dxbc_spv::ir::SsaDef getDebugName(const dxbc_spv::ir::Op& decl, uint32_t index) {
      using namespace dxbc_spv;

      auto [a, b] = m_builder.getUses(decl.getDef());

      for (auto iter = a; iter != b; iter++) {
        if (iter->getOpCode() == ir::OpCode::eDebugMemberName &&
            uint32_t(iter->getOperand(1u)) == index)
          return iter->getDef();
      }

      return ir::SsaDef();
    }

    static dxbc_spv::ir::ShaderStageMask getPushDataStage(MtlStageMask flags) {
      using namespace dxbc_spv;

      if (flags == MtlStageVertex)
        return ir::ShaderStage::eVertex;

      if (flags == MtlStageFragment)
        return ir::ShaderStage::ePixel;

      return ir::ShaderStageMask();
    }

  };


  class D3D9AirShaderBackend : public ID3D9MetalShaderBackend {

  public:

    D3D9AirShaderBackend(
      const std::string&        name,
            MtlShaderStage      stage,
      const D3D9ShaderOptions&  options,
      const D3D9ShaderAnalysis& analysis,
      const void*               bytecode)
    : m_stage(stage), m_analysis(analysis), m_name(name) {
      runPhaseA(options, bytecode);
    }

    MtlShaderStage stage() const override {
      return m_stage;
    }

    D3D9MetalShaderMasks masks() const override {
      return D3D9MetalShaderMasks {
        uint32_t(m_analysis.GetSamplerMask()),
        uint32_t(m_analysis.GetRenderTargetMask()) };
    }

    const std::vector<uint8_t>& serializedIr() const override {
      return m_ir;
    }

    bool depthBiasHook() const override {
      return m_depthBiasHook;
    }

    std::vector<uint8_t> getFinalIr(const PairedStageIo& paired) const override {
      using namespace dxbc_spv;

      ir::Builder builder;

      if (!buildFinalIr(paired, builder))
        return { };

      static const bool s_flatCheck = env::getEnvVar("D9MT_FLAT_CHECK") == "1";

      if (unlikely(s_flatCheck) && m_stage == MtlShaderStage::Fragment)
        checkFlatGate(paired, builder);

      ir::Serializer ser(builder);
      size_t irSize = ser.computeSerializedSize();

      std::vector<uint8_t> irBuf(irSize);
      if (!ser.serialize(irBuf.data(), irSize)) {
        Logger::err(str::format("D3D9 AIR: failed to re-serialize IR for ", m_name));
        return { };
      }

      return irBuf;
    }

  private:

    /// The final IR of getFinalIr; *pReconciled tells whether the paired VS's
    /// outputs needed the semantic and mismatched-I/O reconciliation.
    bool buildFinalIr(const PairedStageIo& paired, dxbc_spv::ir::Builder& builder,
                      bool* pReconciled = nullptr) const {
      using namespace dxbc_spv;

      if (m_ir.empty())
        return false;

      ir::Deserializer deser(m_ir.data(), m_ir.size());

      if (!deser.deserialize(builder)) {
        Logger::err(str::format("D3D9 AIR: failed to deserialize IR for ", m_name));
        return false;
      }

      ir::LowerIoPass ioPass(builder);

      if (m_stage == MtlShaderStage::Fragment
       && paired.prevStageIr != nullptr && !paired.prevStageIr->empty()) {
        ir::Builder prevBuilder;
        ir::Deserializer prevDeser(paired.prevStageIr->data(), paired.prevStageIr->size());

        if (prevDeser.deserialize(prevBuilder)) {
          auto prevStage = ir::ShaderStage::eVertex;
          ir::IoMap prevOut = ir::IoMap::forOutputs(prevBuilder, 0u);
          ir::IoMap thisIn  = ir::IoMap::forInputs(builder);

          const bool compatible = ir::IoMap::checkCompatibility(prevStage, prevOut,
            ir::ShaderStage::ePixel, thisIn, paired.matchSemantics);

          if (pReconciled)
            *pReconciled = !compatible;

          if (!compatible) {
            if (paired.matchSemantics)
              ioPass.resolveSemanticIo(prevOut);

            ioPass.resolveMismatchedIo(prevStage, prevOut);
          }
        } else {
          Logger::warn(str::format("D3D9 AIR: paired VS IR deserialize failed for ", m_name,
            " — compiling PS without interpolant reconciliation"));
        }
      }

      // Only a flat function (D3DSHADE_FLAT, the draw's effective flat) gets
      // the flat mask, after the semantic and mismatched-I/O reconciliation
      // above: the mask's COLOR locations are the fixed-function ones, which
      // the reconciliation doesn't move.
      if (m_stage == MtlShaderStage::Fragment && paired.flat) {
        uint32_t flatMask = m_analysis.GetFlatShadingMask();
        if (flatMask)
          ioPass.enableFlatInterpolation(flatMask);
      }

      return true;
    }

    /// D9MT_FLAT_CHECK=1 (tests): the flat gate, asserted on the final IR
    /// against expectations that don't come from the flat shading mask. The
    /// function's final IR is built once more with the other flat; in both,
    /// every input is identified by the semantic the shader's original IR
    /// (before reconciliation) declares at its location:
    ///  - COLOR0 and COLOR1: exactly flat in the flat IR, not flat in the
    ///    Gouraud one;
    ///  - every other semantic: the interpolation it has in the shader's
    ///    original IR, before reconciliation (a centroid TEXCOORD stays
    ///    centroid), in both.
    /// Logs one line per function: "D9MT-FLAT-CHECK <name> <flat|gouraud>
    /// <prev reconciled=0|1|standalone> ok|FAIL …", with the inputs the
    /// reconciliation removed.
    void checkFlatGate(const PairedStageIo& paired, const dxbc_spv::ir::Builder& final) const {
      using namespace dxbc_spv;

      PairedStageIo otherIo = paired;
      otherIo.flat = !paired.flat;

      ir::Builder other, original;
      ir::Deserializer origDeser(m_ir.data(), m_ir.size());
      bool reconciled = false;
      std::string verdict;

      if (!buildFinalIr(otherIo, other, &reconciled) || !origDeser.deserialize(original)) {
        verdict = "FAIL: the other or the original IR doesn't build";
      } else {
        // The original IR (before reconciliation) names each input location's
        // semantic; reconciliation may drop a rewritten input's Semantic op,
        // so the final IRs' inputs are named through it by location.
        std::ostringstream bad;
        std::map<uint32_t, std::string> semAt;   // location -> "color0", "texcoord1", ...
        std::map<std::string, uint32_t> o;       // semantic -> original interpolation
        { auto [a, e] = original.getDeclarations();
          for (auto it = a; it != e; it++) {
            if (it->getOpCode() != ir::OpCode::eDclInput)
              continue;
            const uint32_t loc = uint32_t(it->getOperand(1u));
            ir::IoSemantic sem = ir::IoMap::getSemanticForOp(original, *it);
            if (!sem) {
              bad << " original input v" << loc << " has no semantic;";
              continue;
            }
            std::string name = sem.name;
            for (auto& c : name)
              c = char(std::tolower(uint8_t(c)));
            name += std::to_string(sem.index);
            semAt[loc] = name;
            o[name] |= it->getOperandCount() > 3u ? uint32_t(it->getOperand(3u)) : 0u;
          }
        }

        // semantic -> interpolation modes in a final IR (all its inputs at that location)
        auto inputs = [&] (const ir::Builder& b) {
          std::map<std::string, uint32_t> m;
          auto [a, e] = b.getDeclarations();
          for (auto it = a; it != e; it++) {
            if (it->getOpCode() != ir::OpCode::eDclInput)
              continue;
            const uint32_t loc = uint32_t(it->getOperand(1u));
            auto sem = semAt.find(loc);
            if (sem == semAt.end()) {
              bad << " final input v" << loc << " is at no original input's location;";
              continue;
            }
            m[sem->second] |= it->getOperandCount() > 3u ? uint32_t(it->getOperand(3u)) : 0u;
          }
          return m;
        };

        const auto f = inputs(paired.flat ? final : other);
        const auto g = inputs(paired.flat ? other : final);
        const uint32_t flatBit = uint32_t(ir::InterpolationMode::eFlat);
        uint32_t colors = 0u, removed = 0u;

        if (f.size() != g.size())
          bad << " input count " << f.size() << " (flat) vs " << g.size() << " (Gouraud);";

        for (const auto& [sem, orig] : o) {
          auto fi = f.find(sem), gi = g.find(sem);
          if (fi == f.end() && gi == g.end()) {
            removed++;   // the previous stage doesn't write it
            continue;
          }
          if (fi == f.end() || gi == g.end()) {
            bad << " " << sem << " in only one IR;";
            continue;
          }
          if (sem == "color0" || sem == "color1") {
            colors++;
            if (gi->second & flatBit)
              bad << " " << sem << " flat in the Gouraud IR;";
            if (fi->second != flatBit)
              bad << " " << sem << " not exactly flat in the flat IR (0x" << std::hex << fi->second << std::dec << ");";
          } else if (fi->second != orig || gi->second != orig) {
            bad << " " << sem << " interpolation 0x" << std::hex << orig << " became 0x" << fi->second
                << " (flat) / 0x" << gi->second << std::dec << " (Gouraud);";
          }
        }

        verdict = bad.str().empty()
          ? str::format("ok (", g.size(), " inputs, ", colors, " COLOR, ", removed, " removed)")
          : "FAIL:" + bad.str();
      }

      Logger::info(str::format("D9MT-FLAT-CHECK ", m_name, paired.flat ? " flat " : " gouraud ",
        paired.prevStageIr != nullptr ? (reconciled ? "prev reconciled=1 " : "prev reconciled=0 ") : "standalone ",
        verdict));
    }

  public:

    std::vector<uint8_t> compileMetallib(const std::vector<uint8_t>& irBuf,
                                         D3D9CbvSlotMap*             outCbvMap) const override {
      std::string entry = "main";

      // the unix side memcpys into PE-owned buffers (the PE side can't free
      // unix allocations)
      std::vector<uint8_t> metallib(512u * 1024u);
      std::vector<uint8_t> reflection(64u * 1024u);

      static const bool noAb = env::getEnvVar("D9MT_NO_AB") == "1";
      static const bool fastMath = env::getEnvVar("D9MT_AIR_FASTMATH") == "1";
      /* diagnostic only: position invariance off (in the AIR cache key) */
      static const bool noInvariance = env::getEnvVar("D9MT_AIR_INVARIANT") == "0";

      d9mt_air_compile_params params = { };
      params.ir_data     = uint64_t(uintptr_t(irBuf.data()));
      params.ir_size     = irBuf.size();
      params.entry_name  = uint64_t(uintptr_t(entry.c_str()));
      params.flags       = D9MT_AIR_FLAG_FOLD_SPEC
                         | (noAb ? 0u : D9MT_AIR_FLAG_ARG_BUFFER)
                         | (fastMath ? D9MT_AIR_FLAG_FAST_MATH : 0u)
                         | (noInvariance ? D9MT_AIR_FLAG_NO_INVARIANCE : 0u);
      params.spec_count  = 0u;
      params.spec_data   = 0u;
      params.pe_metallib_buffer     = uint64_t(uintptr_t(metallib.data()));
      params.pe_metallib_capacity   = metallib.size();
      params.pe_reflection_buffer   = uint64_t(uintptr_t(reflection.data()));
      params.pe_reflection_capacity = reflection.size();

      static const bool s_timeAir = dxvk::profileEnabled();
      const auto airT0 = std::chrono::steady_clock::now();
      uint32_t status = D9MTAirCompile(&params);
      if (s_timeAir) {
        static std::atomic<uint64_t> s_n = { 0u };
        const double ms = std::chrono::duration<double, std::milli>(
          std::chrono::steady_clock::now() - airT0).count();
        Logger::info(str::format("AIRCOMPILE ms=", ms, " n=", ++s_n, " ", m_name));
      }

      if (status != D9MT_AIR_OK || !params.out_size) {
        Logger::err(str::format("D3D9 AIR: compile thunk failed (status ", status, ") for ", m_name));
        return { };
      }

      metallib.resize(params.out_size);
      reflection.resize(params.out_reflection_size);

      if (outCbvMap)
        *outCbvMap = parseReflectionCbvMap(reflection);

      return metallib;
    }

    D3D9CbvSlotMap parseReflectionCbvMap(const std::vector<uint8_t>& blob) const {
      using Cbv = D3D9ShaderResourceMapping::CbvIndex;
      D3D9CbvSlotMap map;

      if (blob.size() < sizeof(d9mt_air_reflection_header))
        return map;

      d9mt_air_reflection_header hdr = { };
      std::memcpy(&hdr, blob.data(), sizeof(hdr));

      map.abUsed = hdr.uses_arg_buffer != 0u;
      map.abTableIndex = hdr.arg_buffer_index;

      size_t off = sizeof(hdr);
      for (uint32_t i = 0u; i < hdr.entry_count; i++) {
        if (off + sizeof(d9mt_air_reflection_entry) > blob.size())
          break;
        d9mt_air_reflection_entry e = { };
        std::memcpy(&e, blob.data() + off, sizeof(e));
        off += sizeof(e);
        e.name[sizeof(e.name) - 1u] = '\0';

        if (e.flags & D9MT_AIR_ENTRY_IN_AB) {
          if (map.abWords.size() <= e.index)
            map.abWords.resize(e.index + 1u, { uint8_t(0xFFu), 0u, 0u });

          D3D9CbvSlotMap::AbWord w = { uint8_t(0xFFu), 0u, 0u };
          if (e.kind == D9MT_AIR_BIND_BUFFER) {
            w.kind = 0u;
            w.reg = e.reg_index != D9MT_AIR_NO_REG_INDEX
              ? uint8_t(e.reg_index) : uint8_t(0xFFu);
            if (e.reg_index != D9MT_AIR_NO_REG_INDEX
             && e.reg_index < uint32_t(Cbv::Count))
              map.slot[e.reg_index] = int8_t(e.index);
          } else if (e.kind == D9MT_AIR_BIND_SAMPLER) {
            w.kind = 2u;
            w.reg = uint8_t(e.reg_index);
          } else if (e.kind == D9MT_AIR_BIND_TEXTURE_2D
                  || e.kind == D9MT_AIR_BIND_TEXTURE_CUBE
                  || e.kind == D9MT_AIR_BIND_TEXTURE_3D) {
            w.kind = 1u;
            w.reg = uint8_t(e.reg_index);
            w.dim = e.kind == D9MT_AIR_BIND_TEXTURE_CUBE ? 1u : e.kind == D9MT_AIR_BIND_TEXTURE_3D ? 2u : 0u;
          }
          map.abWords[e.index] = w;

          Logger::debug(str::format("D3D9 AIR reflect ", m_name, ": AB word ",
            e.index, " kind=", e.kind, " reg=", int32_t(e.reg_index),
            " name='", e.name, "'"));
          continue;
        }

        if (e.kind == D9MT_AIR_BIND_TEXTURE_2D || e.kind == D9MT_AIR_BIND_TEXTURE_CUBE
         || e.kind == D9MT_AIR_BIND_TEXTURE_3D) {
          if (e.index < map.textureDim.size())
            map.textureDim[e.index] = e.kind == D9MT_AIR_BIND_TEXTURE_CUBE ? 1u
              : e.kind == D9MT_AIR_BIND_TEXTURE_3D ? 2u : 0u;
          continue;
        }

        if (e.kind != D9MT_AIR_BIND_BUFFER)
          continue;

        if (e.reg_index != D9MT_AIR_NO_REG_INDEX && e.reg_index < uint32_t(Cbv::Count))
          map.slot[e.reg_index] = int8_t(e.index);

        Logger::debug(str::format("D3D9 AIR reflect ", m_name, ": buffer name='",
          e.name, "' metalSlot=", e.index, " size=", e.byte_size,
          " regIndex=", int32_t(e.reg_index)));
      }

      return map;
    }

    bool valid() const {
      return !m_ir.empty();
    }

  private:

    MtlShaderStage       m_stage;
    D3D9ShaderAnalysis   m_analysis;
    std::string          m_name;
    std::vector<uint8_t> m_ir;
    bool                 m_depthBiasHook = false;

    void runPhaseA(const D3D9ShaderOptions& options, const void* bytecode) {
      using namespace dxbc_spv;

      bool isVs = m_stage == MtlShaderStage::Vertex;

      sm3::Converter::Options opts = { };
      opts.name                   = m_name.c_str();
      opts.includeDebugNames      = true;
      opts.fastFloatEmulation     = options.d3d9FloatEmulation == D3D9FloatEmulation::Enabled;
      opts.isSWVP                 = options.isSWVP && isVs;
      opts.forceDynamicTextureType = options.forceSamplerTypeSpecConstants && !isVs;

      util::ByteReader reader(bytecode, m_analysis.GetLength());
      sm3::Converter converter(reader, opts);

      ir::Builder builder;

      if (!converter.convertShader(builder)) {
        Logger::err(str::format("D3D9 AIR: SM3->IR conversion failed for ", m_name));
        return;
      }

      D3D9ShaderLowerLegacyInputPass lowerLegacyPass(builder, options, m_analysis);

      // The depth-bias rewrite is opt-in (D9MT_DEPTH_BIAS_VS=1). With the
      // switch off no VS is rewritten: its IR, and so its AIR cache key and
      // its code, are the same as without the feature. With it on, the
      // rewritten IR has its own AIR cache entries (the cache keys on the
      // IR), so switching either way never reuses the other form.
      const bool depthBiasVs = isVs && D3D9DepthBiasVsEnabled();

      if (depthBiasVs)
        lowerLegacyPass.requestDepthBias();

      // Tests only: D9MT_DEPTH_BIAS_TEST_UNHOOK=1 leaves every VS that
      // declares a TEXCOORD15 output unhooked (test/code_depth_bias.c).
      static const bool s_testUnhook = env::getEnvVar("D9MT_DEPTH_BIAS_TEST_UNHOOK") == "1";

      if (unlikely(s_testUnhook) && isVs && m_analysis.HasDepthBiasTestMarker())
        lowerLegacyPass.disableDepthBias();

      lowerLegacyPass.run();

      // With the switch on, an unhooked VS keeps the hardware constant (the
      // backend checks the hook bit): the night gate counts these lines
      // (expected 0 for the corpus, apart from the test's marked shader).
      if (depthBiasVs) {
        m_depthBiasHook = lowerLegacyPass.depthBiasHook();

        if (!m_depthBiasHook) {
          Logger::warn(str::format("D9MT: depth bias: ", m_name, ": not in the expected form (",
            lowerLegacyPass.depthBiasProblem(), "); this VS keeps the hardware constant depth bias"));
        }
      }

      ir::CompileOptions compileOptions = { };
      ir::legalizeIr(builder, compileOptions);

      ir::Serializer ser(builder);
      size_t size = ser.computeSerializedSize();

      m_ir.resize(size);
      if (!ser.serialize(m_ir.data(), size)) {
        Logger::err(str::format("D3D9 AIR: IR serialize failed for ", m_name));
        m_ir.clear();
      }
    }

  };


  Rc<ID3D9MetalShaderBackend> createD3D9MetalShader(
    const std::string&        name,
          MtlShaderStage      stage,
    const D3D9ShaderOptions&  options,
    const D3D9ShaderAnalysis& analysis,
    const void*               bytecode) {
    Rc<D3D9AirShaderBackend> backend = new D3D9AirShaderBackend(
      name, stage, options, analysis, bytecode);

    if (!backend->valid())
      return nullptr;

    return backend;
  }

}
