// What the driver tells a game about a format, and how it decodes a sampler: the format table,
// CheckDeviceFormat, supportsFormat and BindSampler's key, cut out of the driver by
// format_caps_extract.py. scripts/run-native-tests.sh builds and runs it.
#include "../../driver/mtl/mtl_types.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>

static int g_fails = 0;
#define CHECK(expr) do { if (!(expr)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #expr); g_fails++; } } while (0)

#define MAKEFOURCC(a, b, c, d) \
  (uint32_t(uint8_t(a)) | uint32_t(uint8_t(b)) << 8 | uint32_t(uint8_t(c)) << 16 | uint32_t(uint8_t(d)) << 24)
#ifndef unlikely
#define unlikely(x) (x)
#endif
#ifndef likely
#define likely(x) (x)
#endif

using DWORD    = uint32_t;
using D3DCOLOR = uint32_t;
using HRESULT  = int32_t;

constexpr HRESULT D3D_OK = 0, D3DOK_NOAUTOGEN = 0x0876086f;
constexpr HRESULT D3DERR_NOTAVAILABLE = HRESULT(0x8876086au), D3DERR_INVALIDCALL = HRESULT(0x8876086cu);
constexpr DWORD D3DUSAGE_RENDERTARGET = 1u, D3DUSAGE_DEPTHSTENCIL = 2u, D3DUSAGE_AUTOGENMIPMAP = 0x400u,
  D3DUSAGE_DMAP = 0x4000u, D3DUSAGE_QUERY_SRGBREAD = 0x10000u, D3DUSAGE_QUERY_SRGBWRITE = 0x40000u;

enum D3DDEVTYPE { D3DDEVTYPE_HAL = 1 };
enum D3DRESOURCETYPE { D3DRTYPE_SURFACE = 1, D3DRTYPE_VOLUME, D3DRTYPE_TEXTURE, D3DRTYPE_VOLUMETEXTURE,
  D3DRTYPE_CUBETEXTURE, D3DRTYPE_VERTEXBUFFER, D3DRTYPE_INDEXBUFFER };
enum D3DTEXTUREFILTERTYPE { D3DTEXF_NONE, D3DTEXF_POINT, D3DTEXF_LINEAR, D3DTEXF_ANISOTROPIC };
enum D3DTEXTUREADDRESS { D3DTADDRESS_WRAP = 1, D3DTADDRESS_MIRROR, D3DTADDRESS_CLAMP, D3DTADDRESS_BORDER,
  D3DTADDRESS_MIRRORONCE };

namespace dxvk {

  #include "format_types.inc"

  namespace str { template<typename... Args> static std::string format(const Args&...) { return { }; } }
  struct Logger { static void warn(const std::string&) { } static void info(const std::string&) { } };

  struct D3D9Options {
    bool supportDFFormats = true, supportX4R4G4B4 = true, supportCubeDepthFormats = false, disableA8RT = false;
    int32_t samplerAnisotropy = -1;
    float   samplerLodBias = 0.0f;
    bool    clampNegativeLodBias = false;
  };

  // The three helpers of d3d9_format.h, for the formats below.
  static bool IsLockableDepthStencilFormat(D3D9Format f) { return f == D3D9Format::D16_LOCKABLE; }
  static bool IsDepthStencilFormat(D3D9Format f) {
    return f == D3D9Format::D24S8 || f == D3D9Format::D16 || f == D3D9Format::INTZ || f == D3D9Format::DF24
        || IsLockableDepthStencilFormat(f);
  }

  struct D3D9Adapter;
  class D3D9MtlFormatTable {
  public:
    D3D9MtlFormatTable(D3D9Adapter* pParent, const D3D9Options& options);
    D3D9_MTL_FORMAT_MAPPING GetFormatMapping(D3D9Format Format) const;
    const MtlFormatInfo* GetUnsupportedFormatInfo(D3D9Format Format) const;
  private:
    bool m_isExtended;
    bool m_dfSupport, m_x4r4g4b4Support, m_w11v11u10Support, m_d16lockableSupport,
      m_d32flockableSupport, m_d24fs8Support;
  };

  struct Parent {
    D3D9Options options;
    const D3D9Options& GetOptions() const { return options; }
    bool IsD3D8Compatible() const { return false; }
    bool extended = false;
  };

  struct D3D9Adapter {
    Parent*            m_parent;
    uint32_t           m_vendorId = 0x106b;
    D3D9MtlFormatTable m_table;

