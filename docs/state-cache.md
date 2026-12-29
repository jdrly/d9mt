# Pipeline state cache (design, issue #10)

Status: implemented; §12 has the measurements. The design below matches the code.

The goal: record the render pipelines (PSOs) a game used and rebuild them in the
background in later sessions, before a draw needs them. That should hold after a
d9mt update, after PSO-archive eviction and after a macOS update too. This
document covers what the logs show, what defines a d9mt PSO, the file format,
the flow, and the expected gains.

## 1. Where render-thread compile waits come from today

### 1.1 What `renderWait` measures

`compile_stats::g_wait` (`driver/mtl/mtl_compile.h`) counts the time the render
(CS) thread blocks on a compile task. A wait starts in three places:

1. **Shader functions** in `MtlContextImpl::resolvePso`
   (`driver/backend/mtl_context_transfer.cpp`): the bound VS or PS
   function (SM3 → IR → AIR → `MTLLibrary`) is still compiling.
2. **PSOs** in `MtlContextImpl::resolvePsoPatches` (same file).
   - `RenderPsoCache::get` submits a missed PSO as an urgent task and returns
     at once.
   - The bind is patched in when the command chunk is encoded, and the render
     thread waits for the task there.
   - If no worker has taken the task yet, `MtlCompileTask::wait()` runs it
     inline on the render thread.
3. **Internal clear/blit PSOs** through `RenderPsoCache::getSync`.

Every PSO build calls `MTL4Compiler newRenderPipelineStateWithDescriptor:` with
the session's archives as `lookupArchives`. When the logs below were made, every
256th successful build, archive hits included, flushed the serializer under a
lock that all builds need. Since then builds move to a second compiler and
serializer, and a thread of the bridge writes the first (§9,
`bridge/unix/pso_rotation.h`).

### 1.2 What the session logs show

The logs analysed are `dev4-lap-opt-on-1344.log` (Desktop) and, under
`~/Library/Logs/SWTOR on Mac/`, `sessions/wine-20261017-1529-*`,
`sessions/wine-20261017-1658-*` and `sessions/dev2-rawmouse-on-20261017-2231/`.

All of them ran with the same AIR cache table (`cache_6138817854601476907`), so
the AIR cache was warm every time. Only the number of loaded PSO archives
differs.

| | dev4 | 1529 | 1658 | dev2 |
|---|---|---|---|---|
| PSO archives loaded | 2 | 4 | 8 | 13 |
| Shaders created (all within render frames 0–37, ≈ first 2 s) | 1925 | 1925 | 1925 | 1925 |
| Slow `AIRCOMPILE` (> 5 ms) | 2 | 0 | 0 | 1 |
| PSOs built / total ms | 369 / 2767 | 339 / 753 | 356 / 2122 | 365 / 1251 |
| PSO < 1 ms (archive hit) | 319 | 336 | 343 | 349 |
| PSO 20–100 ms / > 100 ms | 30 / 4 | 2 / 1 | 10 / 3 | 7 / 3 |
| renderWait total | 341 / 1880 ms | 277 / 705 ms | 305 / 1267 ms | 332 / 1154 ms |
| renderWait in the world | 1821 ms | 609 ms | 1133 ms | 957 ms |
| of it: the n=256 archive flush | 556 ms | 510 ms | 668 ms | 504 ms |
| PSOs before world entry / in the world | 75 / 294 | 131 / 208 | 71 / 285 | 113 / 252 |

The phase splits are inferred from `STATS` draw counts. World entry is at
s 21–27.

Findings:

- **Shaders never cause a render-thread wait** with a warm AIR cache:
  - Frames that only compiled shaders show 0 ms `renderWait`.
  - Linking a PS against its VS always produced IR identical to an existing
    function (`shared=` 201–215, no `ps_` name compiled twice).
- **All render-thread waits are PSO waits.** Builds are submitted at the draw
  and waited for at encode, so `renderWait` count ≈ PSO count.
- **(a) The answer to "archive hits or real compiles":** mostly hits.
  - 87–96 % of the 340–370 PSOs per session are archive hits. They take
    about 0.45 ms each, about 150 ms per session, all of it render-thread
    wait.
  - The rest are real compiles of 20–220 ms. They come from content that is
    not in the loaded archives (dev4 had only 2), and they are the in-world
    stutter.
- **The single biggest wait is the archive flush**: 500–670 ms in every
  session, 30–72 % of all render-thread compile wait. It lands in the world at
  s 60–224.
  - The flush runs inside the 256th build of the session, which the render
    thread is waiting for.
  - This is a bridge issue, separate from the state cache (§9).
- **Frame 1 always pays one 34–162 ms build** (compiler or archive start-up,
  inferred).
- **Timing (question 3):** SWTOR creates all 1925 shaders (292 VS, 1633 PS) in
  the first ≈ 2 s. Its first PSOs are built at character select (s ≈ 10), the
  in-world ones from s 21–27 onward, and new ones keep coming until
  s 375.
  - So **"rebuild when the matching shaders appear" is early enough**: the
    shaders exist 8 s before the first character-select PSO and ≥ 20 s
    before the world.
  - No need to store shader copies, and no need for a debug counter. That
    holds for a game that creates its shaders up front. For one that creates
    them during play, the shader store (§3) is an opt-in experiment.

### 1.3 What a state cache saves, per scenario

