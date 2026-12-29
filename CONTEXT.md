# d9mt domain context

The glossary of d9mt, the Direct3D 9 → Metal 4 driver for Wine on Apple Silicon. Use these terms
in issues, pull requests, code, comments, log lines and design documents.

This glossary defines **language, not implementation**. ADRs in [`docs/adr/`](docs/adr/index.md)
own the decisions; the README, [configuration](docs/configuration.md) and the design documents
in `docs/` describe the behaviour in detail. If a term you need is missing, add it here in the same pull request and say so in the PR
description. Every definition names its source; what is not decided is marked _Open_.

## Architecture

**Driver**
`d3d9.dll`, the PE side the game loads: DXVK's D3D9 front-end (`driver/d3d9`) with d9mt's Metal 4
backend (`driver/backend`) (README, *How it works*).

**Front-end**
DXVK's D3D9 code in `driver/d3d9`, extracted with Vulkan removed: it tracks all D3D9 state and
records work through the CS thread into the seam (README, *How it works*).

**CS thread**
DXVK's command-stream thread: the game's D3D9 calls are recorded on the game's thread and
executed on the CS thread (README, *How it works*). The backend's single submitter.

**Seam**
The interface in `driver/mtl` between the front-end and the backend (README, *How it works*).

**Backend**
`driver/backend`: the seam on Metal 4: argument tables, residency sets, MTL4 command buffers and
allocators, encoders, pipeline compilation, the upload ring, presentation (README).

**Bridge**
`winemetal`: d9mt's fork of DXMT's bridge, which carries Metal calls across Wine's PE/unix
boundary. `winemetal.dll` (PE side) and `winemetal.so` (unix side, x86_64, with the AIR
compiler) (`bridge/`; README). Always built and shipped with the driver from the same build:
there is no version handshake.
_Avoid_: “DXMT” for the bridge (DXMT is the upstream project).

**AIR compiler**
d9mt's own shader compiler on the unix side (`air/`, `airlib/`): it lowers dxbc-spirv's IR of the
game's SM1–3 bytecode to Apple's AIR (LLVM 15 bitcode) and wraps it in a metallib, so no Metal
toolchain or MSL is involved at runtime (README).
_Avoid_: “MSL compiler”, “shader translator”.

