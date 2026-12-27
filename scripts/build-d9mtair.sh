#!/usr/bin/env bash
# Build the d9mtair companion unixlib: the Mach-O x86_64 .so hosting
# AirBuilder + LLVM on wine's unix side, plus builtin-marked PE dlls and
# the import lib the driver links.
#
# Also builds the x86_64 host loopback driver (airlib/loopback_main.cpp).
#
#   bash scripts/build-d9mtair.sh              # build only
#   CX=<engine> BOTTLE=<name> bash scripts/build-d9mtair.sh --install
#        # + install into a (dedicated) CrossOver engine copy and bottle
#   ARCH=arm64 bash scripts/build-d9mtair.sh   # arm64 unix side in build/airlib-arm64: no PE dlls
set -euo pipefail
case "$#:${1-}" in
  0:|1:--install) ;;
  *) echo "FATAL: unexpected arguments '$*' (build-d9mtair.sh takes only --install)" >&2; exit 64 ;;
esac
V2="$(cd "$(dirname "$0")/.." && pwd)"
SRC="$V2/airlib"
DX="$V2/third_party/dxbc-spirv"
case "${ARCH:-}" in
  ''|x86|x64|x86_64) UNIX_ARCH=x86_64; OUT="$V2/build/airlib"; ARCH_FLAGS=() ;;
  arm64)  # -ffp-contract=off: see build-bridge.sh
    [ $# -eq 0 ] || { echo "FATAL: --install is for the x86_64 build" >&2; exit 64; }
    UNIX_ARCH=arm64; OUT="$V2/build/airlib-arm64"; ARCH_FLAGS=(-ffp-contract=off) ;;
  *) echo "FATAL: ARCH must be unset, x86, x64 or arm64, not '$ARCH'" >&2; exit 64 ;;
esac
OBJ="$OUT/obj"
# D9MT_JOBS: the most compiles running at once; 1 compiles one TU at a time.
JOBS="${D9MT_JOBS:-10}"
[[ "$JOBS" =~ ^[1-9][0-9]{0,2}$ ]] || { echo "FATAL: D9MT_JOBS must be a whole number from 1 to 999, not '$JOBS'" >&2; exit 1; }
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
cd "$V2"
mkdir -p "$OBJ"

# Toolchain LLVM was built with LLVM_BUILD_TOOLS=Off (no llvm-config), so
# flags/archives are spelled out (matches `llvm-config --libs bitwriter
# core support` on a stock 15.0.7).
[ -f "$LLVM/lib/libLLVMBitWriter.a" ] || { echo "FATAL: run scripts/build-llvm-unixside.sh (arm64: build-llvm-arm64.sh) first" >&2; exit 1; }

LLVM_MAP_FLAGS=()
if [[ "$LLVM" != "$V2/"* ]]; then
  LLVM_MAP_FLAGS=("-ffile-prefix-map=$LLVM=./toolchains/llvm-$UNIX_ARCH")
fi
if [ "${#D9MT_CCACHE[@]}" -gt 0 ]; then
  CXXFLAGS=(-std=c++17 -O2 -arch "$UNIX_ARCH" -fvisibility=hidden "-ffile-prefix-map=$V2=."
            ${LLVM_MAP_FLAGS[@]+"${LLVM_MAP_FLAGS[@]}"}
            -I./third_party/dxbc-spirv -I. -I"$(d9mt_relpath "$V2" "$LLVM/include")"
            -D__STDC_CONSTANT_MACROS -D__STDC_FORMAT_MACROS -D__STDC_LIMIT_MACROS)
else
  CXXFLAGS=(-std=c++17 -O2 -arch "$UNIX_ARCH" -fvisibility=hidden -ffile-prefix-map="$V2=."
            ${LLVM_MAP_FLAGS[@]+"${LLVM_MAP_FLAGS[@]}"}
            -I"$DX" -I"$V2" -I"$LLVM/include"
            -D__STDC_CONSTANT_MACROS -D__STDC_FORMAT_MACROS -D__STDC_LIMIT_MACROS)
fi
CXXFLAGS+=(${ARCH_FLAGS[@]+"${ARCH_FLAGS[@]}"})
# Link the full archive set (built with no codegen targets, so it is lean);
# ld64 dead-strips unused members. Explicit subsetting kept missing
# transitive deps (MC/Analysis/Object behind BitcodeWriter's symtab path).
LLVM_LIBS=("$LLVM"/lib/libLLVM*.a)

# dxbc-spirv sources both sides need. The dylib needs ir core (deserialize)
# + util; the loopback driver additionally needs sm3 + passes (legalize).
IR_CORE=("$DX"/ir/ir.cpp "$DX"/ir/ir_builder.cpp "$DX"/ir/ir_serialize.cpp
         "$DX"/ir/ir_utils.cpp "$DX"/ir/ir_dominance.cpp "$DX"/ir/ir_divergence.cpp
         "$DX"/ir/ir_disasm.cpp
         "$DX"/util/util_log.cpp "$DX"/util/util_float16.cpp "$DX"/util/util_swizzle.cpp)
