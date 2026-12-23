# G1: commit early, complete late (heuristic flushes without pass splits)

Status: implemented (#31, e22be30); `D9MT_EARLY_COMMIT` in docs/configuration.md. This is the design,
revision 2 (2026-10-20), after two reviews of revision 1 (f7e4787):
- the internal subagent review;
- 0a2ecf2d, `review-014/g1-design.md`: FIX FIRST.

Revision 2 changes the carry gate (§4.2), when the carried serial completes (§4.3), the
deferrable sites (§4.4) and the poll hooks (§4.5), and adds the invariants (§4.6) and the
regression tests (§5, §6). Base: main 2a1bc00. Branch: `perf/g1-early-commit`.

Origin:
- `research/d9mt-architecture/REPORT.md` §5.1 G1 and §4 A2;
- `docs/gpu-4k.md` §1 and candidate 4;
- the earlier attempt on `perf/pass-splits` (add2590, 57ddc7f).

## 1. The problem, priced from Jan's SWTOR logs

- DXVK's flush heuristics (`GpuFlushTracker`, `util/util_flush.cpp`) submit a command buffer
  every few 16 KiB CS chunks, at EndScene, and at render-target changes.
- On a TBDR GPU, a submit in the middle of a render pass ends the pass. Its attachments are
  stored, and the pass that resumes on the same targets loads them again: a *split*
  (`docs/gpu-4k.md` §1.1). That is 149 MB for 4K colour + D32FS8: 0.19–0.21 ms on the M5 Max
  (measured), ~1.5 ms at 100 GB/s.
- STATS of the 0.1.1-dev.1 sessions (world, 4K, median per second):

  | session | split/f | of them splitSubmit | splitMiB/f | cb/f | passes/f | fps |
  |---|---|---|---|---|---|---|
  | 1228 | 12.2 | 7.3 | 900 | 17.0 | 33.7 | 60 |
  | 1234 | 16.4 | 10.2 | 1159 | 18.2 | 38.5 | 90 |
  | 1239 | 16.5 | 10.1 | 1172 | 19.6 | 39.3 | 86 |
  | 1243 | 11.0 | 6.1 | 804 | 14.8 | 34.0 | 60 |
  | 1251 | 10.5 | 6.1 | 768 | 14.4 | 34.0 | 60 |

  `splitSubmit` is 6–10 per frame, ~60% of all splits: ~460–700 MiB per frame of avoidable
  attachment traffic before compression.

## 2. Why the earlier attempt failed, and what revision 1 got wrong

add2590 postponed a heuristic flush to the next pass boundary: no submit at all.
- **(a) Hangs.** The frontend counted the flush as done and then refused later flushes. Fixed
  in 57ddc7f by `FlushIfDeferred()` before waits and polls.
- **(b) Starvation.** With an idle GPU, the GPU got nothing until the pass ended: +35–64% in
  "wait every frame". 57ddc7f deferred only while the GPU was busy *at that moment*.

Revision 1 kept 57ddc7f's gate ("GPU busy now, or something to commit"). Both reviews showed
that most of its carries were 57ddc7f's postpone again:
- after the first carry in a big pass the prefix is empty, so every later chunk-full flush
  commits nothing;
- "busy now" doesn't mean "busy until the pass ends": with wait-every-frame the GPU catches up
  inside the frame and then idles while the pass's draws are held back. The base would have
  given them to it at the split.

Further findings:
- `FlushIfDeferred` flushed whenever the last flush was *deferrable*, not when the backend
  actually carried. That means extra submits and splits on every GetData S_FALSE (also without
  FLUSH), on DONOTWAIT, in the throttle.
- The carry cap was per pass, so one serial could span a frame: ring, renames, arg tables and
  staging fences then retire per frame, and memory grows while streaming.
- Carrying at SetRenderTarget/SetDepthStencilSurface saves no split (the pass ends at the next
  draw anyway), and only holds the finished pass back.

## 3. The idea

- With the attachment optimization (the default), the open pass has no encoder yet: its draws
  sit in `m_cmdChunk`, and the encoder is created when the pass ends.
- A heuristic flush in the middle of a pass can **commit the command buffer as it is**: every
  earlier pass, transfer and clear goes to the GPU now, with no `signalEvent` and no serial
  bump. A fresh command buffer is begun from the same allocator, and the pass is left open
  under the same serial N.
- The deferred flush then **completes at the next pass boundary**: the next `materializePass`
  (or any earlier real submit) runs the real submit. That commits the pass, now ended,
  signals N, and opens N+1.
- So the GPU gets the prefix at once; only the open pass's own draws wait for the pass's end.
  A serial spans at most one pass beyond the flush point.
- Every stamp made while recording refers to N, and N completes after the GPU's last use, so
  all serial-keyed bookkeeping stays conservative:
  - `trackingSerial`, ring chunks, arg tables;
  - retirements, query/event serials;
  - the fences signalled through `ctx->signal`.

## 4. Design

### 4.1 A2: commit ≠ complete (backend, `mtl_context_record.cpp`)
- `commitRecorded()`:
  - ends and commits the main and init (hoisted-upload) command buffers;
  - `residency.beforeSubmit()` and the GPU-capture hooks.

  No serial, no signal.
- `submit()` = close the pass + `commitRecorded()` + `onSubmit` + the serial bookkeeping, as
  before.
- `commitPrefix()` = `commitRecorded()`, then:
  - the committed command buffers are retired after the open serial (`retireAfter(N)`);
  - a new command buffer is begun from the *same* allocator slot, still serial N;
  - `m_allocatorSerial[slot]` is set at the real submit, so the allocator, which backs both
    command buffers, is reset only once N has completed.

### 4.2 When a flush is carried: the backlog gate
A deferrable flush (§4.4) is carried only if all of these hold:
1. the attachment optimization is on, `D9MT_DEFERRED` is off, a pass is open, and its encoder
   isn't created yet;
2. **the GPU is still working on an earlier frame**:
   `completedSerial() < m_frameLastSerial`, re-checked at every carry.
   - `m_frameLastSerial` is the serial of the Present's own flush: the first submit after
     `endFrame()`, which is the `Flush()` at the top of PresentImage. It carries all of the
     frame's work.
   - Not `synchronizeWsi`'s submit: a skipped present (occluded or hidden window, no drawable)
     has none, and the gate must not depend on visibility.
   - This answers "will the GPU be busy until this pass ends" with the one signal that holds
     for a whole frame: a backlog of finished frames. While it lasts, the open pass's draws
     would queue behind that work anyway, so holding them back costs no GPU time.
   - **With wait-every-frame the GPU finishes the previous frame before the next one starts,
     so G1 never carries: base behaviour by construction.**
   - **It can go stale mid-frame (0a2ecf2d, Q1): bounded.** After a carry the GPU can
     finish the backlog and then idle on the held-back draws. The next deferrable flush
     re-checks the gate, fails it (`carryRefused`) and submits normally, so from then on the
     behaviour is base's. The cap submits on the third carry anyway, and the end of the pass
     completes N. Worst case per crossing: one GpuFlushTracker interval of GPU idle, the same
     granularity the base has. "At most one pass beyond the flush" bounds the *serial*; the
     re-check bounds the *time*.
   - Consequence: at a vsync cap with GPU headroom (SWTOR at 60 fps on the M5 Max) the GPU
     finishes each frame early, there is rarely a backlog, and G1 rarely carries. The gain is
     where the GPU is the limit (base chips at 4K, uncapped). That is the price of the hard
     rule: holding draws back from an idle GPU is what made perf/pass-splits slower.
   - `D9MT_EARLY_COMMIT=always` drops this gate (hang tests only);
3. **cost gate**: the open pass's attachments sum to ≥ `D9MT_EARLY_COMMIT_MIN_MIB` (default
   8 MiB). A 1080p colour+depth pass qualifies (~16 MiB); a 1080p colour-only pass (7.9 MiB)
   doesn't, since its split is cheap;
