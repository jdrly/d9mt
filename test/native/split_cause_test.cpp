// Native unit test of the pass split causes and the D9MT_PROFILE CAUSE line (driver/mtl/mtl_render_stats.h,
// driver/d3d9/d3d9_stats.h; no Wine, no Metal):
//   clang++ -std=c++17 -I driver/d3d9 test/native/split_cause_test.cpp -o /tmp/sc && /tmp/sc
#include "d3d9_stats.h"

#include <cstdio>
#include <initializer_list>
#include <string>

using namespace dxvk;
using rstats::Cause;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

struct Frame {
  uint64_t rs[rstats::Count] = { };
  rstats::SplitWatch watch;
  int images[2] = { };

  rstats::PassId pass(uint32_t image, uint32_t sub = 0u) const {
    rstats::PassId id;
    id.img[0] = &images[image];
    id.sub[0] = sub;
    return id;
  }
  // A pass closes, the causes happen, and a pass opens and loads.
  void split(std::initializer_list<Cause> causes, const rstats::PassId& next, uint64_t bytes) {
    watch.closed(rs, Cause::None, pass(0u), false);
    for (Cause c : causes)
      watch.note(rs, c);
    watch.reopened(rs, next, watch.causes(), bytes);
  }
  uint64_t splits(uint32_t bucket) const { return rs[rstats::CauseSplits + bucket]; }
  uint64_t splits(Cause cause) const { return splits(uint32_t(cause)); }

  // Every bucket sums to the class the STATS line counts it in.
  bool reconciles() const {
    using namespace rstats;
    const auto sum = [this] (uint32_t table, Cause first, Cause end, uint32_t mixed) {
      uint64_t n = rs[table + mixed];
      for (uint32_t i = uint32_t(first); i < uint32_t(end); i++)
        n += rs[table + i];
      return n;
    };
    bool ok = true;
    for (uint32_t t : { uint32_t(CauseSplits), uint32_t(CauseSplitBytes) }) {
      const bool n = t == CauseSplits;
      const uint64_t submit = sum(t, Cause::SubmitChunk, Cause::XferBuffer, MixedSubmit);
      const uint64_t xfer   = sum(t, Cause::XferBuffer, Cause::ClearColor, MixedXfer);
      const uint64_t clear  = sum(t, Cause::ClearColor, Cause::InitImage, MixedClear);
      const uint64_t other  = sum(t, Cause::InitImage, Cause::Count, MixedOther);
      ok = ok && submit == rs[n ? SplitsSubmit : SplitBytesSubmit] && xfer == rs[n ? SplitsXfer : SplitBytesXfer]
              && clear == rs[n ? SplitsClear : SplitBytesClear]
              && submit + xfer + clear + other == rs[n ? Splits : SplitBytes]
              && (n || other == rs[SplitBytesOther]);
    }
    return ok;
  }
};

static void testBuckets() {
  Frame f;
  uint64_t bytes = 1u, total = 0u;
  for (uint32_t i = 0u; i <= uint32_t(Cause::None); i++, bytes += 7u) {
    f.split({ Cause(i) }, f.pass(0u), bytes);
    CHECK(f.splits(i) == 1u && f.rs[rstats::CauseSplitBytes + i] == bytes);
    CHECK(f.reconciles());
    total += bytes;
  }
  f.split({ Cause::XferCopy, Cause::XferCopy }, f.pass(0u), 5u);   // twice the same: one cause
  CHECK(f.splits(Cause::XferCopy) == 2u);
  total += 5u;

  struct { std::initializer_list<Cause> causes; uint32_t bucket; } mixed[] = {
    { { Cause::XferTexture, Cause::SubmitRt }, rstats::MixedSubmit },
    { { Cause::SubmitRt, Cause::SubmitWait }, rstats::MixedSubmit },
    { { Cause::ClearColor, Cause::XferTexture }, rstats::MixedXfer },
    { { Cause::XferCopy, Cause::XferRestore }, rstats::MixedXfer },
    { { Cause::ClearColor, Cause::ClearDs }, rstats::MixedClear },
    { { Cause::InitImage, Cause::ClearRectDs }, rstats::MixedClear },
    { { Cause::InitImage, Cause::ClearView }, rstats::MixedOther },
  };
  uint64_t want[rstats::CauseBuckets] = { };
  for (const auto& m : mixed) {
    f.split(m.causes, f.pass(0u), 11u);
    total += 11u;
    CHECK(f.splits(m.bucket) == ++want[m.bucket]);
    CHECK(f.reconciles());
  }
  CHECK(f.rs[rstats::SplitBytes] == total);
}

static void testNoSplit() {
  Frame f;
  f.watch.note(f.rs, Cause::SubmitRt);                         // a serial advances before any pass
  f.watch.reopened(f.rs, f.pass(0u), f.watch.causes(), 9u);
  f.split({ Cause::SubmitRt }, f.pass(1u), 9u);                // another image
  f.split({ Cause::SubmitRt }, f.pass(0u, 1u), 9u);            // another layer of it
  f.split({ Cause::ClearColor }, f.pass(0u), 0u);              // nothing loaded
  f.watch.reopened(f.rs, f.pass(0u), f.watch.causes(), 9u);    // only the next pass counts
  CHECK(f.rs[rstats::Splits] == 0u && f.reconciles());
  CHECK(f.rs[rstats::CauseSeen + uint32_t(Cause::SubmitRt)] == 3u);
}

