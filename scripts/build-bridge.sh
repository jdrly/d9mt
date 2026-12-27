#!/usr/bin/env bash
# Build the forked winemetal bridge (bridge/): DXMT's winemetal + our
# additive entries (the Metal 4 calls, d9mtair AIR-compile thunks).
#
#   unix side : winemetal.so   (x86_64 Mach-O; links the d9mtair compile core
#               + lean LLVM; wine unix ABI via CrossOver's ntdll.so/winemac.so)
#   PE side   : winemetal.dll (x86_64) + winemetal32.dll (i686), builtin-marked
#   gate      : tests/bridge_smoke.cpp (MTL4 PSO and render pass + AIR parity)
#
#   ARCH=arm64: for an arm64 Wine, under names of its own so both bridges can sit in one place:
#   d9mtmetal.so (arm64) and d9mtmetal.dll (ARM64EC, llvm-mingw) in build/bridge-arm64. Needs
#   scripts/build-llvm-arm64.sh's LLVM.
#
# Mirrors scripts/build-d9mtair.sh conventions; the flags are derived from
# upstream's meson.build files.
set -euo pipefail
[ $# -eq 0 ] || { echo "FATAL: unexpected argument '$1' (build-bridge.sh takes none)" >&2; exit 64; }
V2="$(cd "$(dirname "$0")/.." && pwd)"
case "${ARCH:-}" in
  ''|x86|x64|x86_64)
    UNIX_ARCH=x86_64; NAME=winemetal; MACOS_MIN=26.0; ARCH_FLAGS=()
    OUT="$V2/build/bridge"; AIRLIB_OUT="$V2/build/airlib" ;;
  arm64)
    # -ffp-contract=off: clang fuses a*b+c into one rounding on arm64, never on x86_64
    UNIX_ARCH=arm64; NAME=d9mtmetal; MACOS_MIN=27.0; ARCH_FLAGS=(-ffp-contract=off)
    OUT="$V2/build/bridge-arm64"; AIRLIB_OUT="$V2/build/airlib-arm64" ;;
  *) echo "FATAL: ARCH must be unset, x86, x64 or arm64, not '$ARCH'" >&2; exit 64 ;;
esac
# Oldest macOS the unix side runs on (README: Requirements). Without it clang targets the
# SDK's version, and dyld refuses the library on older systems.
export MACOSX_DEPLOYMENT_TARGET="${MACOSX_DEPLOYMENT_TARGET:-$MACOS_MIN}"
BR="$V2/bridge"
DX="$V2/third_party/dxbc-spirv"
OBJ="$OUT/obj"
mkdir -p "$OBJ"

# No Wine engine is needed at build time: the unix side resolves ntdll/winemac
# symbols at load time (-undefined dynamic_lookup below).

