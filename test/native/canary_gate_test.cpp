// Native unit test for the GPU canary's sampling (driver/backend/mtl_canary_gate.h, with a model of
// MtlContextImpl::armCanary's decision for all but the scaled presents: a present copy arms its own
// canary; any other command buffer gets an encoder of its own on every 4th, once CanaryGate lets it).
//  A. occluded, one command buffer every 0.2 ms for 10 s (bench_draws present): ~4 own encoders
//     a second, not ~1250;
//  B. a game presenting by copy, 60 fps, three flushes a frame: no own encoder at all;
//  C. the spacing, from every phase of the every-4th counter: the next own mark comes at the
//     next eligible submit after 250 ms (at least 250 ms, less than 250 ms + 4 submits);
//  D. a finite discarded burst without presents: one inside the spacing isn't reported (the
//     documented trade-off), one longer than the spacing plus 4 submits always is; with copy
//     presents every frame, any burst of a frame or more is.
//   clang++ -std=c++17 -I driver/backend test/native/canary_gate_test.cpp -o /tmp/cgt && /tmp/cgt
#include "mtl_canary_gate.h"

#include <cstdio>

using namespace dxvk::backend;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

static constexpr uint64_t ms = 1'000'000ull;

// armCanary's decision for one submitted command buffer (the counter and the gate as in
// mtl_context_record.cpp). Returns whether the command buffer carries a canary mark.
struct Sampler {
  CanaryGate g;
  uint32_t   counter = 0u;
  unsigned   own = 0u;

  bool submit(uint64_t now, bool copyPresent) {
    if (!copyPresent) {        // canarySlot("present") otherwise: the copy's encoder carries it
      if (counter++ % 4u != 0u || !g.ownDue(now))
        return false;
      own++;                   // canarySlot(reason) for an encoder of its own
    }
    g.armed(now);
    return true;
  }
};

int main() {
  {
    // the gate's own rules
    CanaryGate g;
    CHECK(g.ownDue(0u));
    g.armed(1000 * ms);
    CHECK(!g.ownDue(1250 * ms - 1u));
    CHECK(g.ownDue(1250 * ms));
  }
  {
    // A. occluded bench: 50000 command buffers, 0.2 ms apart, none presents
    Sampler s;
    for (uint64_t i = 0u; i < 50000u; i++)
      s.submit(i * 200'000ull, false);
    std::printf("A. occluded bench, 10 s: %u own encoders\n", s.own);
    CHECK(s.own >= 40u && s.own <= 41u);
  }
  {
    // B. a game presenting by copy: three flushes and a presenting command buffer a frame
    Sampler s;
    uint64_t now = 0u;
    for (int frame = 0; frame < 600; frame++) {
      for (int f = 0; f < 3; f++) { now += 4 * ms; s.submit(now, false); }
      now += 4 * ms;
      s.submit(now, true);
    }
    std::printf("B. copy presents, 600 frames: %u own encoders\n", s.own);
    CHECK(s.own <= 1u);  // the first flush, before any present: the canary's first mark at once
  }
  {
    // C. the spacing, from each phase of the counter: a mark at t = 0, then a command buffer
    // every 1 ms, none presents
    for (uint32_t phase = 0u; phase < 4u; phase++) {
      Sampler s;
      s.counter = 0u;
      s.submit(0u, false);               // the first own mark (counter 0)
      s.counter += phase;                // the counter's phase from here on
      uint64_t next = 0u;
      for (uint64_t t = 1u; t <= 2000u && !next; t++)
        if (s.submit(t * ms, false))
          next = t * ms;
      std::printf("C. phase %u: next own mark at %llu ms\n", phase, (unsigned long long)(next / ms));
      CHECK(next >= 250 * ms);
      CHECK(next < 254 * ms);
    }
  }
  {
    // D. a finite burst: a fault at tf discards every command buffer submitted in [tf, tf + L);
    // it's reported only if one of them carries a mark. No presents, one every 1 ms.
    auto reported = [] (uint64_t tf, uint64_t len, bool copyPresents) {
      Sampler s;
      bool seen = false;
      for (uint64_t t = 0u; t < 3000u; t++) {
        const uint64_t now = t * ms;
        const bool marked = s.submit(now, copyPresents && t % 16u == 0u);
        if (marked && now >= tf && now < tf + len)
          seen = true;
      }
      return seen;
    };
    // inside the spacing, right after a mark: not reported
    const bool shortBurst = reported(10 * ms, 20 * ms, false);
    std::printf("D. a 20 ms burst 10 ms after a mark, no presents: %s\n", shortBurst ? "reported" : "not reported (the trade-off)");
    CHECK(!shortBurst);
    // longer than the spacing plus 4 command buffers: reported, wherever it starts
    for (uint64_t tf = 0u; tf < 300u; tf += 7u)
      CHECK(reported(tf * ms, 254 * ms, false));
    // with copy presents every 16 ms: any burst of 16 ms or more
    for (uint64_t tf = 0u; tf < 300u; tf += 5u)
      CHECK(reported(tf * ms, 16 * ms, true));
  }
  if (g_fail)
    std::printf("canary_gate_test: %d FAILED\n", g_fail);
  else
    std::printf("canary_gate_test: all passed\n");
  return g_fail ? 1 : 0;
}
