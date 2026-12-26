---
status: accepted
date: 2026-12-27
deciders: Jan Drlý
---

# d9mt runs on Metal 4 only, and unused DXMT code may be deleted

## Context

The Metal backend was written for Metal 4 from the start, but the decision was only recorded in
`docs/dev-notes/SOURCE_OF_TRUTH.md` §2, which is historical, and in the README's *Status*. No ADR
said whether a Metal 3 path could still come.

The same note (§3) set the rule for the bridge, which `bridge/UPSTREAM` repeated: our copy of DXMT's
`winemetal` takes additive patches only, so upstream fixes stay easy to cherry-pick. DXMT's bridge
serves a Direct3D 10 and 11 driver on Metal 3 command queues. d9mt never makes a Metal 3 command
buffer. So the rule keeps code that nothing in d9mt can reach:
- the Metal 3 queue, command buffer and encoder calls;
- the Metal 3 MetalFX scalers;
- DXMT's `airconv` entry points, which end in stubs;
- the apitrace recorder;
- `bridge/Metal.hpp`.

An audit of the repository counted about 9,900 such lines. Every reader, every search and every
review pays for them.

## Decision

- **d9mt is 100% Metal 4 and stays so until I retire it.** There is no Metal 3 backend, no Metal 3
  fallback and no mix of Metal 3 and Metal 4 queues. macOS 26 stays the oldest supported system.
- **The additive-only rule no longer applies to DXMT code that d9mt doesn't use.** Such code may be
  deleted, even where it is still verbatim DXMT. Proof that nothing calls it comes with the
  deletion.
- **Dispatch slot numbers never change.** A deleted call's slot stays in both dispatch tables and
  points at one shared stub that fails, and no new call takes the number.
- **The driver and the bridge still ship from one commit**, so both sides of a call go together.
- **Only the Metal 4 code is maintained.** I take a fix from DXMT when it touches code d9mt runs,
  and port it by hand where a cherry-pick no longer applies.
- **The AIR codegen files are a separate matter.** A deletion that would change the AIR codegen id
  still follows [ADR-0006](0006-air-cache-keyed-on-codegen.md).

## Consequences

- Macs that can't run macOS 26 never get d9mt.
- A Metal 4 bug in macOS has no fallback: it needs a workaround in the Metal 4 path or a fix from
  Apple.
- GitHub's hosted runners have no Metal 4 device, so nothing that draws can run in CI there. That
  evidence keeps coming from a real Mac.
- Once unused code goes, a diff against DXMT no longer reads as a patch series, and taking an
  upstream fix costs more work.
- DXMT's own games don't work on an engine that carries this bridge. They already didn't, because
  its `airconv` calls are stubs.
- The bridge gets smaller to read, build and review. Players see no change.

## Alternatives considered

- **Metal 3 and Metal 4 queues side by side**, for example to use a Metal 3 only API. Rejected: every
  resource would need its lifetime, residency and ordering tracked across two kinds of queue, and
  [ADR-0001](0001-gpu-objects-live-until-retired.md) rests on one submission order.
- **A Metal 3 backend for older macOS versions.** Rejected: it would double the backend and its
  testing, and both apps that ship d9mt would have to support systems I don't test on.
- **Keep the additive-only rule.** Rejected: it makes cherry-picks easier for code d9mt never runs,
  and thousands of unreachable lines are the price.

## Implementation status as of 2026-12-27

The backend is Metal 4 only (`driver/backend/`). The unused DXMT code is still in `bridge/`: this
record allows its removal and removes nothing itself.
