# d9mt agent guidance

Work one prepared issue at a time, within its scope and acceptance criteria, and take the next
one only after this one meets the Definition of Done in [`CONTRIBUTING.md`](CONTRIBUTING.md).

Scope and design are in [`CONTEXT.md`](CONTEXT.md), [`docs/adr/index.md`](docs/adr/index.md), the
[README](README.md) and the design documents in [`docs/`](docs/); `docs/dev-notes/` is historical,
not a specification. Accepted ADRs are binding; where the docs are silent, use your judgement
and say in the pull request what you chose.

- Correctness on every supported Mac comes first (ADR-0007). Follow
  [PERFORMANCE.md](PERFORMANCE.md) for evidence by change type and the explicit transition
  while representative calibration is pending. Timing claims name chip, OS and conditions;
  M5 routing checks do not validate M1-M4 hardware.
- SWTOR and SWGL each have their own app profile, `swtor` (ADR-0008) and `swg` (ADR-0010), in
  `driver/mtl/mtl_app_profile.h`: a change for one of them alone goes behind its profile. Every
  other game keeps `generic`, which the hash suite guards, and a fix every game needs stays there.
- Root cause first, no knob tweaking (ADR-0010): every performance, thermal or rendering change
  and every profile default targets a proven root cause in the workload or the driver, with a
  surgical fix and measured evidence. Never flip switches on speculation or copy `swtor` defaults
  onto `swg`.
- Metal 4 doesn't retain resources: anything a command buffer uses lives until its serial retires
  (ADR-0001).
- Don't touch the AIR codegen (`air/`, `airlib/`, dxbc-spirv, LLVM, `bridge/unix/air_cache.c`,
  `bridge/unix/cache.c`) unless the issue needs it: it changes the AIR codegen id and costs every
  player a shader recompile, unless a lineage with byte-identity evidence carries it (ADR-0006).
  The driver and the bridge still ship from one commit.
- Use `scripts/verify.sh --scope auto|<area>...|full` while iterating so verification matches the
  touched areas (builds and native tests automatically share `D9MT_CACHE_DIR` with `ccache` and the
  bare `dxbc-spirv` mirror; disable with `D9MT_NO_CCACHE=1` or `CCACHE_DISABLE`). Keep review
  follow-ups lean: fix real findings directly without adding unjustified regression tests, and do
  not re-run multi-round benchmarks on trivial non-perf deltas.
- Run benchmarks only in a quiet window the maintainer has granted, never while a game runs, and
  never open a test window on the maintainer's screen.
- Work on a branch and open a pull request into `main`. Never push to `main`, and never create
  issues, labels or releases without the maintainer's approval: this repository is public.

## Agent skills

### Issue tracker

GitHub issues in `jdrly/d9mt`. See [`docs/agents/issue-tracker.md`](docs/agents/issue-tracker.md).

### Triage labels

Vocabulary: `needs-triage`, `needs-info`, `ready-for-agent`, `ready-for-human`, `wontfix`, plus
type and `area:` labels. See [`docs/agents/triage-labels.md`](docs/agents/triage-labels.md).

### Domain docs

Single context: root `CONTEXT.md` plus `docs/adr/`. See [`docs/agents/domain.md`](docs/agents/domain.md).
