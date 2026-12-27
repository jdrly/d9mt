#!/usr/bin/env bash
# test-residency.sh — pipeline states in the residency set (#63) and the commit path, five native
# tests, each plain and with ASan/UBSan, the first two also with TSan:
#  - test/native/residency_pso_test.cpp: the tracker (driver/backend/mtl_residency.cpp as is):
#    commit before use, the removal committed before release, no leak, concurrent adds, and who owns
#    a buffer's host memory when its allocation fails (hostAlloc and create/renameBuffer, cut out);
#  - test/native/pso_residency_test.cpp: the PSO cache (driver/backend/mtl_pso_cache.cpp as is)
#    with a stub compiler: every PSO built for a draw, an internal pipeline, the prewarm and a
#    failed prewarm's replacement is in the set once done, and committed by the next submit. It
#    watches bridge calls only, not the tracker's state;
#  - test/native/commit_guard_test.cpp: the context's commit path (commitRecorded to submit, cut
#    out of mtl_context_record.cpp by test/native/commit_guard_extract.py): after a residency
#    commit that couldn't be made (process detach), no queue commit, serial, retirement, wait or
#    canary check, for submit and commitPrefix. Plain and ASan/UBSan (no threads);
#  - test/native/submission_abandon_test.cpp: SubmissionTracker::abandon (mtl_submission.cpp as
#    is): waits unchanged (waitFor and the drain still wait for submitted serials); what is
#    retired past the last submitted serial is leaked, the rest still runs. Plain and ASan/UBSan;
#  - test/native/device_teardown_test.cpp: MtlDeviceImpl's destructor (cut out of mtl_device_impl.cpp
#    by test/native/device_teardown_extract.py) releases the sampler and depth-stencil caches
#    normally and leaks them after a dropped submit. Plain and ASan/UBSan.
# Needs DXVK's native headers as scripts/test-state-cache.sh (DXVK_NATIVE=<dir>).
#   scripts/test-residency.sh [<checkout root>]   (default: this checkout; another one's driver/ is
#                                                  tested with this checkout's tests, for witnesses)
# RESIDENCY_PLAIN_ONLY=1: the plain builds only; RESIDENCY_OUT=<dir>: where binaries and logs go.
# D9MT_JOBS: how many variants build and run at once (default: the host's CPU count).
# Every variant runs; exit status 1 if any of them fails or doesn't build.
set -uo pipefail
V2="$(cd "$(dirname "$0")/.." && pwd)"
SRC="${1:-$V2}"
NATIVE="${DXVK_NATIVE:-$V2/DXVK-3.0-uptsream/include/native}"
[ -d "$NATIVE/windows" ] && [ -d "$NATIVE/directx" ] || {
  echo "[residency] no DXVK native headers at $NATIVE (set DXVK_NATIVE)" >&2; exit 2; }
JOBS="${D9MT_JOBS:-$(getconf _NPROCESSORS_ONLN)}"
[[ "$JOBS" =~ ^[1-9][0-9]{0,2}$ ]] || { echo "FATAL: D9MT_JOBS must be a whole number from 1 to 999, not '$JOBS'" >&2; exit 1; }
# The abandon, teardown and commit guard tests leak on purpose, as the driver does after a dropped
# submit. Linux's ASan looks for leaks by default, macOS's doesn't.
export ASAN_OPTIONS="${ASAN_OPTIONS:+$ASAN_OPTIONS:}detect_leaks=0"
OUT="${RESIDENCY_OUT:-$V2/build/native-tests}"
mkdir -p "$OUT"
INC=(-I"$SRC/driver/backend" -I"$SRC/driver" -I"$NATIVE/windows" -I"$NATIVE/directx"
     -include "$V2/test/native/stubs/virtual_free.h")
sed -n '/^  enum class MtlMemCategory /,/^  };/p; /^  struct MtlBufferCreateInfo /,/^  };/p' \
  "$SRC/driver/mtl/mtl_device.h" > "$OUT/buffer_info.inc"
sed -n '/^  class MtlAllocationImpl /,/^  };/p; /^  class MtlBufferImpl /,/^  };/p' \
  "$SRC/driver/backend/mtl_device_impl.h" > "$OUT/buffer_types.inc"
sed -n '/^  inline .*MtlBufferImpl::/,/^  }$/p' "$SRC/driver/backend/mtl_device_impl.h" > "$OUT/buffer_impl.inc"
sed -E -n '/^  MtlAllocationImpl::~MtlAllocationImpl/,/^  }$/p; /^  void\* MtlDeviceImpl::hostAlloc\(/,/^  }$/p; /^  Rc<.*> MtlDeviceImpl::(create|rename)Buffer\(/,/^  }$/p' \
  "$SRC/driver/backend/mtl_device_impl.cpp" >> "$OUT/buffer_impl.inc"
