---
status: proposed
date: 2026-12-17
deciders: Jan Drlý
---

# Add a dedicated `swg` app profile for `SwgClient_r.exe`

## Context

[ADR-0008](0008-tuned-for-swtor-behind-an-app-profile.md) introduced the app profile mechanism so
SWTOR-specific tuning stays behind `swtor` while every other D3D9 game keeps the `generic` path,
and left open whether [SWGL on Mac](https://github.com/jdrly/swgl-on-mac) (`SwgClient_r.exe`)
gets an app profile of its own once tuning applies to it.

Since ADR-0008 landed, several pass-management and upload optimizations have proved reliable on
the `swtor` profile without relying on SWTOR-specific frame structure: direct static-buffer
mapping across all memory profiles (`staticBuffersDirect`), drawing part-surface depth/stencil
clears inside the open pass (`inpassClear`), keeping an open pass alive across clear-only visits
(`keepPassOverClearVisit`), strong-hint flush capping (`flushCap`), dropping unused depth-stencil
attachments (`dropUnusedDepthAttachment`), and 16-byte constant/spec upload packing
(`constUploadAlign16`). Meanwhile, other `swtor` fields remain specific to SWTOR or unverified for
SWGL: `discardDepthAtPresent` (depends on a verified per-frame full clear of the implicit
depth-stencil), `sceneScale` (opt-in SWTOR scene scaling before native UI draws), `psPrefetch`
disabled (unmeasured on SWGL), and the SWTOR-only switches `presentFoldResolve` and `lowSpin`.

## Decision

- **Add `AppProfileId::Swg` (`swg`) alongside `generic` and `swtor`.** `driver/mtl/mtl_app_profile.h`
  selects `swg` when the game's exe file name matches `swgclient_r.exe` in any case and in any
  folder whose path Windows' `MAX_PATH` holds. `D9MT_APP_PROFILE=generic|swtor|swg` overrides the
  exe match in any case. Start-up logs `d9mt: app profile swg (exe <file name>)`, and the
  performance overlay (`driver/mtl/mtl_overlay.h`) displays `SWG`.
- **Enable only the six proven pass and upload optimizations on `swg`:**
  `staticBuffersDirect`, `inpassClear`, `keepPassOverClearVisit`, `flushCap`,
  `dropUnusedDepthAttachment` and `constUploadAlign16`.
- **Keep SWTOR-specific and unproven fields off (at their `generic` defaults) on `swg`:**
  `sceneScale = false`, `discardDepthAtPresent = false`, `psPrefetch = true`,
  `psIrPrefetch = true`, `reorderShadowVisits = false`, `lowSpin = false`,
  `presentFoldResolve = false`, and all experimental switches off (`false` / `0`). SWTOR-only
  switch helpers (`applyPresentFoldResolve`, `applyLowSpin`) continue to ignore overrides outside
  `AppProfileId::Swtor`.
- **Keep every other D3D9 game on `generic`**, preserving ADR-0008's conservative baseline and the
  default hash-suite contract.
- **Guard `swg` in the hash suite** via the `appswg` variant (`D9MT_APP_PROFILE=swg`) in
  `scripts/run-hash-tests.sh` and `ci/gpu/run.sh`, requiring the
  `d9mt: app profile swg (D9MT_APP_PROFILE` log line on trees that define `AppProfileId::Swg`.

## Consequences

- **Three profile paths to keep correct:** `generic`, `swtor` and `swg`. Every field default in
  `appProfileFor` must be chosen deliberately for all three profiles, and hash-suite verification
  for SWGL tuning uses the `appswg` variant alongside `default`.
- **Isolated evolution for SWGL:** future SWGL-specific tuning can live behind `swg` without
  affecting `generic` or `swtor`, and SWTOR-specific experiments cannot silently reach SWGL.
- **Same filename-only matching limits as ADR-0008:** a renamed `SwgClient_r.exe` falls back to
  `generic`, and any other executable named `SwgClient_r.exe` gets `swg`. `D9MT_APP_PROFILE`
  overrides both cases explicitly.
- **Zero AIR codegen impact:** all changes live in `driver/`, `test/native/`, `scripts/`, `ci/`
  and `docs/`; the bridge and AIR codegen id are unchanged (ADR-0006).

## Alternatives considered

- **Promote the six optimizations to `generic` for every D3D9 game.** Rejected: changing `generic`
  affects arbitrary D3D9 games without broad cross-game testing and breaks ADR-0008's conservative
  baseline for untested titles.
- **Map `SwgClient_r.exe` to the `swtor` app profile.** Rejected: `swtor` enables SWTOR-specific
  behaviour (`discardDepthAtPresent`, `sceneScale`, `psPrefetch = false`, and SWTOR-gated
  switches) that is either specific to SWTOR or unmeasured on SWGL.
- **Pass six individual `D9MT_*` environment variables from SWGL on Mac's launcher.** Rejected for
  the same reasons as ADR-0008: every tuning becomes a launcher-maintained switch that collides
  with user overrides and cannot evolve atomically with `d9mt`.

## Open questions

- **Representative SWGL hardware validation (ADR-0007):** Mac GPU hash-suite runs (`appswg`) and
  in-game SWGL measurements across Apple Silicon generations are pending; `psPrefetch`,
  `discardDepthAtPresent` and any future SWGL-specific fields stay at their `generic` defaults
  until measured on SWGL.

## Implementation status as of 2026-12-17

Implemented in `driver/mtl/mtl_app_profile.h`, `driver/mtl/mtl_device_stub.cpp`,
`driver/mtl/mtl_overlay.h`, `scripts/run-hash-tests.sh` (`VARIANT=appswg`) and `ci/gpu/run.sh`.
Unit-tested natively in `test/native/app_profile_test.cpp` and `test/native/screen_test.cpp`.
Mac GPU hash-suite (`appswg`) verification is pending.
