// Native unit test for the D9MT_PROFILE STATS line (no Wine, no Metal):
//   clang++ -std=c++17 -I driver/d3d9 test/native/stats_test.cpp -o /tmp/st && /tmp/st
#include "d3d9_stats.h"
#include "d3d9_flush_pacing.h"
#include "../../driver/util/util_flush.cpp"
#include "../backend/mtl_profiler_scope.h"
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <utility>

using namespace dxvk;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

static bool has(const std::string& line, const char* part) {
  return line.find(part) != std::string::npos;
}

static void testFrontend() {
  struct Device {
    int locks = 0, profiled = 0;
    int LockDevice() { return ++locks; }
    int LockDeviceProfiled() { return ++profiled; }
  } device;
  stats::FrontendCounts f;
  auto bind = [&] (uint32_t slot, bool same, bool bound, uint32_t offset, uint32_t stride = 16u) {
    stats::lockAndCount(device, [&] { f.noteStream(slot, same, bound, 0, offset, 16, stride); });
  };
  bind(0, false, true, 0);
  bind(0, true, true, 16);
  bind(0, true, true, 32);
  bind(0, true, true, 0);
  bind(1, true, true, 16);
  bind(2, true, true, 16);
  bind(2, true, true, 16, 8);
  bind(3, true, true, 16);
  bind(3, false, false, 0);
  bind(4, true, true, 16);
  bind(4, false, true, 0);
  bind(5, true, true, 16);
  f.noteDraw(31, true, false, 0);
  f.noteDraw(~0u, true, false, 0);
  CHECK(f.pending == 0);

  rstats::Snapshot rs;
  const bool enabled = backend::prof::g_profEnabled;
  rstats::countDrawArgs(enabled, rs.v, 4);
  rstats::countDrawArgs(enabled, rs.v, 2);
  enum class Kind { Cbv, Texture, Sampler };
  struct Word { Kind kind; uint8_t reg; };
  const Word words[] = { {Kind::Cbv, 0}, {Kind::Texture, 1}, {Kind::Sampler, 2} };
  auto build = [&] (uint32_t stage, bool reusable, uint32_t c, uint32_t t, uint32_t s) {
    rstats::countAbBuild(enabled, rs.v, stage, reusable, words, c, t, s);
  };
  build(0, false, 2, 0, 0);
  build(0, true, 1, 0, 0);
  build(0, true, 2, 2, 0);
  build(1, true, 0, 0, 4);
  build(0, true, 2, 0, 0);
  build(1, true, 4, 1, 2);
  CHECK(enabled == hitch::g_enabled);
  if (!enabled) {
    CHECK(device.locks == 12 && !device.profiled);
    CHECK(!f.streamCalls && !f.streamBinds && !f.offsetOnly && !f.fusedCandidates);
    for (auto v : rs.v) CHECK(v == 0);
    return;
  }
  CHECK(!device.locks && device.profiled == 12);
  CHECK(f.streamCalls == 12 && f.streamBinds == 10 && f.offsetOnly == 7 && f.fusedCandidates == 2);
  bind(0, true, true, 16);
  bind(1, true, true, 16);
  bind(2, true, true, 16);
  f.noteDraw(7, false, false, 2);
  bind(0, true, true, 16);
  f.noteDraw(1, true, true, 0);
  CHECK(f.fusedCandidates == 3);
  CHECK(rs.v[rstats::DrawArgs] == 6 && rs.v[rstats::AbBuild] == 6);
  CHECK(rs.v[rstats::AbAvoidVs] == 1 && rs.v[rstats::AbAvoidPs] == 1);
}

// The device's flush decisions (ConsiderFlush, ExecuteFlush) over frames of recorded chunks, with
// the driver's own tracker and pacer.
struct FlushFrames {
  using Origin = stats::FlushOrigin;
  GpuFlushType maxType;
  GpuFlushTracker tracker;
  FlushPacer pacer;
  uint64_t chunk = 0u, submission = 0u;
  stats::FlushCounts counts;

  FlushFrames(bool flushCap, bool paced)
  : maxType(flushCap ? GpuFlushType::ImplicitStrongHint : GpuFlushType::ImplicitWeakHint), tracker(maxType), pacer(paced) { }

  void flush(Origin origin) {   // the device's ExecuteFlush
    counts.noteFlushed(origin);
    pacer.noteFlush(origin);
    tracker.notifyFlush(++chunk, ++submission);
  }
  void consider(GpuFlushType type, Origin origin) {
    GpuFlushDecision decision;
    const bool held  = pacer.hold(type, origin);
    const bool flushes = !held && tracker.considerFlush(type, chunk, uint32_t(submission), &decision);
    if (held)
      decision = tracker.describe(GpuFlushVerdict::Held, chunk, uint32_t(submission));
    CHECK(decision.accepted() == flushes);
    counts.noteHint(origin, decision);
    if (flushes)
      flush(origin);
    else
      counts.noteRefused(origin, type > maxType);
  }
  void frame(bool presentFlushes = true) {
    for (int target = 0; target < 5; target++) {
      for (int i = 0; i < 5; i++) {
        chunk++;
        consider(GpuFlushType::ImplicitWeakHint, Origin::ChunkFull);
      }
      consider(GpuFlushType::ImplicitStrongHint, Origin::RenderTarget);
    }
    chunk += 4;
    consider(GpuFlushType::ImplicitStrongHint, Origin::EndScene);
    pacer.beginPresent();
    if (presentFlushes)
      flush(Origin::Present);
  }
  uint64_t take(Origin origin) { return std::exchange(counts.flushed[uint32_t(origin)], 0u); }
};

