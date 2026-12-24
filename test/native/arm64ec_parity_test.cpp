// The driver's NEON paths (ARM64EC builds) against its SSE paths (x86 and x64 builds): the constant
// buffer copy, UpdateStateConstants, D3D9InputSignature::find and bit::floatToUint. Each section
// checks itself against plain C++ and prints a digest of its results;
// scripts/test-arm64ec-parity.sh builds this for x86_64 and arm64 and requires equal output.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "d3d9_constant_copy.h"
#include "d3d9_shader_analysis.h"
#include "d3d9_state.h"

using namespace dxvk;

namespace {

#if defined(EXPECT_ARM64) != defined(DXVK_ARCH_ARM64) || defined(EXPECT_ARM64) == defined(DXVK_ARCH_X86_64)
#error "util_bit.h picked another architecture's paths"
#endif

int g_failures = 0;

struct Digest {
  uint64_t h = 0xcbf29ce484222325ull;
  void add(const void* p, size_t n) {
    for (size_t i = 0; i < n; i++)
      h = (h ^ static_cast<const uint8_t*>(p)[i]) * 0x100000001b3ull;
  }
  void add(uint32_t v) { add(&v, sizeof(v)); }
};

void report(const char* name, const Digest& d, uint64_t bad) {
  std::printf("%-22s %016llx %s\n", name, (unsigned long long)d.h, bad ? "FAIL" : "ok");
  g_failures += bad != 0;
}

struct Random {
  uint64_t s = 0x9e3779b97f4a7c15ull;
  uint32_t next() {
    s ^= s << 13; s ^= s >> 7; s ^= s << 17;
    return uint32_t(s >> 16);
  }
};

// NaNs (quiet, signalling, both signs), infinities, zeros, denormals, else any bits
uint32_t floatBits(Random& r) {
  static const uint32_t special[] = {
    0x7fc00000u, 0xffc00000u, 0x7f800001u, 0xff800001u, 0x7fffffffu, 0xffffffffu, 0x7f800000u,
    0xff800000u, 0x00000000u, 0x80000000u, 0x00000001u, 0x807fffffu, 0x3f800000u };
  uint32_t k = r.next();
  return k & 3u ? r.next() : special[(k >> 2) % std::size(special)];
}

bool isNan(uint32_t bits) { return (bits & 0x7fffffffu) > 0x7f800000u; }

void testConstantCopy() {
  constexpr uint32_t MaxF = 64u, MaxI = 16u, MaxB = 16u;
  Digest d;
  Random r;
  uint64_t bad = 0;
  std::vector<uint32_t> fSrc(4u * MaxF + 1u), iSrc(4u * MaxI + 1u), bSrc(MaxB + 1u);
  alignas(16) uint32_t fDst[4u * MaxF + 16u], iDst[4u * MaxI + 16u], bDst[MaxB + 16u];

  for (uint32_t iter = 0; iter < 20000u; iter++) {
    for (auto& v : fSrc) v = floatBits(r);
    for (auto& v : iSrc) v = r.next();
    for (auto& v : bSrc) v = r.next();
    // one dword off 16-byte alignment every other time: applications' arrays aren't aligned
    const uint32_t shift = iter & 1u;
    const uint32_t fMask[2] = { r.next() & r.next(), r.next() };
    const uint32_t iMask = r.next() & 0xffffu;
    const uint32_t bCount = 4u * (r.next() % (MaxB / 4u + 1u));
    const D3D9ConstantBufferCopy copy(D3D9ConstantBufferLayout(2u, fMask),
      D3D9ConstantBufferLayout(1u, &iMask), D3D9ConstantBufferLayout(bCount));

    const uint32_t fCount = bit::popcnt(fMask[0]) + bit::popcnt(fMask[1]);
    const uint32_t iCount = bit::popcnt(iMask);
    std::memset(fDst, 0xcd, sizeof(fDst));
    std::memset(iDst, 0xcd, sizeof(iDst));
    std::memset(bDst, 0xcd, sizeof(bDst));

    D3D9ConstantBufferCopyArgs args = {};
    args.floatBuffer = fDst;
    args.floatBufferSize = 16u * (fCount + iter % 3u);
    args.floatConstantCount = fCount;
    args.flushNan = iter & 2u;
    args.intBuffer = iDst;
    args.intBufferSize = 16u * (iCount + iter % 4u);
    args.boolBuffer = bDst;
    args.boolBufferSize = 4u * bCount + 16u * (iter % 3u);
    args.constFloatApi = reinterpret_cast<decltype(args.constFloatApi)>(fSrc.data() + shift);
    args.constIntApi = reinterpret_cast<decltype(args.constIntApi)>(iSrc.data() + shift);
    args.constBoolApi = reinterpret_cast<decltype(args.constBoolApi)>(bSrc.data() + shift);
    copy.copyConstantData(args);

    uint32_t n = 0;
    auto expect = [&bad, &n] (const uint32_t* dst, uint32_t v) { bad += dst[n++] != v; };
    // the used constants packed, zeros up to the size, nothing behind it
    auto expectEnd = [&expect, &n] (const uint32_t* dst, size_t size, size_t capacity) {
      while (n < size / 4u) expect(dst, 0u);
      while (n < capacity) expect(dst, 0xcdcdcdcdu);
      n = 0;
    };
    for (uint32_t i = 0; i < 4u * MaxF; i++) {
      if (fMask[i / 128u] & (1u << (i / 4u % 32u))) {
        const uint32_t v = fSrc[i + shift];
        expect(fDst, args.flushNan && isNan(v) ? 0u : v);
      }
    }
    expectEnd(fDst, args.floatBufferSize, std::size(fDst));
    for (uint32_t i = 0; i < 4u * MaxI; i++) {
      if (iMask & (1u << (i / 4u)))
        expect(iDst, iSrc[i + shift]);
    }
    expectEnd(iDst, args.intBufferSize, std::size(iDst));
    for (uint32_t i = 0; i < bCount; i++)
      expect(bDst, bSrc[i + shift]);
    expectEnd(bDst, args.boolBufferSize, std::size(bDst));

    d.add(fDst, sizeof(fDst));
    d.add(iDst, sizeof(iDst));
    d.add(bDst, sizeof(bDst));
  }
  report("constant_copy", d, bad);
}

struct Consts {
  Vector4 fConsts[32];
  Vector4i iConsts[16];
  uint32_t bConsts[1];
};
struct State {
  Consts* vsConsts;
  Consts* psConsts;
};

void testUpdateStateConstants() {
  Digest d;
  Random r;
  uint64_t bad = 0;
  static Consts vs, ps;
  State state = { &vs, &ps };
  std::vector<uint32_t> src(4u * 32u + 1u);
  uint32_t outcomes[2] = { };

  for (uint32_t iter = 0; iter < 50000u; iter++) {
    const uint32_t start = r.next() % 32u, count = r.next() % (33u - start), shift = iter & 1u;
    const Consts before = vs;
    std::memcpy(src.data() + shift, &vs.fConsts[start], 16u * count);
    // none, or one dword anywhere: every lane and register decides alone whether the state changed
    if (count && (iter & 6u)) src[shift + r.next() % (4u * count)] = floatBits(r);
    if (count && (iter & 6u) == 6u)
      for (uint32_t i = 0; i < 4u * count; i++) src[shift + i] = floatBits(r);

    const bool dirty = UpdateStateConstants<D3D9ShaderType::VertexShader, D3D9ConstantType::Float>(
      &state, start, reinterpret_cast<const float*>(src.data() + shift), count);
    bad += dirty != (std::memcmp(&before.fConsts[start], src.data() + shift, 16u * count) != 0);
    bad += std::memcmp(&vs.fConsts[start], src.data() + shift, 16u * count) != 0;
    bad += std::memcmp(vs.fConsts, before.fConsts, 16u * start) != 0;
    bad += std::memcmp(vs.fConsts + start + count, before.fConsts + start + count, 16u * (32u - start - count)) != 0;
    outcomes[dirty]++;
    d.add(dirty);
    d.add(vs.fConsts, sizeof(vs.fConsts));
  }
  bad += !outcomes[0] || !outcomes[1];
  report("update_state_constants", d, bad);
}

void testInputSignature() {
  Digest d;
  Random r;
  uint64_t bad = 0;
  for (uint32_t iter = 0; iter < 2000u; iter++) {
    D3D9InputSignature sig;
    for (uint32_t n = iter % 32u; n; n--)
      sig.add({ dxbc_spv::sm3::SemanticUsage(r.next() % 14u), r.next() % 16u });
    for (uint32_t packed = 0; packed < 14u * 16u; packed++) {
      const dxbc_spv::sm3::Semantic s = { dxbc_spv::sm3::SemanticUsage(packed / 16u), packed % 16u };
      const uint8_t want = uint8_t(D3D9PackedSemantic(s));
      // the last of the 32 bytes compared is the count
      uint32_t ref = want == sig.size() ? 31u : 32u;
      for (uint32_t i = sig.size(); i; i--)
        if (uint8_t(sig.getPacked(i - 1u)) == want) ref = i - 1u;
      const uint32_t found = sig.find(s);
      bad += found != ref;
      d.add(found);
    }
  }
  report("input_signature", d, bad);
}

// A call of its own: out of range, x86-64's cast is undefined, and an inlining clang may use the
// conversion's 64-bit register without cutting it to 32 bits.
__attribute__((noinline)) uint32_t convert(float f) { return bit::floatToUint(f); }

void testFloatToUint() {
  Digest d;
  uint64_t bad = 0;
  auto one = [&d] (uint32_t bits) {
    const uint32_t v = convert(bit::cast<float>(bits));
    d.add(v);
    return v;
  };
  for (uint64_t bits = 0; bits <= 0xffffffffull; bits += 4099u)
    one(uint32_t(bits));
  bad += one(0x4f800000u) != 0u;           // 2^32
  bad += one(0x4f800001u) != 512u;         // 2^32 + 512
  bad += one(0xbf800000u) != 0xffffffffu;  // -1
  bad += one(0x5f000000u) != 0u;           // 2^63
  bad += one(0x7fc00000u) != 0u;           // NaN
  bad += one(0x44f00000u) != 1920u;
  report("float_to_uint", d, bad);
}

}

int main() {
  testConstantCopy();
  testUpdateStateConstants();
  testInputSignature();
  testFloatToUint();
  return g_failures != 0;
}