**AIR target**
The AIR versions the AIR compiler writes, in the bitcode and the metallib container: Apple's
toolchain's for the macOS the game runs on (macOS 26: AIR 2.8 / Metal 4.0; 27 and later: AIR 2.9 /
Metal 4.1), or the legacy fields before 0.1.8 under `D9MT_AIR_LEGACY=1`. Its code `T` is part of
the AIR cache's table and the PSO archives' partition (`air/air_metallib.h` `AirTarget`;
[configuration](docs/configuration.md#developer-and-diagnostic-switches)).

**Compat metallib**
The second build of each embedded metallib (fixed-function shaders, blit), for the minimum macOS
version: the driver loads the newest Metal language and falls back to Compat where Metal rejects
it (MSL 4.1 on macOS 26) ([building](docs/building.md#toolchain-and-targets)).

**App profile**
`swtor`, `swg` or `generic`: the game-specific tuning d9mt applies, selected by the game's exe
(`swtor.exe` selects `swtor`, `swgclient_r.exe` selects `swg`, every other exe `generic`) or by
`D9MT_APP_PROFILE`. Today `swg` holds the same defaults as `generic`, except
`inpassClear`
([ADR-0008](docs/adr/0008-tuned-for-swtor-behind-an-app-profile.md),
[ADR-0010](docs/adr/0010-swg-app-profile.md),
[configuration](docs/configuration.md#environment-variables)).
_Avoid_: “profile” alone, which also names the memory profile and `D9MT_PROFILE`; “app config”
for it (DXVK's built-in per-exe options in `config.cpp` are a separate thing).

## Submission and lifetime

**Serial**
The number of a submitted command buffer, signalled on one `MTLSharedEvent`. There is one queue
and one submitter (the CS thread), so serials complete in submission order
(`driver/backend/mtl_submission.h`).

**Retire**
To release what a command buffer used once the GPU is past its serial. Retirements run in serial
order: on the `d9mt-retire` pump thread, which observes GPU completion independently of the CS
thread, plus serialised drains on the calling thread (in `submit` and `endFrame` on the CS thread,
and in the recovery from a failed host allocation), never two at once. `retireAfter` releases at
once (inline) when the serial is already complete or the device has drained
(`driver/backend/mtl_submission.h`, `mtl_submission.cpp`, `mtl_context_record.cpp`,
`mtl_device_impl.cpp`). A **retired** serial is one the GPU has completed.
_Avoid_: “free” or “release” for this deferred step.

**Lifetime rule**
Metal 4 command buffers don't retain what they use, so nothing a recorded or committed command
buffer refers to may be released before its serial retires (ADR-0001;
`driver/backend/mtl_lifetime.h`).

**Lifetime check**
`D9MT_LIFETIME_CHECK`: stamps every texture handle put into a command buffer with that command
buffer's serial and reports (`D9MT-LIFETIME`) a release before the GPU is past it, on any Mac,
without needing the GPU to fault (`driver/backend/mtl_lifetime.h`; [configuration](docs/configuration.md#developer-and-diagnostic-switches)).

**Drawable**
The `CAMetalLayer` image d9mt acquires for each present and copies the frame into. It is kept
until the present's command buffer retires (#26). Drawables never enter d9mt's own residency set;
they are in the layer's (`driver/backend/mtl_residency.h`).

**Residency set**
The Metal 4 set that makes resources resident for the GPU; removals wait until the GPU retires
the referencing serial (`driver/backend/mtl_residency.h`).

**GPU canary**
`D9MT_GPU_CANARY`, on by default, marks a command buffer's slot in a small buffer: a present copy
into the drawable in its own encoder; a present that isn't a copy (a scaled blit, MetalFX) in an
encoder of its own every frame; a command buffer that doesn't present in an encoder of its own on
every fourth, and only if no canary ran for 250 ms (`driver/backend/mtl_canary_gate.h`); a marked command
buffer that completes without its mark was discarded by the GPU (after a page fault), which logs
`D9MT-GPU-LOST` (the first 20, then a summary at most every 10 s) ([configuration](docs/configuration.md#environment-variables); #27).

**GPU hang**
A submitted command buffer the GPU never finishes: no serial completes after it, the GPU's
timeout cuts it off with everything queued behind it, and the queue doesn't recover. Unlike a
page fault (see GPU canary), nothing completes afterwards. A wait that sees it for 10 s logs
`D9MT-GPU-HUNG` and ends the game (`D9MT_GPU_HUNG`; `driver/backend/mtl_submission.cpp`).

**GPU error line**
A commit the GPU failed is a `D9MT-GPU-ERROR` line from the bridge's commit feedback: the
error's name and code, and the encoders that faulted when Metal lists them.
It covers both cases above: after a page fault the canary also logs `D9MT-GPU-LOST`, but only for
command buffers that still complete; when nothing completes again, `D9MT-GPU-ERROR` and
`D9MT-GPU-HUNG` are the only lines.

**Pass split**
A submit in the middle of a render pass: the pass ends, so its attachments are stored and loaded
again (`docs/gpu-4k.md`, `docs/g1-early-commit.md`).

**Visit**
A temporary switch from an open render pass's targets to other targets, then back to the pass's
own. With `keepPassOverClearVisit`, visits that only clear (or draw nothing) keep the open pass
alive. Anything else ends the open pass first.

**G1, carry**
G1 (“commit early, complete late”): a heuristic flush in the middle of a pass commits the work
recorded before the open pass, without splitting the pass; that is a **carry**. The serial
completes when the carried pass closes. Carries are gated and capped at two per serial;
`D9MT_EARLY_COMMIT` switches it (`docs/g1-early-commit.md`; #31).

**Upload ring**
Chunks of memory for per-draw uploads; a chunk retires by GPU-completed serial, and a slice is
valid only for the command buffer it was allocated in (`driver/backend/mtl_ring.h`).

## Pipelines and caches

**PSO**
A Metal render pipeline state, built from the shaders and the state fixed at pipeline creation;
its key is `RenderPsoKey` (`docs/state-cache.md` §2, `docs/pso-key-hash.md`).
_Avoid_: “shader” for the whole pipeline.

**PSO MRU**
The last four pipeline snapshots, checked before a full key build. Its state generations are
content-addressed, so returning to earlier state (A → B → A) hits again
(`driver/backend/mtl_pso_gen.h`; #40).

**AIR cache**
The persistent cache of compiled shaders, one sqlite file in the user cache folder
(`air-cache.sqlite3`), shared by all games. Its identity is the AIR codegen id (or that id's
lineage), so only a change to the AIR codegen invalidates it, not any other bridge change
([configuration](docs/configuration.md#environment-variables); ADR-0006).

**AIR codegen id**
The digest of everything linked into `winemetal.so` that decides what an AIR compile or an AIR
cache hit returns (`CODEGEN_OBJS` in `scripts/build-bridge.sh`, normalized by
`scripts/air-codegen-id.py`); `build/bridge/air-codegen-id.txt` names it (ADR-0006).

**Lineage**
An entry in `bridge/unix/air_cache_lineage.c` that lets one exact AIR codegen id use an earlier
build's AIR cache identity, backed by evidence that both write the same bytes; it can adopt that
build's table once (ADR-0006).

**PSO archive**
The Metal 4 pipeline archives in `<user cache>/d9mt/pso/`, one per session, the last eight kept,
in one partition per OS build, GPU, effective AIR identity and AIR target
(`os-<build>-<gpu>-c<identity>-t<T>`); the other partitions are removed
([configuration](docs/configuration.md#environment-variables)).

**PSO archive generation**
One of the bridge's two pairs of a Metal compiler and the serializer that records its pipelines (an
offline prewarm has up to four pairs in each).
Builds use the active one while the other, retired one is written to a PSO archive.

**Metal shader cache**
Metal's own cache of compiled shaders, one folder per game
(`<user cache>/d9mt/<exe>/com.apple.metal`). Metal writes it; d9mt only picks the folder and trims
its usage index ([configuration](docs/configuration.md#metal-shader-cache)).

**Pipeline state cache**
The record of the pipelines a game used (shader identities plus the derived key), rebuilt in the
background in later sessions as soon as the game has created their shaders; it lives entirely in
`d3d9.dll` (`docs/state-cache.md`; ADR-0003).
_Avoid_: “shader cache” (that is the AIR cache).

**Prewarm**
The state cache's background rebuild, on `d9mt-prewarm` threads at the lowest priority
(`docs/state-cache.md` §5).

**Offline prewarm**
The same rebuild without the game: `d9mt-prewarm.exe` creates the shaders the recorded pipelines name
from the player's own files, builds every pipeline and leaves the player's state cache as it was
(`docs/prewarm-host.md`).

**State cache journal**
`<file>.journal`: an append-only file of the records since the last write of the state cache, so
they survive a kill or `ExitProcess` (`docs/state-cache-journal.md`).

**State cache seed**
A read-only state cache file (`D9MT_STATE_CACHE_SEED`) whose pipelines are added to the player's own
cache at load, where it doesn't have them, and saved there once a draw uses them
(`docs/state-cache.md` §3).

**Shader store**
`<file>.shaders`: the bytecode of the shaders the recorded pipelines use, kept only with
`D9MT_STATE_CACHE_SHADER_STORE=1` so the prewarm can start before the game creates them. Local to the
player's Mac, never distributed (`docs/state-cache.md` §3).
_Avoid_: “shader cache” (that is the AIR cache).

**Key signature**
The state cache file's hash of `RenderPsoKey`'s layout and a mapping version; a mismatch drops the
file's entries, so a bump resets every player's state cache. The one exception is a file with every
stride in the key under `dynamicVertexStride`: it is converted (`docs/state-cache.md` §2).

**Pipeline wait budget**
`d9mt.pipelineWaitBudgetMs`: the most the render thread waits per frame for compiles still
running before it skips the draws that need them ([configuration](docs/configuration.md#pipeline-wait-budget)).

## Memory and render passes

**Memory profile**
`auto`, `low`, `medium`, `high`, `ultra` or `unlimited`: the reported video memory and pool sizes,
picked from the Mac's RAM by `auto` ([configuration](docs/configuration.md#memory-profiles)).

**Attachment optimization**
The load/store decisions per render pass: a known clear is Clear-loaded, an unwritten attachment's
store is skipped ([configuration](docs/configuration.md#attachment-loadstore-optimization)).

**Restore**
The re-clear that gives a reader the contents of an attachment whose store was skipped (`restore`
in `STATS`, `RESTORE` lines) ([configuration](docs/configuration.md#attachment-loadstore-optimization)).

**Lossless compression**
Apple GPUs' transparent compression of textures, render targets included, which saves memory
bandwidth. A texture with `PixelFormatView` usage doesn't get it, so d9mt chooses it per texture
with that flag (`D9MT_TEX_PFV`, `driver/mtl/mtl_pfv.h`; [configuration](docs/configuration.md#developer-and-diagnostic-switches)).

**Scene scaling**
The opt-in `swtor` path that backs full-size scene targets with smaller Metal textures and
upscales the composite before native UI draws ([configuration](docs/configuration.md#environment-variables)).

**Resolve image**
The single-sampled texture of a multisampled one (`D3D9CommonTexture::GetResolveImage`) that d9mt
resolves into when a resolve can't write the game's texture directly: a `StretchRect` sub-rect, a
stretching blit, a readback, and on GPUs before Apple10 every resolve into a game's texture (the
resolve image has no lossless compression there; a copy into the game's texture follows).

## Presentation and pacing

**Frame cap**
`D9MT_FPS_CAP`: Present returns on a fixed cadence for a set frame rate. With vsync on and a rate
that divides the refresh rate it is **vsync-aligned**: every frame stays on screen for the same
number of refreshes (`presentAfterMinimumDuration`); otherwise it is a plain timer
(`driver/d3d9/d3d9_frame_cap.h`; [configuration](docs/configuration.md#environment-variables); #44).
_Avoid_: “FPS limiter” for d9mt's cap (SWTOR on Mac's *Frame Rate Limit* is the setting that
turns it on); DXVK's `d3d9.maxFrameRate` is the **DXVK limiter**.

**Even hand-out**
On the `swtor` app profile, with vsync and a full queue, Present's early returns are held until about
one refresh after the last one, so the game's clock steps as evenly as its frames appear on screen
(`driver/d3d9/d3d9_present_pacing.h`).

**Background throttle**
`D9MT_BG_FPS` / `D9MT_BG_FPS_MINIMIZED`: while the window is hidden or minimized, d9mt skips the
presents and Present sleeps to this rate (default 30 / 10 fps, `swtor` 10 / 10); for the first second after the
window disappears, or while there is no drawable, it paces to the display rate instead. Hidden for
longer, or on `swtor` minimized, it takes one system sleep per frame, without the sleeper's spin
(`driver/d3d9/d3d9_swapchain.cpp`; [configuration](docs/configuration.md#environment-variables)).

**Sleeper**
The sleep of the frame cap and the background throttle: the system's sleep in halves down to a
last piece of at most 1 ms, then a spin as long as the last piece recently overslept (200 µs to
4 ms). Wine's sleep on macOS wakes late by about half its length (`driver/d3d9/d3d9_frame_cap.h`; #44).
How late the sleep recently woke is kept by `driver/util/util_oversleep.h`. The DXVK limiter's sleep
(`driver/util/util_sleep.h`) keeps an estimate of its own and sleeps once per wait, not in halves.

## Diagnostics and measurement

**Hitch**
A frame longer than `D9MT_HITCH_MS` (default 50 ms), attributed to d9mt or to the game in a
`HITCH` line under `D9MT_PROFILE` (`driver/d3d9/d3d9_hitch.h`).

**Per-device outer-entry time**
d9mt's share of a frame in the `PACE` (`d9mt`) and `HITCH` (`inD9mtMs`) lines: the wall time of
the D3D9 entries on one device, from any thread, that began while no other entry was open on it.
It is neither the Present thread's time nor a sum over threads: an entry that overlaps another
thread's isn't counted (#81; [PERFORMANCE.md](PERFORMANCE.md) §4).

**Hash suite**
The D3D9 test programs `test/code_*.c` (except `code_sm3_ref` and `code_statecache`, which have
harnesses of their own), five frames each, whose frame hashes are compared with the base commit's; the correctness gate of every PR (CONTRIBUTING, *Definition of Done*).

**Base, basecopy**
**Base** is the commit a change is measured and hashed against. **Basecopy** is a byte-identical
copy of base, run next to the variants as a control for the harness (PERFORMANCE.md §2.3, §2.4).

**ABBA**
Paired rounds with balanced order reduce order bias; they do not by themselves cancel all drift. Record the realized schedule and validate it.

**a64**
A diagnostic comparison with both sources built with -falign-functions=64.
It changes function alignment but does not control data layout, all addresses
or page placement. Disappearance of a gap does not certify zero cost.

**Block**
One call of the benchmark harness: paired rounds of every variant under one admission, in one
setup. A bench's mode can change between blocks, so one block's interval doesn't carry to the
next (PERFORMANCE.md §2.3, §2.5).

**Mode, mode occupancy, within-mode contrast**
A **mode** is one of the few levels a bimodal bench's frame time settles at. A binary's **mode
occupancy** is how many of its runs fall in each mode. The **within-mode contrast** is the paired
contrast over the rounds in which both runs share a mode: diagnosis, not the change's cost
(PERFORMANCE.md §2.4, §2.5).

**Layout-matched**
A diagnostic comparison designed to reduce particular code/data placement
changes. State which placements remain uncontrolled. It is not a merge certificate.

**Outcome**
The reported effect, uncertainty and decision under PERFORMANCE.md. Keep timing
pending, not confirmed, confirmation incomplete and invalid distinct from an
accepted guard result. Unresolved does not mean zero cost.

**Council**
Independent review and debate used when requested for a policy or unresolved
technical decision. An unresolved microbenchmark flag does not automatically
require a council under ADR-0007.

**Fix, speed-only change**
A fix prevents wrong behavior, a hang, crash or GPU fault and is judged primarily
on correctness, with the representative regression guard and specified UAT.
A speed-only change needs positive representative and game evidence and other-
generation rendering coverage for default-on. Otherwise a reviewed experiment
uses a documented default-off switch. Existing optimizations stay as they are.

**Measurable resolution**
The sensitivity demonstrated for one metric, comparison schedule and condition.
It is not an assumed universal percentage. Report uncertainty and detection power
separately from the maintainer's accepted actionable regression guard.

**Smoothness guard**
The candidate's comparison with the last stable on tail frame times, hitch rates,
pacing and cost using validated metric-specific conditions, plus the specified
real-display and game checks. Material losses and cumulative known small costs
reach the maintainer before release.

**Quiet window**
A time slot in which a benchmark runs alone on the Mac: no game, no other build or benchmark
(PERFORMANCE.md §2.1).

**Null variation**
Measured variation with no intended treatment effect for a specified metric, schedule and condition. Identical-copy A/A does not establish cross-binary placement variation.

**Detection power**
The probability of detecting a specified effect under the calibrated comparison and its assumptions. Report it separately from uncertainty and the accepted guard.

**Actionable regression guard**
The maintainer-accepted loss for a metric and condition, supported by calibration of the actual schedule. No numerical guard is accepted yet.