4. **cap per serial**: at most `kMaxCarriesPerSerial` (2) carries before the serial
   completes. In practice §4.3 completes the serial at the next pass boundary first.
   `m_carries` resets only in `submit()`.

Otherwise a normal `submit()` as today.

What a carry does:
- `commitPrefix()` if the command buffer holds encoded work;
- set `m_completePending`;
- publish the backend's `carryOpen` (atomic, §4.5).

### 4.3 Completion
- **When the carried pass closes** (`closePass()`, attachment-optimization path, right after
  its encoder ended): `completeCarry()` = `submit(false); beginRecording()`. That is the
  deferred flush. Serial N then covers exactly the work up to the end of the carried pass.
- **The ordering requirement (0a2ecf2d, condition 2):** the completing submit must come
  *before* the command that ended the pass records, stamps or allocates anything of its own:
  ring slices, arg tables, `setTrackingSerial`, keep-alives, `m_dirty`. Otherwise a slice
  meant for N+1 is stamped N and recycled too early.
  - Completing inside `closePass()` gives that, because every command that ends a pass
    closes it first. Audit, on f784908 + the gate:
    - `bindRenderTargets`: the target compare, then `closePass`;
    - `clearRenderTarget`: only `m_pass.discardMask` of the closing pass is set first, and
      the temporary clear pass is swapped in *after* `closePass`;
    - `clearImageView` / `clearDepthStencilRect`: `closePass` first, then the swap;
    - every transfer: `prepareDirectEncode` is the first call, and it closes the pass;
    - `initImage`, `attRestore`, the vertex-hazard fence: `closePass` first;
    - `synchronizeWsi`: `closePass`, then its own submit.
  - Two things happen before `closePass` and are correct:
    - the MSAA resolve folded into the carried pass's store (`resolveTo`, the stamps at
      `mtl_context_transfer.cpp` ~1052) belongs to the carried pass itself, so N is right;
    - each MetalFX present keeps its scaler and output slot in the consuming serial's batch,
      so a resize can drop the pool's references even with an open carry.
  - Hoisted uploads (`tryHoistBufferCopy`) don't end the pass. They go into N's init command
    buffer only if N doesn't use the destination, so they may run ahead of the continuation.
  - The test is §5's hash suite with G1 forced (`=always`, `D9MT_EARLY_COMMIT_MIN_MIB=0`) on
    tests that clear and transfer mid-pass, plus `MTL_DEBUG_LAYER`.