static void testFrameEnd() {
  for (bool passOpen : { false, true }) {
    Frame f;
    f.watch.closed(f.rs, Cause::ClearColor, f.pass(0u), false);
    f.watch.note(f.rs, Cause::ClearColor);
    const uint32_t opened = f.watch.causes();
    f.watch.endFrame(passOpen);
    f.watch.note(f.rs, Cause::SubmitPresent);
    f.watch.note(f.rs, Cause::SubmitDrawable);                 // also a skipped present's
    f.watch.reopened(f.rs, f.pass(0u), opened, 9u);
    // An open pass was the reopening one, before the frame ended; otherwise it is the next frame's.
    CHECK(f.rs[rstats::Splits] == passOpen && f.splits(Cause::ClearColor) == passOpen);
    f.watch.closed(f.rs, Cause::SubmitPresent, f.pass(0u), true);
    f.watch.reopened(f.rs, f.pass(0u), f.watch.causes(), 9u);
    CHECK(f.rs[rstats::Splits] == passOpen && f.reconciles());
  }
}

// The pass open at the frame's end never gets an encoder (its draws were all skipped), so neither
// closed() nor reopened() runs for it: submit() ends the frame instead (commit_guard_test's
// FrameSkipped runs the driver's own submit).
static void testFrameEndSkippedPass() {
  Frame f;
  f.watch.closed(f.rs, Cause::XferTexture, f.pass(0u), false);
  f.watch.note(f.rs, Cause::XferTexture);
  f.watch.endFrame(true);
  f.watch.endFrame(false);
  f.watch.note(f.rs, Cause::SubmitPresent);
  f.watch.reopened(f.rs, f.pass(0u), f.watch.causes(), 9u);
  CHECK(f.rs[rstats::Splits] == 0u && f.rs[rstats::SplitBytes] == 0u && f.reconciles());
}

static void testLine() {
  uint64_t d[rstats::Count] = { };
  d[rstats::Frames] = 60u;
  auto lines = stats::causeLines(3.0, d);
  CHECK(lines.size() == 1u && lines[0] == "CAUSE t=3 frames=60 |");

  const auto set = [&d] (uint32_t table, Cause c, uint64_t n) { d[table + uint32_t(c)] = n; };
  set(rstats::CauseSeen, Cause::SubmitChunk, 4u);
  set(rstats::CauseSeen, Cause::SubmitDrawable, 60u);
  set(rstats::CauseClosed, Cause::XferScale, 2u);
  set(rstats::CauseSplits, Cause::ClearRectDs, 1u);
  set(rstats::CauseSplitBytes, Cause::ClearRectDs, 1ull << 40);
  set(rstats::CauseClosed, Cause::None, 7u);
  d[rstats::CauseSplits + rstats::MixedOther] = 5u;
  d[rstats::CarryPrefixes] = 6u;
  d[rstats::ClearShapes] = 8u;
  d[rstats::ClearShapes + rstats::ClearShapeCount - 1u] = 9u;
  d[rstats::ClearsInpass] = 10u;
  d[rstats::ClearsInpass + 3u] = 11u;
  d[rstats::InpassRejects] = 12u;
  d[rstats::InpassRejects + uint32_t(rstats::InpassReject::Pipeline)] = 13u;
  d[rstats::ClearsInSampled] = 14u;
  d[rstats::ClearsOutSampled] = 15u;
  lines = stats::causeLines(3.0, d);
  CHECK(lines.size() == 1u && lines[0] == "CAUSE t=3 frames=60 | subChunk=4/0/0/0 subDrawable=60/0/0/0"
    " xferScale=0/2/0/0 clrRectDs=0/0/1/1099511627776 none=0/7/0/0 mixOther=0/0/5/0 carryPrefix=6"
    " shapeColorFullPend=8 shapeDsRectTexOpen=9 inpassPend=10 inpassTexOpen=11 rejectDisabled=12"
    " rejectPipeline=13 inpassThenSampled=14 rejectThenSampled=15");

  // Everything at its longest: each line under the log's limit, each field once.
  for (uint64_t& v : d)
    v = ~0ull;
  lines = stats::causeLines(1e6, d);
  size_t fields = 0u;
  for (const std::string& line : lines) {
    CHECK(line.size() <= stats::kCauseLineMax && line.rfind("CAUSE t=1000000 frames=18446744073709551615 | ", 0u) == 0u);
    for (size_t at = line.find(" | "); (at = line.find('=', at + 1u)) != std::string::npos; )
      fields++;
  }
  CHECK(lines.size() > 1u);
  CHECK(fields == rstats::CauseBuckets + 1u + rstats::ClearShapeCount + 4u + uint32_t(rstats::InpassReject::Count) + 2u);

  // Window::take gives one window's difference.
  stats::Window w;
  rstats::Snapshot rs;
  const auto take = [&] (uint64_t t) {
    return w.take(t, rs, { }, { }, { }, { }, { }).causes;
  };
  w.addFrame(1u);
  rs.v[rstats::Frames] = 60u;
  rs.v[rstats::CauseSeen + uint32_t(Cause::SubmitRt)] = 3u;
  CHECK(take(1000000001u)[0] == "CAUSE t=1 frames=60 | subRt=3/0/0/0");
  rs.v[rstats::Frames] = 100u;
  rs.v[rstats::CauseSeen + uint32_t(Cause::SubmitRt)] = 5u;
  CHECK(take(2000000001u)[0] == "CAUSE t=2 frames=40 | subRt=2/0/0/0");
}

int main() {
  testBuckets();
  testNoSplit();
  testFrameEnd();
  testFrameEndSkippedPass();
  testLine();
  if (g_fail) {
    std::printf("%d check(s) failed\n", g_fail);
    return 1;
  }
  std::printf("split_cause_test: OK\n");
  return 0;
}
