---
status: deprecated
date: 2026-12-07
deciders: Jan Drlý
---

# Reorder drawing shadow visits ahead of the open scene pass with lazy shadow-map renaming

Deprecated on 2026-12-24: it stayed off on every app profile, and I removed the implementation
with its switches and tests. What follows is the record of that design and its measurements.

## Context

In multi-light indoor scenes observed in 4K SWTOR render-pass traces on Apple Silicon, the game draws each shadow-casting point light in turn:

1. a shadow visit into one shared 2048x2048 depth-stencil texture (Depth32Float_Stencil8), paired with a 2048x2048 R32Float colour attachment that is not written (`COLORWRITEENABLE = 0`) and not stored;
2. a lit segment into the 4K scene accumulation colour target (BGRA8Unorm) and 4K scene depth-stencil, sampling that shadow depth texture.

Metal render passes cannot be suspended and resumed. Without reordering, every drawing shadow visit ends the open scene pass, storing its 4K colour and depth attachments (63.3 MiB) and reloading them for the next lit segment (63.3 MiB): 126.6 MiB per light alternation. In a 9-light indoor scene at 4K this adds 1,139 MiB of attachment traffic per frame (~61 % of the frame's 1,869 MiB total attachment loads and stores). Outdoor scenes with no per-light shadow visits incur 0 MiB of this traffic.

In observed traces of these scenes:
- many shadow visits only clear the shadow map and draw nothing (already kept over the open scene pass by `keepPassOverClearVisit`);
- the first drawing shadow visit of a frame may follow an earlier frame-start full clear (`TARGET | ZBUFFER | STENCIL`) without issuing another clear inside the visit itself;
- per-visit clears clear depth and stencil (`ZBUFFER | STENCIL`) over the full shadow surface, clipped to the active viewport;
- shadow passes do not sample the scene pass's attachments and do not write colour;
- between the first shadow pass and the composite pass, no occlusion queries, transfers, resolves, restores, or CPU locks touch the scene attachments or the shadow map;
- strong render-target flush hints fire across the shadow/scene alternations.

## Decision

Behind the `swtor` app profile field `reorderShadowVisits` (default **off** on both `swtor` and `generic`, pending Apple9/Apple10 hardware evaluation and memory-profile pool sizing; `D9MT_REORDER_SHADOW_VISITS=0|1` overrides either profile for testing; configurable backing pool size `D9MT_SHADOW_POOL_SIZE`, default 12), d9mt combines lazy shadow-map backing renaming, drawing shadow visit recording over an open scene pass, and a fail-closed per-frame guard.

### 1. Lazy shadow-map backing renaming

- **Eligible textures:** single-subresource 2D depth-stencil textures created with both depth-stencil and sampled usage (`MtlUsage::DepthStencil | MtlUsage::Sampled`, 1 mip, 1 layer, 1 sample).
- **Trigger (at first draw, not at clear):**
  - Full-surface clears of depth and stencil (verified against the active viewport/scissor; accepting both `ZBUFFER | STENCIL` and `TARGET | ZBUFFER | STENCIL` clears, whether from a frame-start clear, a clear-only visit, or folded into the current visit) leave the texture in a known cleared state without consuming a backing from the pool. Clear-only visits therefore cost zero extra memory.
  - At the **first draw** of a drawing shadow visit into an eligible depth-stencil texture that holds a known full clear and was sampled since its last write (or sampled by the open scene pass), d9mt takes a fresh physical Metal texture backing from that texture's per-texture pool (growing on demand up to `D9MT_SHADOW_POOL_SIZE`, default 12).
  - The pending full clear becomes the new backing's Metal `WMTLoadActionClear`, and the attachment optimizer state for the texture resets to `Cleared`.
  - The logical `MtlTexture` handle, all registered `MtlTextureView` handles and `gpuResourceId`s (which the D3D9 surface and texture caches already hold), and bound stage dirty masks update to the new backing.
  - Draws already recorded into the open scene pass keep the older backing's `gpuResourceId` in their recorded command chunk / argument buffer slices; draws recorded after the rename bind the new backing's `gpuResourceId`.
- **Residency and ADR-0001 recycle rule:**
  - Each pooled backing joins the residency set once on creation and stays resident while pooled (avoiding per-rename residency commits in steady state).
  - Each backing tracks `lastUseSerial` across every GPU user (the shadow pass that wrote it, any scene pass draw that sampled it including a carried scene pass whose command buffer commits later, and any transfer or restore).
  - A backing returns for reuse only once `lastUseSerial <= completedSerial` (ADR-0001). On logical texture destruction, every pooled backing and its cached views retire after `nextSerial()`.

### 2. Drawing shadow visits with the open scene pass kept alive

- Extending `keepPassOverClearVisit`, when a pending visit draws and passes the guard:
  - the open scene pass and its recording state (argument table index and bound flag, `m_lastEncodedPso`, dynamic encoder state, `m_cmdChunk`, `m_psoPatches`, and fixed-function 3D slot tracking) are parked while the shadow visit records into its own command chunk and a fresh argument table pair;
  - when `bindRenderTargets` returns to the scene pass's views, the shadow visit's Metal render pass encoder is created and encoded into the current command buffer immediately, followed by its end-of-pass producer barrier, and the parked scene pass state is restored with D3D9 dirty flags set so the next scene draw diffs against the restored scene encoder state;
  - because the scene pass's encoder is only created when the scene pass itself ends, every reordered shadow pass lands ahead of the merged scene pass on the GPU;
  - render-target change flushes (`SetRenderTarget(0)`) are marked deferrable when `reorderShadowVisits` is enabled, and G1 carry (`carryOpenPass`) commits already-encoded shadow passes as prefix command buffers under the same serial while keeping both the open scene pass and any active visit alive across commits;
  - early encoders (4 MiB command chunk) and `D9MT_DEFERRED` cleanly disable reordering for the frame.

### 3. Guard and per-frame fallback (Option A)

A drawing visit is reordered only when all of the following hold:
- the attachment optimization is active and `D9MT_DEFERRED` is off;
- the visit targets an eligible depth-stencil texture that holds a fresh backing (either renamed at first draw from a known full clear, or freshly cleared and not sampled by the open scene pass);
- the visit writes no bound colour attachment (`writeMask == 0`) and does not clear a colour attachment sampled by the open scene pass;
- the visit samples neither any attachment of the open scene pass nor its own target;
- no occlusion query is active or begun, and no transfer (`StretchRect`, `GetRenderTargetData`, `UpdateSurface`, copy, blit, resolve, partial clear, discard, graphics barrier), attachment restore, non-deferrable submit, early encoder, or switch to a third target interrupts the window.

On the first guard miss or pool exhaustion, d9mt ends the open scene pass (encoding any draws already recorded in the current visit first—which are disjoint from the scene pass by construction—then closing the scene pass), resumes normal D3D9 order **for the rest of that frame**, increments the per-reason `STATS` fallback counter (`shFb=...`), and logs once on pool exhaustion.

## Consequences

- **Attachment bandwidth saved:** eliminates up to ~1.1 GiB/frame of 4K scene attachment stores and reloads in multi-light indoor scenes. Outdoor scenes without drawing shadow visits allocate no pool backings and see no change.
- **Memory footprint:** each pooled 2048x2048 Depth32Float_Stencil8 backing costs ~20 MiB of private GPU memory, bounded by `D9MT_SHADOW_POOL_SIZE`. With 2–3 frames in flight on the GPU, a 9-light indoor 4K loop grew Metal allocations / process footprint by +225 / +384 MiB at `pool=12` (exhausting on alternating frames) and +436 / +624 MiB at `pool=24` (zero exhaustion). Because backings currently remain pooled on the persistent shadow-map texture until texture destruction, outdoor scenes visited after an indoor scene carry that allocation too. On 8 GB Macs this working-set increase must be weighed against unified memory pressure before enabling by default.
- **GPU execution order:** shadow passes execute before the merged lit pass rather than interleaved with it. Visible D3D9 ordering is preserved because every shadow read binds the backing current when recorded and the guard forbids any mid-window observation of the open scene pass.
- **Lighting-pass edge pixels:** moving render-pass boundaries in additive lighting passes can move single edge pixels on Apple TBDR hardware (same mechanism documented in #208); image comparisons evaluate lighting-pass edge deltas separately from exact non-lighting passes.
- **Zero AIR codegen impact:** all changes live in `driver/`; the bridge and AIR codegen ID are unchanged (ADR-0006).

## Alternatives considered

- **Renaming alone without pass reordering:** removes write-after-read hazards between lit segment *i* and shadow pass *i+1* but still ends, stores, and reloads the 4K scene pass on every light (0 MiB saved).
- **Whole-frame deferral (`D9MT_DEFERRED`) with a pass-reordering stage:** handles arbitrary pass graphs, but adds ~1 ms/frame CPU overhead and delays all submissions until frame end.
- **Copying the shadow map into a per-light texture after each shadow pass:** adds 16–20 MiB of copy traffic and an extra pass per light, saving roughly half as much bandwidth for comparable complexity.
- **Eager renaming at clear instead of lazy renaming at first draw:** clear-only shadow visits would consume pool backings unnecessarily, exhausting a 12-backing pool in scenes with many empty shadow visits.

## Evidence (Apple7 / M1 8 GB, macOS 26.7.3)

Single-binary A/B measurements toggling `D9MT_REORDER_SHADOW_VISITS=0` vs `1` on an 8 GB M1 (Apple7, macOS 26.7.3, `low` memory profile) under a single kept virtual display (0 ColorSync profile rewrites, 0 MiB system swap growth across all runs):

### 1. Multi-light indoor 4K loop (9 shadow-casting lights/frame)

| Metric | Off (`=0`) | On (`=1`, pool=12) | On (`=1`, pool=24) |
|---|---:|---:|---:|
| Render passes (`rp`) | 26.0 | 19.5 (13 / 26 alt.) | **15.0** (-42 %) |
| Attachment loads (`ld`) | 25.0 | 12.0 | **3.0** (-88 %) |
| Attachment stores (`st`) | 46.0 | 32.0 | **22.0** (-52 %) |
| `splitMiB` | 189.8 | 126.6 | **63.3** (-67 %) |
| Reordered visits / renames (`shReord` / `shRen`) | 0.0 / 0.0 | 5.5 / 5.5 | **9.0 / 9.0** |
| Fallback reasons (`shFb`, 1 s window) | 0 | 14 pool / 0 other | **0 / 0** |
| Metal allocs (`allocMiB`) / footprint | 1,380 / 2,461 MiB | 1,605 / 2,858 MiB | 1,816 / 3,085 MiB |
| System swap delta (`vm.swapusage`) | 0 MiB | 0 MiB | 0 MiB |
| ABBA uncapped GPU time (Metal HUD, `presentInterval=0`) | **34.897 ms** (34.907 / 34.887) | — | **36.041 ms** (36.048 / 36.034; +1.14 ms / +3.3 %) |
| ABBA uncapped wall time (`presentInterval=0`) | **34.978 ms** (34.986 / 34.969) | — | **36.166 ms** (36.173 / 36.158; +1.19 ms / +3.4 %) |
| ABBA CPU time / frame | 22.12 ms | 20.29 ms | **19.33 ms** (-2.78 ms / -12.6 %) |

- **Pool sizing vs in-flight frames:** With 9 renames/frame and 2–3 frames in flight on the GPU, a 12-backing pool exhausts on every alternating frame (`shFbPool` on odd frames, zero other fallback reasons), producing a 14.5 ms / 57.3 ms frame-pacing sawtooth (35.91 ms mean vs 34.85 ms off). Raising `D9MT_SHADOW_POOL_SIZE=24` eliminates pool exhaustion completely (`shReord=9.0`, `shFb=0`), at a cost of +436 MiB `allocMiB` (+624 MiB process footprint).
- **Apple7 (M1) GPU time:** Despite eliminating 11 render passes, 22 loads, and 24 stores per frame (and cutting CPU time by 2.78 ms/frame), pure Metal GPU time on Apple7 increased by +1.14 ms (+3.3 %). Likely contributors on Apple7's 8 MB SLC and TBDR tiler are 9 distinct 2048x2048 depth backings (~180 MiB) written upfront and sampled cold from DRAM instead of reusing one hot backing in SLC, and merging ~2,960 4K draws into a single TBDR render pass.
- **Image comparison (3840x2160, frames 1600 and 2000, `pool=24`):** `off` vs `off2` and `on` vs `on2` are both 100 % bit-exact. `off` vs `on` differs on 906 / 963 of 8,294,400 pixels (0.011 %; 537/549 and 555/570 connected components ≤ 2 px thick; 813/906 and 837/963 within Δ ≤ 2), matching the known #208 additive lighting-pass encoder-boundary edge-pixel signature with zero shadow or geometry corruption.

### 2. Outdoor 4K loop (no indoor shadow/lit alternations)

- `shReord=0.0`, `shRen=0.0`, `shFb=0`; render passes drop 8.0 → 6.0 (`splitSubmit` 2.0 → 0.0, `splitMiB` 95.3 → 63.3) from deferrable RT flushes.
- ABBA uncapped GPU time (`presentInterval=0`, `pool=24`): **40.662 ms** off (40.670 / 40.654) vs **40.570 ms** on (40.606 / 40.535; -0.09 ms / -0.2 %, neutral); CPU time 22.98 → 21.39 ms/frame (-1.59 ms / -6.9 %); 0 MiB swap growth.
- Footprint still increases (+525 MiB at `pool=24`, +276 MiB at `pool=12`) because backings allocated during earlier indoor/menu frames remain pooled on the persistent shadow-map texture until texture destruction.
- **Image comparison (3840x2160, frames 2381 and 3000):** `off` vs `on`, `off` vs `off2`, and `on` vs `on2` are all 100 % bit-exact (0 differing pixels).

### 3. Synthetic suite, lifetime/validation checks, and failing controls

- Four new hash-suite programs (`code_shadow_reorder`, `code_shadow_reorder_msaa`, `code_shadow_reorder_guards`, `code_shadow_reorder_pool`) plus `code_clear_visit` and `code_clear_visit_msaa` produce bit-exact hashes across `D9MT_REORDER_SHADOW_VISITS=0` and `1` on `default`, `lifetime` (`D9MT_LIFETIME_CHECK=1`, 0 violations), `early` (`D9MT_EARLY_COMMIT=always`), `debug` (Metal API Validation, 0 errors), and `profile`.
- Three failing controls verified on M1 with `D9MT_REORDER_SHADOW_VISITS=1`:
  1. **No rename** (`renameShadowTexture` returning early without switching backing): `code_shadow_reorder` fails (`fails=12`, hash changed).
  2. **Scene state not restored** (omitting scene argument-table restore in `restoreSavedScene`): `code_shadow_reorder` fails (`fails=34`, hash changed, cells and state indicators fail).
  3. **Guard ignores a miss** (disabling `drawSamplesTarget` check): `code_shadow_reorder_guards` fails (`fails=1`, mode 2 hash changed).

### Why `reorderShadowVisits` remains default-off in `swtor`

Because Apple7 (M1) GPU time regressed by +1.14 ms (+3.3 %) on the target indoor 4K loop at `pool=24`, `pool=12` suffers alternating-frame pool exhaustion, and steady-state memory footprint rises by +436–624 MiB (retained even after moving outdoors), `reorderShadowVisits` stays **default-off** (`false`) in the `swtor` app profile until Apple9 (M3-class) and Apple10 (M5-class) hardware measurements (and optional idle pool trimming / memory-profile gating) determine whether and where to enable it by default (ADR-0007).

## Open questions

- **Cross-generation coverage (ADR-0007):** Apple9 (M3-class) and Apple10 (M5-class) hardware validation of image equality, attachment counters, and GPU time with `D9MT_REORDER_SHADOW_VISITS=1 D9MT_SHADOW_POOL_SIZE=24` is needed before enabling by default on newer chips (whose larger SLC and higher tiler capacity may turn the Apple7 +3.3 % regression into a net win).
- **Pool sizing and idle trimming:** Sizing `D9MT_SHADOW_POOL_SIZE` by memory profile (e.g., off on `low` / 8 GB, 24 on `medium+`) and releasing unused pooled backings after N frames without renames would avoid carrying indoor pool allocations into outdoor zones.
- **Per-light vs per-frame fallback:** Option A falls back for the remainder of the frame on the first guard miss (such as an un-cleared multi-face shadow visit). If field traces show scenes mixing cleared and un-cleared shadow visits in the same frame, per-light fallback can be revisited as a follow-up using the `shFb` counters.
