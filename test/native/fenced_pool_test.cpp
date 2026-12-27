// Native unit test for FencedPool, which the D3D9 staging blocks are reused through.
//   clang++ -std=c++17 -I driver/util test/native/fenced_pool_test.cpp -o /tmp/fpt && /tmp/fpt
#include "util_fenced_pool.h"

#include <cstdio>

using namespace dxvk;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

static void basics() {
  FencedPool<int> pool(2);
  int out = -1;
  CHECK(!pool.take(100, out));
  CHECK(pool.retire(1, 10));
  CHECK(pool.retire(2, 20));
  CHECK(!pool.retire(3, 30));           // full: caller drops it
  CHECK(pool.size() == 2);
  CHECK(!pool.take(9, out));            // fence not there yet
  CHECK(pool.take(10, out) && out == 1); // FIFO, ready exactly at readyAt
  CHECK(!pool.take(19, out));
  CHECK(pool.take(25, out) && out == 2);
  CHECK(pool.size() == 0);
  FencedPool<int> none(0);
  CHECK(!none.retire(1, 0));            // capacity 0 = no pooling
}

int main() {
  basics();
  std::printf("%s (%d failures)\n", g_fail ? "FAILED" : "OK", g_fail);
  return g_fail ? 1 : 0;
}