    explicit D3D9Adapter(Parent& parent) : m_parent(&parent), m_table(this, parent.options) { }
    D3D9_MTL_FORMAT_MAPPING GetFormatMapping(D3D9Format f) const { return m_table.GetFormatMapping(f); }
    bool IsExtended() const { return m_parent->extended; }
    static bool IsSupportedAdapterFormat(D3D9Format f) { return f == D3D9Format::X8R8G8B8; }

    HRESULT CheckDeviceFormat(D3DDEVTYPE, D3D9Format, DWORD, D3DRESOURCETYPE, D3D9Format);
    HRESULT check(DWORD usage, D3DRESOURCETYPE type, D3D9Format f) {
      return CheckDeviceFormat(D3DDEVTYPE_HAL, D3D9Format::X8R8G8B8, usage, type, f);
    }
  };

  struct MtlDeviceImpl { bool supportsFormat(MtlFormat format, MtlUsage usage) const; };

  #include "format_table.inc"
  #include "check_format.inc"
  #include "supports_format.inc"
  #include "sampler_decode.inc"

  // The key's fields BindSampler writes, as MtlSamplerKey has them.
  struct MtlSamplerKey {
    MtlSamplerFilter      magFilter = MtlSamplerFilter::Nearest, minFilter = MtlSamplerFilter::Nearest;
    MtlSamplerMipMode     mipMode   = MtlSamplerMipMode::Nearest;
    MtlSamplerAddressMode addressU = MtlSamplerAddressMode::Repeat, addressV = addressU, addressW = addressU;
    uint32_t              maxAnisotropy = 1u;
    float                 mipLodBias = 0.f, minLod = 0.f, maxLod = 16.f;
    MtlCompareFunction    compareOp = MtlCompareFunction::Never;
    bool                  compareEnable = false;
    MtlBorderColor        borderColor = MtlBorderColor::TransparentBlack;
  };

  struct SamplerState {
    D3DTEXTUREADDRESS addressU = D3DTADDRESS_WRAP, addressV = D3DTADDRESS_WRAP, addressW = D3DTADDRESS_WRAP;
    D3DCOLOR borderColor = 0u;
    D3DTEXTUREFILTERTYPE magFilter = D3DTEXF_POINT, minFilter = D3DTEXF_POINT, mipFilter = D3DTEXF_NONE;
    float mipLodBias = 0.f;
    DWORD maxMipLevel = 0u, maxAnisotropy = 1u;
  };

  static MtlSamplerKey samplerKey(const SamplerState& cState, bool cIsCube = false) {
    const D3D9Options m_d3d9Options;
    const bool cIsMultiMip = true, cIsDepth = false;
    #include "sampler_key.inc"
    return key;
  }

}

using namespace dxvk;

static void testCheckDeviceFormat() {
  Parent parent;
  D3D9Adapter adapter(parent);

  for (auto f : { D3D9Format::DXT1, D3D9Format::DXT5, D3D9Format::ATI2 }) {
    CHECK(adapter.check(0u, D3DRTYPE_TEXTURE, f) == D3D_OK);
    CHECK(adapter.check(D3DUSAGE_RENDERTARGET, D3DRTYPE_TEXTURE, f) == D3DERR_NOTAVAILABLE);
    CHECK(adapter.check(D3DUSAGE_RENDERTARGET, D3DRTYPE_SURFACE, f) == D3DERR_NOTAVAILABLE);
    CHECK(adapter.check(D3DUSAGE_AUTOGENMIPMAP, D3DRTYPE_TEXTURE, f) == D3DOK_NOAUTOGEN);
  }

  for (auto f : { D3D9Format::D24S8, D3D9Format::D16, D3D9Format::INTZ }) {
    CHECK(adapter.check(D3DUSAGE_DEPTHSTENCIL, D3DRTYPE_TEXTURE, f) == D3D_OK);
    CHECK(adapter.check(D3DUSAGE_RENDERTARGET, D3DRTYPE_TEXTURE, f) == D3DERR_NOTAVAILABLE);
  }

  for (auto f : { D3D9Format::A8R8G8B8, D3D9Format::X8R8G8B8, D3D9Format::A16B16G16R16F, D3D9Format::R32F }) {
    CHECK(adapter.check(D3DUSAGE_RENDERTARGET, D3DRTYPE_TEXTURE, f) == D3D_OK);
    CHECK(adapter.check(D3DUSAGE_AUTOGENMIPMAP, D3DRTYPE_TEXTURE, f) == D3D_OK);
  }

  // The render-target "formats" a game asks for as a feature test keep their answers.
  CHECK(adapter.check(D3DUSAGE_RENDERTARGET, D3DRTYPE_SURFACE, D3D9Format::NULL_FORMAT) == D3D_OK);
}

