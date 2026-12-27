// bit::bitvector (driver/util/util_bit.h) past its first dword:
//   clang++ -std=c++17 -g -fsanitize=address,undefined -fno-sanitize-recover=all -I driver/util test/native/bitvector_test.cpp -o /tmp/bvt && /tmp/bvt
#include "util_bit.h"

#include <cstdio>

using namespace dxvk;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

int main() {
  for (uint32_t idx : { 0u, 31u, 32u, 63u, 64u, 100u }) {
    bit::bitvector v;
    v.set(idx, true);
    CHECK(v.get(idx) && v.bitCount() == idx + 1u);
    for (uint32_t i = 0u; i < idx; i++)
      CHECK(!v.get(i));
    CHECK(v.exchange(idx, false));
    CHECK(!v.any());
  }
  std::printf(g_fail ? "%d checks FAILED\n" : "bitvector_test: OK\n", g_fail);
  return g_fail != 0;
}
