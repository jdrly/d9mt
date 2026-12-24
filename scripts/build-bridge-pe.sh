#!/usr/bin/env bash
# build-bridge-pe.sh: the bridge's PE side, winemetal.dll for x86_64 and i686 (builtin-marked) and
# the import library for the driver. mingw only, so it builds on Linux too; build-bridge.sh runs
# it after winemetal.so.
#
#   ARCH=arm64ec (or arm64, as build-bridge.sh has it): for an arm64 Wine, d9mtmetal.dll as
#   ARM64EC and libd9mtmetal.a in build/bridge-arm64, with llvm-mingw (LLVM_MINGW or on PATH).
set -euo pipefail
[ $# -eq 0 ] || { echo "FATAL: unexpected argument '$1' (build-bridge-pe.sh takes none)" >&2; exit 64; }
V2="$(cd "$(dirname "$0")/.." && pwd)"
BR="$V2/bridge"
case "${ARCH:-}" in
  ''|x86|x64|x86_64) EC=0; OUT="$V2/build/bridge" ;;
  arm64|arm64ec)
    EC=1; OUT="$V2/build/bridge-arm64"
    [ -z "${LLVM_MINGW:-}" ] || PATH="$LLVM_MINGW/bin:$PATH" ;;
  *) echo "FATAL: ARCH must be unset, x86, x64 or arm64ec, not '$ARCH'" >&2; exit 64 ;;
esac
OBJ="$OUT/obj"
mkdir -p "$OBJ"
D9MT_CCACHE=()
if [ -f "$V2/scripts/cache-env.sh" ]; then
  # shellcheck source=scripts/cache-env.sh
  source "$V2/scripts/cache-env.sh"
  d9mt_setup_ccache "$V2"
fi
cd "$V2"
PE_SRC=("$BR/main.c" "$BR/winecrt0_compat.c" "$BR/winemetal_thunks.c" "$BR/airconv_thunks.c" "$BR/d9mtair_thunks.c")

if [ "$EC" = 1 ]; then
  T=arm64ec-w64-mingw32
  command -v "$T-gcc" >/dev/null || { echo "FATAL: need llvm-mingw's $T-gcc (docs/building.md)" >&2; exit 1; }
  echo "[bridge] PE d9mtmetal.dll (arm64ec)"
  mkdir -p "$OBJ/arm64ec"
  cat > "$OUT/ntdll-arm64ec.def" <<'EOF'
LIBRARY ntdll.dll
EXPORTS
  NtQueryVirtualMemory
  LdrGetDllHandle
  RtlFindExportedRoutineByName
EOF
  (cd "$OUT" && "$T-dlltool" -m arm64ec -d ntdll-arm64ec.def -l libntdll-arm64ec.a --dllname ntdll.dll)
  EC_OBJS=()
  for src in "${PE_SRC[@]}"; do
    obj="$OBJ/arm64ec/$(basename "$src").o"
    "$T-gcc" -O2 -ffp-contract=off "-ffile-prefix-map=$V2=." -I./bridge -I./airlib \
      -c "./bridge/$(basename "$src")" -o "$obj"
    EC_OBJS+=("$obj")
  done
  "$T-gcc" -shared -O2 -s -o "$OUT/d9mtmetal.dll" "${EC_OBJS[@]}" "$OUT/libntdll-arm64ec.a" \
    -Wl,--file-alignment,0x1000 -Wl,--no-insert-timestamp -Wl,--image-base,0x390000000
  python3 "$V2/scripts/make-builtin.py" "$OUT/d9mtmetal.dll"
  python3 -I "$V2/scripts/check-arm64ec.py" "$OUT/d9mtmetal.dll"
  bash "$V2/scripts/gen-bridge-def.sh" d9mtmetal.dll > "$OUT/d9mtmetal.def"
  (cd "$OUT" && "$T-dlltool" -m arm64ec -d d9mtmetal.def -l libd9mtmetal.a --dllname d9mtmetal.dll)
  exit 0
fi

echo "[bridge] ntdll import libs"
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

echo "[bridge] PE winemetal dlls"
mkdir -p "$OUT/i386" "$OUT/x86_64" "$OBJ/pe32" "$OBJ/pe64"
# Fixed image bases: ld's automatic one hashes the -o path (see IMAGE_BASE in build-driver.sh).
PE32_OBJS=()
PE64_OBJS=()
if [ "${#D9MT_CCACHE[@]}" -gt 0 ]; then
  PE_INC=(-I./bridge -I./airlib)
else
  PE_INC=(-I"$BR" -I"$V2/airlib")
fi
for src in "${PE_SRC[@]}"; do
  name="$(basename "$src").o"
  csrc="$src"
  [ "${#D9MT_CCACHE[@]}" -gt 0 ] && csrc="$(d9mt_relpath "$V2" "$src")"
  ${D9MT_CCACHE[@]+"${D9MT_CCACHE[@]}"} i686-w64-mingw32-gcc -O2 "-ffile-prefix-map=$V2=." "${PE_INC[@]}" \
    -c "$csrc" -o "$OBJ/pe32/$name"
  PE32_OBJS+=("$OBJ/pe32/$name")
  ${D9MT_CCACHE[@]+"${D9MT_CCACHE[@]}"} x86_64-w64-mingw32-gcc -O2 "-ffile-prefix-map=$V2=." "${PE_INC[@]}" \
    -c "$csrc" -o "$OBJ/pe64/$name"
  PE64_OBJS+=("$OBJ/pe64/$name")
done
i686-w64-mingw32-gcc -shared -O2 -s -o "$OUT/i386/winemetal.dll" \
  "${PE32_OBJS[@]}" "$OUT/libntdll-cx32.a" \
  -Wl,--file-alignment,0x1000 -Wl,--no-insert-timestamp -Wl,--image-base,0x6d000000
x86_64-w64-mingw32-gcc -shared -O2 -s -o "$OUT/x86_64/winemetal.dll" \
  "${PE64_OBJS[@]}" "$OUT/libntdll-cx64.a" \
  -Wl,--file-alignment,0x1000 -Wl,--no-insert-timestamp -Wl,--image-base,0x390000000
cp "$OUT/i386/winemetal.dll" "$OUT/winemetal32.dll"
cp "$OUT/x86_64/winemetal.dll" "$OUT/winemetal64.dll"

python3 "$V2/scripts/make-builtin.py" "$OUT/winemetal32.dll" "$OUT/winemetal64.dll"

echo "[bridge] import lib for the driver"
bash "$V2/scripts/gen-bridge-def.sh" > "$OUT/winemetal.def"
echo "  $(grep -c '^  ' "$OUT/winemetal.def") exports -> $OUT/winemetal.def"
(cd "$OUT" && i686-w64-mingw32-dlltool --deterministic-libraries -d winemetal.def -l libwinemetal32.a --dllname winemetal.dll)