static void testFlushPacing() {
  using Origin = stats::FlushOrigin;
  for (bool cap : { true, false }) {
    FlushFrames paced(cap, true);
    paced.frame();   // before the first Present nothing is held
    CHECK(paced.take(Origin::RenderTarget) == 5u && paced.take(Origin::EndScene) == 1u);
    paced.take(Origin::Present);
    for (int i = 0; i < 3; i++) {
      paced.frame();
      CHECK(paced.take(Origin::RenderTarget) == 1u);
      CHECK(paced.take(Origin::EndScene) == 0u);
      CHECK(paced.take(Origin::Present) == 1u);
    }

    // The generic pacing, which is also the failing control for the counts above.
    FlushFrames generic(cap, false);
    for (int i = 0; i < 4; i++) {
      generic.frame();
      CHECK(generic.take(Origin::RenderTarget) == 5u);
      CHECK(generic.take(Origin::EndScene) == 1u);
      CHECK(generic.take(Origin::Present) == 1u);
    }
  }

  // Presents without a flush (a minimized window): one frame later every hint submits again, until
  // a Present flushes.
  FlushFrames hidden(true, true);
  hidden.frame();
  hidden.frame(false);
  hidden.take(Origin::RenderTarget);
  hidden.take(Origin::EndScene);
  for (int i = 0; i < 2; i++) {
    hidden.frame(false);
    CHECK(hidden.take(Origin::RenderTarget) == 5u && hidden.take(Origin::EndScene) == 1u);
  }
  hidden.frame();
  hidden.take(Origin::RenderTarget);
  hidden.frame();
  CHECK(hidden.take(Origin::RenderTarget) == 1u);

  // A refused hint leaves the frame's one submit to the next; the other flushes are never held.
  FlushFrames f(true, true);
  f.flush(Origin::Present);
  f.chunk++;
  f.consider(GpuFlushType::ImplicitStrongHint, Origin::RenderTarget);
  CHECK(f.take(Origin::RenderTarget) == 0u);
  f.chunk += 3;
  f.consider(GpuFlushType::ImplicitStrongHint, Origin::RenderTarget);
  CHECK(f.take(Origin::RenderTarget) == 1u);
  for (Origin origin : { Origin::Throttle, Origin::Wait, Origin::Query, Origin::Other }) {
    f.chunk += 20;
    f.consider(GpuFlushType::ImplicitSynchronization, origin);
    f.chunk += 20;
    f.consider(GpuFlushType::ImplicitStrongHint, origin);
    CHECK(f.take(origin) == 2u);
  }
  CHECK(!f.pacer.hold(GpuFlushType::ImplicitWeakHint, Origin::RenderTarget));
  CHECK(!f.pacer.hold(GpuFlushType::ImplicitWeakHint, Origin::EndScene));

  // Polls submit after a held hint, and only then.
  for (bool swtor : { true, false }) {
    FlushFrames p(true, swtor);
    p.flush(Origin::Present);
    CHECK(!p.pacer.held());
    p.consider(GpuFlushType::ImplicitStrongHint, Origin::EndScene);
    CHECK(p.pacer.held() == swtor);
    p.flush(Origin::Wait);
    CHECK(!p.pacer.held());
    p.flush(Origin::RenderTarget);
    CHECK(!p.pacer.held());
    p.consider(GpuFlushType::ImplicitStrongHint, Origin::RenderTarget);
    CHECK(p.pacer.held() == swtor);
    p.flush(Origin::Present);
    CHECK(!p.pacer.held());
  }
}

// GpuFlushTracker::considerFlush as it was before it had verdicts.
struct PlainTracker {
  GpuFlushType maxType, missed = GpuFlushType::None;
  uint64_t chunk = 0u, submission = 0u;
  bool consider(GpuFlushType type, uint64_t chunkId, uint32_t complete) {
    const uint32_t chunks = uint32_t(chunkId - chunk);
    if (!chunks)
      return false;
    if (type > maxType)
      return false;
    type = std::min(type, missed);
    if (type != GpuFlushType::ImplicitSynchronization)
      missed = type;
    if (type == GpuFlushType::ExplicitFlush)
      return true;
    if (type == GpuFlushType::ImplicitStrongHint)
      return chunks >= 3u;
    if (type == GpuFlushType::ImplicitWeakHint && chunks < 6u)
      return false;
    const uint32_t pending = uint32_t(submission - complete);
    return pending < 2u || chunks >= std::min(20u, pending * 3u);
  }
};

