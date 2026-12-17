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

Several pass-management and upload optimizations are currently enabled on `swtor`
([ADR-0008](0008-tuned-for-swtor-behind-an-app-profile.md), #129, #143, C2, C8, C10):
`staticBuffersDirect`, `inpassClear`, `keepPassOverClearVisit`, `flushCap`,
`dropUnusedDepthAttachment` and `constUploadAlign16`. SWGL evidence for those fields is pending
(see Open questions). Other `swtor` fields remain SWTOR-specific or unverified for SWGL:
`discardDepthAtPresent`, `sceneScale`, `psPrefetch = false`, and the SWTOR-only switches
`presentFoldResolve` and `lowSpin`.

Under [ADR-0007](0007-correctness-and-representative-performance.md) and
[PERFORMANCE.md](../../PERFORMANCE.md), speed-only defaults stay off until representative and
in-game evidence is collected. Just as ADR-0008 initially landed `swtor` with the same defaults as
`generic`, adding the `swg` profile plumbing with `generic` defaults first gives SWGL its own
profile identity, override and hash-suite variant without changing default behaviour before
verification.

## Decision

- **Add `AppProfileId::Swg` (`swg`) alongside `generic` and `swtor`.** `driver/mtl/mtl_app_profile.h`
  selects `swg` when the game's exe file name matches `swgclient_r.exe` in any case and in any
  folder whose path Windows' `MAX_PATH` holds. `D9MT_APP_PROFILE=generic|swtor|swg` overrides the
  exe match in any case. Start-up logs `d9mt: app profile swg (exe <file name>)`, and the
  performance overlay (`driver/mtl/mtl_overlay.h`) displays `SWG`.
- **Keep every field of `swg` at its `generic` default initially.** Today `swg` and `generic`
  produce identical runtime behaviour; no speed-only optimization turns on by default for
  `SwgClient_r.exe` until this ADR is accepted with SWGL verification evidence under ADR-0007.
- **Record the six candidate fields for follow-up evaluation on `swg`:**
  `staticBuffersDirect`, `inpassClear`, `keepPassOverClearVisit`, `flushCap`,
  `dropUnusedDepthAttachment` and `constUploadAlign16`. Each already has an individual `D9MT_*`
  override for A/B testing against `generic` before changing any default.
- **Keep SWTOR-specific fields and switches SWTOR-only:** `sceneScale`, `discardDepthAtPresent`,
  `psPrefetch = false`, `reorderShadowVisits`, `presentFoldResolve` (`applyPresentFoldResolve`),
  `lowSpin` (`applyLowSpin`), and all experimental switches stay off (or at `generic` defaults)
  under `swg`.
- **Keep every other D3D9 game on `generic`**, preserving ADR-0008's conservative baseline and the
  default hash-suite contract.
- **Guard `swg` in the hash suite** via the `appswg` variant (`D9MT_APP_PROFILE=swg`) in
  `scripts/run-hash-tests.sh` and `ci/gpu/run.sh`, requiring the
  `d9mt: app profile swg (D9MT_APP_PROFILE` log line on trees that define `AppProfileId::Swg`.

## Consequences

- **Three profile paths to maintain:** `generic`, `swtor` and `swg`. Future field additions in
  `appProfileFor` must choose defaults explicitly across all three profiles, and `swg` tuning runs
  through the `appswg` hash-suite variant alongside `default`.
- **Zero unmeasured risk today:** because `swg` starts identical to `generic`, SWGL players see no
  unverified behaviour change while `appswg` and SWGL sessions are measured.
- **Isolated evolution for SWGL:** once ADR-0010 is accepted and per-field evidence is in,
  SWGL-specific defaults can evolve behind `swg` without affecting `generic` or `swtor`.
- **Same filename-only matching limits as ADR-0008:** a renamed `SwgClient_r.exe` falls back to
  `generic`, and any other executable named `SwgClient_r.exe` gets `swg`. `D9MT_APP_PROFILE`
  overrides both cases explicitly.
- **Zero AIR codegen impact:** all changes live in `driver/`, `test/native/`, `scripts/`, `ci/`
  and `docs/`; the bridge and AIR codegen id are unchanged (ADR-0006).

## Alternatives considered

- **Enable the six candidate optimizations on `swg` immediately.** Rejected for this initial
  change: [PERFORMANCE.md](../../PERFORMANCE.md) requires representative and game evidence before
  enabling speed-only defaults, and Mac `appswg` / SWGL measurements have not been run yet.
- **Promote optimizations to `generic` for every D3D9 game.** Rejected: changing `generic`
  affects arbitrary D3D9 games without broad cross-game testing and weakens ADR-0008's conservative
  baseline for untested titles.
- **Map `SwgClient_r.exe` to the `swtor` app profile.** Rejected: `swtor` enables SWTOR-specific
  behaviour (`discardDepthAtPresent`, `sceneScale`, `psPrefetch = false`, and SWTOR-gated
  switches) that is specific to SWTOR or unmeasured on SWGL.
- **Pass individual `D9MT_*` environment variables from SWGL on Mac's launcher.** Rejected for
  the same reasons as ADR-0008: every tuning becomes a launcher-maintained switch that collides
  with user overrides and cannot evolve atomically with `d9mt`.

## Open questions

- **SWGL hardware validation and ADR acceptance (ADR-0007):** Mac GPU hash-suite runs (`appswg`)
  and in-game SWGL A/B measurements across Apple Silicon generations are pending before accepting
  this ADR and enabling any of the six candidate fields (`staticBuffersDirect`, `inpassClear`,
  `keepPassOverClearVisit`, `flushCap`, `dropUnusedDepthAttachment`, `constUploadAlign16`) on
  `swg`.

## Implementation status as of 2026-12-17

Implemented in `driver/mtl/mtl_app_profile.h`, `driver/mtl/mtl_device_stub.cpp`,
`driver/mtl/mtl_overlay.h`, `scripts/run-hash-tests.sh` (`VARIANT=appswg`) and `ci/gpu/run.sh`.
`appProfileFor(AppProfileId::Swg)` currently returns the `generic` defaults, so no game behaves
differently yet. Unit-tested natively in `test/native/app_profile_test.cpp` and
`test/native/screen_test.cpp`. Mac GPU hash-suite (`appswg`) verification is pending.
