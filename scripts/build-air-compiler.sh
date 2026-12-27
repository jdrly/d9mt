#!/usr/bin/env bash
# Build the host-side AIR compiler CLI (SM3 bytecode -> IR -> AIR/metallib).
#
# Links the fetched dxbc-spirv front-end (sm3 + ir + util) with the AIR
# backend (air/). Host dev tool (reference metallibs for the bridge smoke
# test and scripts/run-air-diff.sh), built for the LLVM libraries'
# architecture (d9mt's own toolchain: x86_64).
#
# Objects cached per-TU in build/air-compiler/obj-<arch>; rebuilt when a source, header or flag changes.
set -euo pipefail
[ $# -eq 0 ] || { echo "FATAL: unexpected argument '$1' (build-air-compiler.sh takes none)" >&2; exit 64; }
V2="$(cd "$(dirname "$0")/.." && pwd)"
DX="$V2/third_party/dxbc-spirv"
BUILD="$V2/build/air-compiler"
OBJ="$BUILD/obj"   # per LLVM architecture, below
# D9MT_JOBS: the most compiles running at once; 1 compiles one TU at a time.
JOBS="${D9MT_JOBS:-10}"
[[ "$JOBS" =~ ^[1-9][0-9]{0,2}$ ]] || { echo "FATAL: D9MT_JOBS must be a whole number from 1 to 999, not '$JOBS'" >&2; exit 1; }

# LLVM 15: $LLVM_CONFIG, else d9mt's own toolchain (toolchains/llvm-build, x86_64:
# `ninja -C toolchains/llvm-build llvm-config llvm-dis`), else Homebrew's llvm@15.
if [ -z "${LLVM_CONFIG:-}" ]; then
  for c in "$V2/toolchains/llvm-build/bin/llvm-config" /opt/homebrew/opt/llvm@15/bin/llvm-config; do
    [ -x "$c" ] && { LLVM_CONFIG=$c; break; }
  done
fi
[ -n "${LLVM_CONFIG:-}" ] && [ -x "$LLVM_CONFIG" ] \
  || { echo "FATAL: need LLVM 15's llvm-config (ninja -C toolchains/llvm-build llvm-config, brew llvm@15, or LLVM_CONFIG)" >&2; exit 1; }
# AIR's LLVM era is exactly 15.0.7: no other version, and no falling back to another candidate.
LLVM_VERSION="$("$LLVM_CONFIG" --version 2>/dev/null || true)"
[ "$LLVM_VERSION" = 15.0.7 ] \
  || { echo "FATAL: $LLVM_CONFIG is LLVM '${LLVM_VERSION:-unknown}', not 15.0.7 (AIR's LLVM)" >&2; exit 1; }
# Build for the architecture of the LLVM libraries: d9mt's toolchain is x86_64 (the tools then run
# under Rosetta); Homebrew's is arm64.
LLVM_ARCH=$(lipo -archs "$("$LLVM_CONFIG" --libdir)/libLLVMCore.a" 2>/dev/null | awk '{print $1}' || true)
LLVM_ARCH=${LLVM_ARCH:-$(uname -m)}
OBJ="$OBJ-$LLVM_ARCH"
mkdir -p "$OBJ"

CXX="${CXX:-clang++}"
# shellcheck source=scripts/build-deps.sh
source "$V2/scripts/build-deps.sh"
# SPIRV-Cross sources (Apache-2.0), only for this host dev tool's SPIR-V/MSL
# reference path: git clone https://github.com/KhronosGroup/SPIRV-Cross
SC="${SPIRV_CROSS_DIR:-$V2/third_party/SPIRV-Cross}"
[ -f "$SC/spirv_msl.cpp" ] || { echo "FATAL: SPIRV-Cross sources not at $SC (set SPIRV_CROSS_DIR)" >&2; exit 1; }
# dxbc-spirv's SPIR-V back end (the reference path) includes its SPIRV-Headers submodule, which
# scripts/fetch-deps.sh doesn't check out (d3d9.dll and winemetal.so don't compile spirv/).
[ -f "$DX/submodules/spirv_headers/include/spirv/unified1/spirv.hpp" ] \
  || { echo "FATAL: no SPIR-V headers in $DX (git -C third_party/dxbc-spirv submodule update --init submodules/spirv_headers)" >&2; exit 1; }
COMMON_FLAGS=(-arch "$LLVM_ARCH" -std=c++17 -O1 -g -I"$DX" -I"$DX/ir" -I"$SC" -Wno-unused-parameter)
# d9mt's own LLVM is built without exceptions and RTTI, and its llvm-config says so; air/ throws
# (air_builder.cpp), and winemetal.so compiles the same files with both on (build-d9mtair.sh).
# So drop the two flags, like the C++ standard: whole words only, never part of another flag or
# of a path. llvm-config prints a list of flags: split into words on purpose.
LLVM_ALL_CXXFLAGS="$("$LLVM_CONFIG" --cxxflags)" \
  || { echo "FATAL: $LLVM_CONFIG --cxxflags failed" >&2; exit 1; }
LLVM_CXXFLAGS=""
# shellcheck disable=SC2086
for flag in $LLVM_ALL_CXXFLAGS; do
  case "$flag" in
    -std=c++14|-fno-exceptions|-fno-rtti) ;;
    *) LLVM_CXXFLAGS+=" $flag" ;;
  esac