| Scenario | Today | With the state cache |
|---|---|---|
| **(a) Warm** (AIR warm, archives hold the session's PSOs) | ~0.45 ms × ~350 hit builds ≈ 150 ms of render-thread wait (≈ 110 ms in the world). Plus in-world cold builds for content that dropped out of the archives (1529: 3, ≈ 0.6 s; dev2: 10, ≈ 1 s). Plus the 0.5–0.67 s flush stall in the world. | The hit builds run in the background during login; the draw finds a finished PSO, so ≈ 0 ms. Previously seen content is rebuilt in the background. The 256th build now happens during the prewarm at startup, so the flush stall leaves the world (it can still delay a character-select draw that builds at that moment). The gain is small but real: ≈ 0.1–0.2 s of small waits plus moving one 0.5 s stall. |
| **(b) Bridge update, AIR codegen output unchanged** | As in (a): the AIR cache and the PSO archives are keyed on the AIR codegen id ([ADR-0006](adr/0006-air-cache-keyed-on-codegen.md)), so both stay valid. | As in (a). |
| **(b') Bridge update that changes the AIR bytes** (codegen fix, new flags), or **macOS update** (the `os-<build>-…` archive directory is wiped; since 0.1.8 a new AIR codegen or AIR target wipes it too) | Every PSO is cold: ~350 builds × 20–220 ms (dev4 mean ≈ 51 ms for ≥ 20 ms builds), ≈ 250 of them in the world. That is several seconds of render-thread wait spread over the first minutes: dev4 had 1.8 s with only 34 cold builds. Estimate: 5–15 s. | The prewarm starts at ≈ 2 s (shaders created and their functions compiled), ordered by last session and first use, ≈ 50–60 ms per PSO. With 2 prewarm threads ≈ 350 PSOs take ≈ 10 s, so the character-select set is ready around s 10 and the world set before s 21. Expected in-world compile waits: near zero (first-time-ever content excepted). |
| **(c) Archive eviction** (content last seen more than 8 sessions ago) | Those PSOs are cold builds (20–220 ms each) in the world. | Every recorded PSO is rebuilt each session, cheaply as an archive hit while one exists, and captured into this session's archive again. Recorded PSOs therefore never age out of the archives, and the 8-session limit stops mattering for them. |

The main value is (b'), (c) and the macOS-update case, as #10 expects. In (a)
the state cache gains little: about 0.1–0.2 s, plus taking the flush stall out
of the world. The bigger warm-path win is fixing the flush itself (§9).

## 2. What determines a d9mt PSO

`RenderPsoKey` (`driver/backend/mtl_pso_key.h`) is the complete build
input. `RenderPsoCache::build` (`mtl_pso_cache.cpp`) turns it into a
`WMTMtl4RenderPipelineInfo` together with the two libraries and entry names.
The struct is 320 bytes on x86_64:

| Bytes | Field | Source | Stable across d9mt versions? |
|---|---|---|---|
| 0–15 | `vsCookie`, `fsCookie` | `MTLLibrary` handles (`MtlContextImpl::resolvePso`, `mtl_context_transfer.cpp`) | **No.** Runtime pointers; replaced by the shader identity below |
| 16–175 | `attrs[20]` (Metal vertex format, offset, buffer index) | D3D9 vertex declaration through `attributeFormat()` | Derived from D3D9 state; stable while the mapping is unchanged |
| 176–255 | `layouts[20]` (stride, step function, buffer index in `pad`) | Declaration + live stream stride + instancing (`streamFreq`) | Derived |
| 256–257 | `attrCount`, `layoutCount` | | Derived |
| 258–259 | `dynamicStrides` (one bit per stream) | `layouts` and the app profile (below) | Derived |
| 260–307 | `colors[4]` (Metal pixel format, blend enable, write mask, factors, ops) | RT view format (D3DFORMAT → Metal, sRGB write) + `D3DRS_*BLEND*`, `COLORWRITEENABLE*` | Derived |
| 308–311 | `colorCount`, `sampleCount`, `topologyClass`, `alphaToCoverage` | Pass + MSAA state | Derived |
| 312–319 | `depthFormat`, `stencilFormat` | Internal depth clear only | Derived |

Shader identity, which is D3D9-side and stable:

- **Programmable VS/PS**: `D3D9ShaderModuleKey` = stage + SHA-1(bytecode ‖
  `D3D9ShaderOptions`) (`D3D9DeviceEx::CreateShaderModule`, `d3d9_device.cpp`).
  - It survives d9mt updates unless `D3D9ShaderOptions` itself changes, which
    would turn every recorded shader into a harmless miss. The app profile's
    `noFetch4` changes the compiled function, not the identity: an entry holds
    no compiled code, and the prewarm builds it from this session's functions.
- **PS linkage**: a programmable PS is linked against the bound programmable VS
  (`D3D9DeviceEx::BindProgrammablePixelShaderLinkage`, `d3d9_device.cpp`), or used
  standalone under the fixed-function VS. Its library is
  `D3D9ShaderProgram::GetFunction(prevVs)` (`d3d9_shader.cpp`). So the PS
  identity is (PS SHA-1, linked yes/no), with the VS SHA-1 as the link partner.
- **Fixed function**: one VS and one FS ubershader from the embedded metallib
  (`D3D9FFShaderModuleSet`, entry names `ffVsMain`/`ffFsMain`). The identity
  is just "FF". The flat FS (`ffFsMainFlat`, `D3DSHADE_FLAT`) is never
  recorded (below).
- **Not recorded**:
  - Pipelines with a flat pixel shader function (`D3DSHADE_FLAT`,
    `MtlShaderFunction::flat`): flat isn't part of the shader identity, so
    replay and prewarm only ever know Gouraud functions, and a flat pipeline
    compiles on its first use in each session. The file format is unchanged.
  - Software-VP emulation shaders (`d3d9_swvp_emu.cpp`): SWTOR doesn't use
    them, and they are keyed by vertex elements.
  - Internal clear/blit/depth-clear PSOs (`getSync`): a handful per render
    target format, built from libraries the context creates lazily. They are
    counted in `STATECACHE` so we can see whether they matter.

Specialization: D3D9 spec state (alpha test, fog, sampler types, bool
constants) is **not** part of the PSO. It is read at run time from the SpecData
CBV (`emitSpecConstant`, `d3d9_shader_compiler.cpp`; `spec_count = 0` at
the AIR compile). No spec constants need recording.

### Recorded entry = stable shader identity + the derived key bytes

The derived bytes are stored as they are, the full `RenderPsoKey` with
both cookies zeroed. The alternative, storing raw D3D9 state and re-deriving
it, would duplicate the CS thread's derivation code outside the CS thread, for
little gain: the mapping rarely changes.

A mapping change is never a correctness risk. The draw always looks the PSO
up by its live key, so a stale entry is only a wasted background build that
no draw ever hits. To avoid even that waste, the file header carries a
**key signature**:

- a hash of `sizeof(RenderPsoKey)`, each field's offset, and a manual
  `kPsoKeyMappingVersion`;
- that version is bumped in the same commit as any change to
  `attributeFormat()`, the D3DFORMAT → Metal format table, or the blend
  mapping;
- on a mismatch the file's entries are dropped.

**Dynamic strides.** Under an app profile with `dynamicVertexStride` (`swtor`), a stream that is
read per vertex with a stride of at least the declaration's vertex size has no stride in the key:
its layout holds stride 0, per vertex, and its bit in `dynamicStrides` (bytes 258–259) is set. The
pipeline gets `MTLBufferLayoutStrideDynamic` and the bind brings the stride, so the draws, the MRU,
the registry, this file and the prewarm all see one pipeline whatever the stride. Stride 0
(constant), instance data and shorter strides keep the exact key. Every other app profile leaves
`dynamicStrides` at 0, and its key bytes and signature are what they were.

The two modes have different key signatures, so neither prewarms the other's entries as they are. The
Metal binary archives stay: Metal looks a pipeline up in them by its descriptor.

**Files with every stride in the key are converted** under `dynamicVertexStride`, not dropped: the
player's file from before the field, or from a session with another app profile, and its journal, at
load and when a write merges what is on disk (`StrideMigration`, `psoMakeStridesDynamic`). The key
alone is enough:
- A stream's vertex size is the largest `offset + format size` of its attributes, as
  `BindInputLayout` computes it. A per-vertex layout on streams 0–15 whose stride is at least that
  becomes dynamic. Constant and instance data, the null stream and shorter strides stay as they are,
  and so does a key with all 20 attributes, which may have been cut.
- Only an entry the old key's rules allow is converted (its check, zero reserved bytes,
  `psoStateValid`), and the result is checked again. Others are left out (`skipped=`).
- Entries that become one pipeline are merged: the earliest first use, the latest session.
- The crash-loop guard's marker names the old identities (§3). They are translated, so a suspect
  takes every entry that becomes the same pipeline with it. If one isn't in the file or the journal,
  that session runs without prewarm; no entry is lost.
- The converted file is written right after the load, before anything is appended to the journal.

The other way round, and for any other signature, the entries are dropped. A seed isn't converted at
load: `scripts/merge-statecache.py` does that when it makes one.

## 3. File format

One binary file per game executable, rewritten whole and atomically. Format:

```
Header, 64 bytes, little-endian:
  char     magic[8]        "D9MTSTC\0"
  uint32   formatVersion   1
  uint32   headerSize      64
  uint32   entrySize       sizeof(StateCacheEntry)
  uint32   entryCount
  uint64   keySignature    see §2
  uint32   session         incremented by every process that writes the file
  uint32   reserved[5]
  uint64   headerCheck     64-bit FNV-1a of header bytes 0..55

Entry (fixed size, 384 bytes):
  uint64   check           64-bit FNV-1a of the rest of the entry
  uint8    vsOrigin        0 = none, 1 = D3D9 shader, 2 = fixed function
  uint8    psOrigin        same
  uint8    psLinked        1 = PS linked against the programmable VS
  uint8    reserved
  uint32   lastSession     header.session of the last process that used it
  uint32   sessionsUsed    saturating count
  uint32   firstUseMs      earliest first use, ms after device creation
  uint8    vsSha[20]
  uint8    psSha[20]
  uint8    key[304]        RenderPsoKey after its two 8-byte library cookies
  uint8    reserved[16]
```

- **Versioned**:
  - A file with an older `formatVersion` is converted, if a converter
    exists, or dropped.
  - A newer `formatVersion` is left alone, neither read nor written, so a
    downgrade never destroys a newer cache.
  - A different `keySignature` or `entrySize` drops all entries, except those §2 converts.
- **Corruption**:
  - A bad magic or `headerCheck` drops the file, which is then rewritten.
  - A truncated file keeps the complete entries before the cut.
  - An entry with a bad `check`, or with origins/link flag out of range
    (`entryValid`), is skipped and counted. A corrupt file is never fatal.
- **Content validation** (`backend/mtl_pso_key.h`, `psoStateValid`):
  - Checksums only catch damage. A forged or semantically broken entry with
    valid checksums would reach Metal, which terminates the process on an
    invalid descriptor: zero stride, an invalid pixel or vertex format,
    blending on a non-blendable format, a buffer index without a layout.
    That would happen on every launch.
  - So at load, every entry's key bytes are checked against what
    `resolvePso()` can produce:
    - counts ≤ 20 attributes, ≤ 20 layouts, ≤ 4 color targets (and
      `build()` never indexes past the arrays, whatever the counts say);
    - vertex formats from `attributeFormat()`'s 19 outputs;
    - buffer indices 3–19 (streams 0–15, the null stream);
    - every attribute's buffer has exactly one layout, with a nonzero stride
      (any step function byte is valid), or a dynamic one: its `dynamicStrides`
      bit, stride 0, per vertex;
    - color formats from the D3D9 format table (or 0 = no target);
    - blending only on blendable formats: not on R8/R16/R32Uint, for which
      Metal terminates the process. It is fine on the 32-bit float formats:
      the draw path uses them, and Metal accepts them at 1/4/8 samples, as
      the verification's format matrix shows;
    - blend factors ≤ 18, operations ≤ 4, write mask ≤ 0xf;
    - 1/2/4/8 samples, topology class 0, alpha-to-coverage 0/1;
    - no depth/stencil format, since that is only used by internal
      pipelines.
  - Entries that fail are dropped (`invalid=` and the first reason in the
    `load` line) and never merged back from disk. `createPrewarmPso` checks
    again before anything is built.
- **Crash-loop guard**: `<file>.prewarm`, a few lines of text:
  `d9mt-prewarm 1`, `trips <n>`, and one identity hash per prewarm job in
  flight (at most one per prewarm thread).
  - It is rewritten when each job starts, before anything of the job runs.
    The write is atomic: a temp file renamed over the old marker, so a
    crash in the middle leaves the previous marker, never a torn or empty
    one. There is no flush: it only has to outlive the process. The marker
    is removed when the queue drains, and on a clean shutdown.
  - Found at load, it means the last session ended while prewarm jobs were
    running. That can be a crash, a kill, or simply a game exiting without
    releasing its device. SWTOR quits that way (`ExitProcess`, so
    `~D3D9DeviceEx` never runs; its sessions have `RESTORE` lines but no
    `RESTORE-SUMMARY`).
  - Only the entries the marker names are dropped, and the file and
    everything else are kept and prewarmed. A suspect that was fine comes
    back the next time a draw misses on it. A descriptor that slips past
    validation and kills the process is one of the suspects, so it costs
    one crash, not a crash loop.
  - The trip count lives in `<file>.trips` (also written atomically), and
    only a prewarm queue that drains resets it. Sessions without a prewarm,
    which can't trip, leave it alone. So a persistent crash the in-flight
    list doesn't catch (one on another thread, say) can't repeat forever:
    - at 3 trips in a row, one session runs without prewarm;
    - the count carries on through that session;
    - at 6 the cache file is dropped, and with nothing left to prewarm
      there is nothing left to trip on (the session records afresh and the
      count is cleared).

    A player who simply quits during the prewarm a few times in a row loses
    at most the in-flight entries each time, and a later session whose
    prewarm drains resets the count.
  - There is no exit-time code. A DllMain or atexit hook would do IO after
    `ExitProcess` has killed the other threads, which may hold Wine's heap
    or fd locks; that would risk hanging the very exit it is meant to keep
    clean.
  - Two game instances on one cache file: the second one's load takes the
    first one's marker as a trip, drops its (at most two) in-flight
    entries, and removes the marker. The first one writes it again with its
    next job, so its builds stay guarded.
- **Games that never release the device** (SWTOR): the final write in
  `shutdown()` doesn't happen either. The journal (`<file>.journal`,
  [state-cache-journal.md](state-cache-journal.md)) keeps the records since the last
  periodic write (§5).
- **Atomic writes**:
  - The file is written to `<file>.tmp-<pid>-<n>`, then `FlushFileBuffers`, then
    `MoveFileExW(MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)`, which
    Wine turns into `rename(2)`.
  - Leftover `.tmp-*` files older than 10 minutes are deleted on load.
- **Merge on write**: the writer re-reads the current file and merges it
  (union by key, max `lastSession`, min `firstUseMs`; entries from disk are
  validated like at load). Two game processes therefore don't drop each
  other's entries, with one exception. If both write within the same few
  milliseconds (read, merge, rename), the later rename replaces the
  earlier one's file, and the earlier one's entries added since its own
  last read are lost. They are re-recorded the next time they are used.
- **Bounded size**:
  - Cap 1024 entries by default ≈ 390 KB; SWTOR uses ~350 per session.
    `D9MT_STATE_CACHE_MAX` sets another cap within 64–16384. The default was
    lowered from 4096: every session's PSO archive captures every prewarmed
    pipeline (§12), and until the bridge keeps fewer archive sessions, the
    cap also bounds the archives.
  - Over the cap, seed entries no draw has used (`sessionsUsed` 0, below) are
    dropped first, then entries with the lowest `lastSession`, then the
    lowest `sessionsUsed`.
  - The cache keeps only a pointer to each announced shader, no reference:
    `RcObject` has no virtual destructor, so a type-erased `Rc` would be
    unsafe as the last owner. The D3D9 shader module set keeps every module
    for the device's lifetime, and the fixed-function adaptors are device
    members. `shutdown()`, called from the device destructor before either
    goes away, drops the pointers.
  - The checks are FNV-1a rather than SHA-1. They detect damage; they are
    not meant to resist tampering, since nothing in the file is executed or
    trusted: a forged entry can only cause a wasted background build.
  - Entries whose build failed in the current d9mt are dropped.
- **Read-only seed** (`D9MT_STATE_CACHE_SEED=<path>`, off by default): a
  second `.d9mtstate` file, for example one shipped with a launcher, so that a
  player's first session already has something to prewarm. It is the same
  metadata as the player's own file (shader SHA-1s and `RenderPsoKey` bytes, no
  shader code), and d9mt never writes to it.
  - The writer thread reads it once, at load, after the player's file and
    journal and after their cap. Nothing on the render thread knows about it.
  - It passes the same checks: magic, version, `headerCheck`,
    `keySignature`, every entry's `check`, `entryValid` and `psoStateValid`.
    A missing, unreadable or rejected seed adds nothing, and a damaged or cut
    one adds its good entries. Both log a warning, and the player's cache
    works as without a seed.
  - If the player's file is from a newer d9mt, the seed isn't read: that
    session leaves the file alone and has no cache of its own to add to.
  - Only entries the player's cache doesn't have are added, the seed's most
    recently used first (then in the seed's order), while there is room under `D9MT_STATE_CACHE_MAX`. An
    entry the player has keeps its counters.
  - An added entry gets `sessionsUsed` 0 and the previous session as its
    `lastSession`. So it is prewarmed like any other, counts as used only
    once a draw needs it, and is the first to go when the cap is reached: a
    seed entry never pushes out one of the player's.
  - Added entries stay in memory. The first draw that needs one makes it the player's: journaled
    and saved like any other, with the measured first use instead of the seed's. So another seed
    replaces the last one's unused entries, and they never pile up in the file. Entries with
    `sessionsUsed` 0 in a file are from a d9mt that saved them, and are dropped at load and when a
    write merges the file.
  - The crash-loop guard covers them. A read-only file would bring a bad
    entry back at every launch, so `<file>.seedskip` (text, one identity
    hash per line) names the entries never to take from a seed again: those in
    flight when a session ended, those whose build failed before any draw
    used them, and the whole seed when the guard drops the cache file. A draw
    still records such a pipeline as usual. Deleting the file gives the seed
    another chance.
  - `.seedskip` holds identities of the current key: a key change gives the
    entries it names another chance, with the guard behind it.
  - Every seeded pipeline goes into the session's PSO archive (§12), needed
    or not, so a seed should hold what most players use rather than
    everything ever seen.
  - `scripts/merge-statecache.py` makes a seed for the `swtor` app profile from recorded files. It
    checks them, converts old keys (§2), merges, and optionally keeps the `--max` most used pipelines
    or those of a list of shaders. The same inputs give the same bytes, without session numbers or
    times: `firstUseMs` is the rank by first use, which orders the prewarm.
- **Shader store** (`D9MT_STATE_CACHE_SHADER_STORE=1`, off by default):
  `<file>.shaders`, the bytecode of the shaders the recorded pipelines use. A
  game that creates its shaders during play, just before their first draw,
  gives the prewarm no lead time: a pipeline can't be built until both its
  shaders exist. With the store, the next launch creates them itself (§5).
  - **It is local only.** The bytecode comes from the player's own copy of the
    game. d9mt writes it on that Mac, reads it on that Mac and never sends it
    anywhere. It must never be redistributed, not in a launcher, not as a
    seed and not in a bug report. A seed holds SHA-1s and no shader code.
  - Without the switch, d9mt neither reads nor writes nor deletes the file
    and keeps no bytecode in memory.
  - Format (`driver/mtl/mtl_shader_store.h`), little-endian:

    ```
    Header, 32 bytes:
      char     magic[8]        "D9MTSHS\0"
      uint32   version         1
      uint32   headerSize      32
      uint32   recordCount
      uint32   reserved
      uint64   headerCheck     64-bit FNV-1a of header bytes 0..23

    Record, 48 bytes and then the bytecode:
      uint64   check           64-bit FNV-1a of the rest of the record
      uint8    stage           0 = VS, 1 = PS
      uint8    optionBytes
      uint8    reserved[2]
      uint32   codeBytes       a multiple of 4, at most 256 KiB
      uint8    sha[20]         SHA-1(bytecode, then options), as in the entries
      uint8    options[12]     the D3D9ShaderOptions it was created with
    ```
  - A record is used only if its check matches **and** the SHA-1 computed
    again from its bytecode and options is the one it is filed under. A bad
    record is skipped and counted, a cut file keeps the records before the
    cut, a bad header drops the file. None of that touches the state cache.
  - A shader is written once a recorded pipeline names it, so shaders the game
    only creates stay out of the file. It is written after the state cache
    file, by the same atomic rename, and only when there is a new shader. The
    write merges what is on disk, with the same small window between two
    processes as the state cache file.
  - Capped at 16 MiB, and the bytecode a session holds in memory until it is
    written has the same cap. Over it, the shaders of the most recently used
    pipelines stay. The default 1024 pipelines name at most 2048 shaders of a
    few KB each.
  - There is no journal for it: a game that exits without releasing its device
    loses the shaders since the last write, and the next session stores them.
  - A state cache file from a newer d9mt turns the store off for the session,
    and nothing beside it is touched. So does a newer store alone, with
    the state cache working as usual.
  - Records with other shader options (another kind of vertex processing, say)
    have identities the session can't produce. They stay in the file, unused.

## 4. Location

`<macOS user cache dir>/d9mt/state/<exe name>.d9mtstate`, next to
`d9mt/air-cache.sqlite3` and `d9mt/pso/`. For SWTOR that is
`$(getconf DARWIN_USER_CACHE_DIR)d9mt/state/swtor.exe.d9mtstate`. It never
lives in the game folder.

The file is GPU- and OS-independent (it describes D3D9-side state), so unlike
the PSO archives it survives macOS updates and GPU changes.

d3d9.dll is a PE module and cannot call `confstr`, so the path is resolved
like this:

1. `D9MT_STATE_CACHE=<unix path>`, a directory or a `.d9mtstate` file. This
   is the test override, and what the launcher should set (one line in
   `som.sh`:
   `export D9MT_STATE_CACHE="$(getconf DARWIN_USER_CACHE_DIR)d9mt/state"`).
   A path not starting with `/` is taken as a Windows path. `0` turns the
   cache off; an empty value counts as unset.
2. Otherwise from `TMPDIR`, if the Windows environment has it.
   - launchd sets it to `/var/folders/<a>/<b>/T/`, and the user cache dir is
     its sibling `/var/folders/<a>/<b>/C/`.
   - It is used only if it matches that pattern and `…/C/d9mt/` exists (the
     AIR cache creates it).
   - **Measured: CrossOver 26.3's Wine (SWTOR on Mac's engine) does not pass
     `TMPDIR` to Windows programs.** `TEMP`/`TMP` are Windows paths, and only
     `WINEHOMEDIR` arrives, from which the per-user `/var/folders/<random>`
     can't be derived. On that engine this fallback never triggers. It stays
     in the code because it is harmless and other Wine builds pass `TMPDIR`
     through.