- `submit()` clears `m_completePending` first (its own `closePass` must not complete again),
  and clears `carryOpen` after `onSubmit`. Any real submit completes an open carry: a
  non-deferrable flush, Present, a wait's flush, `submit(true)`.
- The context destructor completes an open carry (`submit(true)`).

### 4.4 Deferrable sites (frontend)
- Only the CS chunk-full flush (`EmitCs`/`EmitCsCmd`, `d3d9_device.h`) and EndScene pass
  `AllowDefer`. These are the two that fire inside a pass that continues on the same targets.
- SetRenderTarget and SetDepthStencilSurface are not deferrable: their pass ends at the next
  draw anyway, so carrying would only hold the finished pass back (internal review).
- Never deferrable: ImplicitSynchronization, ExplicitFlush, Present, WaitForResource,
  uploads, query End, the initializer, 9on12.

### 4.5 Polls and waits: no extra submits
- The backend publishes `carryOpen` (an atomic on the device: set at a carry, cleared at the
  completing submit). The frontend reads it through `MtlDevice::carryOpen()`.
- **GetData S_FALSE** (with or without FLUSH):
  - the query/event reports whether it's still unsubmitted (the backend's serial ≥
    `nextSerial()`; as built: `MtlGpuQuery/MtlGpuEvent::unsubmitted()`, read by
    `D3D9Query::Unsubmitted()`);
  - the frontend flushes only if `carryOpen()` and the query is unsubmitted. A query
    from an earlier, submitted serial never forces a flush;
  - otherwise exactly base's behaviour: no flush without FLUSH, `ConsiderFlush(Sync)` with
    FLUSH.
