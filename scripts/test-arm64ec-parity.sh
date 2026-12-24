#!/usr/bin/env bash
# test-arm64ec-parity.sh: the driver's NEON paths give the SSE paths' results, bit for bit
# (test/native/arm64ec_parity_test.cpp). Builds the test for x86_64 and for arm64, whose code ARM64EC
# shares, runs both and compares their output. An x86_64 Linux host needs g++-aarch64-linux-gnu
# and qemu-user, an Apple Silicon Mac Rosetta. Needs DXVK's native headers as
# scripts/test-state-cache.sh (DXVK_NATIVE=<dir>).
set -euo pipefail
V2="$(cd "$(dirname "$0")/.." && pwd)"
NATIVE="${DXVK_NATIVE:-$V2/DXVK-3.0-uptsream/include/native}"
[ -d "$NATIVE/windows" ] && [ -d "$NATIVE/directx" ] || {
  echo "[arm64ec-parity] no DXVK native headers at $NATIVE (set DXVK_NATIVE)" >&2; exit 2; }
case "$(uname -s)-$(uname -m)" in
  Linux-x86_64)
    X64=("${CXX:-clang++}"); ARM=(aarch64-linux-gnu-g++ -static); RUN_ARM=(qemu-aarch64) ;;
  Darwin-arm64)
    X64=(clang++ -arch x86_64); ARM=(clang++ -arch arm64); RUN_ARM=() ;;
  *) echo "[arm64ec-parity] needs an x86_64 Linux or an Apple Silicon host" >&2; exit 2 ;;
esac
OUT="$(mktemp -d "${TMPDIR:-/tmp}/d9mt-arm64ec-parity.XXXXXX")"
trap 'rm -rf "$OUT"' EXIT
SRC=(-std=c++17 -O2 -ffp-contract=off -fno-strict-aliasing -I"$V2/driver/d3d9" -I"$V2/third_party/dxbc-spirv"
     -I"$NATIVE/windows" -I"$NATIVE/directx"
     "$V2/test/native/arm64ec_parity_test.cpp" "$V2/driver/d3d9/d3d9_constant_copy.cpp")
"${X64[@]}" "${SRC[@]}" -o "$OUT/x64" &
x64=$!
"${ARM[@]}" -DEXPECT_ARM64 "${SRC[@]}" -o "$OUT/arm64"
wait "$x64"
rc=0
"$OUT/x64" > "$OUT/x64.txt" || rc=1
${RUN_ARM[@]+"${RUN_ARM[@]}"} "$OUT/arm64" > "$OUT/arm64.txt" || rc=1
echo "x86_64:"; cat "$OUT/x64.txt"
echo "arm64:"; cat "$OUT/arm64.txt"
[ "$(wc -l < "$OUT/x64.txt")" -eq 4 ] || { echo "FAIL: not four sections" >&2; rc=1; }
cmp "$OUT/x64.txt" "$OUT/arm64.txt" || rc=1
[ "$rc" = 0 ] && echo "[arm64ec-parity] PASS" || echo "[arm64ec-parity] FAIL"
exit "$rc"