3. Otherwise `~/Library/Caches/d9mt/state/`, the user's Library caches.
   - The home dir comes from Wine's `WINEHOMEDIR` (`\??\Z:\Users\<name>`),
     converted with `kernel32!wine_get_unix_file_name`, or directly for a
     `\??\unix\…` form.
   - It is used only if `<home>/Library/Caches` exists (a Mac). `d9mt/state`
     is created there.
4. Otherwise the cache is off, with a
   `STATECACHE off (no cache dir: no usable TMPDIR or ~/Library/Caches; set D9MT_STATE_CACHE)`
   line.

So on SWTOR on Mac, without the launcher line, the cache lives in
`~/Library/Caches/d9mt/state`. With the line it lives next to the AIR cache
and PSO archives, which keeps every d9mt cache in one place; that is still
the recommended setup.

The Unix path is converted with `kernel32!wine_get_dos_file_name`, Wine's own
mapping, which gives a drive path such as `Z:\…`. If that function is missing
or fails, the path is opened as `\\?\unix\<path>`. Tested on the shipped engine,
through `exc_guard`, with a fake `HOME` under `/tmp` in every run:
- The explicit path: every Wine test in §12 wrote and read its file in
  `/tmp`, and it wins over the fallback.
- The `~/Library/Caches` fallback: `WINEHOMEDIR` arrives as
  `\??\Z:\tmp\…\home`. The file is created there, and the next run loads it
  and prewarms (39/40 hits).