static void testFlushVerdicts() {
  using Verdict = GpuFlushVerdict;
  constexpr auto Weak = GpuFlushType::ImplicitWeakHint, Strong = GpuFlushType::ImplicitStrongHint,
    Sync = GpuFlushType::ImplicitSynchronization, Explicit = GpuFlushType::ExplicitFlush;
  // One hint, chunks after the last flush, with pending submissions.
  const auto one = [] (GpuFlushType type, uint32_t chunks, uint32_t pending, Verdict verdict,
                       GpuFlushType cap = GpuFlushType::ImplicitWeakHint) {
    GpuFlushTracker tracker(cap);
    tracker.notifyFlush(100u, 50u);
    GpuFlushDecision d;
    const bool flushed = tracker.considerFlush(type, 100u + chunks, 50u - pending, &d);
    CHECK(d.verdict == verdict && d.accepted() == flushed && !d.promoted);
    CHECK(d.chunks == chunks && d.pending == pending);
  };
  one(Explicit, 1u, 9u, Verdict::Explicit);
  one(Strong, 3u, 9u, Verdict::Strong);
  one(Strong, 2u, 0u, Verdict::StrongDelta);
  one(Weak, 5u, 0u, Verdict::WeakDelta);
  one(Weak, 6u, 1u, Verdict::LowPending);
  one(Weak, 8u, 3u, Verdict::Backlog);
  one(Weak, 9u, 3u, Verdict::ChunkDelta);
  one(Weak, 19u, 30u, Verdict::Backlog);
  one(Weak, 20u, 30u, Verdict::ChunkDelta);
  one(Sync, 1u, 1u, Verdict::LowPending);
  one(Sync, 5u, 2u, Verdict::Backlog);
  one(Sync, 6u, 2u, Verdict::ChunkDelta);
  one(Weak, 0u, 0u, Verdict::NoChunk);
  one(Weak, 0u, 0u, Verdict::Cap, Strong);
  one(Weak, 30u, 0u, Verdict::Cap, Strong);

  // A refused strong hint promotes the weak ones after it, until a flush.
  GpuFlushTracker t(Weak);
  GpuFlushDecision d;
  CHECK(!t.considerFlush(Strong, 1u, 0u, &d) && d.verdict == Verdict::StrongDelta && !d.promoted);
  CHECK(!t.considerFlush(Strong, 2u, 0u, &d) && d.verdict == Verdict::StrongDelta && !d.promoted);
  CHECK(!t.considerFlush(Weak, 2u, 0u, &d) && d.verdict == Verdict::StrongDelta && d.promoted);
  CHECK(t.considerFlush(Sync, 2u, 0u, &d) && d.verdict == Verdict::LowPending && !d.promoted);
  CHECK(t.considerFlush(Weak, 3u, 0u, &d) && d.verdict == Verdict::Strong && d.promoted);
  t.notifyFlush(3u, 1u);
  CHECK(!t.considerFlush(Weak, 6u, 0u, &d) && d.verdict == Verdict::WeakDelta && !d.promoted);

  // Asking for the verdict changes no answer.
  std::mt19937 rng(1u);
  for (GpuFlushType cap : { Weak, Strong, Explicit }) {
    GpuFlushTracker with(cap), without(cap);
    PlainTracker plain { cap };
    uint64_t chunk = 0u, submission = 0u, complete = 0u;
    for (int i = 0; i < 200000; i++) {
      chunk += rng() % 3u;
      complete += rng() % 8u == 0u && complete < submission ? 1u : 0u;
      const GpuFlushType type = GpuFlushType(rng() % 16u ? 1u + rng() % 3u : 0u);
      const bool flushed = plain.consider(type, chunk, uint32_t(complete));
      CHECK(with.considerFlush(type, chunk, uint32_t(complete), &d) == flushed && d.accepted() == flushed);
      CHECK(without.considerFlush(type, chunk, uint32_t(complete)) == flushed);
      CHECK(with.getPendingType() == plain.missed && without.getPendingType() == plain.missed);
      if (flushed) {
        with.notifyFlush(chunk, ++submission);
        without.notifyFlush(chunk, submission);
        plain.chunk = chunk;
        plain.submission = submission;
        plain.missed = GpuFlushType::None;
      }
    }
  }
}

// The HINT line, and the verdicts against the counts STATS prints.
static void testHintLine() {
  using Origin = stats::FlushOrigin;
  for (bool cap : { true, false }) {
    for (bool paced : { true, false }) {
      FlushFrames f(cap, paced);
      for (int i = 0; i < 4; i++)
        f.frame();
      f.flush(Origin::Wait);
      uint64_t capped = 0u, held = 0u;
      for (uint32_t o = 0u; o < uint32_t(Origin::Count); o++) {
        uint64_t accepted = 0u, refused = 0u;
        for (uint32_t v = 0u; v < uint32_t(GpuFlushVerdict::Count); v++) {
          const auto& h = f.counts.hints[o][v];
          (GpuFlushDecision { GpuFlushVerdict(v) }.accepted() ? accepted : refused) += h.n;
          capped += GpuFlushVerdict(v) == GpuFlushVerdict::Cap  ? h.n : 0u;
          held   += GpuFlushVerdict(v) == GpuFlushVerdict::Held ? h.n : 0u;
        }
        const bool forced = Origin(o) == Origin::Present || Origin(o) == Origin::Wait;
        CHECK(refused == f.counts.refused[o]);
        CHECK(forced ? accepted == 0u && f.counts.flushed[o] != 0u : accepted == f.counts.flushed[o]);
      }
      CHECK(capped == f.counts.capped);
      CHECK((capped != 0u) == cap && (held != 0u) == paced);
    }
  }

  stats::FlushCounts last, now;
  last.noteFlushed(Origin::Present);
  last.noteHint(Origin::ChunkFull, { GpuFlushVerdict::Backlog, false, 7u, 3u });
  now = last;
  CHECK(stats::hintLines(1.0, 60u, now, last).empty());
  now.noteHint(Origin::ChunkFull, { GpuFlushVerdict::Strong, true, 4u, 2u });
  now.noteHint(Origin::ChunkFull, { GpuFlushVerdict::Strong, false, 3u, 1u });
  now.noteFlushed(Origin::ChunkFull);
  now.noteFlushed(Origin::ChunkFull);
  now.noteHint(Origin::EndScene, { GpuFlushVerdict::StrongDelta, false, 2u, 0u });
  now.noteRefused(Origin::EndScene, false);
  now.noteFlushed(Origin::Present);
  const auto lines = stats::hintLines(2.0, 60u, now, last);
  CHECK(lines.size() == 1u && lines[0] == "HINT t=2 presents=60 | chunkAcceptStrong=2/1/7/3"
    " endSceneRefuseStrongDelta=1/0/2/0 presentForced=1/0/0/0");
}

