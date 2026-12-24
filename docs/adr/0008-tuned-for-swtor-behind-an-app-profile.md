---
status: accepted
date: 2026-11-26
deciders: Jan Drlý
---

# Game-specific tuning goes behind an app profile, and every other game keeps the generic path

## Context

d9mt has two main users. [SWTOR on Mac](https://github.com/jdrly/swtor-on-mac) ships it for
SWTOR, and [SWGL on Mac](https://github.com/jdrly/swgl-on-mac) ships it for Star Wars Galaxies
Legends, a 32-bit game. Any other D3D9 game can load it too. Most of my work on d9mt is for
SWTOR: its frame times, its hitches and its rendering are what I measure and what players report.

Until now every change applied to every game. A change tuned on SWTOR captures either waited
until I could show it didn't hurt SWGL, or it reached SWGL untested. Neither is good: SWTOR
tuning stalls, or SWGL players carry a cost nobody measured for them.

DXVK has the same problem across thousands of games and answers it with app profiles: a table
of exe names with the options each game gets (`driver/util/config/config.cpp`). d9mt's front-end
comes from DXVK, and its bridge from DXMT (`driver/UPSTREAM`, `bridge/UPSTREAM`). Both upstreams
target other GPUs and other games than SWTOR on Apple's GPUs.

## Decision

- **I tune d9mt for SWTOR.** A change meant for SWTOR alone goes behind the `swtor` app profile.
  d9mt selects it when the game's exe is named `swtor.exe`, in any case and in any folder whose
  path Windows' `MAX_PATH` holds;
  `D9MT_APP_PROFILE=generic|swtor|swg` overrides that for tests and A/Bs
  ([configuration](../configuration.md#environment-variables)). The app profile is a struct the
  code reads (`driver/mtl/mtl_app_profile.h`). A SWTOR-only change adds its field there, with the
  generic value as the default.
- **SWGL has an app profile of its own, `swg`**, since
  [ADR-0010](0010-swg-app-profile.md) (2026-12-23). Until then it ran `generic`.
- **Every other game runs the `generic` app profile.** It changes only under the existing rules.
  The hash suite guards it: its programs are neither `swtor.exe` nor `swgclient_r.exe`, so they run
  generic, and a change for one game leaves them frame-equal to base. The suite's `appswtor` and
  `appswg` variants run the same programs under the `swtor` and `swg` app profiles.
- **I judge a SWTOR-only change on SWTOR captures under ADR-0007**: its correctness evidence, the
  representative guard on SWTOR workloads, and a UAT in SWTOR. A synthetic program alone doesn't
  show what such a change does.
- **A fix that every game needs goes on the generic path**, not behind an app profile. The
  `swtor` app profile holds choices that are right for SWTOR and unproven or wrong elsewhere, so
  none of them is a default for `swg` without evidence of its own.
- **I read upstream and don't follow it.** I read DXVK, DXMT and dxbc-spirv and port what helps
  SWTOR or every game (`port/` branches, CONTRIBUTING). d9mt doesn't track their releases, and an
  upstream default isn't a reason to change d9mt's without d9mt's own evidence.

## Consequences

- A path per app profile to keep correct: `generic`, `swtor` and, since ADR-0010, `swg`. A field
  turned on for one game is a branch that only that game takes in practice, and the hash suite's
  programs don't draw what the games draw. The `appswtor` and `appswg` variants show that the
  override reached d9mt (the runner requires its log line) and compare the programs' frames with
  base; they can't show what a change does in the game. A session of that game can.
- A SWTOR-only change that would also help SWGL doesn't reach SWGL players until it is proven on
  SWGL and turned on in `swg`, or moved to the generic path, with the evidence that needs.
- The captures that judge SWTOR-only changes contain game data and stay private (ADR-0007).
  Outside contributors can't run that check. I run it.
- The match is on the file name only. A renamed `swtor.exe` runs generic, and any program named
  `swtor.exe` gets SWTOR's tuning. `D9MT_APP_PROFILE` covers both cases by hand.
- d9mt drifts from DXVK and DXMT. Each port gets harder the further the code has moved.

## Alternatives considered

- **Tune the one path for every game.** Rejected: SWGL and other games would carry choices
  measured only on SWTOR, and a SWTOR change would wait for evidence from games I don't measure.
- **A `dxvk.conf` option per tuning, set by SWTOR on Mac.** Rejected: each tuning becomes a
  player-visible option to document and keep, the app has to ship and maintain the config, and
  a player's own `dxvk.conf` can drop it by accident.
- **DXVK's built-in table in `config.cpp`.** Rejected for now: it sets string options that the
  code reads through the config, so every tuning would still need an option of its own, as
  above. A field of the app profile can later read an option where one makes sense.
- **Match the exe by hash or version.** Rejected: every game patch would drop SWTOR's tuning until
  d9mt learned the new hash.

## Open questions

- Which tuning goes behind the `swtor` app profile first. This record adds none: today both app
  profiles hold the same values, so no game behaves differently.
- Whether SWGL gets an app profile of its own: answered by [ADR-0010](0010-swg-app-profile.md),
  it does.

## Implementation status as of 2026-12-03

`driver/mtl/mtl_app_profile.h` (the struct, the exe match, the override), read once by
`MtlInstance` at Direct3DCreate9 (`driver/mtl/mtl_device_stub.cpp`), which logs
`d9mt: app profile <name> (exe <file name>)`. Tested by `test/native/app_profile_test.cpp` and the
hash suite's `appswtor` variant (`scripts/run-hash-tests.sh`). The fields:
- `staticBuffersDirect`: static buffers mapped directly on every memory profile; its override
  `D9MT_STATIC_BUFFERS_DIRECT`, the `swtor-unlimited` variant;
- `inpassClear` (#129): a part-surface depth/stencil clear of the open pass's own depth-stencil
  is drawn inside that pass; its override `D9MT_INPASS_CLEAR`. The device carries the app profile
  (`MtlDevice::appProfile`) for the backend;
- `keepPassOverClearVisit`: an open pass stays open across a visit to other targets that only
  clears them; its override `D9MT_KEEP_PASS_OVER_CLEAR_VISIT`;
- `psPrefetch` and `psIrPrefetch` (C5): a pixel shader's function, and with both off its Phase A
  too, are made when a draw or the state cache's prewarm first asks for them instead of at the
  shader's creation. Their overrides are `D9MT_PS_PREFETCH`, which predates the app profile and
  keeps reading a non-empty value other than `0` as on (empty, or 260 characters or more, is
  unset), and `D9MT_PS_IR_PREFETCH`. Unlike the fields before them, their generic value is on;
  `swtor` turns off `psPrefetch` only, and `psIrPrefetch` stays for A/Bs;
- `flushCap` (#143): weak flush hints no longer submit a command buffer mid-frame. Its override
  `D9MT_FLUSH_CAP` predates the app profile and keeps reading a non-empty value other than `1` as
  off. The device's `D3D9Options` reads the field;
- `frameFlushPacing`: at most one `SetRenderTarget(0)` hint submits per Present, and `EndScene`'s
  doesn't (`FlushPacer`, `driver/d3d9/d3d9_flush_pacing.h`; `docs/g1-early-commit.md` §7). No
  override: `D9MT_APP_PROFILE` compares it;
- `discardDepthAtPresent` (C7): the implicit depth-stencil is discarded at EndScene and Present while
  every frame starts with a full clear of it (`DsDiscardGuard`, `driver/d3d9/d3d9_ds_discard.h`); its override
  `D9MT_DISCARD_DEPTH_AT_PRESENT`. With an MSAA surface and `frameFlushPacing`, Present is the only
  discard point, since the game resolves the surface after `EndScene`;
- `dropUnusedDepthAttachment` (C8): a pass none of whose draws uses depth or stencil leaves its
  depth-stencil out (createPassEncoder, decided at the pass's end); its override
  `D9MT_DROP_UNUSED_DEPTH_ATTACHMENT`;
- `foldDepthResolve`: an MSAA depth-stencil resolve of the open pass's depth-stencil becomes that
  pass's store action (`attachDepthResolve`), so the colour resolve that follows still folds too and
  no sample is loaded again. Metal wants the same store action on depth and stencil when both
  resolve, so the pass stores both when either must be stored. On GPUs that resolve through a resolve image, the copy out of it waits
  for the pass's end. Any other command ends the pass first. No override;
- `constUploadAlign16` (C10): shader constant and spec data uploads are packed at 16 bytes in their
  rings instead of 256 (`D3D9ConstantBuffer::DetermineAlignment`); its override
  `D9MT_CONST_UPLOAD_ALIGN16`;
- `reorderShadowVisits` (C11, [ADR-0009](0009-reorder-shadow-visits-with-lazy-renaming.md), default
  off pending Apple9/Apple10 hardware evidence): drawing shadow visits are reordered ahead of the
  open scene pass with lazy shadow-map backing renaming at first draw; its override
  `D9MT_REORDER_SHADOW_VISITS` (backing pool cap `D9MT_SHADOW_POOL_SIZE`).

### Update as of 2026-12-23

[ADR-0010](0010-swg-app-profile.md) (`accepted`) adds the `swg` app profile (`AppProfileId::Swg`,
matched by `swgclient_r.exe` or `D9MT_APP_PROFILE=swg`, hash suite variant `appswg`). Every field
starts at its `generic` default, so SWGL behaves as before until a fix proven on SWGL turns one on.
Every other game stays on `generic`.