static void testOptions() {
  Parent on, off;
  off.options.supportDFFormats = off.options.supportX4R4G4B4 = false;
  D3D9Adapter all(on), without(off);
  for (auto f : { D3D9Format::DF16, D3D9Format::DF24, D3D9Format::X4R4G4B4 }) {
    CHECK(all.check(0u, D3DRTYPE_TEXTURE, f) == D3D_OK);
    CHECK(without.check(0u, D3DRTYPE_TEXTURE, f) == D3DERR_NOTAVAILABLE);
  }
  CHECK(without.check(0u, D3DRTYPE_TEXTURE, D3D9Format::A4R4G4B4) == D3D_OK);
}

static void testUnsupportedFormatInfo() {
  Parent plain, ex;
  ex.extended = true;
  const D3D9Adapter base(plain), extended(ex);

  const MtlFormatInfo* d32 = extended.m_table.GetUnsupportedFormatInfo(D3D9Format::D32_LOCKABLE);
  CHECK(d32->elementSize == 4u && d32->aspects == MtlAspectDepth);
  const MtlFormatInfo* s8 = extended.m_table.GetUnsupportedFormatInfo(D3D9Format::S8_LOCKABLE);
  CHECK(s8->elementSize == 1u && s8->aspects == MtlAspectStencil);

  for (auto f : { D3D9Format::D32_LOCKABLE, D3D9Format::S8_LOCKABLE })
    CHECK(base.m_table.GetUnsupportedFormatInfo(f)->elementSize == 0u);
}

static void testSupportsFormat() {
  const MtlDeviceImpl device;
  const MtlFormat dxt = ConvertFormatUnfixed(D3D9Format::DXT5).FormatColor;
  CHECK(device.supportsFormat(dxt, MtlUsage::Sampled));
  CHECK(!device.supportsFormat(dxt, MtlUsage::Sampled | MtlUsage::RenderTarget));
  CHECK(device.supportsFormat(MtlFormat::BGRA8Unorm, MtlUsage::Sampled | MtlUsage::RenderTarget));
  CHECK(!device.supportsFormat(MtlFormat::Invalid, MtlUsage::Sampled));
}

static void testSampler() {
  SamplerState state;
  CHECK(samplerKey(state).mipMode == MtlSamplerMipMode::None);
  state.mipFilter = D3DTEXF_POINT;
  CHECK(samplerKey(state).mipMode == MtlSamplerMipMode::Nearest);
  state.mipFilter = D3DTEXF_LINEAR;
  CHECK(samplerKey(state).mipMode == MtlSamplerMipMode::Linear);

  const struct { D3DCOLOR color; MtlBorderColor nearest; } borders[] = {
    { 0x00000000u, MtlBorderColor::TransparentBlack },
    { 0xff000000u, MtlBorderColor::OpaqueBlack },
    { 0xffffffffu, MtlBorderColor::OpaqueWhite },
    { 0x00ffffffu, MtlBorderColor::OpaqueWhite },
    { 0xff202020u, MtlBorderColor::OpaqueBlack },
    { 0xffe0e0e0u, MtlBorderColor::OpaqueWhite },
    { 0x20101010u, MtlBorderColor::TransparentBlack },
  };
  for (const auto& b : borders) {
    state.borderColor = b.color;
    state.addressU = state.addressV = state.addressW = D3DTADDRESS_BORDER;
    CHECK(samplerKey(state).borderColor == b.nearest);
    state.addressU = state.addressV = D3DTADDRESS_CLAMP;
    CHECK(samplerKey(state).borderColor == b.nearest);
    CHECK(samplerKey(state, true).borderColor == MtlBorderColor::TransparentBlack);  // a cube has no border
    state.addressW = D3DTADDRESS_CLAMP;
    CHECK(samplerKey(state).borderColor == MtlBorderColor::TransparentBlack);        // nor other modes: one key
  }
}

int main() {
  testCheckDeviceFormat();
  testOptions();
  testUnsupportedFormatInfo();
  testSupportsFormat();
  testSampler();
  if (g_fails) {
    std::printf("%d check(s) FAILED\n", g_fails);
    return 1;
  }
  std::printf("format_caps_test: OK\n");
}