- **D3DLOCK_DONOTWAIT**: flushes only if `carryOpen()` and the resource's `trackingSerial()`
  ≥ `getNextSerial()`. Otherwise base's hint.
- **Staging throttle** (a blocking wait): before waiting on the staging fence, it flushes only
  if the last flush was deferrable *and* (the CS thread hasn't executed it yet
  (`lastSequenceNumber() < m_flushSeqNum`) or `carryOpen()`).
- Polls repeat, so a poll that comes before the CS thread carried simply sees S_FALSE, and
  the next one sees `carryOpen`.
- Threading: GetData without FLUSH can now call `ExecuteFlush`. It does so only under
  `carryOpen` with an unsubmitted query, and on a device without D3DCREATE_MULTITHREADED
  polled from another thread that is the same class of race as base's GetData(FLUSH).

### 4.6 Invariants
- **Everything recorded is keyed to the open serial N.** A committed prefix runs under N, which
  is signalled only after the continuation. Every wait that matters waits for N or later and is
  preceded by a real submit (§4.5, `WaitForResource`'s `ExecuteFlush`, Present).
- `waitForIdle()`/`drainAndStopPump()` wait for `lastSubmittedSerial`, which does **not**
  cover a committed prefix of the open serial. That is safe only because nothing outlives
  the device without completing N: the context destructor completes an open carry before the
  tracker drains.
- `waitFor()` on a serial that is **still** not submitted after a whole 2 s slice logs
  "still not submitted yet after N s" (it is part of a bounded 10 s stall). It must never
  happen; the tests treat that line as a FAILURE (§5).
  - Waiting on the serial the CS thread is about to submit is normal and older than G1:
    `WaitForResource` flushes and then syncs the CS thread only up to the resource's last
    use, so the wait can start just before the submit.
  - Batch 9 saw that 130 times in the hash suites in every mode, also with
    `D9MT_EARLY_COMMIT=0`, and it always ended within the first slice. So the log moved
    behind the first slice (revision 1 logged it at the start).
- One queue, one submitter: the serial is taken and signalled in submission order (the same
  invariant as perf/serial-cache-retire).
- Heuristic side effect, with no waiter: a carried flush's `m_submissionFence` value signals
  later, so GpuFlushTracker sees more submissions pending and flushes a little less often
  during a carry.

### 4.7 Counters
- STATS `carried=` (carries per frame), `carryRefused=` (deferrable flushes refused by the
  backlog gate) and `carryCap=` (the per-serial cap hit).
- `cb=` and the PROF `Submit` count include prefix commits: a carried frame shows *more* `cb`.
- `splitSubmit` drops by construction: a carried pass keeps its serial and isn't closed.

### 4.8 Rebase onto perf/serial-cache-retire
- The prefix command buffers stay on `retireAfter(N)` (RetireBatch has one slot per command
  buffer kind).
- The open RetireBatch is handed over only at the completing submit, with serial N.

## 5. Tests (correctness)

**Merge gates** (0a2ecf2d, review-014):
- **(a)** The hash suite with G1 forced (`=always`, `D9MT_EARLY_COMMIT_MIN_MIB=0`), alone and with
  `MTL_DEBUG_LAYER=1`, and with G1 default: frame-identical to base. Under the debug layer it
  is compared with the base's own debug run (the FF ubershader's validation failures in
  `code`/`code_ff` predate this).
- **(b)** `code_g1_hang` 1–6 pass in all modes. No run may log "still not submitted yet"
  (a wait on a serial still unsubmitted after a whole 2 s slice): suite.sh, runexe.sh and
  bench-multi.sh treat it as FAIL.
