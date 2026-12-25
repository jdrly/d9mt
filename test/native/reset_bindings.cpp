#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>
#include "../../driver/mtl/mtl_render_stats.h"
#include "../../driver/util/util_bit.h"

using DWORD = uint32_t;
using MtlStageMask = uint32_t;
constexpr MtlStageMask MtlStageVertex = 1, MtlStageFragment = 2;
constexpr DWORD D3DDMAPSAMPLER = 256;
using dxvk::rstats::CsFamily;
#include "slots.inc"

enum {
  D3DSAMP_ADDRESSU = 1, D3DSAMP_ADDRESSV, D3DSAMP_ADDRESSW, D3DSAMP_BORDERCOLOR,
  D3DSAMP_MAGFILTER, D3DSAMP_MINFILTER, D3DSAMP_MIPFILTER, D3DSAMP_MIPMAPLODBIAS,
  D3DSAMP_MAXMIPLEVEL, D3DSAMP_MAXANISOTROPY, D3DSAMP_SRGBTEXTURE, D3DSAMP_ELEMENTINDEX,
  D3DSAMP_DMAPOFFSET
};
constexpr DWORD D3DTADDRESS_WRAP = 1, D3DTEXF_POINT = 1, D3DTEXF_NONE = 0;
namespace bit = dxvk::bit;

struct Logger {
  static inline std::vector<std::string> warnings;
  static void warn(const char* msg) {
    warnings.emplace_back(msg);
    std::fprintf(stderr, "%s\n", msg);
  }
};

struct MtlContext {
  struct StageBindings {
    std::array<const int*, 16> textures;
    std::array<DWORD, 16> samplers;
    uint32_t dirtyTextures = 0, dirtySamplers = 0;
  } m_bindings[2];

  void bindTexture(MtlStageMask stages, uint32_t slot, const int* view) {
    #include "Texture.inc"
  }

  void bindSampler(MtlStageMask stages, uint32_t slot, DWORD sampler) {
    #include "Sampler.inc"
  }
};

struct Device {
  MtlContext ctx;
  struct {
    std::array<const int*, caps::MaxTextures>* textures;
    struct {
      std::array<std::array<DWORD, D3DSAMP_DMAPOFFSET + 1>, caps::MaxTextures> states;
      auto& get() { return states; }
    } samplerStates;
  } m_state;
  struct { uint32_t textureDirty, depth; } m_textureSlotTracking;

  void SetStateTexture(uint32_t i, const int* texture) { (*m_state.textures)[i] = texture; }
  template<CsFamily, typename F> void EmitCs(F bind) { bind(&ctx); }
  void BindSampler(uint32_t i) {
    auto [stage, slot] = D3D9ShaderResourceMapping::getTextureSlotInfo(i);
    ctx.bindSampler(stage, slot, m_state.samplerStates.get()[i][D3DSAMP_ADDRESSU]);
  }

  void ResetState() {
    #include "reset.inc"
  }
};

int main() {
  Device device{};
  std::array<const int*, caps::MaxTextures> textures;
  device.m_state.textures = &textures;
  int sentinel = 42;
  for (int pass = 0; pass < 2; pass++) {
    textures.fill(&sentinel);
    for (auto& state : device.m_state.samplerStates.get())
      state.fill(42);
    for (auto& stage : device.ctx.m_bindings) {
      stage.textures.fill(&sentinel);
      stage.samplers.fill(42);
    }

    device.ResetState();
    assert(Logger::warnings.empty());
    for (auto texture : textures)
      assert(!texture);
    for (auto& state : device.m_state.samplerStates.get()) {
      assert(state[D3DSAMP_ADDRESSU] == D3DTADDRESS_WRAP);
      assert(state[D3DSAMP_DMAPOFFSET] == 0);
    }
    for (int s = 0; s < 2; s++) {
      auto& stage = device.ctx.m_bindings[s];
      for (int slot = 0; slot < (s == 0 ? 4 : 16); slot++) {
        assert(!stage.textures[slot]);
        assert(stage.samplers[slot] == D3DTADDRESS_WRAP);
      }
    }
  }

  std::fprintf(stderr, "Reset passes clean. Expecting two explicit DMAP warnings.\n");
  auto dmap = RemapSamplerState(D3DDMAPSAMPLER);
  auto [stage, slot] = D3D9ShaderResourceMapping::getTextureSlotInfo(dmap);
  device.ctx.bindTexture(stage, slot, &sentinel);
  device.BindSampler(dmap);
  assert(Logger::warnings.size() == 2);
  assert(Logger::warnings[0].find("dropped texture bind") != std::string::npos);
  assert(Logger::warnings[1].find("dropped sampler bind") != std::string::npos);
}