- `=0`, and a home without `Library/Caches`: both log `STATECACHE off`.
- The `TMPDIR` derivation: tested with a fake `TMPDIR`; it stays unused, as
  described above.

Natively, `state_cache_test` covers every branch of the resolution, with
`HOME` standing in for `WINEHOMEDIR`.

Rejected: reusing the bridge's sqlite `CacheReader`/`CacheWriter` thunks (they
resolve relative paths under the cache dir). `CacheReader_get` returns a
`dispatch_data_t` whose bytes the PE side has no thunk to read, so that route
would need a winemetal.so change (§8).

## 5. Flow

All of it lives in `driver/mtl/mtl_state_cache.{h,cpp}` (threads, IO,
recording) and `driver/mtl/mtl_state_cache_core.{h,cpp}` (format, database,
index, ring; plain C++, unit-tested natively).

### Load (device creation)
- `D3D9DeviceEx::InitStateCache` resolves the file (§4), creates the cache
  and announces the fixed-function shaders.
- The `d9mt-statecache` thread (lowest priority) reads and validates the
  file, applies the cap and builds the prewarm index: shader → entries, plus
  a per-entry count of missing shaders. On the synthetic test this takes
  2–4 ms. Nothing waits for it.
- Shaders announced before the index exists are kept and matched once it
  does.
- Only entries used within the last 1024 sessions are prewarmed. Older ones
  stay in the file until the cap pushes them out.

### Shader announcement (`D3D9ShaderModuleSet::GetShaderModule`, new modules only)
- `MtlStateCache::announce(stage, id, shader)`: one hash insert
  and lookup under the cache's mutex. Entries whose missing count reaches 0
  go into the ready queue.
- `D3D9ShaderProgram` implements `MtlStateCacheShader`. Its identity
  (`MtlShaderStateId`: origin, the module key's SHA-1) is stamped on every
  `MtlShaderFunction` it creates, with `linked` set for functions linked
  against a VS.
- The fixed-function module set announces its two ubershader functions.
- Cost: one lookup per new shader (SWTOR: 1925 at startup), nothing per
  frame.

### Stored shaders (`D9MT_STATE_CACHE_SHADER_STORE=1` only)
- The writer thread reads the store after the load above, so it never delays
  it, and waits for `setShaderFactory`. `D3D9DeviceEx`'s constructor calls that
  last, because the thread starts in the middle of it. A constructor that
  throws never gets there.
- It then creates the stored shaders of every prewarmable entry whose shaders
  are all in the store or created already, in the prewarm's order. An entry
  that lacks one doesn't bring in the other.
- The factory is `CreateShaderModule`, the function behind the game's own
  create calls. The module goes into `D3D9ShaderModuleSet` under the same key
  (stage and SHA-1), whoever comes first, under the set's lock. So the game's
  later call finds that module and gets the same `D3D9ShaderProgram`:
  - nothing is compiled twice, and there is one owner, the set, as for any
    other shader;
  - its functions are the ones the prewarm used, with the same library
    handles, so a draw's `RenderPsoKey` is the prewarmed one and hits.
- Its Phase A and functions run where a created shader's always do: on the
  compile workers as prefetch work, or on the prewarm thread that needs them
  first. Draws' urgent work goes before both.
- With `D9MT_STATE_CACHE_THREADS=0` nothing is created; the store is still
  kept up to date.
- The crash-loop guard (§3) covers it. The marker is on disk before the first
  shader is created, with no pipeline named, so a session that dies there
  counts as a trip. A session without prewarm creates none, and when the guard
  drops the cache file, the store goes with it, unless a newer d9mt wrote it.
- `shutdown()` joins the thread: it waits for at most the one shader being
  created.

### Prewarm (`d9mt-prewarm` threads, `ThreadPriority::Lowest`)
- Ready entries come out by the last session that used them, newest first, and within a
  session by first use (`firstUseMs`), then `sessionsUsed`. Character-select pipelines
  therefore come before the world's. Seed entries no draw has used come last.
  - First use alone is the wrong order. `firstUseMs` is the earliest in any session, so a
    pipeline first drawn deep into one session waits behind everything older sessions drew
    sooner, even when the next session's character select needs it. In one SWTOR session (1,199
    entries, 2 threads) that made 20 `exact-existing` misses at 13.5 s: the session before had
    used all 20, and the first uses known for them were 25 to 192 s.
  - Replaying that session's entries offline with the same threads and a fixed build time gives
    those 20 misses ordered by first use, and none in this order. `state_cache_test`'s launch
    burst has the same shape. It isn't measured in the game yet.