FRONT=("$DX"/ir/ir_legalize.cpp "$DX"/ir/passes/*.cpp "$DX"/sm3/*.cpp "$DX"/util/util_md5.cpp)

# wait_batch <pid>...: wait for every compile of a batch; nonzero when any of them failed. A
# single `wait <pid>...` returns only the last pid's status.
wait_batch() {
  local p rc=0
  for p in "$@"; do wait "$p" || rc=1; done
  return "$rc"
}

compile() { # dstvar srcs...
  local -n dst=$1; shift
  local pids=() rc=0
  for src in "$@"; do
    local obj
    obj="$OBJ/$(echo "${src#$V2/}" | tr '/' '_').o"
    dst+=("$obj")
    if stale "$obj" "$src"; then
      echo "[cc] ${src#$V2/}"
      local csrc="$src"
      [ "${#D9MT_CCACHE[@]}" -gt 0 ] && csrc="$(d9mt_relpath "$V2" "$src")"
      ${D9MT_CCACHE[@]+"${D9MT_CCACHE[@]}"} clang++ "${CXXFLAGS[@]}" -MMD -MP -MF "$obj.d" -c "$csrc" -o "$obj" &
      pids+=($!)
      if [ "${#pids[@]}" -ge "$JOBS" ]; then wait_batch "${pids[@]}" || rc=1; pids=(); fi
    fi
  done
  [ "${#pids[@]}" -gt 0 ] && { wait_batch "${pids[@]}" || rc=1; }
  [ "$rc" -eq 0 ] || { echo "FATAL: d9mtair compile failed" >&2; exit 1; }
}

deps_begin "$OBJ" "${MACOSX_DEPLOYMENT_TARGET:-}" clang++ "${CXXFLAGS[@]}"
CORE_OBJS=(); compile CORE_OBJS "${IR_CORE[@]}" \
  "$V2/air/air_builder.cpp" "$V2/air/air_metallib.cpp"
FRONT_OBJS=(); compile FRONT_OBJS "${FRONT[@]}"
deps_done

case "$UNIX_ARCH" in
  x86_64) echo "[d9mtair] unix .so (x86_64: wine's unix side runs under Rosetta)" ;;
  arm64) echo "[d9mtair] unix .so (arm64)" ;;
esac
if [ "${#D9MT_CCACHE[@]}" -gt 0 ]; then
  "${D9MT_CCACHE[@]}" clang++ "${CXXFLAGS[@]}" -c ./airlib/unix.cpp -o "$OBJ/airlib_unix.cpp.o"
  UNIX_INPUT="$OBJ/airlib_unix.cpp.o"
else
  UNIX_INPUT="$SRC/unix.cpp"
fi
clang++ "${CXXFLAGS[@]}" -dynamiclib \
  -o "$OUT/d9mtair.so" \
  "$UNIX_INPUT" "${CORE_OBJS[@]}" "${LLVM_LIBS[@]}" \
  -lm -lpthread \
  -install_name @rpath/d9mtair.so \
  -exported_symbols_list /dev/stdin <<'EOF'
_d9mtair_version
_d9mtair_compile
_d9mtair_free
___wine_unix_call_funcs
___wine_unix_call_wow64_funcs
EOF
echo "  -> $OUT/d9mtair.so ($(wc -c < "$OUT/d9mtair.so") bytes)"

echo "[d9mtair] loopback driver ($UNIX_ARCH host)"
if [ "${#D9MT_CCACHE[@]}" -gt 0 ]; then
  "${D9MT_CCACHE[@]}" clang++ "${CXXFLAGS[@]}" -c ./airlib/loopback_main.cpp -o "$OBJ/airlib_loopback_main.cpp.o"
  LOOPBACK_INPUT="$OBJ/airlib_loopback_main.cpp.o"
else
  LOOPBACK_INPUT="$SRC/loopback_main.cpp"
fi
clang++ "${CXXFLAGS[@]}" \
  "$LOOPBACK_INPUT" "${FRONT_OBJS[@]}" "${CORE_OBJS[@]}" \
  "${LLVM_LIBS[@]}" -lm -lpthread \
  -o "$OUT/airlib_loopback"

# d3d9.dll reaches the compiler through the bridge, so an arm64 Wine needs no d9mtair PE dlls.
if [ "$UNIX_ARCH" = arm64 ]; then echo "[d9mtair] done"; exit 0; fi

echo "[d9mtair] ntdll import libs"
# dlltool runs inside $OUT with relative names: it names the import library's members and
# symbols after its -l path, which would put the checkout's path into the library.
cat > "$OUT/ntdll-cx32.def" <<'EOF'
LIBRARY ntdll.dll
EXPORTS
  __wine_unix_call@16
  NtQueryVirtualMemory@24
EOF
(cd "$OUT" && i686-w64-mingw32-dlltool --deterministic-libraries -k -d ntdll-cx32.def -l libntdll-cx32.a --dllname ntdll.dll)
cat > "$OUT/ntdll-cx64.def" <<'EOF'
LIBRARY ntdll.dll
EXPORTS
  __wine_unix_call
  NtQueryVirtualMemory
EOF
(cd "$OUT" && x86_64-w64-mingw32-dlltool --deterministic-libraries -d ntdll-cx64.def -l libntdll-cx64.a --dllname ntdll.dll)

echo "[d9mtair] PE dlls (builtin file-alignment, stripped: see d9mtmetal notes)"
mkdir -p "$OUT/i386" "$OUT/x86_64"
# Fixed image bases: ld's automatic one hashes the -o path (see IMAGE_BASE in build-driver.sh).
if [ "${#D9MT_CCACHE[@]}" -gt 0 ]; then
  "${D9MT_CCACHE[@]}" i686-w64-mingw32-gcc -O2 "-ffile-prefix-map=$V2=." -I ./airlib -c ./airlib/dll.c -o "$OBJ/dll32.o"
  i686-w64-mingw32-gcc -shared -O2 -s -o "$OUT/i386/d9mtair.dll" \
    "$OBJ/dll32.o" "$OUT/libntdll-cx32.a" \
    -Wl,--file-alignment,0x1000 -Wl,--no-insert-timestamp -Wl,--image-base,0x6e000000
  "${D9MT_CCACHE[@]}" x86_64-w64-mingw32-gcc -O2 "-ffile-prefix-map=$V2=." -I ./airlib -c ./airlib/dll.c -o "$OBJ/dll64.o"
  x86_64-w64-mingw32-gcc -shared -O2 -s -o "$OUT/x86_64/d9mtair.dll" \
    "$OBJ/dll64.o" "$OUT/libntdll-cx64.a" \
    -Wl,--file-alignment,0x1000 -Wl,--no-insert-timestamp -Wl,--image-base,0x380000000
else
  i686-w64-mingw32-gcc -shared -O2 -s -ffile-prefix-map="$V2"=. -o "$OUT/i386/d9mtair.dll" \
    "$SRC/dll.c" -I "$SRC" "$OUT/libntdll-cx32.a" \
    -Wl,--file-alignment,0x1000 -Wl,--no-insert-timestamp -Wl,--image-base,0x6e000000
  x86_64-w64-mingw32-gcc -shared -O2 -s -ffile-prefix-map="$V2"=. -o "$OUT/x86_64/d9mtair.dll" \
    "$SRC/dll.c" -I "$SRC" "$OUT/libntdll-cx64.a" \
    -Wl,--file-alignment,0x1000 -Wl,--no-insert-timestamp -Wl,--image-base,0x380000000
fi
cp "$OUT/i386/d9mtair.dll" "$OUT/d9mtair32.dll"
cp "$OUT/x86_64/d9mtair.dll" "$OUT/d9mtair64.dll"

python3 "$V2/scripts/make-builtin.py" "$OUT/d9mtair32.dll" "$OUT/d9mtair64.dll"

echo "[d9mtair] import lib for d3d9.dll"
cat > "$OUT/d9mtair.def" <<'EOF'
LIBRARY d9mtair.dll
EXPORTS
  D9MTAir_UnixCall
EOF
(cd "$OUT" && i686-w64-mingw32-dlltool --deterministic-libraries -d d9mtair.def -l libd9mtair32.a --dllname d9mtair.dll)

if [ "${1:-}" = "--install" ]; then
  CX="${CX:?set CX to the Wine engine root (a dedicated copy, not CrossOver.app)}"
  BOTTLE="${BOTTLE:?set BOTTLE to the CrossOver bottle name}"
  echo "[d9mtair] installing (CrossOver dxmt dir + wine tree + bottle)"
  mkdir -p "$CX/lib/dxmt/i386-windows" "$CX/lib/dxmt/x86_64-windows" "$CX/lib/dxmt/x86_64-unix"
  cp "$OUT/d9mtair32.dll" "$CX/lib/dxmt/i386-windows/d9mtair.dll"
  cp "$OUT/d9mtair64.dll" "$CX/lib/dxmt/x86_64-windows/d9mtair.dll"
  cp "$OUT/d9mtair.so"    "$CX/lib/dxmt/x86_64-unix/d9mtair.so"
  cp "$OUT/d9mtair32.dll" "$CX/lib/wine/i386-windows/d9mtair.dll"
  cp "$OUT/d9mtair.so"    "$CX/lib/wine/i386-windows/d9mtair.so"
  cp "$OUT/d9mtair64.dll" "$CX/lib/wine/x86_64-windows/d9mtair.dll"
  cp "$OUT/d9mtair.so"    "$CX/lib/wine/x86_64-windows/d9mtair.so"
  cp "$OUT/d9mtair.so"    "$CX/lib/wine/x86_64-unix/d9mtair.so"
  BOTTLE_WIN="$HOME/Library/Application Support/CrossOver/Bottles/$BOTTLE/drive_c/windows"
  cp "$OUT/d9mtair32.dll" "$BOTTLE_WIN/syswow64/d9mtair.dll"
  cp "$OUT/d9mtair64.dll" "$BOTTLE_WIN/system32/d9mtair.dll"
  "$CX/bin/wine" --bottle "$BOTTLE" reg add \
    'HKCU\Software\Wine\DllOverrides' /v d9mtair /d builtin /f \
    >/dev/null 2>&1 || true
fi

echo "[d9mtair] done"