# shellcheck source=scripts/build-deps.sh
source "$V2/scripts/build-deps.sh"
if [ -n "${D9MT_LLVM:-}" ] && [[ "$D9MT_LLVM" != /* ]]; then
  D9MT_LLVM="$PWD/$D9MT_LLVM"
fi
D9MT_CCACHE=()
if [ -f "$V2/scripts/cache-env.sh" ]; then
  # shellcheck source=scripts/cache-env.sh
  source "$V2/scripts/cache-env.sh"
  d9mt_setup_ccache "$V2"
  LLVM="$(d9mt_find_llvm "$V2" "$UNIX_ARCH")"
else
  LLVM="${D9MT_LLVM:-$V2/toolchains/llvm-$UNIX_ARCH}"
fi
export D9MT_LLVM="$LLVM"
cd "$V2"
[ -f "$LLVM/lib/libLLVMBitWriter.a" ] || { echo "FATAL: run scripts/build-llvm-unixside.sh (arm64: build-llvm-arm64.sh) first" >&2; exit 1; }

# The airlib compile-core objects (AirBuilder + metallib writer + ir core).
# Always run build-d9mtair.sh (incremental: build-deps.sh) so edits under air/ never
# link a stale air_builder.o into winemetal.so.
bash "$V2/scripts/build-d9mtair.sh"

LLVM_MAP_FLAGS=()
if [[ "$LLVM" != "$V2/"* ]]; then
  LLVM_MAP_FLAGS=("-ffile-prefix-map=$LLVM=./toolchains/llvm-$UNIX_ARCH")
fi
if [ "${#D9MT_CCACHE[@]}" -gt 0 ]; then
  CXXFLAGS_UNIX=(-std=c++17 -O2 -arch "$UNIX_ARCH" -fvisibility=hidden "-ffile-prefix-map=$V2=."
                 ${LLVM_MAP_FLAGS[@]+"${LLVM_MAP_FLAGS[@]}"}
                 -I./third_party/dxbc-spirv -I. -I"$(d9mt_relpath "$V2" "$LLVM/include")" -I./bridge -I./airlib
                 -D__STDC_CONSTANT_MACROS -D__STDC_FORMAT_MACROS -D__STDC_LIMIT_MACROS)
  CFLAGS_UNIX=(-ObjC -O2 -arch "$UNIX_ARCH" "-ffile-prefix-map=$V2=." -I./bridge -I./bridge/unix -I./airlib)
else
  CXXFLAGS_UNIX=(-std=c++17 -O2 -arch "$UNIX_ARCH" -fvisibility=hidden "-ffile-prefix-map=$V2=."
                 ${LLVM_MAP_FLAGS[@]+"${LLVM_MAP_FLAGS[@]}"}
                 -I"$DX" -I"$V2" -I"$LLVM/include" -I"$BR" -I"$V2/airlib"
                 -D__STDC_CONSTANT_MACROS -D__STDC_FORMAT_MACROS -D__STDC_LIMIT_MACROS)
  CFLAGS_UNIX=(-ObjC -O2 -arch "$UNIX_ARCH" "-ffile-prefix-map=$V2=." -I"$BR" -I"$BR/unix" -I"$V2/airlib")
fi
CXXFLAGS_UNIX+=(${ARCH_FLAGS[@]+"${ARCH_FLAGS[@]}"})
CFLAGS_UNIX+=(${ARCH_FLAGS[@]+"${ARCH_FLAGS[@]}"})
# byte_order <glob>: its matches, one per line, sorted by byte value. A glob sorts by the caller's
# locale, and the order of the lists below is part of the AIR codegen id and of winemetal.so's
# link line: macOS 27's en_US.UTF-8 puts ir_ir_builder before ir_ir.cpp and BitstreamReader
# before BitWriter, C doesn't, and the same files then give another id.
byte_order() { compgen -G "$1" | LC_ALL=C sort; }
mapfile -t LLVM_LIBS < <(byte_order "$LLVM/lib/libLLVM*.a")

echo "[bridge] airlib compile core for the bridge (table symbols renamed:"
echo "         airlib/unix.cpp also defines __wine_unix_call_funcs; the bridge"
echo "         has its own tables, so airlib's are renamed out of the way)"
UNIX_CPP_SRC="$V2/airlib/unix.cpp"
[ "${#D9MT_CCACHE[@]}" -gt 0 ] && UNIX_CPP_SRC="./airlib/unix.cpp"
${D9MT_CCACHE[@]+"${D9MT_CCACHE[@]}"} clang++ "${CXXFLAGS_UNIX[@]}" \
  -D__wine_unix_call_funcs=d9mtair_private_call_funcs \
  -D__wine_unix_call_wow64_funcs=d9mtair_private_wow64_funcs \
  -c "$UNIX_CPP_SRC" -o "$OBJ/airlib_unix_renamed.o"

echo "[bridge] unix $NAME.so"
deps_begin "$OBJ" "$MACOSX_DEPLOYMENT_TARGET" clang "${CFLAGS_UNIX[@]}"
for src in "$BR/unix/winemetal_unix.c" "$BR/unix/cache.c" "$BR/unix/air_cache.c" \
           "$BR/unix/air_cache_lineage.c"; do
  obj="$OBJ/$(basename "$src").o"
  flags=("${CFLAGS_UNIX[@]}")
  if [ "$src" = "$BR/unix/winemetal_unix.c" ]; then
    if [ -e "$V2/.git" ] && revision=$(git rev-parse --verify HEAD 2>/dev/null); then
      flags+=("-DD9MT_OVERLAY_BUILD=0x${revision:0:8}u")
    fi
  elif ! stale "$obj" "$src"; then
    continue
  fi
  echo "[cc] ${src#$BR/}"
  csrc="$src"
  [ "${#D9MT_CCACHE[@]}" -gt 0 ] && csrc="$(d9mt_relpath "$V2" "$src")"
  ${D9MT_CCACHE[@]+"${D9MT_CCACHE[@]}"} clang "${flags[@]}" -MMD -MP -MF "$obj.d" -c "$csrc" -o "$obj"
done
deps_done

# exports: upstream's two tables + the d9mtair direct symbols (host testing)
cat > "$OUT/exports.list" <<'EOF'
___wine_unix_call_funcs
___wine_unix_call_wow64_funcs
_d9mtair_version
_d9mtair_compile
_d9mtair_free
EOF

# The AIR codegen: everything that decides the bytes an AIR compile (or an AIR
# cache hit) returns, linked from this one array. Its normalized digest is the
# AIR codegen id, the AIR cache's identity (ADR-0006): winemetal_unix.c, the
# lineage table and the id itself are outside it, so a change there keeps every
# player's AIR cache, and a change inside it gives a cold cache, never a stale one.
# The array's order is hashed too. Its globs are listed in byte order (byte_order above), so the
# id doesn't depend on the locale of the shell that starts the build.
mapfile -t CODEGEN_IR < <(byte_order "$AIRLIB_OUT/obj/third_party_dxbc-spirv_ir_*.o")
mapfile -t CODEGEN_UTIL < <(byte_order "$AIRLIB_OUT/obj/third_party_dxbc-spirv_util_*.o")
[ "${#CODEGEN_IR[@]}" -gt 0 ] || { echo "FATAL: no dxbc-spirv ir objects in $AIRLIB_OUT/obj" >&2; exit 1; }
CODEGEN_OBJS=("$OBJ/airlib_unix_renamed.o" "$OBJ/air_cache.c.o" "$OBJ/cache.c.o" \
              "${CODEGEN_IR[@]}" \
              ${CODEGEN_UTIL[@]+"${CODEGEN_UTIL[@]}"} \
              "$AIRLIB_OUT/obj/air_air_builder.cpp.o" "$AIRLIB_OUT/obj/air_air_metallib.cpp.o" \
              "${LLVM_LIBS[@]}")
AIR_ID=$(python3 -I "$V2/scripts/air-codegen-id.py" --c "$OBJ/air_codegen_id.c" "${CODEGEN_OBJS[@]}")
AIR_ID_SRC="$OBJ/air_codegen_id.c"
[ "${#D9MT_CCACHE[@]}" -gt 0 ] && AIR_ID_SRC="$(d9mt_relpath "$V2" "$AIR_ID_SRC")"
${D9MT_CCACHE[@]+"${D9MT_CCACHE[@]}"} clang "${CFLAGS_UNIX[@]}" -c "$AIR_ID_SRC" -o "$OBJ/air_codegen_id.c.o"

clang++ -arch "$UNIX_ARCH" -dynamiclib \
  -o "$OUT/$NAME.so" \
  "$OBJ/winemetal_unix.c.o" "$OBJ/air_cache_lineage.c.o" "$OBJ/air_codegen_id.c.o" \
  "${CODEGEN_OBJS[@]}" \
  -install_name "@rpath/$NAME.so" \
  -Wl,-exported_symbols_list,"$OUT/exports.list" \
  -Wl,-U,_macdrv_get_metal_layer \
  -undefined dynamic_lookup \
  -weak_framework CoreFoundation -weak_framework Metal \
  -weak_framework Foundation -weak_framework CoreGraphics \
  -weak_framework QuartzCore -weak_framework Cocoa \
  -framework MetalFX \
  -lsqlite3 -lm -lpthread
# The id the library carries is the digest of what it links.
[ "$(strings -a "$OUT/$NAME.so" | sed -n 's/^D9MT-AIR-CODEGEN-ID \([0-9a-f]\{64\}\)$/\1/p')" = "$AIR_ID" ] \
  || { echo "FATAL: $NAME.so does not carry AIR codegen id $AIR_ID" >&2; exit 1; }
if grep -q "\"$AIR_ID\"" "$BR/unix/air_cache_lineage.c"; then
  AIR_LINEAGE="lineage $(grep -A3 "\"$AIR_ID\"" "$BR/unix/air_cache_lineage.c" | sed -n 's/.*"\([^"]*\)" *},.*/\1/p' | head -1): players keep their AIR caches"
else
  AIR_LINEAGE="no lineage: a new AIR codegen, every player's AIR cache recompiles once"
fi
echo "AIR codegen $AIR_ID ($AIR_LINEAGE)" | tee "$OUT/air-codegen-id.txt"
echo "  -> $OUT/$NAME.so ($(wc -c < "$OUT/$NAME.so") bytes)"

bash "$V2/scripts/build-bridge-pe.sh"

# Smoke test (runs as UNIX_ARCH, needs a Metal GPU): the MTL4 path
# and AIR parity with d9mtair.so, rendering the reference metallibs of the host
# AIR compiler (scripts/build-air-compiler.sh, which needs LLVM 15 and a SPIRV-Cross
# checkout). Skipped when those references can't be built;
# SMOKE=0 skips it explicitly, SMOKE=1 makes a missing reference fatal.
SMOKE="${SMOKE:-auto}"
if [ "$SMOKE" != 0 ] && [ ! -f "$V2/build/air-compiler/vs.metallib" ]; then
  bash "$V2/scripts/build-air-compiler.sh" >"$OUT/air-compiler.log" 2>&1 || {
    [ "$SMOKE" = 1 ] && { echo "FATAL: build-air-compiler.sh failed (smoke test references): $OUT/air-compiler.log" >&2; exit 1; }
    echo "[bridge] smoke test skipped: no reference metallibs (scripts/build-air-compiler.sh failed: $OUT/air-compiler.log)"
    SMOKE=0
  }
fi
if [ "$SMOKE" != 0 ]; then
  echo "[bridge] smoke test ($UNIX_ARCH host)"
  mapfile -t SMOKE_DXBC < <(byte_order "$AIRLIB_OUT/obj/third_party_dxbc-spirv_*.o")
  clang++ "${CXXFLAGS_UNIX[@]}" \
    "$BR/tests/bridge_smoke.cpp" \
    "${SMOKE_DXBC[@]}" \
    "$AIRLIB_OUT/obj/air_air_builder.cpp.o" "$AIRLIB_OUT/obj/air_air_metallib.cpp.o" \
    "${LLVM_LIBS[@]}" -lm -lpthread \
    -o "$OUT/bridge_smoke"
  (cd "$V2" && "$OUT/bridge_smoke" \
    "$OUT/$NAME.so" "$AIRLIB_OUT/d9mtair.so" \
    build/air-compiler/vs.metallib build/air-compiler/ps.metallib \
    air/tests/bin/vs_mvp.bin)
fi

echo "[bridge] done"
