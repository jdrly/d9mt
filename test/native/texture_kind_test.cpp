// Native unit test for a sampler's texture kind (driver/backend/mtl_texture_kind.h, #150).
//  A. the kind of every Metal texture type: 2D, cube and 3D are the declared kinds, every array,
//     multisample and buffer type is none of them;
//  B. matches: a view's kind is accepted only at a sampler that declares that kind;
//  C. nullOf: each declared kind's own null texture.
//   clang++ -std=c++17 -I driver/backend test/native/texture_kind_test.cpp -o /tmp/tkt && /tmp/tkt
#include "mtl_texture_kind.h"

#include <cstdio>
#include <initializer_list>

using namespace dxvk::backend;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

// MTLTextureType / WMTTextureType
enum : uint32_t { T1D = 0, T1DArray, T2D, T2DArray, T2DMS, TCube, TCubeArray, T3D, T2DMSArray, TBuffer };

static constexpr texkind::NullIds kNulls = { 0x2d00u, 0xc0beu, 0x3d00u };
int main() {
  // A
  CHECK(texkind::ofMetalType(T2D) == texkind::k2D);
  CHECK(texkind::ofMetalType(TCube) == texkind::kCube);
  CHECK(texkind::ofMetalType(T3D) == texkind::k3D);
  for (uint32_t t : { T1D, T1DArray, T2DArray, T2DMS, TCubeArray, T2DMSArray, TBuffer })
    CHECK(texkind::ofMetalType(t) == texkind::kOther);
  CHECK(texkind::ofMetalType(0xFFFFu) == texkind::kOther);

  // B
  const uint8_t dims[] = { texkind::k2D, texkind::kCube, texkind::k3D };
  const uint8_t kinds[] = { texkind::k2D, texkind::kCube, texkind::k3D, texkind::kOther };
  for (uint8_t d : dims)
    for (uint8_t k : kinds)
      CHECK(texkind::matches(d, k) == (d == k));

  // C
  CHECK(texkind::nullOf(texkind::k2D, kNulls) == kNulls.tex2D);
  CHECK(texkind::nullOf(texkind::kCube, kNulls) == kNulls.cube);
  CHECK(texkind::nullOf(texkind::k3D, kNulls) == kNulls.tex3D);

  std::printf("texture_kind_test: %s (%d failed)\n", g_fail ? "FAIL" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
