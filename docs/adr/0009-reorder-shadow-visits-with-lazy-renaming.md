---
status: proposed
date: 2026-12-07
deciders: Jan Drlý
---

# Reorder drawing shadow visits ahead of the open scene pass with lazy shadow-map renaming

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

Behind the `swtor` app profile field `reorderShadowVisits` (override `D9MT_REORDER_SHADOW_VISITS=0|1`, `generic` always off; configurable backing pool size `D9MT_SHADOW_POOL_SIZE`, default 12), d9mt combines lazy shadow-map backing renaming, drawing shadow visit recording over an open scene pass, and a fail-closed per-frame guard.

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
- **Memory footprint:** each pooled 2048x2048 Depth32Float_Stencil8 backing costs ~20 MiB of private GPU memory (~180–200 MiB peak for 9–10 lights, bounded by `D9MT_SHADOW_POOL_SIZE`). On 8 GB Macs this working-set increase must be measured against unified memory pressure and swap before enabling by default.
- **GPU execution order:** shadow passes execute before the merged lit pass rather than interleaved with it. Visible D3D9 ordering is preserved because every shadow read binds the backing current when recorded and the guard forbids any mid-window observation of the open scene pass.
- **Lighting-pass edge pixels:** moving render-pass boundaries in additive lighting passes can move single edge pixels on Apple TBDR hardware (same mechanism documented in #208); image comparisons evaluate lighting-pass edge deltas separately from exact non-lighting passes.
- **Zero AIR codegen impact:** all changes live in `driver/`; the bridge and AIR codegen ID are unchanged (ADR-0006).

## Alternatives considered

- **Renaming alone without pass reordering:** removes write-after-read hazards between lit segment *i* and shadow pass *i+1* but still ends, stores, and reloads the 4K scene pass on every light (0 MiB saved).
- **Whole-frame deferral (`D9MT_DEFERRED`) with a pass-reordering stage:** handles arbitrary pass graphs, but adds ~1 ms/frame CPU overhead and delays all submissions until frame end.
- **Copying the shadow map into a per-light texture after each shadow pass:** adds 16–20 MiB of copy traffic and an extra pass per light, saving roughly half as much bandwidth for comparable complexity.
- **Eager renaming at clear instead of lazy renaming at first draw:** clear-only shadow visits would consume pool backings unnecessarily, exhausting a 12-backing pool in scenes with many empty shadow visits.

## Open questions

- **8 GB Mac default:** whether `swtor` sets `reorderShadowVisits = true` by default or caps `D9MT_SHADOW_POOL_SIZE` by memory profile depends on the 8 GB M1 memory/swap and 4K A/B evidence collected in this change.
- **Cross-generation coverage (ADR-0007):** Apple9 (M3-class) and Apple10 (M5-class) hardware validation of image equality, attachment counters, and frame time remains required before a release enables this by default across all chips.
- **Per-light vs per-frame fallback:** Option A falls back for the remainder of the frame on the first guard miss (such as an un-cleared multi-face shadow visit). If field traces show scenes mixing cleared and un-cleared shadow visits in the same frame, per-light fallback can be revisited as a follow-up using the `shFb` counters.