static void testPackAndCarryLines() {
  uint64_t d[rstats::Count] = { };
  CHECK(stats::csPackLines(1.0, d).empty() && stats::carryLines(1.0, d).empty());
  d[rstats::Frames] = 2u;
  rstats::CsTally tally;
  tally.note(rstats::CsFamily::Draw, 1u, 48u);
  tally.note(rstats::CsFamily::State, 1u, 80u);
  tally.note(rstats::CsFamily::Draw, 0u, 100u);
  tally.reason = rstats::CsDispatch::Full;
  rstats::countCsChunk(d, tally, 16384u - 100u);
  auto lines = stats::csPackLines(1.0, d);
  CHECK(lines.size() == 1u && lines[0] == "CSPACK t=1 frames=2 | draw=1/68 state=1/32 full=1/16284");
  rstats::countCarry(d, rstats::Cause::SubmitEndScene, rstats::CarryOutcome::Carried, true);
  rstats::countCarry(d, rstats::Cause::SubmitEndScene, rstats::CarryOutcome::Carried, false);
  rstats::countCarry(d, rstats::Cause::SubmitCarried, rstats::CarryOutcome::FrameDone, true);
  lines = stats::carryLines(1.0, d);
  CHECK(lines.size() == 1u && lines[0] == "CARRY t=1 frames=2 | endSceneCarried=2/1 carriedFrameDone=1/1");
  // every field at its longest: each once, in lines the log keeps whole
  for (uint64_t& v : d)
    v = ~0ull;
  stats::FlushCounts all;
  for (auto& o : all.hints) for (auto& h : o) h = { ~0ull, ~0ull, ~0ull, ~0ull };
  size_t fields = 0u;
  for (const auto& more : { stats::csPackLines(1e6, d), stats::carryLines(1e6, d), stats::hintLines(1e6, 1u, all, { }) }) {
    for (const std::string& line : more) {
      CHECK(line.size() <= stats::kCauseLineMax);
      fields += std::count(line.begin(), line.end(), '=') - 2u;
    }
  }
  CHECK(fields == 15u + 14u * 10u + 11u * 11u);
}

// SetShaderConstantB as the device counts it: only a value that changes is a change.
static void testBoolWrites() {
  stats::ConstCounts cc;
  uint32_t bits = 0u;
  for (int value : { 1, 2, 0, 0 }) {   // true, another true, false, false again
    cc.noteWrite(1u, cc.noteBools(1u, &bits, 3u, &value, 1u));
    bits = value ? bits | (1u << 3u) : bits & ~(1u << 3u);
  }
  CHECK(cc.writes[1] == 4u && cc.changed[1] == 2u && cc.changedBytes[1] == 8u);
  CHECK(!cc.writes[0] && !cc.changed[0] && !cc.changedBytes[0]);
}

static void checkLines(const stats::Window::Lines& lines) {
  std::printf("%s\n%s\n", lines.stats.c_str(), lines.elig.c_str());
  CHECK(lines.stats.size() + hitch::stampSuffix("23:59:59.999").size() < 960);
  CHECK(lines.elig.size() < 960);
  CHECK(!has(lines.stats, "drawCalls=") && !has(lines.stats, "splitMiBSubmit="));
}

static void testGpuTimes() {
  using rstats::GpuTime;
  struct Time { uint64_t number; double ms; uint32_t status; };   // WMTFrameTime's fields
  rstats::GpuTimes times;
  CHECK(stats::gpuFields(times.take())
        == " | gpuMs=n/a gpuSamples=0 gpuFrames=n/a");

  // 24 frames, the first and the tenth not one presented frame's work, reported three frames late
  // and in pairs the wrong way round; one of each loss.
  std::vector<Time> done;
  for (uint64_t frame = 1; frame <= 24; frame++) {
    CHECK(times.number() == frame);
    const GpuTime status = frame == 5 ? GpuTime::Missing : frame == 6 ? GpuTime::Overflow
                         : frame == 7 ? GpuTime::Error : GpuTime::Ok;
    done.push_back({ frame, status == GpuTime::Ok ? double(frame) : 0.0, uint32_t(status) });
    times.endFrame(frame != 1 && frame != 10);
    if (frame >= 4 && frame % 2 == 0) {
      const Time pair[] = { done[frame - 3], done[frame - 4] };
      times.add(pair, 2);
    }
  }
  const std::string line = stats::gpuFields(times.take());
  std::printf("%s\n", line.c_str());
  // 22 reported: 2 to 4, 8, 9 and 11 to 22
  CHECK(line == " | gpuMs=14.00/22.00/22.00 gpuSamples=17 gpuFrames=2/22 gpuMiss=1 gpuOver=1 gpuErr=1 gpuGap=2");
  CHECK(times.take().ms.empty());   // the next window starts empty

  const Time unknown = { 25, 1.0, uint32_t(GpuTime::Count) };
  times.add(&unknown, 1);
  CHECK(times.take().ms.empty());
}

