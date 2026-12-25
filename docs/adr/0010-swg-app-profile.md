---
status: accepted
date: 2026-12-23
deciders: Jan Drlý
---

# SWGL gets its own `swg` app profile, and every tuning change targets a proven root cause

## Context

[ADR-0008](0008-tuned-for-swtor-behind-an-app-profile.md) introduced the app profile so that
SWTOR-specific tuning stays behind `swtor` while every other D3D9 game keeps `generic`, and left
open whether [SWGL on Mac](https://github.com/jdrly/swgl-on-mac) (`SwgClient_r.exe`) gets an app
profile of its own.

SWGL is one of the two games I ship d9mt for. It has its own workload, and what I
measured on SWTOR doesn't show what limits SWGL. Without a profile of its own, a change for SWGL
alone has nowhere to go: `generic` would carry it to every other game, and `swtor` holds choices
that are specific to SWTOR.

A second profile also makes a shortcut tempting: copy the switches that helped SWTOR, or toggle
them until a number moves. That hides the cause, and it leaves defaults nobody can explain or
safely change later. [ADR-0007](0007-correctness-and-representative-performance.md) and
[PERFORMANCE.md](../../PERFORMANCE.md) say what evidence a change needs. They don't say that the
change has to start from a cause.

## Decision

- **`swg` is a first-class app profile in d9mt, alongside `swtor` and `generic`.** SWGL work
  happens in this repository, not in a fork. `driver/mtl/mtl_app_profile.h` selects `swg` when the
  game's exe file name matches `swgclient_r.exe` in any case and in any folder whose path Windows'
  `MAX_PATH` holds. `D9MT_APP_PROFILE=generic|swtor|swg` overrides the exe match in any case.
  Start-up logs `d9mt: app profile swg (exe <file name>)`, and the performance overlay
  (`driver/mtl/mtl_overlay.h`) displays `SWG`.
- **Root cause first, no knob tweaking.** This binds every app profile and the generic path. Every
  performance, thermal or rendering change, and every profile default, targets a proven root cause
  in the workload or the driver, with a surgical fix and measured evidence under ADR-0007. I don't
  flip switches on speculation, and I don't copy `swtor` defaults onto `swg`. An A/B with a
  `D9MT_*` switch can help find or confirm a cause; a better number alone doesn't justify a default.
- **`swg` starts at the `generic` defaults** and turns on only surgical fixes, each proven on its
  own against real SWG workloads and telemetry. It never takes over `swtor` toggles wholesale, and
  no `swtor` field is a preselected candidate for it.
- **SWTOR-only switches stay SWTOR-only:** `sceneScale` has no effect under `swg`.
- **Every other D3D9 game keeps `generic`**, and a fix every game needs goes there, as in ADR-0008.
- **The hash suite guards `swg`** with the `appswg` variant (`D9MT_APP_PROFILE=swg`) in
  `scripts/run-hash-tests.sh` and `ci/gpu/run.sh`, which requires the
  `d9mt: app profile swg (D9MT_APP_PROFILE` log line on trees that define `AppProfileId::Swg`.

## Consequences

- Three app profiles to maintain. A new field in `appProfileFor` chooses its value for each of
  them, and a change to `swg` runs the `appswg` variant alongside `default`.
- SWGL players see no behaviour change from this record, because `swg` starts identical to
  `generic`. From here `swg` can change without affecting SWTOR or any other game.
- Tuning SWGL is slower to start: each fix needs its cause found and measured first, even where
  `swtor` already has a switch that looks related.
- The match is on the file name only, as in ADR-0008: a renamed `SwgClient_r.exe` runs `generic`,
  and any other program with that name gets `swg`. `D9MT_APP_PROFILE` covers both cases by hand.
- The AIR codegen id doesn't change (ADR-0006): the profile lives in `driver/`, not in the AIR
  compiler or the bridge.

## Alternatives considered

- **Fork d9mt for SWGL.** Rejected: both games need the same fixes on the generic path, and a fork
  would have to port each of them and drift from this repository.
- **Start `swg` from `swtor`'s defaults, or from a selection of them.** Rejected: those defaults
  answer costs measured on SWTOR. On SWGL they would be guesses, and a regression would have no
  cause to trace it to.
- **Map `SwgClient_r.exe` to the `swtor` app profile.** Rejected for the same reason, and because
  every later SWTOR change would reach SWGL untested.
- **Put SWGL's changes on `generic`.** Rejected: that changes every other D3D9 game without
  evidence from those games, which ADR-0008 rules out.
- **Pass `D9MT_*` variables from SWGL on Mac.** Rejected as in ADR-0008: each tuning becomes a
  switch the app has to maintain, it collides with a player's own overrides, and it can't change in
  the same commit as d9mt.

## Open questions

- What limits SWGL, and so which fix `swg` turns on first. This record turns on none.
  `inpassClear` is the first candidate, under validation (see the update of 2026-12-25).
- `appswg` on M1 to M4 hardware, and a session of `SwgClient_r.exe` itself under `swg`: neither has
  run yet.

## Implementation status as of 2026-12-23

Implemented in `driver/mtl/mtl_app_profile.h`, `driver/mtl/mtl_device_stub.cpp`,
`driver/mtl/mtl_overlay.h`, `scripts/run-hash-tests.sh` (`VARIANT=appswg`) and `ci/gpu/run.sh`.
`appProfileFor(AppProfileId::Swg)` returns the `generic` defaults, so no game behaves differently
yet. Tested natively in `test/native/app_profile_test.cpp` and `test/native/screen_test.cpp`.

The hash suite passed on an Apple M5 Max (macOS 27.2.1) at `d4bff56` against base `b119642`: under
`appswg`, 82 of 82 common programs were frame-identical to base `default` (`code_mtlock` excepted),
every program logged `d9mt: app profile swg (D9MT_APP_PROFILE`, and there were no validation,
invalid-usage or lifetime findings
([results](https://github.com/jdrly/d9mt/pull/294#issuecomment-8004102269)).

### Update as of 2026-12-25: `inpassClear` is a candidate for `swg`

`appProfileFor(AppProfileId::Swg)` now sets `inpassClear`. Every other field keeps its `generic`
value, and `D9MT_APP_PROFILE=generic` still runs SWGL without it. This is a candidate for
measurement, not an accepted default, and it doesn't merge until the evidence below is in and I
have approved it under this record.

The cost it targets is in the driver: with the field off, a part-surface depth/stencil clear of the
open pass's own depth-stencil ends that pass, runs in a pass of its own, and the next draw loads
every attachment again. With it on, an eligible clear is a draw inside the pass. Whether that cost
limits SWGL, and how many of its clears are eligible, isn't measured yet, so I claim no gain in
frame rate or GPU time.

`swg` is the first app profile with `inpassClear` on and `keepPassOverClearVisit` off, so `appswtor`
results don't cover it.

Required on a Mac before it merges:
- **Admission in game.** The `CAUSE` line of a `SwgClient_r.exe` session under `D9MT_PROFILE=1`:
  `inpassTexOpen` and `inpassTexPend` (and `inpassOpen`, `inpassPend`) against each `reject<Why>`.
  `inpassThenSampled` shows how many of those clears still end the pass, because a later draw
  samples the image.
- **Reloads and passes.** Total passes, splits and reloaded bytes per frame, with the field on and
  off in the same scene.
- **GPU time**, with the field on and off in matched conditions and `D9MT_PROFILE` off, plus the
  evidence ADR-0007 asks of a speed-only default, other GPU generations included.
- **Correctness.** The full hash suite under `appswg`, frame-identical to base, also with
  `MTL_DEBUG_LAYER=1` and without new validation messages.
- **Delivery and image.** Even frame delivery and a visual check of the game's shadows and depth
  effects.

If the evidence doesn't show the cause and a gain, the field goes back to its `generic` value.