- Per entry:
  1. **Functions.**
     - `prewarmFunction(prev)` returns the same function object a draw
       would get: `GetFunction`'s slot for that (shader, linked VS) pair.
       It creates the slot if needed, but never queues it.
     - If the function's task is still pending, the prewarm thread runs it
       itself (`tryRun`): Phase A, AIR compile, `newLibrary`.
     - If a worker or a draw is already running it, the thread waits for it
       in 5 ms steps (`waitFor`, never inline), checking for shutdown.
  2. **Key.** `MtlDeviceImpl::createPrewarmPso` puts the recorded 304 bytes
     after this session's library handles, as `resolvePso` would, and uses
     the functions' entry names.
  3. **De-dup.**
     - The key goes into the device's `RenderPsoCache::Registry` (mutex +
       map), which the render thread's misses also use while the cache is
       on.
     - If the key is already there (a draw got there first), the entry is
       counted as `dup` and skipped.
  4. **Build.** `tryRun()` on the prewarm thread, through the same
     `RenderPsoCache::build` and compiler as a draw.
     - A pipeline that no longer builds is logged as a warning and dropped
       from the file. The failed entry is never adopted by a draw:
       `Registry::adoptOrInsert` replaces it with the draw's own fresh build.
     - Prewarm builds are not counted in the render path's
       `COMPILE psos=` and `PSOBUILD` lines; the `STATECACHE` lines report
       them.
- **Yield rules**, checked before the functions and again before the build:
  - Wait in 2 ms steps while the compile pool has urgent tasks queued
    (`MtlCompileWorkers::urgentQueued()`, a relaxed atomic).
  - Wait while the render thread is blocked on a compile
    (`compile_stats::RenderWaitScope`: two relaxed atomics, only when the
    render thread actually waits). The design had a 50 ms grace period after
    each wait. Measured (§12), that starved the prewarm exactly when the
    draws caught up with it, while on-demand builds got no faster from it,
    so it was dropped.
  - At most one build in flight per prewarm thread.
  - Default 2 threads. The second only takes work while more than 32
    entries are ready. `D9MT_STATE_CACHE_THREADS` (0–4) overrides the count.
- **Eager prewarm** (`D9MT_STATE_CACHE_EAGER_PREWARM=1`, off by default): an
  experiment for games that create their shaders a few at a time, which
  rarely have 32 pipelines ready. It changes two of the rules above:
  - every worker takes work while at least 2 entries are ready;
  - while the render thread waits for a compile, Macs with more than 8 cores
    keep the first half of the workers (at least one) building
    (`renderWaitWorkers`). Up to 8 cores they all pause, and a queued urgent
    compile pauses them all on any Mac.

  It stays off until it is measured on M1 to M5, including fanless Macs: the
  core count is its only criterion, and there are fanless Macs with 10
  cores. §12's numbers are from the default rules.

### Render thread (`RenderPsoCache::get`)
- Unchanged on every hit path (`m_last`, the PSO MRU in `resolvePso`,
  `m_cache`). With the cache off, the only addition to the miss path is one
  atomic pointer load.
- The miss path (SWTOR: ~350 per session), which already allocates an
  `Entry`:
  1. `Registry::adoptOrInsert` under its mutex. A prewarmed entry replaces
     the fresh one.
     - Done: no wait, a **hit**.
     - Not done: submitted urgent as today. If a prewarm thread is already
       building it, the draw waits for that build: a **late** hit. Then
       `boostPrewarm` raises that prewarm thread to normal priority, the
       way compile workers switch for urgent work: one `SetThreadPriority`
       on the thread's handle, only in this case. The thread resets itself
       to the lowest priority after the build. If it finishes in between,
       it runs at most its next build at normal priority.
     - Done but failed (a prewarm build that didn't compile): not adopted;
       the draw builds its own.
     - Adopted while running, failed afterwards: `emitPso()`'s failure
       branch, which only failed entries reach, calls
       `RenderPsoCache::replaceFailedPrewarm()`. A fresh build of the same
       key replaces the entry in `m_cache`, the registry, `m_last` and the
       PSO MRU, so the key's draws come back from the next frame instead of
       being skipped all session. That fresh build isn't recorded in this
       session; the next session records it on its first miss.
     - A prewarm failure never erases an entry a draw built and recorded in
       the same session (`Database::eraseUnlessUsedIn`).
  2. `MtlStateCache::record` copies the key bytes and both shader identities
     into a preallocated single-producer ring of 1024 records.
     - No allocation, no lock, no IO.
     - If the ring is full, the record is dropped and counted (`ringDrops`).
       It is recorded again the next time the pipeline is missed, i.e. in a
       later session. Under very heavy load (thousands of new pipelines
       within a quarter second), the verification measured 2.7 % drops. So
       right after a large intake (≥ 256 records) the writer polls every
       20 ms instead of every 250 ms.
  3. Internal clear/blit pipelines (`getSync`) and other shaders without an
     identity, and flat-shaded pipelines, are counted as `unrecorded`.

### Write (`d9mt-statecache` thread)
- Every 250 ms (20 ms after a large intake): drains the ring. A record is kept only once its pipeline
  has built successfully (`isDone() && handle()`), so a failing descriptor
  is never replayed. Prewarm failures are removed.
- Writes the file 20 s after the last change, at most every 5 min while
  changes keep coming, and once more in `shutdown()`.
- `D3D9DeviceEx::~D3D9DeviceEx` calls `shutdown()` after the CS thread is
  synchronized. It joins the prewarm threads (at most one in-flight build
  each), then the writer (one final write, a few ms), and drops all shader
  and pipeline references.
- A killed process, or a game that exits without releasing its device,
  keeps its records: each intake appends them to the journal
  ([state-cache-journal.md](state-cache-journal.md)), and the next load replays it.
- `MtlDeviceImpl::~MtlDeviceImpl` also calls `shutdown()` (idempotent), in
  case the D3D9 device's constructor threw after creating the cache: prewarm
  threads must stop before the compiler goes away.
- During process exit (`RtlDllShutdownInProgress`) `shutdown()` doesn't
  join or lock anything: `ExitProcess` has already killed the other
  threads, possibly while they held a lock. It only marks the cache stopped
  and detaches its threads. The marker stays, which costs at most the
  in-flight entries next session.

### Threading summary

| Thread | Work | Locks |
|---|---|---|
| App (D3D9) | `announce`: hash insert/lookup per new shader | state cache mutex, short |
| CS (render) | per PSO miss: registry adopt/insert, ring push | registry mutex, only on a miss |
| Compile workers | unchanged (plus an atomic urgent count) | |
| `d9mt-prewarm` × 2 | functions + PSO builds, lowest priority, yielding | state cache mutex to pop; registry |
| `d9mt-statecache` | load, intake, merge, atomic writes, stats; with the shader store, creating stored shaders | file IO only here; the module set's mutex per stored shader |

## 6. Interaction with the AIR cache and PSO archives

- **AIR cache**: unchanged.
  - Prewarm function compiles go through the same `D9MTAirCompile` path
    and hit or fill the AIR cache like any other compile.
  - After a bridge update that changes the AIR codegen the existing shader
    prefetch already recompiles all shaders at creation; the prewarm adds
    only the linked PS functions, which are cheap (they share IR, §1.2).
  - With the app profile's `psPrefetch` off (the `swtor` app profile), no
    pixel shader's function is made at creation. A recorded pipeline's
    linked PS function is run by the first thread that claims its task: the
    prewarm thread (`tryRun`), a compile worker after a draw queued it, or
    the CS thread waiting for it. That thread does its AIR lookup (a compile
    on a miss) and `newLibrary`, and its Phase A too when `psIrPrefetch` is
    off as well; the others wait. A pixel shader no recorded pipeline names
    is made at its first draw.
- **PSO archives**: unchanged in the bridge.
  - Prewarm builds use the same compiler, so they are archive hits when
    possible and are captured by the serializer.
  - Consequence 1: the current session's archive contains every prewarmed
    PSO. Eviction after 8 sessions no longer loses recorded PSOs.
  - Consequence 2: each session's archive gets bigger (all recorded PSOs
    instead of ~350), and the newest 8 are kept. §12 measures the bytes per
    PSO. The 1024-entry default cap bounds it.
  - Consequence 3: the 256-PSO flush happens during the prewarm at startup.
    More prewarmed PSOs mean more flushes at startup (one per 256), but no
    build waits for one (§9).

