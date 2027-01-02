# Testing

How d9mt is tested, and which script runs which test. The [README](../README.md#tests) has the
short version; the Definition of Done in [CONTRIBUTING.md](../CONTRIBUTING.md) says which of
these a pull request runs.

## Hash suite

The correctness gate of every pull request. It runs the D3D9 test programs `test/code_*.c` and
compares their frame hashes with the base commit's. Each program renders five frames, with these
exceptions:

- `code_sm3_ref` and `code_statecache` aren't part of the suite. Their own runners are
  `scripts/sm3_ref_test.py` and `scripts/run-statecache-bench.sh`.
- `code_readback` ends after one frame, on every side.
- `code_frontbuffer` reads the presented frame back with `GetFrontBufferData` and prints a `FAIL`
  line per wrong pixel.
- `code_mtlock` isn't deterministic. Its frames differ between two runs of the same commit
  because of thread timing, so a pull request compares it with an A/A run of base instead of
  requiring identical frames (#117, [gpu-4k.md](gpu-4k.md) §8). Its own runner is
  `scripts/run-hang-test.sh`.

`code_msaa_resolve_fold` resolves MSAA depth and colour at 4x and 2x and then goes on using the
samples. Only the `swtor` app profile folds the depth resolve into the pass that drew it, so a
change to the resolves runs it with `VARIANT=appswtor` as well, and with
`D9MT_APP_PROFILE=swtor VARIANT=debug` for Metal's validation of the folded store actions.

The suite also runs with `MTL_DEBUG_LAYER=1`,
`D9MT_NO_ATTACHMENT_OPT=1` and `d3d9.reproducibleCommandStream=True`, with
`D9MT_EARLY_COMMIT=always` for a change to the submission path, and `D9MT_LIFETIME_CHECK=1`
must find no violation.

Its runner is `scripts/run-hash-tests.sh`. It needs a Mac with Metal 4 and an x86_64 Wine
engine (the one the app installs, `cx-26.3.0-8` from `jdrly/wine-engine`):

```bash
ENGINE=<engine> SRC=<a built checkout of base> WORK=<scratch>/base scripts/run-hash-tests.sh
ENGINE=<engine> WORK=<scratch>/head scripts/run-hash-tests.sh    # this tree, after its builds
scripts/cmp-hash-runs.py <scratch>/base/hashes.txt <scratch>/head/hashes.txt \
  --stats <scratch>/base/stats.txt <scratch>/head/stats.txt
```

Both runs go through this tree's runner and harness; `SRC` names the tree whose programs and
builds are tested, so a base from before the runner existed works too.

- `VARIANT=debug|noattach|repro|lifetime|shaderval|early|profile|appswtor|appswg|unlimited|swtor-unlimited` sets one of the variants above;
  `profile` runs with `D9MT_PROFILE=1`, for a change to the profiling counters, and is invalid
  unless every program logs `D9MT: profiler clock:` (a base from #141 on). `ci/gpu/run.sh` keeps
  the logs of every profile run that finishes (not of one the queue ended). Five frames reach no `PROF` window (256 frames) and rarely a `STATS`
  second;
  `appswtor` runs with `D9MT_APP_PROFILE=swtor`, for a change to the SWTOR app profile
  ([ADR-0008](adr/0008-tuned-for-swtor-behind-an-app-profile.md)), and is invalid unless every
  program of a tree that has the app profile logs `d9mt: app profile swtor (D9MT_APP_PROFILE`; a
  base from before it runs generic. `ci/gpu/run.sh` keeps its logs too;
  `appswg` runs with `D9MT_APP_PROFILE=swg`, for a change to the SWG app profile
  ([ADR-0010](adr/0010-swg-app-profile.md)), and is invalid unless every program of a tree that
  defines `AppProfileId::Swg` logs `d9mt: app profile swg (D9MT_APP_PROFILE`; a base from before
  it runs generic. `ci/gpu/run.sh` keeps its logs too;
  `unlimited` runs with `D9MT_MEMORY_PROFILE=unlimited D9MT_WRITEONLY_DIRECT=0`, the memory
  profile `auto` picks on a Mac with 64 GB or more, so a smaller Mac runs its paths (static buffers
  on the staging path, not mapped directly, whatever `D9MT_WRITEONLY_DIRECT` the caller has), and is
  invalid unless every program logs `D9MT: memory profile unlimited:` with `writeOnlyDirect off`;
  `swtor-unlimited` runs with `D9MT_APP_PROFILE=swtor D9MT_MEMORY_PROFILE=unlimited`: the `swtor`
  app profile on a Mac with 64 GB or more, where its `staticBuffersDirect` maps static buffers
  directly (a base without the field stages them), and is invalid unless every program logs both
  the app profile line and `D9MT: memory profile unlimited:` with the path its tree must take
  (`writeOnlyDirect on (demote after 2 in-place locks)` with the field, `writeOnlyDirect off`
  without). Both clear `DXVK_CONFIG` and `DXVK_CONFIG_FILE`, so an inherited `dxvk.conf` option
  can't change the path behind the memory profile. `ci/gpu/run.sh` keeps its logs;
  `D9MT_AIR_MACOS=26` or `27` reaches the programs for the AIR target.
- `CACHE=<dir>` puts d9mt's three caches (AIR cache, PSO archives, state cache) into a folder
  of the caller's, used as found and left behind (neither it nor `WORK` may lie inside the other). Without it every run starts
  on empty caches inside `WORK`. Two runs on one `CACHE` are how a change to a cache's key or
  folder is tested: base fills it, head runs on it, and `WORK/cache.txt` of each run lists the
  PSO folders and the AIR cache's tables with their row counts.
- The runner clones the engine into `WORK`, installs this tree's bridge and `d3d9.dll`, makes a
  new prefix in which no crash dialog can open (and checks that before any program runs), and
  runs each program under `test/harness/exc_guard.c`, which turns a crash into a log file.
  `test/harness/d9h.h` is force-included into every program and prints a hash of each frame.
- `hashes.txt` has one line per program, `stats.txt` the counts of Metal validation lines,
  lifetime violations and programs whose log doesn't prove that d9mt drew them. The runner's
  exit status is 1 when the run itself is unusable and 3 when the GPU was lost or hung
  (`D9MT-GPU-LOST`, `D9MT-GPU-HUNG`): no verdict, run it again. A program's own exit status
  and `FAIL` lines are data for the comparison, and so is the `FAIL` the runner adds for a log with
  "not submitted yet" ([g1-early-commit.md](g1-early-commit.md)).
- A program that Wine kills at exit (`rc=137`, issue #164) after it printed every frame runs
  once more, and the second run counts. `stats.txt` names it under `exit-kill-reruns`. If the
  second run draws other frames than the first, the program isn't deterministic: its line
  gets a `FAIL`, `stats.txt` names it under `rerun-differs`, and the runner exits 1.
  The kill is wineserver's: `process_sigkill` ends the unix process about 0.48 s after its last
  Windows thread, and until then macOS's own exit handlers run (CoreAnalytics' waits up to 0.3 s
  for its daemon). d9mt does its exit work before that, at DLL detach. A driver that hangs at
  detach never reaches the timer and shows as the runner's timeout (`rc=124`), not as 137.
- `scripts/cmp-hash-runs.py` fails when a common program's frames differ (`code_mtlock` aside),
  a program is gone, head isn't clean, or head has a program not named in `--new`.
  `--allow-notclean` excuses a program only where base is unclean in the same way. With
  `--stats` it also fails on a lifetime violation on head and on more validation or
  "Invalid Metal usage" lines than base has. Its own checks are
  `scripts/test-cmp-hash-runs.py`.
- `--build-only` stops before the first program: it is what CI runs, since the hosted runners
  have no Metal 4.

`ci/gpu/run.sh <set> <out dir>` is the entry point for a Mac with a real GPU: `probe` (the Metal
device must be an Apple GPU with Metal 4, else exit status 3, no verdict), `build`, `gpu-tests`
(the native tests plus `test-commit-feedback.sh`, `test-compile-mt.sh` and
`test-pso-partition.sh`), `hash` (builds `BASE`
in a worktree, runs both for the spec's `variants=` and `targets=`, compares each pair's frames
and diagnostics), `merged-main` (`gpu-tests`, then `hash` against the commit's first parent
for AIR targets 26 and 27) and `bench` (`BASE` against the checkout on the synthetic benches:
every counter of `bench_draws` with `D9MT_PROFILE=1` into `counters.tsv`
(`scripts/bench-counters.py`), the timings of `scripts/perf-abba.sh` as a diagnostic in
`summary.md`, and the code of the hot-path functions of `ci/gpu/hot-functions.txt`, x64 and i686,
into `hot-code.tsv` (`scripts/cmp-hot-code.sh`: `same`, `moved only` or `changed`). `bench` fails
only when a step doesn't run, never on a difference or a timing). Every set builds the checkout first. It writes one line per step to
`<out dir>/summary.md`, with the swap and memory pressure before and after and the count of
`IOGPUMetalError` lines in the system log of the run's interval. Exit status 3 is "no verdict"
(no usable Metal 4, or the GPU was lost or hung); a gate that failed stays a failure.

## Native unit tests

No Wine or GPU needed, from the repo root:

```bash
scripts/run-native-tests.sh   # the host tests in test/native/; never starts Wine
scripts/test-query-getdata.sh # a TIMESTAMPFREQ query answers GetData with S_OK at once, under ASan/UBSan
scripts/test-arm64ec-parity.sh # the NEON paths of ARM64EC builds give the SSE paths' results
```

`scripts/run-native-tests.sh` builds and runs every `test/native/*_test.cpp` that
needs only the host's compiler (each source's first lines give its own command) and the
tests that build themselves (`test/native/*.sh`, `test/native/*/run.sh`), and names the
runner of each test it skips. `--macos-only` leaves out what Linux covers just as well, see
[CI](#ci). Three of the skipped tests, `lifetime_check_test`,
`submission_retire_test` and `submission_tracker_test`, are mingw programs run by hand
under Wine (the build line is in each source). A test in neither list fails the run,
and so does any failing or unbuildable test (exit status 1).

Six tests there compile the driver's own lines, cut out by `test/native/*_extract.py`, under ASan/UBSan:
`upload_copy_test` (`UploadPerDrawData`'s clamp and copy), `wait_resource_test` (`WaitForResource` syncs the CS
thread before it hands out a mapping), `sampler_lod_bias_test` (the LOD bias `createSampler` sends),
`null_kind_test` (the null texture of an unbound slot), `pass_barrier_test` (the producer barrier's stages) and
`env_parsing_test` (the numbers in `D9MT_COMPILE_THREADS`, `D9MT_BG_FPS` and `D9MT_MEMSTATS`).
An extractor takes the source file as its argument, so a test can run on another commit's file.

`sm3_scan_test` (in `scripts/run-native-tests.sh`, under ASan/UBSan) runs the shader scanner of
[`d9mt-prewarm.exe`](prewarm-host.md) on token streams it makes up: whole, cut, damaged and hidden in
other data. `air_checkpoint_test` checks the flush of the AIR cache's log. Nothing in CI runs the
program itself, which needs Wine and a GPU.

`pass_replay_test` (in `scripts/run-native-tests.sh`, under ASan/UBSan and TSan) runs the driver's own
pass, clear, copy and resolve code on a memory model of Metal and compares what every draw samples, and
every image, with an immediate-mode reference: fixed cases of `deferRectClears` and `skipUnreadCopy`,
then random sequences on every app profile. `pass_replay_test <sequences> <first seed>` runs more.

`copy_split_test` (in `scripts/run-native-tests.sh`, under ASan/UBSan) runs the driver's own draws, buffer
copies and pass ends against a fake encoder, with `D9MT_PROFILE` off and on: which copies are encoded before the
open pass, in which order, and the `COPY` line. In random sequences each draw must read what it read in the
recorded order.

`vertex_stride_test` (there too, under ASan/UBSan) runs the driver's own vertex buffer binds, PSO key and argument
table shadow against a model of the table, per app profile: which draws share a pipeline and a state cache entry,
that a new stride at the same address is bound, and that every slot is bound the way the pipeline declares it.
It also converts the entries recorded without `dynamicVertexStride` and requires exactly those that the same draws
record with it.

`arg_table_recycle_test` (there too, under ASan/UBSan and TSan) runs the driver's own argument table pairs and a
draw's binds against a model of Metal that gives a released texture's resource ID to a new texture: a pass on a
recycled pair sets its textures again, also one whose ID the pair held before, but not the null textures and
samplers that are still there. Later in the pass, a texture that is still in its slot isn't set again.

Three tests there check the counters of `CSPACK`, `HINT` and `CARRY`: `cs_profile_test` (ASan/UBSan and TSan)
fills the driver's own chunks through the front end's emitters with `D9MT_PROFILE` off and on, and compares where
they are cut and the totals with `PROF`'s; `stats_test` checks `GpuFlushTracker`'s verdicts and that asking for
them changes no answer; `commit_guard_test` runs every carry outcome for every origin through the driver's own flush.

## MetalFX present

`commit_guard_test` (in `scripts/run-native-tests.sh`, under ASan/UBSan) tests switch parsing, slot reuse,
held submissions across resizes, allocation backoff and drawable routing. To run
just the MetalFX cases with ASan and UBSan on Linux or macOS, use

```bash
out=build/native-tests/metalfx-guard
python3 -I test/native/commit_guard_extract.py driver/backend/mtl_context_record.cpp "$out"
c++ -std=c++17 -I "$out" -fsanitize=address,undefined -fno-sanitize-recover=all \
  test/native/commit_guard_test.cpp -o "$out/test"
"$out/test" --metalfx
```

This mocks the bridge results. Check the actual selector and texture usage on a Mac
with the scaled present in bindbench, `D9MT_METALFX=1`, `MTL_DEBUG_LAYER=1` and
`D9MT_LIFETIME_CHECK=1`. Repeat with deferred passes and compare the off runs to base.

## Tests with their own runners

`scripts/test-state-cache.sh` runs the pipeline state cache tests (file
format, corruption, versions, cap, record → load → prewarm with a fake
backend, the opt-in shader store, the offline prewarm), plain and under ThreadSanitizer, plus the render-thread cost of
recording; it needs DXVK's native headers like `test-compile-mt.sh`.
`scripts/run-statecache-bench.sh` runs `test/code_statecache.c`, a synthetic
SWTOR-like many-pipeline workload, under Wine with every cache in a scratch
directory.

`scripts/test-air-versions.sh` (after `scripts/build-bridge.sh`; needs Xcode's
metal toolchain and an LLVM 15 `llvm-dis`: `LLVM_DIS`, or
`ninja -C toolchains/llvm-build llvm-dis`) checks that the metallibs and bitcode
d9mt writes for each AIR target carry the versions Apple's toolchain writes for that
macOS. Its header lists the targets and fields.

`scripts/test-air-forms.sh` (same needs) checks the AIR built-in forms contract:
every intrinsic declaration AirBuilder can emit is in `air/tests/forms/inventory.txt`
and equals Apple's. A new emitter without an entry fails.

`scripts/test-air-invariance.sh` (same needs) checks position invariance: every
vertex shader has the form Apple's compiler writes for `[[position, invariant]]`, and
pixel shaders don't change. Its header lists the modes. `test/code_invariant.c` draws one
mesh twice with two vertex shaders that share the position expression (the
second with unrelated outputs and scheduling), the second pass with
`D3DCMP_EQUAL`, and counts the pixels that fail it (must be 0).
`test/perf/bench_vs.c` is the vertex-bound bench for its cost: about 2 M
vertices a frame through a 4-bone skinning vertex shader into 640x360.

`scripts/test-air-cache-lineage.sh` (after `scripts/build-bridge.sh`) checks the
AIR cache's identity, tables and lineage ([ADR-0006](adr/0006-air-cache-keyed-on-codegen.md))
on scratch caches, without Wine. Its header lists the cases and `OLD_BRIDGE`.

`scripts/run-native-tests.sh` runs the portable PSO archive health checks
(`bridge/tests/pso_health_test.c`). On a Mac, run `D9MT_PSO_HEALTH=1 scripts/test-compile-mt.sh`
and compare the cold and warm [archive reports](configuration.md#pso-archive-diagnostics).
It also runs `test/native/pso_rotation_test.cpp`, the swap between the two PSO archive
generations (`bridge/unix/pso_rotation.h`), with one compiler and with four, under ASan/UBSan and
ThreadSanitizer.

`scripts/test-pso-partition.sh` (after `scripts/build-bridge.sh`; no Wine) checks the
PSO archives' partition, `os-<build>-<gpu>-c<identity>-t<T>`: which directory a start
uses, which ones it removes, its leases, links and FIFOs. Its header lists the cases.

`scripts/run-air-diff.sh` follows `D9MT_AIR_MACOS`, `D9MT_AIR_LEGACY` and
`D9MT_AIR_INVARIANT` (`0`: `air_compiler --no-invariance`): its
artifacts live under `build/air-compiler/diff/<target, math, invariance,
samples>`, and every AIR artifact's target fields are checked before it renders.

`scripts/sm3_hazard_test.py` checks the `D3D9 SM3 hazard` warning (shader
patterns dxbc-spirv's SM3 converter mishandles, GitHub issue #8) under Wine:
`ENGINE=<engine with this build's bridge> [FRAMEWORKS=<dir>] [WORK=<scratch dir>]
scripts/sm3_hazard_test.py build/driver-x64/d3d9.dll [<dir of .asm/.bin>...]`
(corpora from `scripts/sm3_corpus.py gen`). `scripts/sm3_ref_test.py` (same
environment) renders `crs`/`setp` with every write mask, modifier and
predicate and packed I/O declarations on the GPU and compares the results
with a scalar model of the D3D9 semantics; `--strict` uses
`d3d9.floatEmulation = Strict`, `--corpus <dir>` adds a differential test of
every corpus `crs` against a `mul`/`mul`/`add` expansion. Its `pin_*` cases
(`--only pin_`) cover the dxbc-spirv pin: unpacked relative input reads, the
assert paths of unreachable loops, the `if`/`breakp` predicate truth table
(with and without NOT) and the signed-zero witnesses of ConditionPass.
`conditions_signed_zero_test` (in `run-native-tests.sh`) checks the same
signed-zero case on the IR after `legalizeIr`, and
`conditions_duplicate_operand_test` that a boolean op of two equal conditions
stays that one condition (`patches/dxbc-spirv/0004`).

`scripts/test-no-fetch4.sh` compiles the driver's own shader compiler (`DXVK_NATIVE=<dir>`, as
`test-state-cache.sh`) and checks the app profile's `noFetch4`: no gather or size query is left in a
pixel shader, its IR and so its AIR cache key differ from those without the field, and a vertex
shader's are the same. Given SM3 files, it prints each one's IR hashes, to compare two commits.

`staging_window_test` (in `run-native-tests.sh`) runs the driver's own staging throttle, staging
allocator, buffer and texture uploads, buffer `Lock` and flush (`test/native/staging_window_extract.py`
cuts them out) against a fake CS thread and GPU: a flush signals exactly the bytes whose commands it contains,
no draw reads memory the CPU got back too early, a DISCARD that gets no new backing fails without
changing the buffer, and an upload that gets no staging block fails, charges nothing and stays pending. `residency_pso_test` (`scripts/test-residency.sh`) covers the backend's side of
that failure: who owns the host memory. `test/code_staging_window.c` is its counterpart
on the GPU: dynamic vertex and index rings with managed uploads in between, past the window in every
frame, each draw's pixel checked.

`buffer_create_test` (in `run-native-tests.sh`, under ASan/UBSan) runs the driver's own creation of
vertex and index buffers, from the factories down to the backend (`test/native/buffer_create_extract.py` cuts it
out), and fails each allocation in turn: the create returns `D3DERR_OUTOFVIDEOMEMORY`, leaves nothing behind and
doesn't stop a later Reset, and the next create works.

`up_texmap_oom_test` (in `run-native-tests.sh`, under ASan/UBSan) does the same for the UP buffer and a
texture's map buffer (`test/native/up_texmap_oom_extract.py` cuts them out): a draw that gets no UP memory, for the
first UP buffer, a rollover or an oversized one, returns `D3DERR_OUTOFVIDEOMEMORY`, draws nothing and leaves the UP
buffer and the bindings alone, and a `Lock` or `GetRenderTargetData` that gets no map buffer, or whose data a 32-bit
process can't map, fails and keeps the texture's data and its readback. `staging_window_test` also checks which way
the D3D8 bridge copies.

`fps_limiter_test` (in `run-native-tests.sh`, under ASan/UBSan and TSan) runs the DXVK limiter and its
sleep, compiled as for Windows, on a fake clock and a fake `NtDelayExecution`: `PACE`'s limiter fields
add up, the sleep is `wait` and the busy-wait stays in `d9mtBusy`, and with profiling the limiter reads
the clock and sleeps exactly as without it. It also checks that no wait ends before its deadline and
that the busy-wait follows the sleep's lateness, per thread, through late, early and failed sleeps. It says nothing about Wine's own timers.

`test/code_flat_select.c` draws with `D3DSHADE_FLAT` across the topologies
d9mt draws flat and the ones it keeps Gouraud (triangle fans), a pixel shader
without COLOR inputs and a VS/PS pair that needs semantic reconciliation. Its
frames must hash as base until the AIR compiler honours flat.
The fixed-function pipeline draws `D3DSHADE_FLAT` with its own flat fragment
shader (`ffFsMainFlat`: colour inputs flat; `test/code_ff_flat.c` checks every
primitive against D3D9's provoking vertex).
The fixed-function batch's tests read back their own pixels and print
`PASS`/`FAIL` (each file's header gives the oracle): `code_ff_fog.c` (linear
fog with start == end: no fog in front of the end, full fog at and behind it, fixed
function and SM1/2 emulated fog, an SM3 control),
`code_ff_cliprhw.c` (no user clip planes for pre-transformed vertices),
`code_ff_dot3.c` (a DOTPRODUCT3 alpha op on a depth-only target),
`code_ff_cube3d.c` (cube and volume textures in fixed-function stages, #152;
run it under `MTL_SHADER_VALIDATION=1` too) and `code_ff_invariant.c` (a
fixed-function depth pass and an SM3 EQUAL pass: reported, with an asserted
depth-offset control).
Flat shading is partial: triangle fans stay Gouraud (D3D9 takes fan triangle
t's flat values from vertex t+1, Metal would take the hub of the expanded
`(0, t+1, t+2)`; non-indexed fans follow once the fan index rotation lands,
#170), and points have nothing to interpolate.

`test/code_depth_bias.c` checks `D9MT_DEPTH_BIAS_VS` (the constant depth bias in the vertex
shader, #163): one frame renders its cells at 1x and then 4x MSAA and prints a
`D9MT-DEPTHBIAS` line per checked pixel and a summary per pass. The file's header explains the
runs, the expected values, the `px=` column and what `fixture-FAIL` and `norast` mean.

`scripts/test-compile-mt.sh` runs the compile-path concurrency tests (with
ThreadSanitizer) against the built bridge.
`scripts/test-ps-first-use.sh` (`ENGINE`, `WORK`; on a Mac with Metal 4, after a build) runs
`test/code_ps_first_use.c` through `scripts/run-hash-tests.sh` under each app profile (their
`psPrefetch` and `psIrPrefetch`) with `D9MT_PROFILE=1`, and checks from each log the fields line,
the Phase A runs and libraries the `COMPILE` lines count (only the drawn pixel shaders' with
`psPrefetch` off), the program's colour checks, and that every profile draws the same frames. The program
also runs in the hash suite like any other.
`scripts/test-perf-abba.sh` checks the benchmark harness without Wine or a GPU. Run it by hand on a Mac
after a change to `perf-abba.sh` or `perf-compare.py`: on a hosted runner its two "two callers" cases fail,
because they depend on the caller's environment.
`scripts/test-present-ring.sh` runs `present_ring_test` (the bridge's presented-time ring
behind the `SCREEN` line, `bridge/unix/present_ring.h`) under ThreadSanitizer; its plain build
runs in `scripts/run-native-tests.sh`.

## Hang test

`scripts/run-hang-test.sh` is the profiling/debug regression test: it runs
`test/code_mtlock.c` (a render thread presenting frames while a second thread
locks managed textures, on a device without `D3DCREATE_MULTITHREADED`, as
SWTOR does) with `D9MT_PROFILE`, `D9MT_MEMSTATS`, `DXVK_LOG_LEVEL=info` and a
`D9MT_DEBUG_FILE` flags file, in a throwaway prefix, and fails if a run doesn't
finish within the timeout:

```bash
ENGINE=<Wine engine root> scripts/run-hang-test.sh --arch x64   # or --arch x86
```

## CI

The `Checks` workflow (`.github/workflows/checks.yml`) runs on every pull request and every push
to `main`, on GitHub's hosted runners, with a read-only token and no secrets. It also runs by
hand on any branch: `gh workflow run checks.yml --ref <branch>`, with `-f full=true` for the step
that is too slow for every push. Only a run by hand starts the two macOS 26 jobs, `metallib-load`
and `metal-probe (macos-26)`: their NoMac VMs cost money, and every other run reports them as
skipped, which `main`'s ruleset accepts. A pull request keeps one run per branch; every commit on `main` gets a run of
its own that a later push doesn't cancel. Its jobs:

- `lint` runs actionlint over the workflows, Depot's included, `shellcheck -x -S warning` (0.11.0)
  over every tracked `*.sh`, and `scripts/check-switches.py`. It also classifies pull
  requests for docs-only changes (`*.md`, `docs/`, `LICENSE*`, `THIRD_PARTY_NOTICES*`, `.gitignore`).
- `linux-tests` runs on `ubuntu-24.04` everything that needs no Apple tool, no Wine and no GPU,
  with clang: `scripts/run-native-tests.sh`, then `scripts/run-test-scripts.sh portable` and
  `scripts/run-test-scripts.sh build-jobs` (`test-build-jobs.sh`).
  DXVK's native headers come from DXVK v3.0.2.
  - `test-layout-cmp.py` runs `scripts/layout_cmp.py`: every struct of the bridge's headers has one
    layout on x86_64 and ARM64EC Windows and on x86_64 and arm64 macOS. It reads C++ headers too
    (`.hpp`, or `-x c++`).
  - `test-check-arm64ec.py` runs `scripts/check-arm64ec.py` on small made-up DLLs, one per fault it
    must find in `d3d9.dll` or in `d9mtmetal.dll`. `test-check-arm64-bridge.py` does the same for
    `scripts/check-arm64-bridge.py` and `d9mtmetal.so`.
  - `test-merge-statecache.py` checks the seed packer (`scripts/merge-statecache.py`) and compares it
    with the driver's own parser and stride conversion on random entries.
  - `test-cache-paths.py` checks the AIR cache's and the PSO archives' default paths for x86_64 and
    for arm64, and that `D9MT_AIR_CACHE` and `D9MT_PSO_ARCHIVE_DIR` win on both.
  - `test-arm64ec-parity.sh` builds the driver's SSE and NEON paths for x86_64 and arm64 (the latter
    runs under qemu) and requires the same results.
  - `scripts/run-test-scripts.sh` has a table that puts every `scripts/test-*` in one lane:
    `portable`, `build-jobs`, `macos`, `wine` or `by-hand`. It fails when a script of
    the tree is in no lane or in two, so a new test script needs a line there.
  - `test-state-cache.sh`'s benchmark runs 20 rounds on a pull request and 200 elsewhere
    (`BENCH_ROUNDS`).
- `driver-linux` builds `d3d9.dll` for x64 and x86 (one runner each) and `winemetal.dll` on
  `ubuntu-24.04` with Ubuntu's mingw-w64, and checks that each file is a PE image for its machine.
  A third runner builds the ARM64EC `d3d9.dll`, `d9mtmetal.dll` and `d9mt-prewarm.exe` with
  llvm-mingw (pinned by SHA-256) and checks them with `scripts/check-arm64ec.py`. Nothing in CI runs an
  ARM64EC binary.
  `build` builds x64 again for the steps that use it; x86 is built only here. Ubuntu's GCC is older
  than Homebrew's, which builds the releases.
- `build` runs what needs macOS, on `xcode-27`, GitHub's macOS 27 image with Xcode 27. It restores
  `ccache` (`~/.cache/d9mt/ccache`, 500 MB cap; only a push to `main` saves it) and builds LLVM
  15.0.7 for x86_64 with `scripts/build-llvm-unixside.sh` (kept in the Actions cache, keyed by the
  recipe's hash), then `scripts/fetch-deps.sh`, `scripts/build-bridge.sh` with `SMOKE=0` and
  `scripts/build-driver.sh` for x64, and fails if a build changes a tracked file or keeps
  a metallib header that is older than its shader sources. Then it runs
  `scripts/run-native-tests.sh --macos-only` and
  `scripts/run-test-scripts.sh macos`: `test-air-versions.sh`, `test-air-forms.sh`,
  `test-air-invariance.sh` and `test-air-cache-lineage.sh`, three at once.
  - `--macos-only` runs the tests that compile an arm64 branch of the driver, those of the bridge's own
    code, and `prof_clock_test`, which runs only here, for arm64 and x86_64 (a tick is another clock on
    each). Apple's libc++ rejects some code that Linux's libstdc++ takes: here it compiles these tests,
    and `ci/gpu/run.sh gpu-tests` compiles all of them on a Mac. llvm-mingw's libc++ compiles the
    driver's own sources in `driver-linux`.
  - The two Wine scripts, `test-fatal-log.sh` and `test-cs-sync.sh`, run console programs with no
    window and no GPU. Their Wine is the engine the app installs (`cx-26.3.0-8` from
    `jdrly/wine-engine`, fetched with `gh release download` under the run's read-only token,
    three tries, then checked against its SHA-256), in a prefix `test-fatal-log.sh` makes.
  - `scripts/run-hash-tests.sh --build-only` builds every hash suite program and makes the
    runner's prefix; no program runs. `ci/gpu/run.sh probe` must end with exit status 3 there:
    the hosted runner has no Metal 4.
  - `test-build-deps.sh` with `BUILD=1` (five x64 driver builds) runs only in a run
    by hand with `full=true`.
- `metallib-load` (by hand only) runs on `nomac`, an ephemeral NoMac VM with macOS 26 and Xcode 27. It takes the
  AIR corpus metallibs the build job compiled for AIR targets 26 and 27 through Metal's classic API
  (`.github/metallib-load.sh`, `.github/metallib-load.m`). Target 26 must load, build its render
  pipelines, and get a command buffer that uses each through to completion. Target 27 must be
  refused at `newLibraryWithData`, which is what a metallib with too new a language version
  does to a macOS 26 player. On the build runner (macOS 27) both targets must load. No pixel
  is read, so a pass doesn't say that anything was drawn.
- `metal-probe` prints what the runner's Metal device can do into the job summary, on
  `xcode-27` and, by hand only, on `nomac` (its check keeps the name `metal-probe (macos-26)`).
- `gate` always runs and passes only when every other job succeeded, so a ruleset can require it
  alone. A docs-only pull request skips `linux-tests`, `driver-linux`, `build` and
  `metal-probe (xcode-27)`, and `gate` accepts that skip when `lint` says the pull request is one.
  It accepts the two skipped NoMac jobs in
  every run that wasn't started by hand.

The `arm64 builds` workflow (`.depot/workflows/arm64-builds.yml`) runs on Depot CI, by hand only,
because its macOS runner costs money. Its copy in `.github/workflows/` runs on GitHub's runners and
never publishes:

- `arm64-pe` builds the ARM64EC `d3d9.dll`, `d9mtmetal.dll` and `d9mt-prewarm.exe` as `driver-linux`
  does, strips the driver and the exe and checks all three.
- `arm64-bridge` builds the arm64 LLVM (cached) and `d9mtmetal.so` on `depot-macos-27` with Xcode
  27.2, and checks it with `scripts/check-arm64-bridge.py` against Mach9's `ntdll.so` and
  `winemac.so`. It then compiles the AIR corpus through that file for AIR target 27, and Metal must
  load every metallib (`.github/metallib-load.sh`).
- `publish-arm64` runs on `main` alone, with `publish=true`, and is the only job with write access. It
  publishes the archive ([building.md](building.md#published-arm64-builds)).

The hosted runners' GPU is the Apple Paravirtual device, which doesn't support Metal 4
(`supportsFamily` is true for Mac2 only, and `newMTL4CommandQueue` returns nil). So nothing that
drives the bridge's Metal 4 objects runs in CI: `test-commit-feedback.sh`, `test-compile-mt.sh`,
`test-pso-partition.sh`, the bridge's smoke test, and the hash suite. Those need a Mac with a real GPU
(`ci/gpu/run.sh`), as the Definition of Done's evidence in the pull request.

`scripts/run-air-diff.sh` isn't in CI either. It was tried on the hosted runner (pull request
#185, 2026-11-12): it reported 46 of 46 cases in all four modes with `maxdiff=0`, and it reported
the same `maxdiff=0` for nine comparisons of deliberately different shaders (`ps_show` against
the reference of `ps_sincos`, twice, and of `ps_alu_mix`, `ps_cmp`, `ps_pow`, `ps_nrm`,
`ps_if_else` and `ps_modifiers`, and `vs_base` against `vs_mvp`). A comparison that can't tell
those apart is no gate, so air-diff stays with a Mac with a real GPU. The cause wasn't looked
for: these runs don't say whether the device drew nothing or `air_diff_test`'s readback missed
it. What the hosted device does show is whether a macOS version loads a metallib and builds a
pipeline from it.

The job summary shows the build's AIR codegen id. The runner builds its own LLVM with
`scripts/build-llvm-unixside.sh`. The id hashes the files of `CODEGEN_OBJS` in byte order,
whatever the locale of the shell that starts the build. No step compares the id with a
recorded one.

The summary and the `codegen-digests` artifact also list the id's parts: the digest
`scripts/air-codegen-id.py` gives each object and each LLVM archive of `CODEGEN_OBJS`
(`.github/codegen-digests.py`), in byte order. Comparing that list between two builds says which
files moved the id. The step fails when its list doesn't give the build's id: the build listed
the files in another order, or `CODEGEN_OBJS` in `scripts/build-bridge.sh` changed and the list
in the workflow has to follow.

## Benchmarks

The benchmarks are in `test/perf/` and `test/bench_4k.c`. `scripts/build-benches.sh` builds
them and lists them in its header; [PERFORMANCE.md](../PERFORMANCE.md) §3 says how to use them.
