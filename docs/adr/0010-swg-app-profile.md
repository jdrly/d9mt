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
  `inpassClear` is the first field it turned on (see the update of 2026-12-25). What else limits
  SWGL is open.
- `appswg` and SWGL on M1 to M4 hardware: not run yet.
- What `inpassClear` changes in SWGL's GPU time: not measured yet.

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

### Update as of 2026-12-25: `inpassClear` is on for `swg`

`appProfileFor(AppProfileId::Swg)` sets `inpassClear`, the first field where `swg` differs from
`generic`. Every other field keeps its `generic` value, and `D9MT_APP_PROFILE=generic` runs SWGL
without it. I approved it under this record on the evidence below.

**Root cause.** With the field off, a part-surface depth/stencil clear of the open pass's own
depth-stencil ends that pass, runs in a pass of its own, and the next draw loads every attachment
again. With it on, an eligible clear is a draw inside the pass. SWGL makes about four such clears a
frame, and all of them are eligible.

**Evidence**, on an Apple M5 Max (macOS 27.2.1, Metal 4.1), with a build that combined this change
with pull requests #320 and #323:
- **In game.** An open-planet session of `SwgClient_r.exe` with `D9MT_PROFILE=1` (175 s, 9,945
  frames) drew 40,304 of 40,304 clipped depth clears inside their pass (`inpassTexOpen` 31,101,
  `inpassTexPend` 9,203). None was rejected, and no later draw sampled a cleared image in the same
  pass (`inpassThenSampled` 0). The reloads from pass splits caused by these clears (`clrRectDs`)
  fell from 85.22 MiB to 0.00 MiB per frame.
- **Correctness.** Ten hash suite programs rendered bit-identical frames under `default`, `appswg`
  and `MTL_DEBUG_LAYER=1`, without validation, invalid-usage, lifetime or lost-GPU findings:
  `code_inpass_clear`, `code_inpass_clear_atlas`, `code_inpass_clear_msaa`, `code_clear_split`,
  `code_clear_visit`, `code_readback`, `code_staging_window`, `code_throttle_flush`,
  `code_vb_relock` and `code_statecache`. `appswg` covers `inpassClear` on with
  `keepPassOverClearVisit` off, which `appswtor` doesn't.

**Not measured.** GPU time with the field on and off, and every GPU generation before the M5. So
the evidence ADR-0007 asks of a speed-only default is incomplete: this shows fewer reloads, not a
gain in GPU time or frame rate, and it says nothing about M1 to M4. The rest of the hash suite
wasn't run for this change.