TRACKER=(-I"$OUT" "$V2/test/native/residency_pso_test.cpp" "$SRC/driver/backend/mtl_residency.cpp")
CACHE=("$V2/test/native/pso_residency_test.cpp" "$SRC/driver/backend/mtl_pso_cache.cpp"
       "$SRC/driver/backend/mtl_residency.cpp" "$SRC/driver/mtl/mtl_state_cache.cpp"
       "$SRC/driver/mtl/mtl_state_cache_core.cpp" "$SRC/driver/util/sha1/sha1_util.cpp")
ASAN=("-fsanitize=address,undefined" -fno-sanitize-recover=undefined) TSAN=(-fsanitize=thread)
sha1() { clang++ -x c -O1 -g "${@:2}" -c "$SRC/driver/util/sha1/sha1.c" -o "$OUT/$1.o"; }   # for CACHE
sha1 sha1; sha1 sha1_asan "${ASAN[@]}"; sha1 sha1_tsan "${TSAN[@]}"
fails=0
names=() pids=()
variant() { # <name> <compiler args...>: builds and runs one variant; its result goes to <name>.result
  local n=$1 detail=""; shift
  if ! clang++ -std=c++17 -O1 -g -Wall "$@" -o "$OUT/$n" > "$OUT/$n.build.log" 2>&1; then
    echo "$n: FAIL (build, $OUT/$n.build.log)" > "$OUT/$n.result"; return
  fi
  if TSAN_OPTIONS=halt_on_error=1 "$OUT/$n" > "$OUT/$n.log" 2>&1; then
    case "$n" in residency_pso_test*|pso_residency_test*) detail=" ($(tail -1 "$OUT/$n.log"))" ;; esac
    echo "$n: ok$detail" > "$OUT/$n.result"
  else echo "$n: FAIL ($OUT/$n.log: $(grep -c '^FAIL' "$OUT/$n.log") failed checks)" > "$OUT/$n.result"; fi
}
start() { # variant in the background, at most JOBS at once
  local n=${#pids[@]}
  [ "$n" -lt "$JOBS" ] || wait "${pids[n - JOBS]}"
  rm -f "$OUT/$1.result"
  variant "$@" &
  pids+=($!) names+=("$1")
}
for t in TRACKER CACHE; do
  case $t in TRACKER) n=residency_pso_test ;; CACHE) n=pso_residency_test ;; esac
  if [ $t = TRACKER ]; then srcs=("${INC[@]}" "${TRACKER[@]}"); s=(); else srcs=("${INC[@]}" "${CACHE[@]}"); s=("$OUT/sha1"); fi
  start "$n" "${srcs[@]}" "${s[@]/%/.o}"
  [ -n "${RESIDENCY_PLAIN_ONLY:-}" ] && continue
  start "${n}_asan" "${ASAN[@]}" "${srcs[@]}" "${s[@]/%/_asan.o}"
  start "${n}_tsan" "${TSAN[@]}" "${srcs[@]}" "${s[@]/%/_tsan.o}"
done
plain_asan() { # <name> <compiler args...>: the plain and the ASan/UBSan variant
  local n=$1; shift
  start "$n" "$@"
  [ -n "${RESIDENCY_PLAIN_ONLY:-}" ] || start "${n}_asan" "-fsanitize=address,undefined" -fno-sanitize-recover=all "$@"
}
# submission_abandon_test: the tracker's abandonment
plain_asan submission_abandon_test -I"$SRC/driver/backend" -I"$SRC/driver" -I"$NATIVE/windows" -I"$NATIVE/directx" \
  -include "$V2/test/native/stubs/win_submission.h" "$V2/test/native/submission_abandon_test.cpp" \
  "$SRC/driver/backend/mtl_submission.cpp"

# device_teardown_test: the driver's own device destructor
n=device_teardown_test
if ! python3 -I "$V2/test/native/device_teardown_extract.py" "$SRC/driver/backend/mtl_device_impl.cpp" "$OUT/$n.src" > "$OUT/$n.extract.log" 2>&1; then
  echo "$n: FAIL (extract, $OUT/$n.extract.log)"; fails=$((fails + 1))
else
  plain_asan "$n" -I "$OUT/$n.src" "$V2/test/native/device_teardown_test.cpp"
fi

# commit_guard_test: the driver's own commit path
n=commit_guard_test
if ! python3 -I "$V2/test/native/commit_guard_extract.py" "$SRC/driver/backend/mtl_context_record.cpp" "$OUT/$n.src" > "$OUT/$n.extract.log" 2>&1; then
  echo "$n: FAIL (extract, $OUT/$n.extract.log)"; fails=$((fails + 1))
else
  plain_asan "$n" -I "$OUT/$n.src" -I "$V2/test/native" "$V2/test/native/commit_guard_test.cpp"
fi
wait
for n in "${names[@]}"; do
  if [ -f "$OUT/$n.result" ]; then cat "$OUT/$n.result"; else echo "$n: FAIL (no result)"; fi
  grep -q "^$n: ok" "$OUT/$n.result" || fails=$((fails + 1))
done
[ "$fails" -eq 0 ]