int main(int, char** argv) {
  testFrontend();
  if (!hitch::g_enabled) {
    if (g_fail) return 1;
    setenv("D9MT_PROFILE", "1", 1);
    execv(argv[0], argv);
    return 1;
  }
  testFlushPacing();
  testFlushVerdicts();
  testHintLine();
  testPackAndCarryLines();
  testBoolWrites();
  constexpr uint64_t ms = 1000000u;
  stats::Window w;
  uint64_t t = 5000u * ms;

  CHECK(!w.addFrame(t));  // the first Present only starts the clock

  // 57 frames of 16 ms, one of 40 ms and one of 60 ms: 1.012 s, due at
  // the frame that crosses the second.
  bool due = false;
  for (int i = 0; i < 59; i++) {
    t += (i == 20 ? 40u : i == 40 ? 60u : 16u) * ms;
    due = w.addFrame(t);
    CHECK(due == (i == 58));
  }

  rstats::Snapshot rs;
  rs.v[rstats::Frames]        = 60u;
  rs.v[rstats::RenderPasses]  = 60u * 30u;
  rs.v[rstats::PassesSkipped] = 60u * 2u;
  rs.v[rstats::CmdBufs]       = 60u * 13u;
  rs.v[rstats::Draws]         = 60u * 1500u;
  rs.v[rstats::LoadLoad]      = 60u * 12u;
  rs.v[rstats::StoreDontCare] = 60u * 6u;
  rs.v[rstats::BytesSaved]    = 60u * (32u << 20);
  rs.v[rstats::AttNs]         = 2024000u;   // 2.024 ms in a 1.012 s window: 2 ms per second
  rs.v[rstats::ClearsFolded]  = 60u * 6u;
  rs.v[rstats::ClearPasses]   = 60u * 1u;
  rs.v[rstats::Splits]        = 60u * 8u;
  rs.v[rstats::SplitsSubmit]  = 60u * 6u;
  rs.v[rstats::SplitsClear]   = 60u * 2u;
  rs.v[rstats::SplitBytes]    = 60ull * (420ull << 20);
  // #80: the same bytes by reason, 315 + 0 + 105 + 0 = 420 MiB a frame
  rs.v[rstats::SplitBytesSubmit] = 60ull * (315ull << 20);
  rs.v[rstats::SplitBytesClear]  = 60ull * (105ull << 20);
  // #127: the clear paths
  rs.v[rstats::ClearsOpen]     = 60u * 2u;
  rs.v[rstats::ClearsPending]  = 60u * 1u;
  rs.v[rstats::ClearsRect]     = 30u;
  rs.v[rstats::ClearsRectDs]   = 60u * 3u;
  rs.v[rstats::ClearsRectDsIn] = 60u * 2u;
  rs.v[rstats::VisitsKept]     = 60u * 4u;
  rs.v[rstats::DsDropped]      = 60u * 1u;
  rs.v[rstats::ClearsHeld]        = 60u * 5u;
  rs.v[rstats::ClearsHeldRun]     = 60u * 2u;
  rs.v[rstats::ClearsHeldDropped] = 60u * 3u;
  rs.v[rstats::CopiesUnread]      = 60u;
  rs.v[rstats::CopiesLate]        = 1u;
  stats::CompileTotals ct;
  ct.shaders = 3u; ct.psos = 2u; ct.waits = 1u; ct.waitsNs = 12500000u;
  stats::Extra extra;
  extra.allocBytes = 5000ull << 20;

  // Front-end flush requests (d9mt #127): 59 Presents in this window.
  stats::FlushCounts fc;
  for (int i = 0; i < 59 * 3; i++) fc.noteFlushed(stats::FlushOrigin::ChunkFull);
  for (int i = 0; i < 59 * 21; i++) fc.noteRefused(stats::FlushOrigin::ChunkFull, false);
  for (int i = 0; i < 59; i++) fc.noteFlushed(stats::FlushOrigin::Present);
  for (int i = 0; i < 59 * 2; i++) fc.noteRefused(stats::FlushOrigin::Buffer, true);
  fc.noteFlushed(stats::FlushOrigin::Other);
  CHECK(fc.flushed[uint32_t(stats::FlushOrigin::ChunkFull)] == 59u * 3u);
  CHECK(fc.refused[uint32_t(stats::FlushOrigin::ChunkFull)] == 59u * 21u);
  CHECK(fc.refused[uint32_t(stats::FlushOrigin::Buffer)] == 59u * 2u);
  CHECK(fc.flushed[uint32_t(stats::FlushOrigin::Buffer)] == 0u);
  CHECK(fc.capped == 59u * 2u);            // only the refusals above the cap

  // Shader constants (d9mt #127): per stage, writes/changed and uploads with bytes and padding.
  stats::ConstCounts cc;
  for (int i = 0; i < 59 * 4; i++) cc.noteWrite(0u, (i % 4) != 0);       // VS: 4 writes, 3 changed
  for (int i = 0; i < 59 * 2; i++) cc.noteWrite(1u, true);                // PS: 2 writes, both changed
  for (int i = 0; i < 59 * 2; i++) cc.noteUpload(0u, 3584u, 4096u);       // VS: 2 uploads, 4 KiB each, 0.5 KiB padding
  for (int i = 0; i < 59; i++)     cc.noteUpload(1u, 256u, 256u);         // PS: 1 upload, 0.25 KiB, no padding
  CHECK(cc.writes[0] == 59u * 4u && cc.changed[0] == 59u * 3u && cc.changed[1] == 59u * 2u);
  CHECK(cc.uploadBytes[0] == 59u * 8192u && cc.padBytes[0] == 59u * 1024u && cc.padBytes[1] == 0u);
  // The spec data (C10): 4 uploads of 80 bytes a Present (constUploadAlign16), and 59 ring wraps
  // in the window, which the device sums over its rings into `wraps` when it copies the counts.
  for (int i = 0; i < 59 * 4; i++) cc.noteSpecUpload(80u);
  cc.wraps = 59u;
  CHECK(cc.specUploads == 59u * 4u && cc.specBytes == 59u * 320u);

  // Lock waits: window totals by what for and how; a Readback never counts as a buffer Lock.
  stats::LockWaitCounts lw;
  lw.noteWait(stats::LockWait::StaticBuffer, false, 1500000u);   // CS sync, 1.5 ms
  lw.noteWait(stats::LockWait::StaticBuffer, true,  4000000u);   // GPU, 4 ms
  lw.noteWait(stats::LockWait::Buffer,       true,  250000u);    // GPU, 0.25 ms
  lw.noteWait(stats::LockWait::Readback,     true,  2000000u);   // a readback, 2 ms
  lw.demoted = 1u;
  CHECK(lw.cs == 1u && lw.gpu == 2u && lw.staticBuffer == 2u && lw.readback == 1u);
  CHECK(lw.csNs == 1500000u && lw.gpuNs == 4250000u && lw.readbackNs == 2000000u);

  const struct { uint64_t number; double ms; uint32_t status; } gpu = { 1u, 7.125, 0u };
  rstats::GpuTimes gpuTimes;
  gpuTimes.add(&gpu, 1u);
  extra.gpu = gpuTimes.take();
  auto lines = w.take(t, rs, ct, extra, fc, cc, lw);
  const auto& line = lines.stats;
  checkLines(lines);
  CHECK(has(line, "STATS t=1 fps=58.3 "));
  CHECK(has(line, " ms=17.2/60.0/60.0 slow33=2 slow50=1 "));
  CHECK(has(line, "| rp=30.0 skip=2.0 cb=13.0 draws=1500 "));
  CHECK(has(line, "| ld=12.0 clr=0.0 ldDc=0.0 st=0.0 stDc=6.0 rsv=0.0 restore=0.0 savedMiB=32.0 "));
  CHECK(has(line, " savedMiB=32.0 attMs=2.00 clrFold=6.0 clrPass=1.0 | sh=3 "));
  CHECK(has(line, "| sh=3 pso=2 wait=1/12.5ms | allocMiB=5000 att=on"));
  CHECK(has(line, " att=on | split=8.0 splitSubmit=6.0 splitXfer=0.0 splitClear=2.0 splitMiB=420.0"));
  CHECK(has(line, " splitMiB=420.0 carried=0.0 carryRefused=0.0 carryCap=0.0"
                  " | flushChunk=3.0/21.0 flushRt=0.0/0.0 flushDs=0.0/0.0 flushEndScene=0.0/0.0"
                  " flushTex=0.0/0.0 flushBuf=0.0/2.0 flushThrottle=0.0/0.0 flushWait=0.0/0.0"
                  " flushQuery=0.0/0.0 flushPresent=1.0/0.0 flushOther=0.0/0.0 flushCapped=2.0"
                  " | constVs=4.0/3.0 constPs=2.0/2.0 upVs=2.0 upVsKiB=8.0 upVsPadKiB=1.0"
                  " upPs=1.0 upPsKiB=0.2 upPsPadKiB=0.0"));
  CHECK(has(line, " upPs=1.0 upPsKiB=0.2 upPsPadKiB=0.0 upSpec=4.0 upSpecKiB=0.3 upWrap=1.00"
                  " | lockCs=1/1.50ms lockGpu=2/4.25ms lockStatic=2 demoted=1 readWait=1/2.00ms"
                  " | gpuMs=7.12/7.12/7.12 gpuSamples=1 gpuFrames=1/1"));
  { // #80: countSplit (splitCheck's classification) picks the first reason that holds, and the
    // reasons' bytes add up to SplitBytes.
    uint64_t c[rstats::Count] = { };
    rstats::countSplit(c, true,  true,  true,  100u);    // a submit wins
    rstats::countSplit(c, false, true,  true,  20u);     // then a transfer
    rstats::countSplit(c, false, false, true,  3u);      // then a clear
    rstats::countSplit(c, false, false, false, 4000u);   // the rest
    rstats::countSplit(c, true,  false, false, 1u);
    CHECK(c[rstats::Splits] == 5u && c[rstats::SplitsSubmit] == 2u);
    CHECK(c[rstats::SplitsXfer] == 1u && c[rstats::SplitsClear] == 1u);
    CHECK(c[rstats::SplitBytesSubmit] == 101u && c[rstats::SplitBytesXfer] == 20u);
    CHECK(c[rstats::SplitBytesClear] == 3u && c[rstats::SplitBytesOther] == 4000u);
    CHECK(c[rstats::SplitBytesSubmit] + c[rstats::SplitBytesXfer] + c[rstats::SplitBytesClear]
          + c[rstats::SplitBytesOther] == c[rstats::SplitBytes]);
    CHECK(c[rstats::SplitBytes] == 4124u && c[rstats::Draws] == 0u);
  }
  CHECK(lines.elig == "ELIG t=1 | drawCalls=0 streamCalls=0 streamBinds=0 offsetOnly=0 offsetToDraw=0 chunkRetry=1416"
    " changedVsB=0 copiedVsB=422912 changedPsB=0 copiedPsB=15104 drawArgs=0 abBuild=0 abAvoidVs=0 abAvoidPs=0 newPairs=0"
    " | splitMiBSubmit=315.0 splitMiBXfer=0.0 splitMiBClear=105.0 splitMiBOther=0.0"
    " | clrOpen=2.0 clrPending=1.0 clrViewFull=0.0 clrRect=0.5 clrRectDs=3.0 clrRectDsIn=2.0 visitKept=4.0 dsDrop=1.0"
    " clrHeld=5.0 clrHeldRun=2.0 clrHeldDrop=3.0 copyUnread=1.0 copyLate=1");

  // The next window reports deltas only, and a negative saving (restores).
  for (int i = 0; i < 63; i++) {
    due = w.addFrame(t += 16u * ms);
    CHECK(due == (i == 62));
  }
  rs.v[rstats::Frames] += 61u;
  rs.v[rstats::Restores] += 61u;
  rs.v[rstats::SplitBytes]      += 61ull << 20;   // 1 MiB a frame, all of it after a view change
  rs.v[rstats::SplitBytesOther] += 61ull << 20;
  rs.v[rstats::BytesSaved] -= 61u * (1u << 20);
  extra.att = "live-off";
  for (int i = 0; i < 63 * 2; i++) fc.noteFlushed(stats::FlushOrigin::Wait);
  for (int i = 0; i < 63; i++) cc.noteWrite(1u, false);
  lw.noteWait(stats::LockWait::Buffer, false, 500000u);
  const uint32_t old[] = { 0, 0, 0x7fc00000, 0, 0, 0, 0, 0 };
  const uint32_t data[] = { 0, 0x80000000, 0x7fc00000, 0, 0, 3, 0, 0 };
  cc.noteVectors(0, old, data, 2);
  cc.noteVectors(1, data, data, 2);
  const uint32_t bits[] = { 0x80000000, 0 };
  const int values[] = { 2, 1 };
  CHECK(cc.noteBools(1, bits, 31, values, 2));
  cc.noteUpload(0, 48, 256);
  cc.noteUpload(1, 32, 32);
  extra.frontend.drawCalls = 3;
  extra.frontend.noteStream(0, true, true, 0, 16, 16, 16);
  extra.frontend.noteDraw(1, true, false, 0);
  rs.v[rstats::DrawArgs] = 2;
  rs.v[rstats::AbBuild] = 3;
  rs.v[rstats::AbAvoidPs] = 2;
  rs.v[rstats::NewPairs] = 4;
  lines = w.take(t, rs, ct, extra, fc, cc, lw);
  CHECK(lines.elig == "ELIG t=2 | drawCalls=3 streamCalls=1 streamBinds=1 offsetOnly=1 offsetToDraw=1 chunkRetry=0"
    " changedVsB=8 copiedVsB=48 changedPsB=4 copiedPsB=32 drawArgs=2 abBuild=3 abAvoidVs=0 abAvoidPs=2 newPairs=4"
    " | splitMiBSubmit=0.0 splitMiBXfer=0.0 splitMiBClear=0.0 splitMiBOther=1.0"
    " | clrOpen=0.0 clrPending=0.0 clrViewFull=0.0 clrRect=0.0 clrRectDs=0.0 clrRectDsIn=0.0 visitKept=0.0 dsDrop=0.0"
    " clrHeld=0.0 clrHeldRun=0.0 clrHeldDrop=0.0 copyUnread=0.0 copyLate=0");
  checkLines(lines);
  // The flush fields are this window's only: 63 Presents, nothing carried over.
  CHECK(has(line, " | flushChunk=0.0/0.0 flushRt=0.0/0.0 "));
  CHECK(has(line, " flushBuf=0.0/0.0 flushThrottle=0.0/0.0 flushWait=2.0/0.0 "));
  CHECK(has(line, " flushPresent=0.0/0.0 flushOther=0.0/0.0 flushCapped=0.0"));
  CHECK(has(line, " | constVs=0.0/0.0 constPs=1.0/0.0 upVs=0.0 upVsKiB=0.0 upVsPadKiB=0.0 upPs=0.0 "));
  CHECK(has(line, " upSpec=0.0 upSpecKiB=0.0 upWrap=0.00 | "));
  CHECK(has(line, " splitMiB=1.0 "));
  CHECK(has(line, " ms=16.0/16.0/16.0 slow33=0 slow50=0 "));
  CHECK(has(line, " rp=0.0 "));
  CHECK(has(line, " restore=1.0 savedMiB=-1.0 attMs=0.00 clrFold=0.0 clrPass=0.0 "));
  CHECK(has(line, "| sh=0 pso=0 wait=0/0.0ms "));
  CHECK(has(line, " att=live-off"));
  // The lock waits are this window's only too.
  CHECK(has(line, " | lockCs=1/0.50ms lockGpu=0/0.00ms lockStatic=0 demoted=0 readWait=0/0.00ms"));

  CHECK(std::abs(w.seconds(t) - 2.02) < 0.01);
  CHECK(w.addFrame(t += stats::Window::PeriodNs));
  constexpr uint64_t large = 10000000000000000000ull;
  extra.frontend = { large, large, large, large, large };
  fc.flushed[uint32_t(stats::FlushOrigin::ChunkFull)] += large;
  for (unsigned stage : { 0u, 1u }) {
    cc.changedBytes[stage] += large;
    cc.uploadBytes[stage] += large;
  }
  for (auto counter : { rstats::DrawArgs, rstats::AbBuild, rstats::AbAvoidVs, rstats::AbAvoidPs,
                        rstats::NewPairs })
    rs.v[counter] += large;
  lw.readback += large;
  lines = w.take(t, rs, ct, extra, fc, cc, lw);
  checkLines(lines);
  CHECK(has(line, "STATS t=3 ") && has(line, " readWait=10000000000000000000/0.00ms"));
  CHECK(has(lines.elig, "ELIG t=3 | drawCalls=9999999999999999997 streamCalls=9999999999999999999 "));

  testGpuTimes();

  // RESTORE: what the restores were for, per second and for the session.
  {
    rstore::Log log;
    rstore::Key shadow;
    shadow.format = 260u; shadow.width = shadow.height = 2048u;
    shadow.aspects = rstore::AspectStencil;
    shadow.reason = rstore::Reason::Sample; shadow.api = rstore::Api::Draw;
    rstore::Key scene;
    scene.format = 80u; scene.width = 3840u; scene.height = 2160u;
    scene.aspects = rstore::AspectColor;
    scene.reason = rstore::Reason::Copy; scene.api = rstore::Api::StretchRect;
    rstore::Key part = shadow;
    part.aspects = rstore::AspectDepth | rstore::AspectStencil;
    part.reason = rstore::Reason::PartialClear; part.api = rstore::Api::Clear;

    rstore::Window rw;
    CHECK(rw.take(1.0, 60u, log.snapshot()).empty());           // nothing restored: no line

    for (int i = 0; i < 120; i++) log.add(shadow);
    for (int i = 0; i < 6; i++)   log.add(scene);
    log.add(part);
    std::string r = rw.take(2.0, 120u, log.snapshot());
    std::printf("%s\n", r.c_str());
    CHECK(r == "RESTORE t=2 frames=60 n=127 perFrame=2.12"
               " | 120x 2048x2048 Depth32Float_Stencil8 s sample@Draw"
               " | 6x 3840x2160 BGRA8Unorm c copy@StretchRect"
               " | 1x 2048x2048 Depth32Float_Stencil8 ds partial-clear@Clear");

    CHECK(rw.take(3.0, 180u, log.snapshot()).empty());         // a second without any
    log.add(scene);
    r = rw.take(4.0, 240u, log.snapshot(), 0u);
    CHECK(r == "RESTORE t=4 frames=60 n=1 perFrame=0.02 | +1 other");

    r = rstore::summary(240u, log.snapshot(), 1u);
    std::printf("%s\n", r.c_str());
    CHECK(r == "RESTORE-SUMMARY frames=240 n=128 perFrame=0.53"
               " | 120x 2048x2048 Depth32Float_Stencil8 s sample@Draw | +8 other");
    CHECK(rstore::summary(0u, rstore::Entries()) == "RESTORE-SUMMARY frames=0 n=0 perFrame=0.00");

    // Bounded: keys beyond MaxKeys count as one default key.
    rstore::Log big;
    for (uint32_t i = 0u; i < rstore::Log::MaxKeys + 10u; i++) {
      rstore::Key k;
      k.width = i + 1u;
      big.add(k);
    }
    rstore::Entries e = big.snapshot();
    CHECK(e.size() == rstore::Log::MaxKeys);
    CHECK(e.back().key == rstore::Key() && e.back().count == 11u);

    CHECK(rstore::formatName(123456u) == "fmt123456");
    CHECK(std::string(rstore::apiName(rstore::Api(200))) == "Unknown");
    CHECK(std::string(rstore::reasonName(rstore::Reason::RtView)) == "rt-view");
  }

  if (g_fail) {
    std::printf("%d check(s) failed\n", g_fail);
    return 1;
  }
  std::printf("stats_test: OK\n");
  return 0;
}