done

SRCS=(
  "$DX"/ir/*.cpp
  "$DX"/ir/passes/*.cpp
  "$DX"/sm3/*.cpp
  "$DX"/spirv/*.cpp
  "$DX"/util/*.cpp
  "$SC"/spirv_cross.cpp
  "$SC"/spirv_parser.cpp
  "$SC"/spirv_cross_parsed_ir.cpp
  "$SC"/spirv_cfg.cpp
  "$SC"/spirv_glsl.cpp
  "$SC"/spirv_msl.cpp
  "$V2"/air/*.cpp
)

# wait_batch <pid>...: wait for every compile of a batch; nonzero when any of them failed. A
# single `wait <pid>...` returns only the last pid's status.
wait_batch() {
  local p rc=0
  for p in "$@"; do wait "$p" || rc=1; done
  return "$rc"
}

deps_begin "$OBJ" "${MACOSX_DEPLOYMENT_TARGET:-}" "$CXX" "${COMMON_FLAGS[@]}" "$LLVM_CXXFLAGS"
OBJS=()
PIDS=()
RC=0
for src in "${SRCS[@]}"; do
  obj="$OBJ/$(echo "${src#$V2/}" | tr '/' '_').o"
  OBJS+=("$obj")
  if stale "$obj" "$src"; then
    echo "[cc] ${src#$V2/}"
    case "$src" in
      */air/*) $CXX "${COMMON_FLAGS[@]}" $LLVM_CXXFLAGS -MMD -MP -MF "$obj.d" -c "$src" -o "$obj" & ;;
      *)       $CXX "${COMMON_FLAGS[@]}" -MMD -MP -MF "$obj.d" -c "$src" -o "$obj" & ;;
    esac
    PIDS+=($!)
    if [ "${#PIDS[@]}" -ge "$JOBS" ]; then wait_batch "${PIDS[@]}" || RC=1; PIDS=(); fi
  fi
done
[ "${#PIDS[@]}" -gt 0 ] && { wait_batch "${PIDS[@]}" || RC=1; }
[ "$RC" -eq 0 ] || { echo "FATAL: air compiler compile failed" >&2; exit 1; }
deps_done

echo "[link] air_compiler"
# llvm-config prints a list of flags: split into words on purpose.
# shellcheck disable=SC2046
$CXX "${COMMON_FLAGS[@]}" $LLVM_CXXFLAGS \
  "$V2/air/tools/air_compiler.cpp" \
  "${OBJS[@]}" \
  $("$LLVM_CONFIG" --ldflags --libs bitwriter core support) \
  $("$LLVM_CONFIG" --system-libs) \
  -o "$BUILD/air_compiler"

echo "[build] air_render_test"
clang++ -std=c++17 -O1 -g -fobjc-arc \
  "$V2/air/tools/air_render_test.mm" \
  -framework Metal -framework Foundation \
  -o "$BUILD/air_render_test"

echo "[build] air_diff_test"
clang++ -std=c++17 -O1 -g -fobjc-arc \
  "$V2/air/tools/air_diff_test.mm" \
  -framework Metal -framework Foundation \
  -o "$BUILD/air_diff_test"

echo "[run] shadertri VS/PS -> AIR -> render"
"$BUILD/air_compiler" --test-vs -o "$BUILD/vs.metallib"
"$BUILD/air_compiler" --test-ps -o "$BUILD/ps.metallib"
"$BUILD/air_render_test" "$BUILD/vs.metallib" "$BUILD/ps.metallib" || {
  rm -f "$BUILD/vs.metallib" "$BUILD/ps.metallib"  # build-bridge.sh takes them as rendered
  echo "FATAL: air_render_test failed" >&2; exit 1
}
