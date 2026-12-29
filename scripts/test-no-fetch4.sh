#!/usr/bin/env bash
# test-no-fetch4.sh — the app profile's noFetch4 (test/native/no_fetch4_test.cpp) in the driver's own
# shader compiler: no gather or size query left in a pixel shader, and other AIR cache keys. Needs
# DXVK's native headers as scripts/test-state-cache.sh (DXVK_NATIVE=<dir>).
#   scripts/test-no-fetch4.sh [sm3 files...]   # with files: prints their IR hashes, off and on
set -euo pipefail
V2="$(cd "$(dirname "$0")/.." && pwd)"
NATIVE="${DXVK_NATIVE:-$V2/DXVK-3.0-uptsream/include/native}"
[ -d "$NATIVE/windows" ] && [ -d "$NATIVE/directx" ] || {
  echo "[no-fetch4] no DXVK native headers at $NATIVE (set DXVK_NATIVE)" >&2; exit 2; }
OUT="$(mktemp -d "${TMPDIR:-/tmp}/d9mt-no-fetch4.XXXXXX")"
trap 'rm -rf "$OUT"' EXIT
DXBC="$V2/third_party/dxbc-spirv"
clang++ -x c -O1 -c "$V2/driver/util/sha1/sha1.c" -o "$OUT/sha1.o"
# __cdecl: airlib/d9mtair.h declares the Windows bridge's entry point.
clang++ -std=c++17 -O1 -pthread -D__cdecl= -I"$V2/driver" -I"$V2/airlib" -isystem "$DXBC" \
  -I"$NATIVE/windows" -I"$NATIVE/directx" "$V2/test/native/no_fetch4_test.cpp" \
  "$V2"/driver/d3d9/d3d9_{shader_compiler,shader_analysis,constant_copy}.cpp "$V2/driver/util/log/log.cpp" \
  "$V2/driver/util/util_env.cpp" "$V2/driver/util/sha1/sha1_util.cpp" \
  "$DXBC"/ir/*.cpp "$DXBC"/ir/passes/*.cpp "$DXBC"/util/*.cpp "$DXBC"/sm3/*.cpp \
  "$OUT/sha1.o" -o "$OUT/no_fetch4_test"
DXVK_LOG_PATH=none "$OUT/no_fetch4_test" "$@"
