# Configuration

Every `dxvk.conf` option and environment variable d9mt reads. The [README](../README.md) has the
short version.

d9mt reads DXVK-style configuration: `dxvk.conf` next to the game's `.exe`
(or the file in `DXVK_CONFIG_FILE`), with environment variables taking
priority where both exist. Under CrossOver, environment variables reach the
game only through the bottle's `cxbottle.conf` (`[EnvironmentVariables]`),
not through a shell `export`.

## `dxvk.conf` options

The D3D9 options of DXVK's front-end apply (`d3d9.*`, `dxvk.maxFrameRate`,
...). Options added or worth knowing:

| Option | Default | Effect |
|---|---|---|
| `d3d9.presentInterval` | `-1` (the game decides) | `1` forces vsync, e.g. for games that request immediate present in borderless mode and tear |
| `d3d9.maxFrameRate` / `dxvk.maxFrameRate` | `0` (off) | frame-rate cap |
| `d3d9.maxAvailableMemory` | `-1` (= the memory profile's value) | video memory (MB) reported to the game |
| `d3d9.samplerLodBias` | `0` | an offset, clamped to -2 to 1, added to the `D3DSAMP_MIPMAPLODBIAS` of every sampler with mip filtering (`D3DSAMP_MIPFILTER` not `NONE`); `d3d9.clampNegativeLodBias`, when on, then raises a negative sum to 0. It has an effect only where the sampler bias does: on Apple10 GPUs (M5), see `D9MT_SAMPLER_LOD_BIAS` |
| `d3d9.allowOutOfRangeVsDefs` | `False` | accept hardware vertex shaders whose only float constants ≥ 256 are `def` immediates (advanced) |
| `d9mt.memoryProfile` | `auto` | `auto`, `low`, `medium`, `high`, `ultra` or `unlimited` (see below); env `D9MT_MEMORY_PROFILE` |
| `d9mt.reportedVramMB` | per profile | video memory reported when `d3d9.maxAvailableMemory` is unset |
| `d9mt.memoryBudgetMB` | per profile | soft Metal budget; currently only logged |
| `d9mt.writeOnlyDirect` | `True` (`False` in `unlimited`, except under the `swtor` app profile) | map DEFAULT-pool WRITEONLY buffers directly, like upstream DXVK; env `D9MT_WRITEONLY_DIRECT` |
| `d9mt.writeOnlyDemoteLocks` | `2` (`0` in `unlimited`, except under the `swtor` app profile) | a directly mapped buffer locked in place more often than this goes back to a staging copy; `0` = never; env `D9MT_WRITEONLY_DEMOTE` |
| `d9mt.memoryStats` | `False` | log a `DIAG MEM` line every 256 frames; env `D9MT_MEMSTATS` (`1`, or a frame interval ≥ 16) |
| `d9mt.resourceLabels` | `False` | label Metal resources for Xcode's GPU tools; env `D9MT_LABELS` |
| `d9mt.pipelineWaitBudgetMs` | `-1` (off: wait as long as it takes) | most the render thread waits per frame for shaders/pipelines still compiling before it skips the draws that need them (see below); `0` = never wait (= `D9MT_ASYNC_SKIP=1`); max `10000`; env `D9MT_PSO_WAIT_MS` |
| `d9mt.attachmentOpt` | `True` | attachment load/store optimization (see below); `D9MT_NO_ATTACHMENT_OPT=1` turns it off |
| `d9mt.stateCache` | `True` | pipeline state cache: record the pipelines the game uses, rebuild them in the background in later sessions ([state-cache.md](state-cache.md)); `D9MT_STATE_CACHE=0` turns it off too |

## Memory profiles

`auto` picks by installed RAM: up to 8 GB `low`, up
to 16 GB `medium`, up to 24 GB `high`, below 64 GB `ultra`, otherwise
`unlimited`. The tiers set the reported video memory (`low` 2 GB, `medium`
3 GB, otherwise 4 GB) and how much the driver keeps pooled
(staging blocks, staging bytes in flight, spare buffer backings, idle
upload-ring chunks, command allocators). `unlimited` behaves like the driver
before profiles existed (legacy pools, static buffers on a staging copy) and is meant for A/B
comparisons; the `swtor` app profile maps static buffers directly there too
(`D9MT_STATIC_BUFFERS_DIRECT`).

## Pipeline wait budget

When a draw needs a shader or pipeline that is
still compiling on the worker threads, the render thread waits for it by
default: no draw is ever missing, but a slow compile is a hitch.
`D9MT_ASYNC_SKIP=1` never waits and skips such draws instead: no hitch, but
objects pop in a few frames late. `d9mt.pipelineWaitBudgetMs = N` sits in
between: the render thread waits for pending compiles, but at most N ms per
frame in total (each wait gets what is left of the frame's N ms, so many
pending pipelines can't stack up their waits). Draws whose compile isn't done
when the budget runs out are skipped for that frame, as with
`D9MT_ASYNC_SKIP`; the compile carries on and the draws come back once it is
done. Most compiles finish within a few ms and are still waited for; only
the rare slow one is skipped, so a budget of e.g. `30` caps compile hitches
at about 30 ms in exchange for occasional brief pop-in. While a draw is
skipped, occlusion queries that cover it count fewer samples. Clears and
blits are never skipped (their pipelines are built on the spot). `D9MT_ASYNC_SKIP=1` takes
precedence and acts as a budget of `0`; without compile workers
(`D9MT_COMPILE_THREADS=0`) the budget is ignored. With `D9MT_PROFILE`, the
`COMPILE` and `HITCH` lines count skipped draws (`skipped=`) and waits cut
short by the budget (`budgetHit=`).

## Attachment load/store optimization

A Metal render pass loads each
attachment from memory when it starts and stores it when it ends. d9mt
creates a pass's encoder only when the pass ends, so it knows what the pass
did, and it tracks for each single-subresource attachment image whether its
contents are a known clear value:

- An attachment that holds a known clear (from creation or a clear) is
  Clear-loaded instead of read from memory.
- If no draw of the pass writes it and nothing samples it during the pass,
  its store is skipped. Its contents are still the clear value: the next pass
  Clear-loads it, and any other reader (sampling, copies, blits, resolves,
  readbacks, Present) gets it by a re-clear first (`restore` in `STATS`).
  Sampling reads only the view's aspects: a depth-stencil texture sampled as a
  shadow map or INTZ (depth) doesn't need its unstored stencil clear.
- Once a reader has needed such a clear (a target cleared every frame and
  sampled or copied later in the frame), the passes of the next 8 frames store
  it as before instead of leaving it to a re-clear; the hint lapses when the
  reads stop.
- A pass without draws whose clears needn't be stored gets no encoder at all;
  the clear moves into the next pass's load action.
- An MSAA color resolve (StretchRect) right after the pass that rendered the
  source becomes that pass's `StoreAndMultisampleResolve`, instead of a pass
  of its own that loads every sample again. Not when the pass sampled the
  destination: tiles would then read what other tiles already resolved.
- With `D3DPRESENTFLAG_DISCARD_DEPTHSTENCIL`, the pass still rendering into
  the auto depth-stencil at Present doesn't store it, and the next pass
  doesn't load it (wined3d discards it too). The `swtor` app profile does the
  same without the flag, at `EndScene` too, behind a guard
  (`D9MT_DISCARD_DEPTH_AT_PRESENT`).

Everything else is loaded and stored as before. Written contents are never
dropped: when a pass ends, nothing tells whether a later pass needs them
(only `D9MT_DEFERRED`'s whole-frame rules can). In SWTOR this removes the
load and store of the 2048² R32F color target that its shadow passes bind with
color writes off, about 32 MB per shadow pass. Memoryless textures aren't
used: D3D9 surfaces outlive the pass. `no_attach_opt` in the
`D9MT_DEBUG_FILE` flags switches back to the previous actions live, for A/B
tests; `att_trace` logs the decisions and the restores. With `D9MT_PROFILE`, a
`RESTORE` line follows each second's `STATS` line when there were restores:
the most frequent images (Metal format, size, aspects re-cleared), why (`sample`,
`copy`, `blit`, `resolve`, `readback`, `partial-clear`, ...) and the D3D9 call
they came from, e.g. `120x 2048x2048 Depth32Float_Stencil8 s sample@Draw`;
`RESTORE-SUMMARY` has the session's totals when the device is destroyed. `D9MT_DEFERRED` turns it off (deferred
passes have their own load/store rules).

## Metal shader cache

Metal keeps its own cache of compiled shaders per application. Under
CrossOver that is one folder for every app, so d9mt gives each game its own,
`<user cache dir>/d9mt/<exe>/com.apple.metal`, when `d3d9.dll` loads. Metal keeps
the first path set or read in a process, and a launcher or game can reach Metal
before it creates a device, so setting it later could leave the shared one. A path
that Mullion or DXMT set earlier stays. The result is one
`D9MT: Metal shader cache:` line in the log, written with the first device.
The first start with a new path begins with an empty cache; d9mt's AIR cache,
PSO archives and pipeline state cache don't move.

Metal's usage index in that folder, `archiveUsage.db`, has a fixed 1 MB map
that Metal never trims; once it is full, every write to it fails with
`MDB_MAP_FULL` (#123). At start, before Metal opens the folder, d9mt removes
the index if its `data.mdb` has reached 768 KB and logs
`d9mt: trimmed Metal archiveUsage.db (<n> bytes)`. It also removes the
`gpuarchiver-*` folders that ended processes left behind, in the background.
Nothing else in the folder is touched, the compiled shaders included, and
neither happens while another process of the same game runs: each one holds
`d9mt.lock` in the folder for as long as it lives. The system's default folder
is never cleaned. `D9MT_USE_DEFAULT_METAL_CACHE=1` turns all of this off.

## Environment variables

| Variable | Default | Effect |
|---|---|---|
| `D9MT_AIR_CACHE` | on | persistent compiled-shader cache (`<user cache dir>/d9mt/air-cache.sqlite3`); `0` turns it off, a path relocates it |
| `D9MT_PSO_ARCHIVE` / `D9MT_PSO_ARCHIVE_DIR` | on | Metal 4 pipeline archives in `<user cache dir>/d9mt/pso/` (last 8 sessions); `0` turns them off, `_DIR` relocates them |
| `D9MT_USE_DEFAULT_METAL_CACHE` | off | `1` leaves Metal's own shader cache where macOS puts it, shared with every CrossOver app that has none of its own. By default each game gets one in `<user cache dir>/d9mt/<exe>/com.apple.metal` ([Metal shader cache](#metal-shader-cache)). Any other value counts as unset |
| `D9MT_STATE_CACHE` | `~/Library/Caches/d9mt/state/<exe>.d9mtstate` | pipeline state cache file; `0` turns the cache off, a Unix directory or `.d9mtstate` file path relocates it. Launchers should set it to `"$(getconf DARWIN_USER_CACHE_DIR)d9mt/state"`, next to the AIR cache and PSO archives. Without it, d9mt uses that dir if Wine passes `TMPDIR` (CrossOver's doesn't), else `~/Library/Caches/d9mt/state` (home from `WINEHOMEDIR`), else the cache stays off (logged) |
| `D9MT_STATE_CACHE_MAX` | `1024` | most pipelines kept per game (least recently used dropped first), `64`–`16384`; every session's PSO archive holds every prewarmed pipeline, ≈ 45 KB each |
| `D9MT_STATE_CACHE_SEED` | off | absolute path (Unix or Windows) of a read-only `.d9mtstate` file whose pipelines are added to the player's cache at load, only those it doesn't have and only up to `D9MT_STATE_CACHE_MAX`. Never written to; a missing or bad file is a warning in the log ([state-cache.md §3](state-cache.md#3-file-format)) |
| `D9MT_STATE_CACHE_THREADS` | `2` | background prewarm threads (lowest priority, the second one only for long queues), `0`–`4`; `0` records and loads but never prewarms. They all pause while the game waits for a compile |
| `D9MT_STATE_CACHE_EAGER_PREWARM` | off | experiment, not measured yet: `1` lets every prewarm thread work from 2 ready pipelines on instead of more than 32, and on Macs with more than 8 cores keeps half of them (at least one) building while the render thread waits for a compile ([state-cache.md §5](state-cache.md#5-flow)) |
| `D9MT_STATE_CACHE_SHADER_STORE` | off | experiment, not measured yet: `1` keeps the bytecode of the shaders your recorded pipelines use in `<state cache file>.shaders` and, at the next launch, creates those shaders and prewarms their pipelines before the game creates them. For games that create shaders during play. At most 16 MiB, written only next to the state cache. **The file is derived from your own copy of the game: it is for this Mac only and must never be shared or shipped** ([state-cache.md §3](state-cache.md#3-file-format)) |
| `D9MT_COMMIT_FEEDBACK` | on | `0` commits without a feedback handler. By default each commit carries one (a new `MTL4CommitOptions` per commit), and a commit the GPU failed is a `D9MT-GPU-ERROR` line on stderr: the error's name and code (`PageFault`, `Timeout`, `InvalidResource`, …; Metal 4's queue errors as `queue Timeout` etc.), its description, the GPU start and end times, the host time and the commit count, the encoders that didn't complete when Metal lists them in the error (index in recorded order, state, label), and the error's other userInfo keys. At most 30 lines per 10 s, then a count of the suppressed. macOS's unified log has these errors only as `IOGPUMetalError: <private>` |
| `D9MT_COMPILE_THREADS` | `min(4, cores/2)` | shader/pipeline compile worker threads; `0` compiles on first use |
| `D9MT_COMPILE_MAXCONC` | `0` | `1` asks Metal at device creation to maximize concurrent pipeline compilation (`MTLDevice.shouldMaximizeConcurrentCompilation`): more of Metal's own compiler threads, which can compete with the game on Macs with few performance cores. A scheduling request, not guaranteed parallelism; an A/B switch. Independent of `D9MT_COMPILE_THREADS` |
| `D9MT_PS_PREFETCH` | the app profile's (`swtor`: `0`, `swg`: `1`, `generic`: `1`) | `1`: a pixel shader's stand-alone function (its AIR lookup or compile and its `MTLLibrary`) is queued at the shader's creation, after its Phase A (SM3 to IR), as a vertex shader's always is. `0`: it is made when a draw first needs it, or earlier when the state cache's prewarm builds a pipeline recorded with it; a draw that finds it still compiling waits for it (C5). Empty is unset, and so is a value of 260 characters or more, which d9mt can't read. Any other value reads as `1`, as it did before the app profile had the field, with a warning that doesn't repeat it. Read when Direct3DCreate9 creates d9mt's instance and logged in the app profile's fields line, with ` (D9MT_PS_PREFETCH)` after its value when the variable set it. `D9MT_PROFILE`'s `COMPILE` lines count the libraries made (`shaders=`) |
| `D9MT_PS_IR_PREFETCH` | `1` (the app profile's, on in all profiles) | `1`: a pixel shader's Phase A (SM3 to IR) is queued at its creation. `0`, with `D9MT_PS_PREFETCH` off: it runs when the shader's first function is asked for, by a draw or the prewarm, on that function's thread, so the program keeps its copy of the bytecode until then. With `D9MT_PS_PREFETCH` on it has no effect (the queued function needs Phase A first). Exactly `0` or `1`; empty is unset, and so is a value of 260 characters or more; any other value is ignored with a warning that doesn't repeat it. Read when Direct3DCreate9 creates d9mt's instance and logged in the app profile's fields line, with ` (D9MT_PS_IR_PREFETCH)` after its value when the variable set it. `D9MT_PROFILE`'s `COMPILE` lines count Phase A runs (`phaseA=`) |
| `D9MT_ASYNC_SKIP` | off | `1` skips draws whose pipeline isn't ready yet: less stutter, brief pop-in; overrides `D9MT_PSO_WAIT_MS` |
| `D9MT_PSO_WAIT_MS` | off | wait at most this many ms per frame for pending pipelines, then skip (see `d9mt.pipelineWaitBudgetMs`); `off` or `-1` overrides a `dxvk.conf` value |
| `D9MT_IMAGE_MAP` | on | `0` turns off the image map: `d9mt: image <when> <name> <start>-<end>` lines (their `__TEXT` range) for Metal, each device's driver (AGXMetal…), IOGPU, MetalTools and GPUCompiler (those loaded), and the dyld shared cache's range (`d9mt: image <when> dyld-shared-cache …`), so a `D9MT-FATAL` address that no PE module holds (`no module known at install`) maps to an image and offset offline (`atos` on the same macOS build). Logged by the bridge (`bridge/unix/winemetal_unix.c`) twice per process: at the first device enumeration (`devices`) and before the first render pipeline build (`first-pso`). Never from a dyld callback or an exception handler, and no walk of dyld's image list: each image is found from an address it holds, logged only if it lies in the shared cache (mapped for the life of the process), and held with `dlopen(RTLD_NOLOAD)` while its header is read. With it, once, a `d9mt: device "<name>" …` line per Metal device: its limits (threads and memory per threadgroup, buffer length, working set, argument-buffer samplers, sparse tile size, concurrent compilation tasks) and families (Apple7–Apple10, Metal3, Metal4) |
| `D9MT_FATAL_LOG` | on | `0` turns off the fatal-exception log: a vectored exception handler in d3d9.dll writes a `D9MT-FATAL` line for each fatal exception (an NTSTATUS of the 0xC0000000 class: access violation, integer divide by zero, illegal instruction, …) with the code, the address as module+RVA (a module d3d9.dll knew at install, its range read then: the exe, d3d9.dll, winemetal.dll, ntdll, kernelbase, kernel32, user32, the C runtimes …; any other address, a DLL loaded later or one outside every PE image such as Metal, is the raw address with `no module known at install`, see `D9MT_IMAGE_MAP`), the thread's id, and the d9mt step entered last on any thread (render PSO build, MSAA texture creation, Present, …): the first 8, then one line that says more were left out. C++ throws, thread naming and debug output are not of that class and are never logged; a stack overflow is never logged either. It never handles anything (always `EXCEPTION_CONTINUE_SEARCH`), so a game that catches its own crash still does, and still ends with the exception code as its exit code (0xC0000094 → Unix status 148). In the handler it allocates nothing, takes no lock (no `VirtualQuery`, which takes Wine's virtual-memory lock), reads no image; the line goes out in one `write` to the log (Wine's `__wine_dbg_write`). Installing it pins d3d9.dll for the life of the process. At most 64 threads at once are inside it (a lock-free table of thread ids, its recursion guard); a fault on a 65th at the same time isn't logged, and goes on as without the log. It runs only when an exception is dispatched; the steps are one relaxed pointer store each at a few places, none per draw (`driver/util/util_fatal_log.h`) |
| `D9MT_GPU_CANARY` | on | `0` turns off the GPU canary: three cases mark a command buffer's slot: a present copy into the drawable marks it in its own encoder; a present that ends in a render blit gets a marking encoder of its own every frame; a command buffer that doesn't present gets one on every 4th, and only if no canary ran for 250 ms (`driver/backend/mtl_canary_gate.h`). The mark goes into the command buffer's slot in a 16 KiB buffer; a command buffer that completed without its mark was discarded by the GPU (after a page fault: always the command buffers queued after it, the faulting one if the fault came before the mark); `D9MT-GPU-CANARY: on` once the first mark arrived (or `off` and why), so a log shows the canary worked and is a `D9MT-GPU-LOST` line in the log (the first 20, then a summary at most every 10 s, and the session's total). macOS itself only logs `IOGPUMetalError` in its unified log |
| `D9MT_NO_ATTACHMENT_OPT` | off | `1` turns the attachment load/store optimization off (see `d9mt.attachmentOpt`) |
| `D9MT_FLUSH_CAP` | the app profile's (`swtor`: `1`, `swg`: `0`, `generic`: `0`) | `1` caps the heuristic flushes at strong hints, as upstream DXVK does on tiling GPUs: a full CS chunk and the other weak hints no longer submit a command buffer mid-frame (#143). `0`: every hint can submit, as before. `d3d9.reproducibleCommandStream` takes precedence ([`g1-early-commit.md`](g1-early-commit.md) §7). Empty is unset, and so is a value of 260 characters or more, which d9mt can't read. Any other value reads as `0`, as it did before the app profile had the field, with a warning that doesn't repeat it. Read when Direct3DCreate9 creates d9mt's instance and logged in the app profile's fields line, with ` (D9MT_FLUSH_CAP)` after its value when the variable set it; with the cap on, the device logs `D9MT: flush cap ImplicitStrongHint (app profile flushCap)`. `D9MT_PROFILE`'s `flushCapped` counts the hints it holds back |
| `D9MT_CONST_UPLOAD_ALIGN16` | the app profile's (`swtor`: `1`, `swg`: `0`, `generic`: `0`) | `1`: each draw's shader constant upload (a vertex or pixel shader's float, int and bool constants, and a relatively addressed vertex shader's floats) and each spec data upload (the 80-byte block of alpha test, fog, sampler and bool state both stages read) take their size rounded up to 16 bytes in their 1 MiB rings, and start at the next 16-byte boundary; `0`: rounded up to 256 bytes, as before (a shader constant upload fills the rest with zeros, the spec data leaves it unwritten). The shaders read every constant buffer as 16-byte vectors, Metal's own minimum is 4 bytes on every Apple GPU family, and no shader reads past the bytes uploaded for its draw (a relatively addressed read is clamped to the uploaded count, whose spare register stays zeroed), so the packing changes no value a shader reads; it copies fewer bytes and wraps the rings less often. The fixed-function, clip-plane and vertex-blend buffers stay at 256. Exactly `0` or `1`; empty is unset, and so is a value of 260 characters or more, which d9mt can't read; any other value is ignored with a warning that doesn't repeat it. Read when Direct3DCreate9 creates d9mt's instance and logged in the app profile's fields line, with ` (D9MT_CONST_UPLOAD_ALIGN16)` after its value when the variable set it. `D9MT_PROFILE`'s `upVsKiB`, `upPsKiB` and `upSpecKiB` count the bytes, `upVsPadKiB` and `upPsPadKiB` the padding, `upWrap` the ring wraps |
| `D9MT_DISCARD_DEPTH_AT_PRESENT` | the app profile's (`swtor`: `1`, `swg`: `0`, `generic`: `0`) | `1`: the implicit (auto) depth-stencil is discarded at `EndScene` and at Present, as `D3DPRESENTFLAG_DISCARD_DEPTHSTENCIL` makes it at Present: the pass that renders into it then doesn't store it, and the next one doesn't load it. For a game that clears all of it at the start of every frame without setting the flag (SWTOR). `EndScene` is a discard point because its flush can end the frame's last pass, and decide its stores, before Present. Under the `swtor` app profile an MSAA surface is discarded at Present only, where `EndScene` doesn't flush: the game resolves it between the two. Guarded: each of these points ends a window, and the discard starts only after 60 windows whose first use of that surface was a `Clear` of every aspect it has (depth, and stencil when the format has one) over the whole surface, and only while it is the bound depth-stencil. A window without any use of it counts neither way. The first window whose first use is anything else (a draw while it is bound, a partial clear, a `StretchRect`, `GetRenderTargetData`, `UpdateSurface`, a RESZ resolve or a lock) turns it off for the session and logs `D9MT: discardDepthAtPresent off for this session: ...` with that use, a clear's area, rectangles and scissor, and the surface's size and samples; a game that draws a second scene without clearing never gets the discard. If that window comes after the discard started, the discard is taken back first: a render pass still open since the discard point keeps its contents and stores them, and only a pass that already ended leaves that window reading depth and stencil the discard dropped. A device `Reset` counts the 60 windows again. The first discard logs `D9MT: discardDepthAtPresent: the auto depth-stencil is discarded at EndScene and Present from ...`. `0`: kept unless the game sets the flag, as before. Exactly `0` or `1`; empty is unset, and so is a value of 260 characters or more, which d9mt can't read; any other value is ignored with a warning that doesn't repeat it. Read when Direct3DCreate9 creates d9mt's instance and logged in the app profile's fields line, with ` (D9MT_DISCARD_DEPTH_AT_PRESENT)` after its value when the variable set it |
| `D9MT_DROP_UNUSED_DEPTH_ATTACHMENT` | the app profile's (`swtor`: `1`, `swg`: `0`, `generic`: `0`) | `1`: a render pass none of whose draws tests or writes depth or stencil leaves its depth-stencil out of the pass: no load and no store of it, and memory keeps what the last pass stored, so the next pass that attaches it loads that. The pass keeps the attachment when any draw in it has the depth test, depth writes or the stencil test on, when its pixel shader writes depth (`oDepth`), when an occlusion query counts during one of its draws, when a clear of depth or stencil is folded into it or drawn inside it (`D9MT_INPASS_CLEAR`), when its commands were encoded before it ended (a full command chunk), and when it has no colour target. With the attachment optimization only (not with `D9MT_NO_ATTACHMENT_OPT` or `D9MT_DEFERRED`). Metal 4 pipelines carry no depth or stencil formats, so such a pass uses the same pipelines: nothing more is compiled. `0`: every pass keeps its depth-stencil, as before. Exactly `0` or `1`; empty is unset, and so is a value of 260 characters or more, which d9mt can't read; any other value is ignored with a warning that doesn't repeat it. Read when Direct3DCreate9 creates d9mt's instance and logged in the app profile's fields line, with ` (D9MT_DROP_UNUSED_DEPTH_ATTACHMENT)` after its value when the variable set it. `D9MT_PROFILE`'s `dsDrop` counts the passes per frame |
| `D9MT_LIMIT_FRAME_LEAD` | `0` | Experimental on all app profiles (`generic`, `swtor`, `swg`). Use a single digit. `0` keeps the usual command stream pacing. `1`, `2` or `3` limit [frames awaiting GPU completion](#frame-lead) per swapchain. Other values warn at startup and are ignored. |
| `D9MT_AB_USED_MASK` | `0` on all app profiles | Experimental. Set to `1` to reuse a stage’s argument buffer when only constant buffer slots absent from the shader’s reflection changed. A new shader, pass, argument table or command buffer, a shadow visit restore or an unknown mapping requires a fresh upload. Read at startup and logged as `abUsedMask`. Only `0` and `1` are valid. Other values warn and are ignored. With `D9MT_PROFILE=1`, compare actual uploads (`abBuild`) with disjoint candidates (`abAvoidVs`, `abAvoidPs`). Candidates include skipped uploads and disjoint texture or sampler changes that still rebuild. |
| `D9MT_BULK_NULL_TABLE` | `0` on all app profiles | Experimental. Set to `1` to initialize null buffer addresses, typed texture IDs and samplers in one Wine call per new argument table. `0` keeps per-slot calls. Other values warn and are ignored. Logged at startup as `bulkNullTable`. |
| `D9MT_RELEASE_ARRAY` | `0` on all app profiles | Experimental. Set to `1` to release up to 4096 Metal objects per Wine call within one retired batch, in order after buffer recycling and before fence signals. `0` keeps per-object calls. Other values warn and are ignored. Logged at startup as `releaseArray`. |
| `D9MT_AB_SKIP_EQUAL` | `0` on all app profiles | Experimental. Set to `1` to skip the upload when every resolved argument buffer word matches the stage’s current slice. A shader, layout, binding mode, pass, table, command buffer or ring chunk change, a shadow visit restore or a reset forces a fresh upload. If enabled, `D9MT_AB_USED_MASK` filters unused constant buffer slots first. Only `0` and `1` are valid. Other values warn at startup and are ignored. Logged as `abSkipEqual`. With `D9MT_PROFILE=1`, `abBuild` counts uploads. When equality skips occur, `abEqual` counts them and `abEqualB` reports the payload bytes saved. Skips can overlap with `abAvoidVs` and `abAvoidPs` candidates. |
| `D9MT_CS_CONSTANTS` | `0` on all app profiles | Experimental. With `1`, the CS thread packs static float-only programmable vertex shader constants. The game thread reserves storage and sends a full 256-register seed on first use and after resets, stateblock application or an overflowing fallback (>64 changed registers). Subsequent uploads send up to 64 changed registers. Larger changes, API reads above c255, dynamic indexing, int or bool layouts, software or mixed vertex processing and DMA stay synchronous; non-overflowing fallbacks keep the mirror seeded. With `0`, all packing stays synchronous. Logged as `csConstants`. Other values warn and are ignored. |
| `D9MT_CS_RETRY_APPEND` | `0` on all app profiles | Experimental. With `1`, a draw retried successfully after a full chunk can batch with the next compatible draw. With `0`, the next draw starts a separate command. Logged at startup as `csRetryAppend`. Only `0` and `1` are valid. Other values warn and are ignored. |
| `D9MT_CS_QUEUE_WAKE` | `0` on all app profiles | Experimental. With `1`, enqueueing a chunk signals the CS worker only if both the ordered and high-priority queues were empty, and the consumer skips locking and signalling `m_condOnSync` when no thread is waiting in `synchronize()` or a synchronous inject. With `0`, every enqueue and completion signals as before. Shutdown signals stay unchanged. Independent of `D9MT_CS_RETRY_APPEND`. Logged at startup as `csQueueWake`. Only `0` and `1` are valid. Other values warn and are ignored. |
| `D9MT_DRAW_VB_RANGE` | `0` on all app profiles | Experimental. With `1`, consecutive offset changes on the same stream 0 vertex buffer with unchanged nonzero stride use the last offset. An adjacent hardware draw records the range and draw in one CS command. Instancing, multiple streams, system memory, UP draws, fans and intervening commands use separate binds. Read at startup and logged as `drawVbRange`. Only `0` and `1` are valid. Other values warn and are ignored. `D9MT_PROFILE` reports `offsetToDraw` candidates, which can include draws that still need separate binds. |
| `D9MT_PRESENT_DEADLINE` | `0` | Experimental [present deadline](#present-deadline) on all app profiles (`generic`, `swtor`, `swg`). Set exactly `1` to enable or `0` to disable. Other values warn at startup and are ignored. |
| `D9MT_PROMOTION` | `0` | Experimental [ProMotion pacing](#promotion) on all app profiles (`generic`, `swtor`, `swg`). Set exactly `1` to enable or `0` to disable. Other values warn at startup and are ignored. |
| `D9MT_FPS_CAP` | off | frame rate cap with even frame times (`20`–`1000`), for heat and battery: with vsync and a cap that divides the refresh rate (30 at 60 Hz; 30, 40, 60 at 120 Hz) every frame stays on screen for the same number of refreshes (`presentAfterMinimumDuration`); otherwise (40, 45 at 60 Hz, or vsync off) an exact timer, frames then shown for uneven numbers of refreshes at 60 Hz; at or above the refresh rate with vsync, nothing (vsync caps already). Logs a `frame cap` line. Takes over from `d3d9.maxFrameRate` while it caps ([`driver/d3d9/d3d9_frame_cap.h`](../driver/d3d9/d3d9_frame_cap.h)) |
| `D9MT_FPS_CAP_ALIGN` / `D9MT_FPS_CAP_SPIN_US` | on / `200` | `0`: the cap's timer only, no vsync alignment; the least time the cap's and the background throttle's sleep spin before the deadline (more while the system's sleep oversleeps, at most 4 ms) |
| `D9MT_PRESENT_FOLD_RESOLVE` | `0` | Experimental, `swtor` app profile only. Set to `1` to resolve a full-size MSAA back buffer into the swapchain’s single-sample image when the final render pass stores its samples. A closed pass, hidden window, partial or scaled Present, or first Present after reset keeps the separate resolve. The resolve image follows `D9MT_TEX_PFV`. With `D9MT_PROFILE=1`, `STATS` reports `presentFold` and `presentFallback` counts per reporting window. Set to `0` to restore the usual path. |
| `D9MT_LOW_SPIN` | `0` | Experimental, `swtor` app profile only. Set to `1` to sleep without spinning during background throttling, including minimized windows and display-rate stall pacing. Foreground waits use separate oversleep history and spin for at most 100 µs, even with a higher `D9MT_FPS_CAP_SPIN_US`. With that floor set to zero, only recent oversleep adds spin. Late wakeups can cause uneven frame times. Set to `0` or leave unset for the usual shared adaptive spin. |
| `D9MT_BG_FPS` / `D9MT_BG_FPS_MINIMIZED` | `30` / `10` | the background throttle: the rate Present sleeps to while the window is hidden / minimized; `0` turns it off |
| `D9MT_DRAWABLE_TIMEOUT_MS` | max(3 frames, 50 ms) | longest wait for a drawable before a present is skipped |
| `D9MT_DEPTH_BIAS_VS` | off | `1` (opt-in, for A/B and testers) moves the constant depth bias (`D3DRS_DEPTHBIAS`) into the vertex shader on float depth formats (D24S8, D24X8, INTZ, D24FS8 and D32F_LOCKABLE, which are all Depth32Float(_Stencil8) on Apple GPUs). D3D9's bias is absolute in depth-buffer units, but Metal's constant bias on a float format scales with the depth's exponent, so the hardware path gives only half the bias below z = 0.5, a quarter below 0.25, and so on (#163). The vertex shader adds k·w to clip-space z (k = DEPTHBIAS / the viewport's depth range) and writes the original near and far planes as clip distances 6 and 7, so clipping stays the original geometry's (for finite positions with normal, not subnormal, z and w; no claim beyond that); the hardware keeps the slope term, and Metal's depth clip mode is clamp while k ≠ 0, so a fragment the bias moves past the near or far plane is kept. **The biased depth is not clamped to the viewport's depth range:** with MinZ and MaxZ narrower than [0, 1] it can leave [MinZ, MaxZ] by up to the bias, as it does on the hardware path. D3D9's documentation defines no clamp of the biased depth (its viewport page says MinZ and MaxZ "are not used for clipping"); D3D10 and later clamp the final depth to the viewport's range (D3D11.3 §15.6), and d9mt doesn't follow that rule here. Apple documents no range for Metal's clamp mode, on the M5 Max it isn't the viewport's (`test/code_depth_bias.c`, rows K), and Metal's render encoder offers no clamp to a chosen range (its depth bounds test discards fragments), so one per sample would need a depth write in every pixel shader of a biased draw. Only triangle draws with a programmable vertex shader and a pixel shader that doesn't write depth; not with \|k\| > 2^-6 (a 0.001-wide depth range, say), a subnormal k, or the `depth_clamp` debug flag; a vertex with \|z\| > 2^126 or \|w\| outside [2^-100, 2^126] keeps its unbiased z (a triangle mixing such vertices gets a partial bias, and that bias's own gradient is an artificial slope: with a slope-scaled bias it moves the whole triangle); D16, fixed-function and POSITIONT draws, lines and points keep the hardware path. Off: today's behaviour; no vertex shader is rewritten, so every shader's code and AIR cache entry are the same as without the feature. On: every vertex shader is compiled in its rewritten form (its own AIR cache entries, compiled once; switching back uses the unrewritten entries again), and without a bias the extra code leaves z and the clip distances unchanged; a vertex shader the rewrite can't handle logs `D9MT: depth bias: <vs>: not in the expected form` and keeps the hardware path. Read once per process |
| `D9MT_AIR_FASTMATH` | off | `1` restores full fast-math in compiled shaders (faster, but can produce NaN specks) |
| `D9MT_METALFX` | off | Only `1` enables [MetalFX spatial upscaling](gpu-4k.md#metalfx-present) for full-frame SDR BGRA8 upscales up to 2× with matching aspect ratios. Managed fullscreen fits the image with black bars. The linear fallback uses the same placement. |
| `D9MT_SCENE_SCALE` | off (`0`) | Experimental [scene scaling](gpu-4k.md#scene-scaling) for the `swtor` profile only. Use `0.50`–`0.90` (for example `0.67`) with a single-sample BGRA8 backbuffer of at least 1280×720. Keep the game at native resolution and MSAA off (a multisampled backbuffer disables scaling and logs one warning). MetalFX Spatial or a linear blit scales the 3D scene before the UI. Invalid values disable it. Independent of `D9MT_METALFX`. |
| `D9MT_METALFX_TRACE` | off | Set to `1` to log geometry, route and fallback changes for `D9MT_METALFX=1` (`D9MT-FX:`, up to ten lines per second per CS thread) or changes to the scene upscale and its trigger (`D9MT-FX-SCENE:`). |
| `D9MT_APP_PROFILE` | the exe's | the app profile ([ADR-0008](adr/0008-tuned-for-swtor-behind-an-app-profile.md), [ADR-0010](adr/0010-swg-app-profile.md)): `generic`, `swtor` or `swg`, in any case, instead of the one the game's exe selects (`swtor.exe` selects `swtor`, `swgclient_r.exe` selects `swg`, both in any case and any folder; every other exe `generic`). For tests and A/Bs. Empty is unset, and so is a value of 260 characters or more, which d9mt can't read. Any other value is ignored, with a warning that doesn't repeat it, and the exe decides. An exe path d9mt can't read (260 characters or longer, Windows' `MAX_PATH`) selects `generic`; `D9MT_APP_PROFILE` still works there. Today `swg` holds the same defaults as `generic` (see [App profiles](#app-profiles)). Read when Direct3DCreate9 creates d9mt's instance, and logged: `d9mt: app profile swtor (exe swtor.exe)` or `d9mt: app profile swg (exe SwgClient_r.exe)`, with `D9MT_APP_PROFILE, ` before `exe` when the variable chose it (the exe's file name only, never its folder) |
| `D9MT_STATIC_BUFFERS_DIRECT` | the app profile's (`swtor`: `1`, `swg`: `0`, `generic`: `0`) | `1`: static buffers (DEFAULT pool, `D3DUSAGE_WRITEONLY` without `DYNAMIC`) are mapped directly on every memory profile, and go to a staging copy after `d9mt.writeOnlyDemoteLocks` in-place locks (2 unless set), as below 64 GB of RAM. It changes only `unlimited`, which otherwise stages them (and then also tracks the uses of DYNAMIC buffers, as the other profiles do). `0`: each memory profile's own choice. Empty is unset, and so is a value of 260 characters or more, which d9mt can't read; any other value is ignored, with a warning. `d9mt.writeOnlyDirect`, `d9mt.writeOnlyDemoteLocks` and their variables win over it. Logged after the app profile: `d9mt: app profile fields: staticBuffersDirect on, inpassClear on, keepPassOverClearVisit on, psPrefetch off, psIrPrefetch on, flushCap on, discardDepthAtPresent on, dropUnusedDepthAttachment on, constUploadAlign16 on`, with ` (D9MT_STATIC_BUFFERS_DIRECT)` after its value when the variable set it |
| `D9MT_INPASS_CLEAR` | the app profile's (`swtor`: `1`, `swg`: `0`, `generic`: `0`) | `1` draws a part-surface depth/stencil clear (a D3D9 `Clear` of depth or stencil clipped to a smaller viewport or to rectangles) of the open render pass's own depth-stencil inside that pass, as a draw with the clear's depth-stencil state, viewport and scissor, and then sends the pass's own state again (#129); `0` ends the pass and clears in a pass of its own, as before. Not while an occlusion query counts, not with `D9MT_DEFERRED`, and never for another surface than the pass's depth-stencil. Not either for a depth-stencil texture shaders can sample (INTZ, a D24S8 texture), nor in a pass with a feedback loop. Exactly `0` or `1`; empty is unset, and so is a value of 260 characters or more, which d9mt can't read; any other value is ignored with a warning that doesn't repeat it. Read when Direct3DCreate9 creates d9mt's instance, and logged in the app profile's fields line (`D9MT_STATIC_BUFFERS_DIRECT`), with ` (D9MT_INPASS_CLEAR)` after its value when the variable set it; the first clear drawn in a pass logs `D9MT: inpassClear: a depth/stencil clear drawn inside its pass`. `D9MT_PROFILE`'s `clrRectDsIn` counts them |
| `D9MT_KEEP_PASS_OVER_CLEAR_VISIT` | the app profile's (`swtor`: `1`, `swg`: `0`, `generic`: `0`) | `1`: when an open render pass's targets are switched for other targets (a "visit") that are only cleared, or not even that, and the open pass's own views then come back, the open pass goes on instead of being stored and loaded again. The visit's clears take the state a skipped clear-only pass leaves (the clear not in memory yet; a later reader restores it first). The visit ends the open pass, as before, when it draws, when anything else reads, writes, copies, resolves or presents, when an occlusion query begins or ends, when a third set of targets is bound, when its targets share an image with the open pass, and when the pass it would be needs a store: a reader wanted that clear in memory lately, or one of its images is still bound for sampling when the open pass's targets come back. `0`: every target change ends the open pass, as before. With the attachment optimization only, and during a G1 carry only with `D9MT_CLEAR_VISIT_CARRY` or active shadow reordering. Disabled with `D9MT_NO_SAMEVIEW_SKIP`. Exactly `0` or `1`; empty is unset, and so is a value of 260 characters or more, which d9mt can't read; any other value is ignored with a warning that doesn't repeat it. Read when Direct3DCreate9 creates d9mt's instance and logged in the app profile's fields line, with ` (D9MT_KEEP_PASS_OVER_CLEAR_VISIT)` after its value when the variable set it. `D9MT_PROFILE`'s `visitKept` counts the visits the open pass stayed open across; a restore later in that pass can still end it |
| `D9MT_CLEAR_VISIT_CARRY` | `0` on all app profiles | `1` enables clear-only visits even when `keepPassOverClearVisit` is off. A target-zero change can defer a flush through [G1](g1-early-commit.md). A disjoint visit can start during a carry and a flush can be carried during the visit. These three need no feedback loop and no active occlusion query. Other visits and carries follow their usual rules. With shadow reordering off, the usual attachment size, GPU backlog and two-carry limit apply. A draw ends the visit in order, without shadow pools or renames. `D9MT_REORDER_SHADOW_VISITS` independently enables its own carry rules. Visits require attachment optimization and same-view skipping. Exactly `0` or `1` at `Direct3DCreate9`, logged in the app profile fields. Empty is unset and invalid values are ignored with a warning. Compare `D9MT_PROFILE` counts for `carried`, `carryRefused`, `carryCap`, `visitKept` and `split` at the same flush cap |
| `D9MT_REORDER_SHADOW_VISITS` | the app profile's (`swtor`: `0`, `swg`: `0`, `generic`: `0`) | `1`: extends `keepPassOverClearVisit` to drawing depth-only shadow visits targeting a sampled single-subresource 2D depth-stencil texture ([ADR-0009](adr/0009-reorder-shadow-visits-with-lazy-renaming.md)). At the first draw of a visit whose depth-stencil holds a known full clear and was sampled since its last write, d9mt lazily takes a fresh Metal texture backing from the texture's pool (`D9MT_SHADOW_POOL_SIZE`), records the shadow visit into its own command chunk, encodes the shadow pass ahead of the open scene pass, and carries the open scene pass across G1 render-target commits. On the first guard miss or pool exhaustion, d9mt falls back to D3D9 order for the rest of that frame. `0`: off. With the attachment optimization only, never with `D9MT_DEFERRED` or `D9MT_NO_SAMEVIEW_SKIP`. Exactly `0` or `1`; read at `Direct3DCreate9` and logged in the app profile's fields line. `D9MT_PROFILE` reports `shReord`, `shRen`, and per-reason fallback counts `shFb`. When a rename allocation fails, `shFbAlloc` reports these fallbacks separately from pool exhaustion |
| `D9MT_SHADOW_POOL_SIZE` | `12` | Maximum number of physical Metal texture backings kept per renamed shadow-map texture when `D9MT_REORDER_SHADOW_VISITS=1` (0–64; backings are allocated lazily on demand and recycled only once their last-use GPU serial retires, ADR-0001). Values `<= 1` force pool exhaustion on the first rename |
| `D9MT_MEMORY_PROFILE`, `D9MT_WRITEONLY_DIRECT`, `D9MT_WRITEONLY_DEMOTE`, `D9MT_MEMSTATS`, `D9MT_LABELS` | | see the `dxvk.conf` table |
| `DXVK_LOG_PATH`, `DXVK_LOG_LEVEL` | none, `info` | log directory and verbosity, as in DXVK |

## App profiles

Defaults per app profile (`driver/mtl/mtl_app_profile.h`,
[ADR-0008](adr/0008-tuned-for-swtor-behind-an-app-profile.md),
[ADR-0010](adr/0010-swg-app-profile.md)). Today `swg` matches `generic` on every field; a
field changes there only with a fix proven on SWGL under
[ADR-0007](adr/0007-correctness-and-representative-performance.md).
Every other experimental field defaults to `0` (`false`) on all profiles;
`D9MT_PRESENT_FOLD_RESOLVE`, `D9MT_LOW_SPIN` and `D9MT_SCENE_SCALE` apply to `swtor` only.

| Field | Override | `generic` | `swtor` (`swtor.exe`) | `swg` (`swgclient_r.exe`) |
|---|---|---:|---:|---:|
| `staticBuffersDirect` | `D9MT_STATIC_BUFFERS_DIRECT` | off | on | off |
| `inpassClear` | `D9MT_INPASS_CLEAR` | off | on | off |
| `keepPassOverClearVisit` | `D9MT_KEEP_PASS_OVER_CLEAR_VISIT` | off | on | off |
| `flushCap` | `D9MT_FLUSH_CAP` | off | on | off |
| `frameFlushPacing` | none | off | on | off |
| `dropUnusedDepthAttachment` | `D9MT_DROP_UNUSED_DEPTH_ATTACHMENT` | off | on | off |
| `foldDepthResolve` | none | off | on | off |
| `constUploadAlign16` | `D9MT_CONST_UPLOAD_ALIGN16` | off | on | off |
| `psPrefetch` | `D9MT_PS_PREFETCH` | on | off | on |
| `psIrPrefetch` | `D9MT_PS_IR_PREFETCH` | on | on | on |
| `discardDepthAtPresent` | `D9MT_DISCARD_DEPTH_AT_PRESENT` | off | on | off |
| `sceneScale` | `D9MT_SCENE_SCALE` | off | allowed | off |
| `reorderShadowVisits` | `D9MT_REORDER_SHADOW_VISITS` | off | off | off |

## Developer and diagnostic switches

| Variable | Effect |
|---|---|
| `D9MT_OVERLAY` | [Performance overlay](#performance-overlay), off when unset, empty or `0`. Choose lines with `fps,frametime,gpu,draws,cpu,switches,version`, or use `1` or `full` for `fps,frametime,draws,version`. |
| `D9MT_OVERLAY_POS` | Anchor, default `top-left`. Hyphens are optional. |
| `D9MT_OVERLAY_OFFSET` | Two signed integer point offsets `x,y`, default `0,0`. Each is clamped to −4096 through 4096. |
| `D9MT_OVERLAY_SCALE` | Text scale, default `1.0`, clamped to 0.5 through 4.0. |
| `D9MT_PROFILE` | per-frame timing lines (`PSOBUILD`, `AIRCOMPILE`, compile counters), `HITCH` lines that attribute frames longer than `D9MT_HITCH_MS` (default 50) to d9mt or to the game (ending in the local wall clock and the presenter's state: `| at=HH:MM:SS.mmm vis=0x3 stalled=0`, so a hitch at a Space switch, the window leaving the screen, tells itself apart from one on screen; `PACE` and `STATS` end in `| at=` too), and a `STATS` line every second: fps, Present-to-Present frame time (avg/p99/max, frames over 33 and 50 ms), per-frame render passes, skipped passes, command buffers, draws, attachment loads/stores and the estimated attachment traffic saved, the render thread's CPU time in the attachment optimization (`attMs`, ms per second) and clears folded into a pass or given one of their own, compiles and render-thread compile waits, Metal's allocated MiB, the front end's flush requests by origin, shader constant writes and uploads, the split bytes by reason, the clear paths and the lock waits (buffer Locks that found the CS thread behind or the GPU still using the buffer, of them the static buffers', the second's demotions, readbacks that found the same: counts and ms; fields: `driver/d3d9/d3d9_stats.h`), plus a `RESTORE` line in seconds with attachment restores and `RESTORE-SUMMARY` at device destruction (`driver/mtl/mtl_restore_stats.h`), a `STAGING` line in seconds that charged the staging window (charges and throttle waits by producer, the bytes in flight, reused and new backings and blocks; `driver/d3d9/d3d9_staging_stats.h`), and a `PACE` line every second: the interval between the game's Present calls (min/avg/max, standard deviation), d9mt's share of each frame as per-device outer-entry time (the D3D9 entries on the device, from any thread, that began while no other entry was open on it; the Present thread's time only when the game calls d9mt from one thread), the device's blocked time from any thread (the cap's sleep included) and the rest of the frame, and `cpu` (`GetThreadTimes` on the Present thread, which on Wine for macOS returns the whole process's CPU time) with d9mt's busy wall time subtracted from it as `gameCpu` (`driver/d3d9/d3d9_pace.h`), and a `SCREEN` line every second: when the presented frames actually reached the screen, from each drawable's `presentedTime` (retired strictly in present order: frames shown, dropped (`presentedTime` 0) and lost, the presents still pending, the on-screen interval median/sd/max, never across a lost present, a window switch or skipped presents, the intervals by length in refreshes (about 1 / 2 / 3 or more), `late` frames that stayed on screen at least one refresh longer than the game's requested cadence (its swap interval, or the `D9MT_FPS_CAP` duration if longer; `req`), present-to-screen latency median/p90), preceded by a `SCREEN-INFO` line with the layer's displaySync and drawable count, the swap interval, the frame cap, the refresh rate, the window's screen (maximum frames per second, refresh interval range), whether the window is in macOS fullscreen and `D9MT_FORCE_COMPOSITED`, an unknown value as `?` (`driver/d3d9/d3d9_screen.h`; profiling or present tracing enables a presented handler, into a stream per presenter, `bridge/unix/present_ring.h`), and a [`DELIVERY`](#delivery-accounting) line that counts every requested, skipped, presented and shown frame. With both switches off, `SCREEN-INFO` is written too, and only it: once the screen's values are known, and again when one changes (another screen, another mode, Low Power Mode switched). It is read without waiting on the main thread at the first Present and every 64th after it until the values are known (from the 129th Present), then every 512th; values that stay unknown are written once, at the 513th Present. No GPU time: MTL4 command buffers don't report it |
| `D9MT_PRESENT_TRACE` | `1` enables [present tracing](#present-trace) with `SCREEN`, `SCREEN-INFO` and [`DELIVERY`](#delivery-accounting) independently of `D9MT_PROFILE`. Unset or `0` disables it. Other values warn once and are ignored. |
| `D9MT_DIAG_BURN_US=<n>`, `D9MT_DIAG_BURN_CS_US=<n>` | a CPU cost of known size, the control for a speed guard (#199): once per Present, a spin of `n` microseconds on the cheap clock (never a sleep), `_US` on the thread that calls Present at its entry, before the frame is handed to the CS thread (ahead of `PACE`'s entry mark, so `PACE` and `HITCH` count it as the game's time), `_CS_US` on the CS thread inside EndFrame's command. `n` is a whole number from 0 to 1000000; leading zeros count, so `000` and `300` are values of the same length. Anything else is ignored (0) and named in the log. Read when the device is created; when either is set, one `D9MT: diagnostic CPU burn per Present` line gives both values. Unset, Present and EndFrame only test a zero. Tests only: no app sets it (`driver/d3d9/d3d9_diag_burn.h`) |
| `D9MT_RT_SAMPLE=<Hz>` | a sampler of the render thread, the thread that created the device: how its wall time splits between modules (the game's own, DLLs it calls such as d3dx9, d3d9.dll, winemetal.dll, ntdll.dll). A thread of its own suspends that thread at the rate asked (a whole number from 1 to 1000; 100 to 200 is plenty; it waits in whole milliseconds, so the first line's sample count gives the real rate), reads its instruction pointer and copies the top of its stack, resumes it, then maps the address to its module. Every 10 s, and when the device is released, it writes `D9MT-RT-SAMPLE` lines at warn level: one with the window's samples, misses, how long a capture took and the captures slower than a sampling period, then one per module with its share, the most first. A system DLL's line (ntdll, win32u, kernelbase, kernel32, user32, gdi32, the C runtimes) also names its callers: for each sample, the module of the first of the 64 stack slots above the stack pointer that points into the code of a module that isn't a system DLL, so time a d3dx9 call spends in the C runtime counts as `ucrtbase.dll ..., called from d3dx9_43.dll n`. A heuristic: a stale return address can stand in for the caller. It reads no further than the thread's stack base, and a sample whose stack pointer is outside the thread's own stack counts as `stack not read`. `D9MT_RT_SAMPLE_STACK=0` turns that stack copy off (every system DLL sample then counts as `stack not read`; the module shares and the `rva` lines stay): the copy runs while the thread is suspended, and a live stack page that another thread made unreadable would fault it there, which can hang or end the program. Any other value leaves it on, and a value other than `0` or `1` is named in the log. Then `d3dx9_43.dll rva` lines give that DLL's samples by RVA in 16-byte buckets (`<rva>=<count>`, hex RVA), and `d3dx9_43.dll caller rva` lines the return addresses into it of samples in a system DLL, for a function map of the DLL to sum. Shares are of wall time, waits included (a wait shows in ntdll.dll); a Unix call shows its PE caller (winemetal.dll for Metal). A capture can take longer than a sampling period (on the rented M1, macOS 26.7.3 and the CrossOver 26.3 engine: 42 to 54 ms on average, some over 250 ms, in one test program whose samples landed in winemetal.dll); the periods it covered get no sample, and the first line counts those slow captures and their time. Under Wine + Rosetta a thread suspended while Wine handles its CPU fault can die, so the sampler only watches for the first second and never samples a thread that faulted by then, and stops for good at the thread's first CPU fault afterwards (a line names the code). While the thread is suspended it only waits for its own capture thread's `GetThreadContext`, at most 2 s a device release waits for it too, up to 2.5 s for the capture and the last window (past 2 s the sampler resumes the thread and stops for good), and copies stack slots with plain loads from the stack the thread had at the start (a thread on a fiber's stack isn't read). What it can't avoid: a first fault while a suspend is in flight, a fault a vectored handler added later as first resolves, and one Wine resolves itself (stack growth). The module table is made again from the loaded modules at each window's start. Anything other than 1 to 1000 is ignored and named in the log. Read when the device's creation has succeeded; unset, that read is all it costs. Not for play: no app sets it (`driver/util/util_rt_sample.h`, tests `test/native/rt_sample_test.cpp` and `scripts/test-rt-sample.sh`) |
| `D9MT_EXIT_TRACE=0` | Unset or `0` disables teardown tracing. Only `1` enables it at DLL load. Look in the new private `/tmp/d9mt-exit-XXXXXX` file (random suffix) on the Mac. Run `grep '^#' FILE \| sort` for the last 128 slots in sequence order. Fields are sequence, monotonic uptime in ns, Unix PID, Mach thread port and event. Destructor body markers exclude member destruction. Archive attempts can finish after a wait timeout. Busy means the archive lock was unavailable, async means the background flusher owns flushing. The file is mapped at attach so a kill needs no final log flush. Setup failure disables tracing and contention can drop records. Delete the file after diagnosis. |
| `D9MT_TRACE` | verbose trace lines |
| `D9MT_FORCE_COMPOSITED` | `1`: a diagnostic for #153's direct-vs-composited A/B, off by default. It requests composition: the bridge adds a 1x1-point opaque black sublayer at the game layer's bottom-left corner, overlapping content that should make macOS composite the window instead of presenting it directly. That isn't guaranteed: verify with the Metal HUD's present mode (Direct/Composited). The layer itself stays opaque. Read at start; `SCREEN-INFO` shows it as `forceComposited` (the request, not the measured mode) |
| `D9MT_LIFETIME_CHECK` | `1`: a texture d9mt releases before the GPU is past the last command buffer that uses it (sampled, attachment, copy) is a `D9MT-LIFETIME` line and an abort, on any Mac, without needing the GPU to fault; `log`: the lines only (the first 100, then every 1000th). A drawable's texture (Core Animation holds it too) is logged as `D9MT-LIFETIME drawable`, never aborts (`driver/backend/mtl_lifetime.h`) |
| `D9MT_UNWRITTEN_NULL` | `0`: a DEFAULT 2D texture nothing has written yet is sampled as it is (undefined memory, losslessly compressed) instead of as the null texture (zero) until its first write; for A/B. The first 8 such binds are `D9MT-UNWRITTEN` lines |
| `D9MT_GPU_CANARY_TEST_FAULT` | `<n>`: the n-th armed mark is written far outside the canary buffer, which Metal drops, so the mark stays unwritten: tests the `D9MT-GPU-LOST` detection (not a GPU fault). Tests only |
| `D9MT_COMMIT_FEEDBACK_TEST` | `<n>`: every commit's feedback reads as error `n` (`q<n>`: of `MTL4CommandQueueErrorDomain`), with one faulted and one affected encoder: tests the `D9MT-GPU-ERROR` line (`scripts/test-commit-feedback.sh`). Tests only |
| `D9MT_GPU_HUNG` | `continue`: a command buffer the GPU never finishes (a submitted serial not signalled for 10 s it spent submitted) only gives up the wait, and the game renders on, as before. By default that ends the game: the GPU stopped and its queue doesn't recover, so rendering on left the game frozen with its GPU context alive (and, once, the process running past a WindowServer crash and logout). A `D9MT-GPU-HUNG` line names the serial (on stderr even with `DXVK_LOG_LEVEL=none`), no further wait on an unfinished serial returns, and the process exits with code 0xD9D9 |
| `D9MT_WSILOG` | window-system / presenter log (bridge, stderr) |
| `D9MT_DEBUG_FILE=<Windows path>` | live debug flags file, polled once a second: `occ_visible`, `occ_trace`, `occ_sync`, `no_scissor`, `no_depthbias`, `cull_none`, `depth_clamp`, `no_ztest_blended`, `no_sameview_skip`, `no_clipplanes`, `bools_off`, `no_attach_opt` (previous attachment load/store actions), `att_trace` (log up to 400 render-pass load/store decisions and restores each time it's set), and `dump` to dump the next frame's draws. Off unless set |
| `D9MT_SHADER_DUMP_PATH=<Windows dir>` | disassembly of vertex shaders rejected (or accepted via `d3d9.allowOutOfRangeVsDefs`) for using more than 256 float constants. Off unless set |
| `D9MT_FLAT_CHECK=1` | tests: log the first 64 draws' flat choice (`D9MT-FLAT-DRAW topo=… indexed=… effective=… psflat=…`) and check every pixel shader function's final IR against the other flat (`D9MT-FLAT-CHECK <ps> flat|gouraud … ok|FAIL`): COLOR inputs exactly flat in the flat IR and not in the Gouraud one, every other input the same. Compiles each PS twice. Off unless set |
| `D9MT_DEPTH_BIAS_TEST_UNHOOK=1` | tests (`test/code_depth_bias.c`): a vertex shader that declares a `TEXCOORD15` output doesn't get the depth-bias rewrite, so the fail-closed path (the hardware constant for an unhooked shader) can be tested |
| `D9MT_AIR_ERRLOG=<host path>` | append the AIR compiler's reason for rejecting a shader. Off unless set |
| `D9MT_AIR_MACOS=<version>` | the macOS the AIR compiler targets instead of this Mac's: 27 and later give target 27 (AIR 2.9 / Metal 4.1, `air64_v29-apple-macosx27.0.0`), anything else, also a value that isn't a version, target 26 (AIR 2.8 / Metal 4.0). Both are what Apple's toolchain writes for that macOS, in the bitcode and the metallib container. The choice is logged once (`d9mt: AIR target macOS 26: AIR 2.8 / Metal 4.0`). Tests only; use it with its own `D9MT_AIR_CACHE` path, since the cache keeps one target's table |
| `D9MT_AIR_INVARIANT=0` | diagnostic: compile vertex shaders without position invariance. By default a vertex shader whose position output dxbc-spirv marks invariant (every SM3 one) gets Apple's `-fpreserve-invariance` form (`air.invariant` on the position; no reassociation or contraction before the backend's own invariance analysis), so passes that draw the same position expression with different vertex shaders get the same depth, as D3D9's EQUAL depth tests expect. It's a compile flag, so it's in the AIR cache key: on and off never share entries. Not a shipping switch |
| `D9MT_AIR_LEGACY=1` | the support switch: the AIR versions d9mt wrote before 0.1.8 (AIR 2.7 / Metal 3.0, `air64-apple-macosx15.0.0`, container 2.7; VERS 2.7 on macOS 26, 2.9 on 27). For a Mac where the per-macOS target fails; set it with `D9MT_AIR_CACHE=<separate path>`, since a cache file keeps one target's table and drops the other's |
| `D9MT_DUMP_TRIGGER=1` | backbuffer dump for the test scripts (`C:/d9mt-test/DUMP` trigger) |
| `D9MT_GPUCAPTURE=<n>\|trigger`, `D9MT_GPUCAPTURE_COMMITS` | Xcode GPU trace to `/tmp/d9mt.gputrace` |
| `D9MT_PSO_HEALTH=0` | Only `1` enables `d9mt: PSO_HEALTH` reports for PSO archives. Compare two launches with the same cache. See [PSO archive diagnostics](#pso-archive-diagnostics). |
| `D9MT_PSO_FLUSH_EVERY` | pipelines between archive flushes (default 256) |
| `D9MT_PSO_ASYNC_FLUSH` | `1`: the pipeline archive is flushed by its own thread at a quiet moment (`D9MT_PSO_FLUSH_EVERY` pipelines pending and no build for 2 s, anything pending and no build for 10 s, or between two builds once a flush is 60 s overdue: new builds then hold off until the flush has the lock), not by the build that made it due (#11), and not at exit; pipelines built in a session's last 10 s aren't saved. A build that arrives during a flush still waits for it. `0` (the default): the build that makes a flush due writes it, and once at exit, when the bridge's DLL is detached (on a thread of its own; exit waits for it at most 5 s, #191) |
| `D9MT_PSO_FLUSH_FORCE_MS=<n>` | with `D9MT_PSO_ASYNC_FLUSH=1`: the deadline after which an overdue archive flush goes between two builds, in ms (default 60000). Tests only (`scripts/test-compile-mt.sh`) |
| `D9MT_STATE_CACHE_TEST_NO_VALIDATE=1`, `D9MT_STATE_CACHE_TEST_FAIL_PREWARM=1` | test builds only (`STATE_CACHE_TESTING=1 scripts/build-driver.sh`): skip the state cache's content validation to test its crash-loop guard with a real Metal crash (`scripts/forge-statecache.py`); make prewarm builds fail after 150 ms |
| `STATECACHE` log lines (info) | `load` (file, entries, how many can be prewarmed, `invalid=` entries dropped by content validation, a warning if the last session ended during prewarm builds (crash, kill, or exit without releasing the device): only the entries in flight then are dropped), `prewarm` (each time the background queue drains: built, already built by a draw, failed, time paused for the render thread), `use` (every 60 s and at the end: PSO misses served by a finished prewarm `hits`, by a still-building one `late`, not prewarmed `misses`, new records, the build time the hits saved, `boosts`: prewarm threads raised to normal priority for a late hit), `write` |
| `D9MT_DEFERRED`, `D9MT_XFER_HOIST` | experimental: deferred render passes; hoisting vertex/index uploads into an earlier command buffer |
| `D9MT_EARLY_COMMIT`, `D9MT_EARLY_COMMIT_MIN_MIB` | G1 ([g1-early-commit.md](g1-early-commit.md)): a heuristic flush inside a pass commits the work before it and keeps the pass open, while the GPU is on an earlier frame and the pass's attachments sum to at least `_MIN_MIB` (default `8`). On with the attachment optimization and without `D9MT_DEFERRED`. Exactly `0` turns it off; exactly `always` drops the backlog gate (hang tests and the hash suite of a submission-path change, CONTRIBUTING); any other value, empty included, leaves the default. `_MIN_MIB` set and not empty is read with `strtoull` base 10: leading whitespace and an optional sign are accepted, the decimal integer prefix is consumed (`8junk` and ` +8` are 8, `1.5` is 1, `-1` wraps to the largest unsigned value before the shift to bytes), and text with no number is `0`; unset or empty keeps `8`. Read when the device's context is created; the choice is logged |
| `D9MT_PASS_BARRIER` | exactly `all`: every pass ends with the barrier before all stages, as before #18's narrowing; any other value leaves the narrow barrier (before Fragment\|Blit\|Dispatch, vertex fences for vertex textures). Without the attachment optimization the barrier is always before all stages. Read when the device's context is created; logged |
| `D9MT_CLEAR_DISCARD` | exactly `0`: a clear that ends a pass keeps the pass's stores; any other value, empty included, leaves the store-skip on. Only with the attachment optimization. Read when the device's context is created; logged |
| `D9MT_TEX_PFV` | which textures get `PixelFormatView`, which turns lossless compression off (block-compressed ones always do; `driver/mtl/mtl_pfv.h`). Unset or empty: the GPU's default: on GPUs before Apple10 (M1–M4) multisampled textures and the textures MSAA resolves write, nothing more on Apple10 (M5). A value starting with `1`: every texture. `0`: none, on every GPU. `msaa` (multisampled colour and depth-stencil textures), `resolve` (resolve images), `ds` (the depth-stencil ones of both), or a comma list such as `msaa,resolve` (the M1–M4 default on any Mac): those, on every GPU. Where resolve images are uncompressed, a `StretchRect` or RESZ resolve into a game's texture that a resolve can write (render-target usage) goes through the source's resolve image and a copy. Another value is the default, with a warning. Read once per device; the GPU-path line at start-up names the set and the mode (for example `D9MT: PixelFormatView on block-compressed textures and MSAA colour, MSAA depth-stencil, colour resolve, depth-stencil resolve images (default, GPU before Apple10): no lossless compression on those`) |
| `D9MT_SAMPLER_LOD_BIAS` | exactly `0`: samplers get no LOD bias on Apple10 GPUs (M5) either, as on older GPUs, for an A/B of `D3DSAMP_MIPMAPLODBIAS`. Unset, empty or `1`: the GPU decides. Apple10 GPUs apply the bias of each sampler with mip filtering, `D3DSAMP_MIPMAPLODBIAS` plus `d3d9.samplerLodBias`, raised to 0 if negative when `d3d9.clampNegativeLodBias` is on (`MTLSamplerDescriptor.lodBias`, clamped to Metal's range of -16 to 15.984 and rounded to its steps of 1/64). GPUs before Apple10 have no sampler LOD bias and get none, and nothing turns it on there. Another value is the default, with a warning. Read once per device; a start-up line names the result (`D9MT: sampler LOD bias on (Apple10 GPU)`, `off (GPU before Apple10)` or `off (D9MT_SAMPLER_LOD_BIAS=0)`, `driver/backend/mtl_sampler_bias.h`) |
| `D9MT_NO_SAMEVIEW_SKIP`, `D9MT_NO_PSOMRU`, `D9MT_NOPSOCACHE`, `D9MT_NO_PASSMERGE`, `D9MT_NO_RULE_{B,C,E,F}`, `D9MT_NOCOLORCLEAR`, `D9MT_NO_AB`, `D9MT_RTSKIP`, `D9MT_STALL_PACE=0` | A/B escape hatches that turn individual optimizations off |
| `PROFILE_INSTRUMENT=1` (build) + `D9MT_PROFILE_INSTRUMENT=1` | per-function CPU profiler build: never a release or player build. `scripts/build-driver.sh` compiles the TUs named in `INSTRUMENT_TUS` (file names separated by spaces; default the backend's CS-thread draw loop: `mtl_context_record.cpp mtl_context_transfer.cpp mtl_pso_cache.cpp mtl_submission.cpp mtl_device_impl.cpp mtl_ring.cpp mtl_residency.cpp`) with `-finstrument-functions`, skipping the functions whose qualified name (without parameters) contains an entry of `INSTRUMENT_EXCLUDE` (comma-separated; it replaces the default, `INSTRUMENT_EXCLUDE_DEFAULT` in the script, which leaves out trivial helpers such as `operator->`, `dxvk::Com<`, `dxvk::bit::`, the dirty flags' `dxvk::Flags<` and `D3D9DeviceLock`: each instrumented call costs two hook calls, which land in its caller's self time). For the game thread's front end: `PROFILE_INSTRUMENT=1 INSTRUMENT_TUS="d3d9_device.cpp d3d9_constant_buffer.cpp d3d9_stateblock.cpp dxvk_cs.cpp d3d9_multithread.cpp"` (the last for a contended device lock's wait, `LockContested`, as a row of its own). A name that is no TU of the DLL stops the build. Without `PROFILE_INSTRUMENT=1` neither variable changes the build. At run time each thread writes its table to stderr when 10 s have passed since its last table, checked once every 8192 returns of its outermost instrumented call (a thread that makes few calls writes less often), and at exit: `D9MTINST BEGIN tid=… base=… ns_per_tick=… dropped=… overflow=… at=period\|exit name=<the thread's description, e.g. dxvk-cs, as it was at the thread's first and every 2^20th return from an instrumented call; - without one; the rest of the line>`, then `D9MTINST F <offset from base> <calls> <self ns> <total ns>` per function, cumulative since the thread's first call; the offsets name functions through the same DLL's symbols (`x86_64-w64-mingw32-nm -C`) |

## Performance overlay

Set these variables before starting the game. d9mt reads them when it creates the first device.
For example, `D9MT_OVERLAY=fps,frametime,gpu` and `D9MT_OVERLAY_POS=top-right` place three lines
just inside the upper right corner.
Names ignore case and surrounding whitespace. Repeated lines appear once. Unknown names
produce one warning and are ignored. With no recognized lines the overlay stays off.
Invalid position, offset or scale values warn once and use the respective defaults.

Choose `top-left`, `top-center`, `top-right`, `center-left`, `center`, `center-right`,
`bottom-left`, `bottom-center` or `bottom-right`. The compact forms such as `topcenter`
and `centered` work too. The default inset is 12 points from each anchored edge and scales
with the text. Centered axes have no inset. Offsets apply afterward in points, with positive
values moving right and down. The overlay follows the drawable's backing scale and shrinks or moves
to fit after a resize.

The text updates about four times a second. Each visible Metal present draws it over the
final image, including after scaling or MetalFX. Backbuffer dumps happen earlier.
The overlay works independently of `D9MT_PROFILE`.

- `fps` and `frametime` use intervals between drawable writes on the CS thread. They show
  the rate and mean milliseconds since the last update. The 1% low is 1000 divided by
  the mean milliseconds of the slowest 1% of the last 300 intervals, rounding the sample
  count up. Skipped presents, window switches, resets and gaps over a second restart sampling.
- `gpu` shows the latest complete frame's GPU time in milliseconds. Overlapping commit
  intervals count once and gaps between commits are excluded. Feedback is asynchronous.
  Missing, invalid or disabled feedback (`D9MT_COMMIT_FEEDBACK=0`) shows as N/A, as do
  frames with more than 64 commits. History holds eight frames.
- `draws` counts draw arguments recorded between samples, including batched draws.
- `cpu` measures wall milliseconds on the CS thread from dequeuing the present through
  drawable acquisition and the final copy or scale, before overlay encoding and submission.
- `switches` shows the app profile and its flush cap, pixel shader prefetch and frame lead.
- `version` identifies the d9mt build as `D9MT` followed by the first eight hex digits of the
  Git commit, falling back to the bridge's LC_UUID prefix when Git metadata is unavailable.

## Present deadline

With `D9MT_PRESENT_DEADLINE=1`, d9mt asks Metal to show each eligible frame one
refresh after the app calls Present. The bridge adds one display period to
`CACurrentMediaTime()` before queuing the frame. If the target has passed by
submission, d9mt calls plain `present`. Profiling and present tracing use the same rule.

This requires a known refresh rate, display sync at interval 1 and a visible foreground
window according to the latest asynchronous AppKit snapshot. Hidden or minimized windows,
drawable stalls and the first drawable after a stall are excluded. `D9MT_PROMOTION=1`
and a frame cap using `presentAfterMinimumDuration:` take precedence. The experiment
can add latency. Compare with `0` on the same display and keep frame lead fixed.

## ProMotion

With `D9MT_PROMOTION=1`, a visible foreground window at swap interval 1 can use the
shortest refresh interval reported by AppKit as its `presentAfterMinimumDuration`.
This turns off the layer's display sync and skips the DXVK limiter's sleep. It may
reduce uneven frame spacing on a variable-refresh display, but it can introduce tearing.

Each Present checks the latest asynchronous AppKit snapshot for that view. A positive
minimum below the maximum confirms variable refresh. Moving to a fixed or unknown
screen, losing focus, hiding the window, a drawable stall or a different swap interval
restores layer sync. This includes interval 0 while the experiment is enabled.
An active frame cap or a lower explicit frame rate limit takes precedence.

Use `D9MT_PRESENT_TRACE=1` to check `SCREEN-INFO`. On a 120 Hz ProMotion panel expect
`displaySync=0`, `interval=1` and `cap=8.3` (milliseconds) once the layer change takes
effect. `screenMaxFps` is the panel maximum. Use `SCREEN` for observed frame spacing.
Check again after moving between displays or changing Low Power Mode.

## Frame lead

With `D9MT_LIMIT_FRAME_LEAD` enabled, each Present reserves a slot before queuing work.
All windows on the swapchain share the limit. Skipped presents free their slots. For
a submitted frame the slot counts until the GPU signals its command buffer serial,
even if the display never reports the drawable as shown. A reset clears the window.

When full, Present waits outside the device lock for a slot. The wait checks for shutdown
in short slices. After 10 seconds it returns `D3DERR_WASSTILLDRAWING`. A later call can
retry without a reset. The timeout keeps the slot and never releases GPU resources.
The driver's GPU hang policy still applies to resource waits.

A smaller limit may reduce input latency and memory use at the cost of GPU idle time
and lower 1% lows. Compare with `0` on the same display. The present trace's `app`
interval starts after admission, and `outstanding` counts command buffers, not frames.

## Present trace

Set `D9MT_PRESENT_TRACE=1` with `D9MT_PROFILE` unset to measure presentation without
the draw and pass profilers. Each swapchain reports about once per second as it presents.
The trace also works with profiling enabled. Both modes use one presented handler per
drawable and a single drain of the current presenter's stream.

`PRESENT-TRACE` reports median / p90 / maximum in milliseconds, except for `outstanding`
(serial counts). Empty samples read `n/a`. Stages overlap, so don't add their percentiles.

- `app` measures the call to `PresentImage`, including frame latency waits. It excludes
  subsequent frame cap and background sleeps. `dequeue` runs from the same entry to
  the start of the command stream's present task.
- `submit` runs from task start to the tracked drawable present call, including `acquire`,
  the wait in `takeDrawable`. The latter also includes failed attempts. `hidden` and
  `noDrawable` count tasks skipped before and during acquisition respectively.
  Minimized windows that bypass `PresentImage` produce no sample.
- `outstanding` is the latest submitted command buffer serial minus cached GPU completion
  at present submission. The cache can lag. Several command buffers may belong to one frame.
- `display` measures Metal submit to display. `onscreen` uses the same intervals and
  chain breaks as `SCREEN`. `total` estimates entry to display for matched, shown frames
  by adding the driver's steady-clock duration to submit and Metal's own display latency.
  It omits the crossing into the bridge. Neither clock's epoch is used with the other.

The driver pairs app and command stream samples by frame ID within each presenter. The
command stream counts the bridge's sequence positions, including one extra position before
a drawable with a break marker. Each drain advances by records plus losses. `matched`
counts drawable records with both driver samples, including drops. `shown`, `dropped`,
`pend` and `lost` follow `SCREEN`. Driver stages can still be measured for lost records.
An earlier pending drawable can delay reporting subsequent tasks. The driver keeps 2048
tasks per presenter. `overflow` counts tasks discarded when full and `appLost` counts
tasks whose app timing slot was reused. Neither changes `SCREEN` accounting.

## Delivery accounting

With `D9MT_PROFILE` or `D9MT_PRESENT_TRACE=1`, a `DELIVERY` line follows each `SCREEN` line and
says what became of every frame the render thread handled in that presenter's stream. The
presenter's stall and slow-acquire messages are rate-limited; these counts are kept apart from
them and stay exact. Each count reads `<since the previous line>/<since the presenter was
created>`. With both switches off nothing is counted.

- `frames` is `presented` plus `skipped`. `skipped` is the sum of `late` (the drawable request was
  still outstanding when the frame stopped waiting, or when it looked during a stall), `empty`
  (the request came back without a drawable), `hidden` (the window wasn't visible, so none was
  asked for) and `failed` (no layer, or a drawable without a texture).
- `requests` counts the drawable requests to the layer, at most one outstanding at a time.
  `ready` came back with a drawable and `none` without. `discarded` drawables were thrown away
  before a frame took them, because the layer had been recreated. `acquired` ones were taken by
  a frame.
- `shown`, `dropped` and `lost` split the retired presents as in `SCREEN`, but `lost` counts
  frames only, not break markers. `pend` presents have no result yet, and the GPU hasn't
  completed the command buffer of `gpuPend` of them (`completed` is the last serial it has).
- `last` and `lastShown` are the last presented and the last shown frame as
  `<frame ID>@<command buffer serial>`, `presentedTime` the latter's, in seconds of host time.

`late` here counts skipped frames. In `SCREEN` it counts shown frames that stayed up too long.
Minimized windows and the GDI fallback bypass the render thread's present and aren't counted.

## PSO archive diagnostics

Set `D9MT_PSO_HEALTH=1` for two launches and filter stderr for `d9mt: PSO_HEALTH`.
Compare the first run's flushes with the next run's `partition` (OS build, GPU, first eight
bytes of the effective AIR identity and AIR target) and `loaded` count. Unset or `0` disables
the reports. The switch leaves archive policy and verification unchanged.

- Startup totals are files/bytes. `discovered` includes other partitions. `rejected` covers
  everything outside `loaded`. Zero rejection categories are omitted. `mismatch_pruned`
  counts files selected for removal under an exclusive lease, `mismatch_lease` those kept
  because the lease was unavailable and `mismatch_kept` those kept without an AIR identity.
  `retention` covers both session and archive limits. `bad_sum` means missing or invalid
  checksum, `malformed` a bad session name, unreadable archive or size mismatch (including
  truncation), and `metal_rejected` a verified file Metal refused. Scans are best effort.
  Unreadable partitions and missing metadata can undercount files or bytes (`scan_errors`).
- Writer totals are cumulative. `flushes` counts published archives and `failed` counts
  unsuccessful attempts. `serialized` counts successful render builds between flush attempts
  credited to published archives. Metal exposes no unique entry count. `pending` is the
  writer's queue, sampled at `exit_tail` before any exit flush. A busy lock or killed process
  can prevent the exit report. `writer_wait_ns` measures blocking writer lock acquisition and
  `writer_stall_ns` measures writes under that lock, including checksumming and publication.
- After each successful render pipeline creation, a separate lookup with the same descriptor
  tries each loaded archive until one supplies a pipeline (`archive_backed`) or none does
  (`miss`, including no archives). This tests availability. Metal does not report which
  lookup the compiler used. The extra lookups, metadata scans and logging can affect timing.
