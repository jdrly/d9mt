# Architecture Decision Records

An ADR records a decision or a proposed direction. **Its existence does not prove that the
behaviour is implemented.** When the code and an ADR differ, the code and its checks describe
what runs; the ADR stays the target and the difference is recorded as a gap.

## Statuses

| Status | Meaning |
|---|---|
| `proposed` | Awaiting discussion; **not an implementation specification**. |
| `accepted` | The valid target contract. |
| `superseded by ADR-NNNN` | Historical context; follow its successor. |
| `deprecated` | Don't use this approach in new work. |

## When to write an ADR

Only when there were real alternatives with consequences that matter. Ask: “Will someone want
to know a year from now why this wasn't done differently?” Tool choices and style rules belong in
`CONTRIBUTING.md`, not in an ADR.

## Format

`NNNN-english-slug.md`, in English, started from [0000-template.md](0000-template.md). Never reuse
a number; keep superseded records and change their status. Write only what a source shows, and
put what isn't decided under *Open questions*.

## Records

This table is the status source of truth. Update both it and the ADR's frontmatter.

| # | Decision | Status |
|---|---|---|
| [0001](0001-gpu-objects-live-until-retired.md) | Metal objects live until the GPU has retired the last command buffer that uses them | `accepted` |
| [0002](0002-nothing-measurably-slower.md) | Nothing merges that is measurably slower | `superseded by ADR-0005` |
| [0003](0003-pipeline-state-cache-in-d3d9.md) | A pipeline state cache in `d3d9.dll`, with a journal for the newest records | `accepted` |
| [0004](0004-batch-bridge-changes.md) | Changes to `winemetal.so` are batched, because its LC_UUID keys every player's AIR cache | `superseded by ADR-0006` |
| [0005](0005-correctness-first-speed-proven.md) | Correctness on every supported Mac comes first, and a speed-only change proves itself or waits behind a switch | `superseded by ADR-0007` |
| [0006](0006-air-cache-keyed-on-codegen.md) | The AIR cache is keyed on the AIR codegen, not on `winemetal.so`, and keeps 0.1.5.1's metallibs | `accepted` |
| [0007](0007-correctness-and-representative-performance.md) | Correctness fixes merge on correctness evidence with a representative performance guard | `accepted` |
| [0008](0008-tuned-for-swtor-behind-an-app-profile.md) | Game-specific tuning goes behind an app profile, and every other game keeps the generic path | `accepted` |
| [0009](0009-reorder-shadow-visits-with-lazy-renaming.md) | Reorder drawing shadow visits ahead of the open scene pass with lazy shadow-map renaming | `deprecated` |
| [0010](0010-swg-app-profile.md) | SWGL gets its own `swg` app profile, and every tuning change targets a proven root cause | `accepted` |
| [0011](0011-metal-4-only.md) | d9mt runs on Metal 4 only, and unused DXMT code may be deleted | `accepted` |

## Candidates

Recorded elsewhere and worth an ADR once someone needs the reasoning: d9mt's own AIR compiler
instead of MSL at runtime (README). Its rationale is only partly written down (`docs/dev-notes/`,
historical).