## 7. Opt-out and logging

- `D9MT_STATE_CACHE=0`: off. No load, no record, no prewarm, no registry;
  the miss path is today's plus one atomic load.
- `D9MT_STATE_CACHE=<unix dir|file>`: location (the launcher sets it; tests
  point it at `/tmp`).
- `D9MT_STATE_CACHE_THREADS=<0..4>`: prewarm threads. `0` loads and records
  but never prewarms; this is the A/B switch.
- `D9MT_STATE_CACHE_MAX=<64..16384>`: the entry cap (default 1024).
- `D9MT_STATE_CACHE_SEED=<unix or Windows path>`: a read-only seed file
  (§3). A relative path is ignored with a warning.
- `D9MT_STATE_CACHE_EAGER_PREWARM=1`: the eager prewarm (§5).
- `D9MT_STATE_CACHE_SHADER_STORE=1`: the local shader store (§3, §5). It stays
  off until it is measured on M1 to M5.
- A relative `D9MT_STATE_CACHE` (neither `/…` nor `X:\…` / `\\…`) is
  ignored with a warning, and the default location is used. Values of
  `_THREADS` and `_MAX` that aren't plain numbers leave the default.
- Test builds only (`STATE_CACHE_TESTING=1 scripts/build-driver.sh`, which
  defines `D9MT_STATE_CACHE_TESTING`; release builds don't contain these):
  - `D9MT_STATE_CACHE_TEST_NO_VALIDATE=1` skips content validation, to test
    the crash-loop guard with a real Metal crash;
  - `D9MT_STATE_CACHE_TEST_FAIL_PREWARM=1` makes prewarm builds take 150 ms
    and fail, so draws adopt them while they run.
- `dxvk.conf`: `d9mt.stateCache = False` turns it off like the env var.

Log lines (info level, so they show with Debug Logging; a few per session):

```
STATECACHE load path=<unix path> status=ok entries=40 session=2 prewarmable=40 readyAtLoad=0 corrupt=0 truncated=0 invalid=1 (first: layout stride) capped=0 max=1024 journal=ok/0/0 corrupt=0 torn=0 threads=2 ms=3.8
STATECACHE seed path=<unix path> status=ok entries=400 added=360 present=40 over=0 skipped=0 invalid=0 corrupt=0 truncated=0 ms=1.9
STATECACHE the last session ended while prewarm builds were running (crash, kill, or exit without releasing the device; 1 in a row): dropped 2 in-flight entries, kept the rest
STATECACHE prewarm t=0.83s built=399 dup=1 failed=0 skipped=0 buildMs=991 pausedMs=201
STATECACHE write entries=400 bytes=153664 ms=1.7
STATECACHE use t=5s hits=399 late=0 misses=1 recorded=0 unrecorded=0 ringDrops=0 hitBuildMs=991 | prewarm built=399 dup=1 failed=0 skipped=0 buildMs=991 pausedMs=201 boosts=0 ready=0 | entries=400 invalid=0 (final)
```

With `D9MT_STATE_CACHE_SHADER_STORE=1` also (the numbers are made up):

```
STATECACHE shaders load path=<unix path>.shaders status=ok shaders=212 usable=212 corrupt=0 mismatched=0 truncated=0 ms=4.1
STATECACHE shaders prewarm t=0.31s created=208 failed=0 skipped=4 ms=6.0
STATECACHE shaders write shaders=230 new=18 capped=0 notKept=0 bytes=912344 ms=5.2
```

- `shaders`: good records. `usable`: those with this session's shader options.
  `mismatched`: the bytecode doesn't have its SHA-1.
- `created`: stored shaders created ahead of the game. `skipped`: no
  prewarmable pipeline needs them, or lacks another shader, or the game was first.
- `capped`: left out by the file's size cap. `notKept`: larger than one
  record may be, or no room in memory.
- `status`: `ok`, `new` (no file), `bad-header`, `older-version`,
  `newer-version` (left alone, never written), `key-changed` (the
  `RenderPsoKey` layout or mapping changed; entries dropped), `migrated` (the
  strides in the keys were converted, §2).
- With `migrated`, of the file or the journal: `converted=` entries read from both,
  before equal ones are merged, and `skipped=` those that can't be converted.
- `unusedSeed=`: entries of a seed that an older d9mt saved, dropped (§3).
- The `seed` line comes only with `D9MT_STATE_CACHE_SEED`, as a warning when
  something is wrong. `status` is one of the above except `new`, or
  `missing`, `directory`, `unreadable`, `empty`. `present`: the player's cache has them
  already. `over`: past the cap, or twice in the seed. `skipped`: named in
  `<file>.seedskip`.
- `prewarmable`: entries used within the last 1024 sessions.
- `invalid`: entries dropped at load by content validation (§3).
- `boosts`: prewarm threads raised to normal priority for a late hit.
- `hits`: a draw needed a PSO that was already prewarmed and done.
- `late`: prewarmed, but still building when the draw needed it.
- `misses`: recordable on-demand builds, including keys already on disk that prewarm did not serve.
- `recorded`: new entries this session.
- `unrecorded`: internal clear/blit pipelines, flat-shaded pipelines and
  shaders without an identity.
- `hitBuildMs`: the sum of the prewarm build times of the hits, an upper
  bound on the render-thread wait they saved.
- `dup`: a draw built it first.
- `skipped`: its shader didn't compile in this d9mt.
- `pausedMs`: time spent yielding to the render thread.
- The `prewarm` line is printed each time the queue drains. The `use` line
  is printed every 60 s while something changed, and at shutdown.

### Live misses under `D9MT_PROFILE`

The writer logs one `STATECACHE miss` per recordable on-demand miss at first
intake, even if the build fails or never finishes. `ms` is the draw's record
time since cache creation. Hits, late prewarms and unrecorded uses are excluded.
The local PSO cache's `PROF psoMiss` counts a wider set.

The writer compares against the database before inserting the miss. Only
successful builds have been learned from earlier draws. Among keys with the
same shader origins, both SHA-1s and link flag, it minimizes changed groups,
then changed bytes, then key bytes in lexical order. The selected key's
`source` is `loaded` if present at initial load (including journal replay and the seed)
or `session` if learned later, including merges from other processes.

Each class is `new-pair` (no candidate), `exact-existing` (no byte changed)
or a combination joined by `+`. The groups are `attributes`, `counts`
(attribute and layout counts), `strides` (including which are dynamic), `steps` (including layout buffer
indices), `formats` (pixel formats), `blend` (including write masks) and
`other` (including attachment count and sample count).

Each `use` report includes cumulative `STATECACHE class` counts and a
`STATECACHE summary`. Count a combination once. Periodic `outstanding`
includes misses still in transit. At clean shutdown, each missing record
gets a `ring-drop` line because the writer never received its key.
Class counts plus this loss count equal `misses`. Any ring drop (even
a hit or late use) or outstanding miss sets `incomplete=1`. Exclude those
reports from specialization decisions. Abrupt exit can lose the tail
after the last report.

Each on-demand miss and each late use also gets one `STATECACHE timing` line, once its build and
the render thread's wait for it are over, or with `state=building` at shutdown:

    STATECACHE timing id=9f1c0a5be2d47733 use=miss class=strides shaderReady=61200.114
      registered=61950.402 queued=61950.405 demand=61950.398 done=61958.911 leadMs=750.284
      buildMs=8.310 waitMs=8.492 state=ok

- `id`: the hash of the entry's shaders and key, the same in every session.
- `use`: `miss` (the draw built it) or `late` (the draw caught up with its prewarm build). `class`
  is as above, and a late use's is normally `exact-existing`.
- `shaderReady`: both shader functions were compiled. `registered`: the pipeline got its place in
  the registry, from the draw or from the prewarm. `queued`: the draw gave it to the compile
  workers. `demand`: the draw asked for it. `done`: the build ended. All in ms since cache
  creation, `n/a` if it didn't happen or isn't known.
- `leadMs`: from `shaderReady` to `demand`, the time a prewarm would have had.
- `buildMs`: the build alone. `waitMs`: how long the render thread was blocked on it.
- `state`: `ok`, `failed` or `building`.

The times are taken where a pipeline or shader is built or first asked for. A draw that finds its
pipeline in the local PSO cache takes none.

## 8. Which files change; winemetal.so stays byte-identical

The cache lives in `d3d9.dll` alone. It uses only existing `winemetal` thunks and does its
file IO through Win32, so it needs no bridge change and leaves the AIR cache valid. Only the
[offline prewarm](prewarm-host.md) calls thunks of its own, `D9MT_setPsoCompilers` and `D9MT_flushCaches`.

## 9. Bridge follow-ups worth bundling into the next winemetal.so change

These are not part of this work; each one changes `winemetal.so`, though not the AIR codegen.

1. **Flush off the build path** (done). In the logs of §1.2 the flush was 0.5–0.67 s
   per session, 30–72 % of all render-thread compile wait. Now there are two
   generations, each an `MTL4Compiler` with a serializer of its own. When one is
   due, builds move to the other, and a thread of the bridge writes the first once
   its last build has ended. If the other is still being written, builds stay where
   they are and the flush comes after it, so there are never more than two.
2. A QoS thunk (`pthread_set_qos_class_self_np(QOS_CLASS_UTILITY)`) for the
   prewarm threads. Until then, `THREAD_PRIORITY_LOWEST` is all there is
   (§12 measures what it does).
3. A thunk returning the user cache dir, which would replace the `TMPDIR`
   derivation (which CrossOver's Wine doesn't support anyway, §4).
4. Fewer PSO archive sessions while the state cache is on: 2–3 instead of 8.
   Every session's archive then holds all recorded pipelines (§12, archive
   growth).

