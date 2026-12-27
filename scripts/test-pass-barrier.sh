#!/usr/bin/env bash
# test-pass-barrier.sh — the producer barrier's stage masks (#64; test/native/pass_barrier_test.cpp).
# The test compiles the driver's own MtlContextImpl::emitProducerBarrier:
# test/native/pass_barrier_extract.py cuts it out of mtl_context_transfer.cpp by its source
# anchors, and fails (exit 2) if an anchor is missing or not unique.
#
#   scripts/test-pass-barrier.sh [mtl_context_transfer.cpp]   # default: this checkout's
#
# PASS_BARRIER_OUT=<dir> keeps the build and the log (default: a mktemp dir).
set -uo pipefail
V2="$(cd "$(dirname "$0")/.." && pwd)"
if [ -n "${PASS_BARRIER_OUT:-}" ]; then OUT=$PASS_BARRIER_OUT; mkdir -p "$OUT"
else OUT="$(mktemp -d "${TMPDIR:-/tmp}/d9mt-pass-barrier.XXXXXX")"; trap 'rm -rf "$OUT"' EXIT; fi
SRC=${1:-$V2/driver/backend/mtl_context_transfer.cpp}

case_run() { # <name> <source file>: prints the result, returns the test's status
  local n=$1 src=$2
  python3 -I "$V2/test/native/pass_barrier_extract.py" "$src" "$OUT/$n" || { echo "$n: extract FAILED"; return 2; }
  clang++ -std=c++17 -g -O1 -Wall -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I "$OUT/$n" "$V2/test/native/pass_barrier_test.cpp" -o "$OUT/$n/pbt" > "$OUT/$n/build.log" 2>&1 \
    || { echo "$n: build FAILED ($OUT/$n/build.log)"; return 2; }
  "$OUT/$n/pbt" > "$OUT/$n/test.log" 2>&1; local r=$?
  echo "$n: rc $r, $(grep -c '^FAIL ' "$OUT/$n/test.log") failed cases"
  return $r
}

case_run head "$SRC"
