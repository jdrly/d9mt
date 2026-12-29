#!/usr/bin/env bash
# run-test-scripts.sh: runs the test scripts (scripts/test-*.sh, test-*.py) of one CI lane,
# several at a time, and prints each one's output as a block in the order of the table below.
# Every run first compares the table with the tree: a test script in no lane, in two lanes or
# gone from the tree fails the run.
#
#   scripts/run-test-scripts.sh portable|build-jobs|macos
#
# D9MT_JOBS: how many run at once (default: the host's CPU count). test-residency.sh reads it too,
# for its own compiles. Every script of the lane runs; exit status 1 if any fails.
set -uo pipefail
V2="$(cd "$(dirname "$0")/.." && pwd)"
cd "$V2" || exit 1

# <lane> <script>. The longest come first within a lane.
#   portable    host C++, Python and mingw: no Wine, no GPU, no Apple tool (checks.yml: linux-tests)
#   build-jobs  the same, but alone: it counts how many stand-in compiles overlap (linux-tests)
#   macos       Apple's Metal toolchain and the x86_64 AIR libraries (build)
#   wine        a step of the build job, with the Wine engine
#   advisory    a step of the build job that doesn't block
#   by-hand     Metal 4, an Apple GPU or a real game: docs/testing.md, ci/gpu/run.sh
TABLE='
portable   test-state-cache.sh
portable   test-residency.sh
portable   test-query-getdata.sh
portable   test-cmp-hot-code.sh
portable   test-pso-key-hash.sh
portable   test-fetch-deps.sh
portable   test-no-fetch4.sh
portable   test-present-ring.sh
portable   test-perf-compare.py
portable   test-arm64ec-parity.sh
portable   test-upload-copy.sh
portable   test-wait-resource.sh
portable   test-sampler-lod-bias.sh
portable   test-cmp-hash-runs.py
portable   test-null-kind.sh
portable   test-pass-barrier.sh
portable   test-bench-counters.py
portable   test-check-switches.py
portable   test-arm64-prune-list.py
portable   test-layout-cmp.py
portable   test-check-arm64ec.py
portable   test-check-arm64-bridge.py
portable   test-cache-paths.py
portable   test-merge-statecache.py
portable   test-build-args.sh
portable   test-build-deps.sh
build-jobs test-build-jobs.sh
macos      test-air-invariance.sh
macos      test-air-versions.sh
macos      test-air-forms.sh
macos      test-air-cache-lineage.sh
wine       test-fatal-log.sh
wine       test-cs-sync.sh
advisory   test-perf-abba.sh
by-hand    test-commit-feedback.sh
by-hand    test-compile-mt.sh
by-hand    test-ps-first-use.sh
by-hand    test-pso-partition.sh
by-hand    test-rt-sample.sh
'

LANE="${1:-}"
case "$#:$LANE" in
  1:portable|1:build-jobs|1:macos) ;;
  *) echo "usage: scripts/run-test-scripts.sh portable|build-jobs|macos" >&2; exit 64 ;;
esac
JOBS="${D9MT_JOBS:-$(getconf _NPROCESSORS_ONLN)}"
[[ "$JOBS" =~ ^[1-9][0-9]{0,2}$ ]] || { echo "FATAL: D9MT_JOBS must be a whole number from 1 to 999, not '$JOBS'" >&2; exit 1; }

listed="$(awk 'NF { print $2 }' <<< "$TABLE" | LC_ALL=C sort)"
tree="$(cd scripts && printf '%s\n' test-*.sh test-*.py | LC_ALL=C sort)"
if [ "$listed" != "$tree" ]; then
  echo "FATAL: the table in scripts/run-test-scripts.sh isn't the tree's test scripts, each once (< table, > tree):" >&2
  diff <(echo "$listed") <(echo "$tree") >&2
  exit 1
fi

unknown="$(awk 'NF && $1 !~ /^(portable|build-jobs|macos|wine|advisory|by-hand)$/' <<< "$TABLE")"
[ -z "$unknown" ] || { echo "FATAL: no such lane in scripts/run-test-scripts.sh: $unknown" >&2; exit 1; }

unset WORK  # the AIR scripts each remove and fill $WORK, whose default differs
LOGS="$(mktemp -d "${TMPDIR:-/tmp}/d9mt-test-scripts.XXXXXX")"
trap 'rm -rf "$LOGS"' EXIT
run_one() {
  local start=$SECONDS rc=0
  case "$1" in
    *.py) python3 -I "scripts/$1" ;;
    *) "scripts/$1" ;;
  esac > "$LOGS/$1.log" 2>&1 < /dev/null || rc=$?
  echo "$rc $((SECONDS - start))" > "$LOGS/$1.result"
}

SUMMARY="${GITHUB_STEP_SUMMARY:-/dev/null}"
printf '%s\n' "### Test scripts: $LANE" "" "| Script | Result | Seconds |" "|---|---|---|" >> "$SUMMARY"
failed=0
report() {
  local rc="no exit status" secs="?" result=ok
  read -r rc secs < "$LOGS/$1.result"
  [ "$rc" = 0 ] || { result="FAILED (exit $rc)"; failed=$((failed + 1)); }
  echo "::group::scripts/$1"
  cat "$LOGS/$1.log"
  echo "::endgroup::"
  echo "scripts/$1: $result, $secs s"
  echo "| \`scripts/$1\` | $result | $secs |" >> "$SUMMARY"
}

names=() pids=()
for t in $(awk -v lane="$LANE" '$1 == lane { print $2 }' <<< "$TABLE"); do
  n=${#pids[@]}
  if [ "$n" -ge "$JOBS" ]; then wait "${pids[n - JOBS]}"; report "${names[n - JOBS]}"; fi
  run_one "$t" &
  pids+=($!) names+=("$t")
done
wait
n=${#names[@]}
for ((i = n > JOBS ? n - JOBS : 0; i < n; i++)); do report "${names[i]}"; done
echo "[test-scripts] $LANE: $n scripts, $failed failed"
[ "$failed" = 0 ]