## 10. DXVK's state cache, and why DXVK's reason for dropping it doesn't apply

DXVK's state cache lived from 0.80 to v2.6.2. It was removed in DXVK 2.7
(2025-07, commit `57d5a1e4`). The references below are at the parent commit,
`ca1aa206`.

### How it worked
- **File**: `<exe>.dxvk-cache`, version 18.
- **Entry**: a SHA-1 per shader stage (D3D9: the SHA-1 of the DXSO
  bytecode), the full graphics state as raw struct bytes, and a SHA-1 per
  entry used as a checksum.
- **Recording**: a pipeline is recorded when it is created, through a writer
  thread.
- **Prewarm**: `registerShader()` runs on every shader creation and queues
  each cached pipeline once all of its stages exist. A worker compiles it at
  low priority. A draw on a pipeline that is still being built waits for that
  build instead of starting a second one.

The design here keeps that core: recorded state keyed by shader hash, and a
rebuild when the shaders appear. It avoids DXVK's known weaknesses:
- DXVK appended in place and rewrote non-atomically; here every write goes
  to a temp file and is renamed over the old one.
- DXVK had no size cap; here the file is capped.
- DXVK's variable-size entries could put the reader out of sync after one bad
  `entrySize`; here entries have a fixed size.
- DXVK went through 18 format versions as raw-struct layouts changed; here a
  `keySignature` derived from the layout drops stale entries automatically.

### Why DXVK dropped it
Quoting the 2.7 commit: "nowadays just isn't really needed anymore since
everyone … supports GPL". With `VK_EXT_graphics_pipeline_library`:
- each shader compiles on its own when the game creates it;
- the draw only does a cheap link;
- the driver's disk cache keeps the binaries.

Without GPL, DXVK 2.7+ simply compiles at draw time, which stutters.

### Why that doesn't apply to d9mt on Metal 4
- Metal 4's "flexible" pipelines (unspecialized pixel format, write mask and
  blend, plus `newRenderPipelineStateBySpecialization…`) are the equivalent
  of GPL's **fragment-output** library only.
- The VS+PS pair, the vertex descriptor, the sample count, alpha-to-coverage
  and the topology class are still fixed when the pipeline is created.
- In D3D9 those are only known at the draw.
- So the expensive compile of each first-seen combination stays at the draw,
  and that is exactly what a state cache moves into the background.
- Like DXVK's own non-GPL fallback before 2.7.

### What does carry over
- Metal has no depth format in the pipeline. Rasterizer and depth/stencil
  state are encoder state. D9MT's D3D9 spec state is a runtime CBV. The key
  space is therefore small: SWTOR uses ~350 PSOs per session.
- The system Metal shader cache, plus d9mt's PSO archives, already make
  repeats cheap (§1.2: 0.45 ms per archive hit). That is why the warm gain is
  small and the value is in (b'), (c) and macOS updates.
- A later, separate option: build unspecialized pipelines and specialize them
  per format and blend. A missing color/blend combination would then cost
  only the fast fragment-output step, but there is a small GPU cost (Apple:
  "compile with full state in the background" for expensive shaders). That
  complements the state cache rather than replacing it.

Other Metal layers:
- DXMT caches shader variants only (sqlite, like our AIR cache). It does no
  PSO prewarm.
- MoltenVK caches MSL only.
- D3DMetal's `d3dm/<game>/shaders.cache` is closed source, and its content
  is unknown.

## 11. Tests

`scripts/test-state-cache.sh` builds and runs `test/native/state_cache_test.cpp` (no Wine or
GPU), plain and under ThreadSanitizer. The test's header lists most of what it covers.
`scripts/run-statecache-bench.sh` runs the synthetic workload under Wine.

## 12. Measurements (phase 2)

### Setup
- Wine: a copy of SWTOR on Mac's engine (CrossOver 26.3, `winemetal.so`
  2BBB585C-…, unchanged) in `/tmp`, with a throwaway prefix.
- Driver: `d3d9.dll` from this branch (x64, clean build), against `main`'s
  (4b7ab26).
- Workload: `test/code_statecache.c`, SWTOR-shaped:
  - 16 VS and 200 PS created up front (generated SM3, 40–120 ALU rounds);
  - 3 s of "loading" with one pipeline;
  - then a "world" bringing in 4 new pipelines per frame (400 in total:
    VS/PS pairs × 3 blend modes × 3 render target formats), 160 world frames
    at vsync.
- Every AIR cache, PSO archive and state cache is in `/tmp`
  (`scripts/run-statecache-bench.sh`); 3–4 runs per arm.
- "Fastmath" runs used the driver's `D9MT_AIR_FASTMATH=1` (since removed): the AIR bytes differ from the
  recording run, so Metal gets nothing for free. That is exactly a bridge
  update that changes the AIR. A rerun with the same AIR flags and fresh
  d9mt caches cost as much as the first run (8.0–8.4 s vs 8.0–8.8 s), so
  Metal's own shader cache doesn't help MTL4 pipeline builds either.

### Results