- **(c)** Waits on unsubmitted serials (`PROF-UNSUB` lines and PROF `unsubWait=`, with
  D9MT_PROFILE): over the hash suite, G1 default and forced count no more than G1 off, and
  the longest is at base's level (G1 off), never near 2 s. Without a carry they come from the
  older WaitForResource race (§4.6); a carry holding back a submit that someone waits on
  would show here as more or longer waits.
  - The counter's positive test: `submission_tracker_test` `unsubmittedWait()`.
  - Result (a482510, 2026-10-21): 306 / 307 / 306 waits (off / default / forced), the same
    per test except `code_xfer_order` (19/20/19). The longest are 31.7 / 31.4 / 31.5 ms, all in
    `code_split_load`, `code_vtf_alias` and `code_vtf_fb`, at the same serials with G1 off
    (pre-existing, in PLAN for later). Everything else is ≤6.3 ms. No 2 s line.
- **Hash suite** (33 programs) with G1 on, with `D9MT_EARLY_COMMIT=always`, and with it off:
  all frame-identical to base, also with `MTL_DEBUG_LAYER=1` (two sequential command buffers
  per allocator).
- **`test/code_g1_hang.c`** (in the tree; 57ddc7f's adversarial tests were in /tmp and are
  gone). With `D9MT_EARLY_COMMIT=always`, a 4K pass of 1500 UP draws, so chunk-full flushes
  happen inside it, and a 5 s bound on every poll:
  1. event GetData without FLUSH (base's result is the reference);
  2. event GetData(FLUSH);
  3. 4 × 26 MiB managed uploads in one pass (the staging throttle);
  4. VB Lock(DONOTWAIT);
  5. dynamic texture LockRect(DONOTWAIT);
  6. occlusion query over the carried pass, samples > 0.
- **Every** G1 run (suites, hang tests, benches) fails if the log contains "not submitted yet".
- Counters (D9MT_PROFILE):
  - `carried` > 0 and `splitSubmit` down on bench_4k (GPU-bound);
  - **`carried` ≈ 0 on bench_4kw "wait"** (the backlog gate);
  - submits per frame (`cb`) on the GetData-spin bench, base vs g1;
  - `ringMiB`/`recycledMiB` (D9MT_MEMSTATS) on the upload bench, base vs g1.

## 6. Performance (the hard rule: no scenario slower)

Variants:
- base;
- basecopy (identical bytes: the harness control);
- g1;
- g1-off (the G1 DLL with `D9MT_EARLY_COMMIT=0`: the cost of the code alone).

Uncapped, 10 rotated rounds, paired diffs, in a quiet window.

| bench | what it guards |
|---|---|
| bench_4k (4K, ~2200 draws, GPU-bound) | the gain: fewer splits |
| **bench_4kw wait** (the same, waiting for the GPU every frame) | the case perf/pass-splits lost: the backlog gate means G1 must not carry, so = base |
| bench_draws flush / present | small targets: no carry (cost gate), = base |
| **bench_getdata** (new: 4K, chunk flushes, GetData spin on the previous frame's occlusion query) | no extra submits from the poll hooks |
| **bench_upload** (new: 4K pass, per-draw DISCARD renames + managed texture updates per frame) | bounded serial length: ring/rename/staging recycling |
| bindbench, churnbench | CPU regression check |

### 6.1 What G1 costs when it doesn't carry (static, 2fc13bb vs perf/serial-cache-retire)

Per frame on bench_4kw "wait": ~13 flushes (~10 of them deferrable), ~30 passes, ~4 command
buffers, and ~500 GetData S_FALSE polls (20 µs spin).

| added work | where | count/frame | cost |
|---|---|---|---|
| a deferrable flag in the CS lambda + `m_flushDeferPending.store` | ExecuteFlush | ~13 | a few ns each |
| `carryOpenPass()` refusal: flags, attachment-byte sum (5 × `lookupFormatInfo`), cap, `completedSerialCached()`, and one `MTLSharedEvent_signaledValue` only while the cache lags `m_frameLastSerial` | flushCommandList, deferrable only | ~10 | ≤ ~1 µs each with the unix read, ~50 ns without |
| `rstats::CarryRefused++` | D9MT_PROFILE only | ~10 | ns |
| `m_completePending` test | closePass | ~30 | ns |
| `setCarryOpen(false)` atomic store, `m_frameEnding` test | submit | ~4 | ns |
| `commitRecorded()` as its own function | submit | ~4 | one call |
| `m_prefixWork = true` stores | closePass, prepareDirectEncode, encodeDirect, attRestore, vertexFence | ~30 | ns |
| `CarryOpen()` acquire load | GetData S_FALSE | ~500 | ~1 ns each |
| `m_dxvkDevice->carryOpen()` | DONOTWAIT / staging throttle | rare | ns |
| `serial >= nextSerial()` check | SubmissionTracker::waitFor | per wait | ns |

- In total **≤ ~15 µs per frame, worst case with every refusal reading the event; typically
  < 2 µs.** Nothing comes near 0.1 ms.
- The one non-local effect is **layout**:
  - ~48 bytes of new members in the middle of `MtlContextImpl` (with `submit`'s declarations),
    which moves every later member;
  - an 8-byte atomic at the end of `MtlDevice`, which moves `MtlDeviceImpl`'s members;
  - the n013 controls showed that a rebuild moves microbenches by up to ±3%.
- The window therefore has `g1-off` (the same DLL, `D9MT_EARLY_COMMIT=0`: identical code and
  layout, no carry) against serial on 4kwait, at its start and its end. That splits code+layout
  from carry effects, and the start/end pair controls drift.
- If code+layout shows a cost, the first step is to move the new members to the end of the
  class (cold) and put the refusal counters behind `prof::g_profEnabled`. They are already.

## 7. The flush cap on tilers (#82)

### The decision
- **Upstream DXVK** caps the flush tracker at `ImplicitStrongHint` on tiling GPUs (MoltenVK and
  Honeykrisp included): `GetMaxFlushType` returns it when `perfHints().preferRenderPassOps` is
  set (upstream c2f9dfca `src/d3d9/d3d9_device.cpp:9118-9125`, `src/dxvk/dxvk_device.cpp:719-731`).
  Weak hints then never submit, unless their estimated cost reaches `MaxCostPerSubmission`.
- **d9mt** keeps `ImplicitWeakHint`, the cap of non-tiling GPUs (`GetMaxFlushType`,
  `driver/d3d9/d3d9_device.cpp`), for every game but SWTOR. The `swtor` app profile caps at
  `ImplicitStrongHint` (`flushCap`, #143), as the maintainer's exception to ADR-0007. On the M1
  (Apple7, macOS 26.7.3), in SWTOR's Sanctuary replay loop at 4K, which is GPU-bound there, the
  strong cap lowered both the median GPU time (Metal HUD) and the median presented frame time
  by 1.8 %. The maintainer's M5 Max showed fewer command buffers and split reloads at no CPU or
  power cost. 1080p and Apple9 are still to measure. `d3d9.reproducibleCommandStream`
  still caps at `ExplicitFlush` and takes precedence over everything below.
- **Why the generic default stays weak:** outside SWTOR no A/B has shown that the strong cap is
  faster on Apple GPUs, and the last attempt to hold heuristic flushes back measured the opposite. add2590's postpone
  cost +35–64 % in "wait every frame" by starving an idle GPU (§2). The strong cap is the same
  kind of change: a later GPU start for the work recorded before the next strong hint.
- **What a weak hint is** (`driver/d3d9`): a full CS chunk (`EmitCs`, `EmitCsCmd`, the one
  deferrable weak site, §4.4), `SetRenderTarget` on an index other than 0,
  `SetDepthStencilSurface`, `UpdateTexture`, `UpdateTextureFromBuffer`, `FlushBuffer`, the
  `D3DLOCK_DONOTWAIT` poll on a busy resource, and `End` of a stalling occlusion query.
  `EndScene`, `SetRenderTarget(0, …)` and `End` of an event query are strong hints;
  the staging throttle is `ImplicitSynchronization` or `ExplicitFlush`; Present, waits and
  GetData(FLUSH) flush as before. None of those change with the cap (the first two do with
  frame flush pacing, below).

### What is measured (before the switch)
- At vsync in the maintainer's 0.1.5 session (M5 Max, 4K), all 3.79 mid-pass submits a frame
  (`splitSubmit`) were refused carries (`carryRefused` 3.80): the backlog gate (§4.2) saw an
  idle GPU, so G1 couldn't remove those splits. In total 3.9 of 7.7 splits a frame came with a
  submit, and splits reloaded 452 MiB a frame.
- A strong cap would remove the chunk-full submits outright. The bound on a gain is GPU
  bandwidth and power from those submit splits (not all pass traffic), and fewer command
  buffers a frame. It is not an fps promise: at vsync with GPU headroom the frame time doesn't
  move, and in GPU-bound frames the risk is the starvation above.

### The switch
- The app profile's `flushCap` (ADR-0008; `swtor` on, `generic` off; #143) sets the cap to
  `ImplicitStrongHint`, and `D9MT_FLUSH_CAP` overrides it: `1` on, `0` off, empty
  (or 260 characters or more) unset, and any other value off, as before the field, with a
  warning. Off keeps `ImplicitWeakHint`. The device's `D3D9Options` reads the field once at
  device creation (`flushCapStrong`), and `GetMaxFlushType` tests that bool after
  `reproducibleCommandStream`. The read stays out of `d3d9_device.cpp`: an env read there
  changed GCC's code for other functions of that file. The same DLL serves both arms of an A/B, so they compare the same code
  and layout (both arms set the variable, `0` and `1`, at equal width).
- Unchanged with the switch on: `GpuFlushTracker` itself (`driver/util/util_flush.cpp`, with
  its estimated-cost escape, which d3d9's hints pass as 0), explicit flushes, synchronization,
  the `reproducibleCommandStream` precedence, and every G1 rule of §4 (G1 still carries a
  strong hint at `EndScene`; the polls of §4.5 complete an open carry as before).
- **Risk with the switch on:** a weak hint that used to start the GPU no longer does. A game
  that polls `D3DLOCK_DONOTWAIT` without calling anything that flushes waits for its next
  strong hint or Present, as it does upstream on tilers. `code_g1_hang` (§5) guards the polls.

### Frame flush pacing
- The app profile's `frameFlushPacing` (`swtor` on, `swg` and `generic` off, no variable;
  `FlushPacer`, `driver/d3d9/d3d9_flush_pacing.h`) also limits the strong hints. Between two Presents,
  `EndScene` doesn't submit, since Present's flush follows it, and at most one
  `SetRenderTarget(0, …)` does. The counter resets where Present flushes, on the GDI path too.
- Nothing is held before the first Present, after a `Reset`, or after a Present that returned
  without a flush (a minimized window), and never with `d3d9.reproducibleCommandStream`. Weak
  hints keep the cap above. Queries, waits, the staging throttle and every explicit flush submit
  as before.
- **Polls:** after a held hint, a `D3DLOCK_DONOTWAIT` lock or a `GetData` that finds its resource
  or query in work not submitted yet submits it, as §4.5 does for a carry. Without that, a game
  that polls between `EndScene` and Present would wait for a Present that never comes. A held
  hint doesn't dispatch the CS chunk, so a query end still in it counts as not submitted.
- **Risk:** the GPU gets the rest of a frame later, the starvation above. The M1 bench gate
  (ADR-0005) and `code_g1_hang` decide whether it stays on.

### The A/B
- Guards: §6's bench_4k plain, `wait` (bench_4kw) and balanced `8` (PERFORMANCE.md §3), and
  `code_g1_hang`, with `D9MT_FLUSH_CAP=0` against `=1` in the same DLL, plus main and a basecopy.
  Starvation and latency are reported, not only `cb`.
- In game: STATS `cb`, `splitSubmit` and `splitMiB` with the switch off and on, in the same
  scene.
- Results: pending. The default changes only with them and ADR-0007's cross-hardware evidence;
  the decision is the maintainer's.
