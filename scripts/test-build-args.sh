#!/usr/bin/env bash
# test-build-args.sh: the build scripts refuse arguments and ARCH values they don't know (exit 64)
# before they write anything, and build-driver.sh's check_pe_arch tells x64, x86 and ARM64EC PE
# images apart. Needs no compiler: each script runs as a copy in an empty tree, so none can start a build.
set -uo pipefail
V2="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d "${TMPDIR:-/tmp}/d9mt-build-args.XXXXXX")"; trap 'rm -rf "$T"' EXIT
fails=0
check() { if [ "$2" = "$3" ]; then echo "  $1: ok"; else echo "  $1: FAIL (got '$2', want '$3')"; fails=$((fails + 1)); fi; }

mkdir "$T/scripts"
cp "$V2"/scripts/build-{driver,bridge,bridge-pe,d9mtair,air-compiler,llvm-arm64}.sh "$T/scripts/"
# rc <ARCH> <script> [arg...]: its exit status, and "wrote" if it made a build directory
rc() {
  local arch=$1 s=$2 rc=0; shift 2
  env ARCH="$arch" "$BASH" "$T/scripts/$s" "$@" > "$T/out" 2> "$T/err" || rc=$?
  [ ! -e "$T/build" ] || { rc="$rc, wrote"; rm -rf "$T/build"; }
  echo "$rc"
}
echo "[build-args] arguments and ARCH"
check "build-driver.sh --arch x64" "$(rc x86 build-driver.sh --arch x64)" 64
check "its message names ARCH=x86|x64" "$(grep -c 'ARCH=x86|x64' "$T/err")" 1
check "ARCH=amd64 build-driver.sh" "$(rc amd64 build-driver.sh)" 64
check "build-driver.sh --help" "$(rc x86 build-driver.sh --help)" 0
check "its usage is on stdout" "$(grep -c '^usage:' "$T/out")" 1
check "build-bridge.sh --arch x64" "$(rc x86 build-bridge.sh --arch x64)" 64
check "build-air-compiler.sh --arch x64" "$(rc x86 build-air-compiler.sh --arch x64)" 64
check "build-d9mtair.sh --arch x64" "$(rc x86 build-d9mtair.sh --arch x64)" 64
check "build-d9mtair.sh --install x64" "$(rc x86 build-d9mtair.sh --install x64)" 64
check "build-llvm-arm64.sh --arch x64" "$(rc x86 build-llvm-arm64.sh --arch x64)" 64
for s in build-bridge.sh build-bridge-pe.sh build-d9mtair.sh; do
  check "ARCH=amd64 $s" "$(rc amd64 $s)" 64
done
check "ARCH=arm64ec build-bridge.sh (its PE side's name)" "$(rc arm64ec build-bridge.sh)" 64
check "ARCH=arm64 build-d9mtair.sh --install" "$(rc arm64 build-d9mtair.sh --install)" 64

echo "[build-args] check_pe_arch"
eval "$(sed -n '/^check_pe_arch() {/,/^}/p' "$V2/scripts/build-driver.sh")"
# the DOS header with e_lfanew = 0x80, the stub, "PE\0\0", Machine, then the optional header's magic
pe() { printf 'MZ%58s\200\0\0\0%64sPE\0\0'"$1"'%18s'"$2" '' '' '' > "$T/$3"; }
pe '\144\206' '\013\002' pe64.dll
pe '\114\001' '\013\001' pe32.dll
printf 'MZ' > "$T/short.dll"
arch() { if check_pe_arch "$T/$1" "$2" > /dev/null 2>&1; then echo pass; else echo fail; fi; }
check "PE32+ x86_64 as x64" "$(arch pe64.dll x64)" pass
check "PE32 i386 as x86" "$(arch pe32.dll x86)" pass
check "PE32 i386 as x64" "$(arch pe32.dll x64)" fail
check "PE32+ x86_64 as x86" "$(arch pe64.dll x86)" fail
check "a truncated file as x64" "$(arch short.dll x64)" fail
# pe_ec <CHPE metadata pointer> <file>: a PE32+ x86_64 image with one section, which holds the load config
pe_ec() {
  python3 -I - "$1" "$T/$2" <<'EOF'
import struct, sys
d = bytearray(0x600)
d[:2] = b'MZ'; struct.pack_into('<I', d, 0x3C, 0x80)
d[0x80:0x84] = b'PE\0\0'
struct.pack_into('<HH12xH', d, 0x84, 0x8664, 1, 0xF0)
struct.pack_into('<H', d, 0x98, 0x20B)
struct.pack_into('<I', d, 0x98 + 108, 16)
struct.pack_into('<II', d, 0x98 + 112 + 8 * 10, 0x1000, 0x140)
struct.pack_into('<IIII', d, 0x188 + 8, 0x400, 0x1000, 0x400, 0x200)
struct.pack_into('<I', d, 0x200, 0x140)
struct.pack_into('<Q', d, 0x200 + 0xC8, int(sys.argv[1], 0))
open(sys.argv[2], 'wb').write(d)
EOF
}
pe_ec 0x180001200 ec.dll
pe_ec 0 not-ec.dll
check "ARM64EC as arm64ec" "$(arch ec.dll arm64ec)" pass
check "x86_64 without CHPE metadata as arm64ec" "$(arch not-ec.dll arm64ec)" fail
check "x86_64 without a load config as arm64ec" "$(arch pe64.dll arm64ec)" fail
check "PE32 i386 as arm64ec" "$(arch pe32.dll arm64ec)" fail
echo "[build-args] $fails failure(s)"
[ "$fails" -eq 0 ]