| Scenario | Arm | World max frame | World frames > 50 ms (of 160) | Render-thread compile wait | Prewarm hits / late / misses |
|---|---|---|---|---|---|
| (a) warm | `main` | 436–475 ms | 1 (the archive flush) | 622–1004 ms | – |
| (a) warm | branch, state cache off | 451–479 ms | 1 | 748–1010 ms | – |
| (a) warm | branch, state cache on | **18.3–18.6 ms** | **0** | 193–388 ms, 3 waits, all during loading | 399 / 0 / 1 |
| (b') AIR-changing update | off | 331–351 ms | 99 | 6.8–6.9 s | – |
| (b') AIR-changing update | on, 2 threads | 58–68 ms | **4.7** | **0.29–0.55 s** | 378 / 2 / 20 |
| (b') AIR-changing update | on, 1 thread | 329–344 ms | 55 | 3.9–4.1 s | 171 / 4 / 225 |
| (b) fresh AIR + PSO dirs, same AIR | off | 331–369 ms | 100 | 8.0–8.1 s | – |
| (b) fresh AIR + PSO dirs, same AIR | on | 34–108 ms | 19 | 0.1–2.7 s | 324 / 3 / 73 |
| (c) eviction (warm AIR, no archives) | off | 352–363 ms | 100 | 8.1–8.4 s | – |
| (c) eviction (warm AIR, no archives) | on | 90–101 ms | 27 | 1.9–2.4 s | 292 / 5 / 103 |

- **(a) warm, no regression:**
  - `main` vs this branch with the cache off, paired runs 2–4: render
    waits differ by +3, +6 and +10 ms on 830–1010 ms; per-PSO build
    2.2 vs 2.3 ms. That is noise; the code difference is one atomic load per
    PSO miss.
  - With the cache on, the world is flat (16.7 ms frames, max 18.6 ms). The
    0.44 s archive flush moves into the loading phase, where the prewarm's
    256th build triggers it.
  - The 399-pipeline prewarm (archive hits) finishes 0.8 s after startup
    and is paused 0.2–0.7 s of that.
- **Render-thread cost of recording:** 47–62 ns per PSO miss (native arm64
  micro-benchmark, `state_cache_test bench`). That is ≈ 20 µs per SWTOR
  session (350 misses), against ≥ 0.45 ms that each miss already costs.
  The hit paths are unchanged code.
- **Cold:**
  - The remaining misses are the pipelines the draws reached before the
    prewarm did. Here the lead is 3 s for 400 builds at ≈ 21–26 ms each
    (5.3 s of work on 2 threads), and in (b)/(c) the AIR compiles of the
    fresh shaders take part of those 3 s too.
  - SWTOR's lead is ≈ 20 s to the world (§1.2) for ≈ 350 pipelines, so the
    world set should be ready well before it is needed.
  - One thread is too slow for the cold case; 2 is the default.
- **Prewarm vs the game's own compiles and frames ("overlap": the world
  starts at frame 0 while the prewarm has 400 cold builds queued):**
  - The prewarm yields almost completely: paused 13.7 s, 7–13 builds.
  - On-demand builds are not slower: 23.0 vs 22.6 ms per PSO with no
    prewarm. World frames: 50.9 vs 50.3 ms average.
  - In (b') the misses built on demand while the prewarm ran took
    20.5 ms vs 21.8 ms without a prewarm.
  - So with the yield rule the prewarm costs the game nothing measurable.
    The measured case where it can't help is a game that needs everything
    at once.
- **The grace period that was dropped.** The design paused the prewarm for
  50 ms after every render-thread wait. With it, (b) and (c) paused
  4.3–4.7 s and missed 104–114 of 400 pipelines (first measurement batch):
  once the draws catch up, each miss is a wait, and each wait stopped the
  prewarm. Without it: 73–103 misses, (b') 20 instead of 21. The pause now
  lasts only while an on-demand compile is pending.
- **`THREAD_PRIORITY_LOWEST` under Wine.**
  - `ps -M` during a run shows it maps to a lower Mach priority: 17 instead
    of the default 31, for the prewarm and writer threads and for compile
    workers doing prefetch.
  - That is scheduling precedence, not a QoS class. It does not move the
    threads to E-cores, nor the XPC requests to `MTLCompilerService`, which
    carry the caller's QoS.
  - The yield rule, not the priority, is what keeps the prewarm out of the
    game's way (above). A real QoS class is the bridge follow-up (§9).

### Forged entries and the crash-loop guard (fix round after verification)
- Setup: Wine on the /tmp engine copy, every run through `exc_guard`.
  `scripts/forge-statecache.py` takes a recorded 40-entry file and writes
  ten copies, each with one entry forged and every checksum recomputed:
  - zero stride;
  - an invalid vertex format;
  - an invalid pixel format;
  - a depth format as a color target;
  - blending on R32Uint;
  - an attribute buffer without a layout;
  - color count 9;
  - attribute count 40;
  - 3 samples;
  - a depth format in the key.
- All ten load with `invalid=1` and the matching reason; none crashes. The
  other 39 are prewarmed and hit (39/40), and the forged pipeline is built
  by the draw and recorded correctly.

### Exit during the prewarm, the guard, and late failures (fix round 3)
- Setup: Wine on the /tmp engine copy, every run through `exc_guard`.
  `test/code_statecache.c` with `exitAfterMs` (`ExitProcess(0)` without
  releasing the device, as SWTOR quits) and the readback pixel check (400
  pipelines, hash of the centre pixels). Golden: a recorded 400-entry file,
  pixel hash `da3a8be4c4d731a7`.
- **Exit mid-prewarm, 5 × cold** (fresh AIR and PSO dirs, fastmath, exit at
  1.5–6 s) **and 5 × warm** (exit at 150–600 ms):
  - every exit left a marker naming 1–2 in-flight entries (`trips 0`);
  - every next launch loaded the file (`status=ok`, 398–399 entries),
    dropped exactly the named entries, prewarmed the rest, ended with all
    400 recorded again, and had the golden pixel hash;
  - no crash.
  - Before this round the same exit deleted the whole file (5/5 in the
    verification).
- **Real Metal crash** (test build, validation off, the zero-stride forged
  entry):
  - Metal's "has no stride" assertion fired in the prewarm, and
    `exc_guard` absorbed it (no report, no dialog);
  - the marker named the forged entry (identity `79e16928ae6c8f4b`) and the
    other thread's job;
  - the next launch dropped exactly those 2, kept 398, didn't crash, and
    had the golden hash;
  - the launch after that was normal (400 entries, 399 hits).
- **Prewarm builds failing after a draw adopted them** (test build,
  `D9MT_STATE_CACHE_TEST_FAIL_PREWARM=1`, world from 300 ms):
  - 37 late adoptions failed (37 boosts);
  - every draw was rendered (pixel hash equal to the baseline);
  - the 37 were recorded again the next session.
- **Warm A/B, interleaved** `main` / branch with the cache off / branch with
  the cache on, 3 rounds. The display ran at 30 Hz, so p50 is 33.3 ms in
  every arm.
  - Cache off vs `main`: render waits 708/672, 824/752, 867/886 ms, i.e.
    noise.
  - Cache on: world max 33.8–34.1 ms vs 386–411 ms.
  - Pixel hash cache off = cache on.

### Crash-loop guard: persistent crashes (fix round 4)
- Setup: Wine through `exc_guard`, warm caches, a recorded 400-entry file,
  golden pixel hash `da3a8be4c4d731a7`.
- **Persistent chain**: every session with a prewarm ends during it
  (`ExitProcess` at 250 ms).
  - Sessions 1–3 trip (2 suspects dropped each, `trips` 1, 2, 3).
  - Session 4 runs without prewarm, so no marker is left.
  - Session 5 keeps the count at 3 and prewarms (and ends during it).
  - Sessions 6–7 go to 4 and 5; session 8 reaches 6 and drops the file
    ("6 sessions in a row … recording afresh"), clearing the count.
  - The next normal session records 400; the one after prewarms 399, with
    the golden pixel hash and no trip count left.
  - Before this round the count restarted after the skip session, so such
    a crash repeated in 3 of every 4 sessions.
- **Crash in the marker-write window** (a complete marker naming one entry,
  plus a torn temp file): exactly that entry is dropped, golden hash.
- **Exit mid-prewarm ×3**: 2 in-flight entries dropped each time, back to
  400, golden hash, and the count reset by the drained queue.
- No crash in any run.

### PSO archive growth
- The synthetic pipelines take ≈ 51 KB each in an archive (400 PSOs = 12.6 +
  8.0 MB per session). SWTOR's real archives are 9–18 MB per session for
  340–370 PSOs, ≈ 30–50 KB each (file sizes only).
- Every session's archive captures every pipeline the compiler builds, so
  with the state cache it holds every prewarmed pipeline, not just the
  ~350 used.
- With N recorded pipelines, a session archive is ≈ N × 45 KB, and 8 are
  kept:

  | N | Per session | 8 sessions |
  |---|---|---|
  | today's ~350 | ≈ 16 MB | ≈ 130 MB |
  | 1000 | ≈ 45 MB | ≈ 360 MB |
  | the default cap, 1024 | ≈ 46 MB | ≈ 370 MB |
  | the old cap, 4096 | ≈ 185 MB | ≈ 1.5 GB |

- The default cap is therefore 1024 until the archive follow-up in §9
  lands. Eviction is least recently used, so the pipelines of recent
  sessions stay. In Wine, `D9MT_STATE_CACHE_MAX=64` on a 400-entry file
  dropped 336 and wrote 64 (24 640 bytes).
