#!/usr/bin/env bash
# test-build-args.sh: the build scripts refuse arguments and ARCH values they don't know (exit 64)
# before they write anything, and build-driver.sh's check_pe_arch tells an x64 PE image from an x86
# one. Needs no compiler: each script runs as a copy in an empty tree, so none can start a build.
set -uo pipefail
V2="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d "${TMPDIR:-/tmp}/d9mt-build-args.XXXXXX")"; trap 'rm -rf "$T"' EXIT
fails=0
check() { if [ "$2" = "$3" ]; then echo "  $1: ok"; else echo "  $1: FAIL (got '$2', want '$3')"; fails=$((fails + 1)); fi; }

mkdir "$T/scripts"
cp "$V2"/scripts/build-{driver,bridge,d9mtair,air-compiler}.sh "$T/scripts/"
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

echo "[build-args] check_pe_arch"
eval "$(sed -n '/^check_pe_arch() {/,/^}/p' "$V2/scripts/build-driver.sh")"
# the DOS header with e_lfanew = 0x80, the stub, "PE\0\0", Machine, then the optional header's magic
pe() { printf 'MZ%58s\200\0\0\0%64sPE\0\0'"$1"'%18s'"$2" '' '' '' > "$T/$3"; }
pe '\144\206' '\013\002' pe64.dll
pe '\114\001' '\013\001' pe32.dll
printf 'MZ' > "$T/short.dll"
arch() { if check_pe_arch "$T/$1" "$2" 2> /dev/null; then echo pass; else echo fail; fi; }
check "PE32+ x86_64 as x64" "$(arch pe64.dll x64)" pass
check "PE32 i386 as x86" "$(arch pe32.dll x86)" pass
check "PE32 i386 as x64" "$(arch pe32.dll x64)" fail
check "PE32+ x86_64 as x86" "$(arch pe64.dll x86)" fail
check "a truncated file as x64" "$(arch short.dll x64)" fail
echo "[build-args] $fails failure(s)"
[ "$fails" -eq 0 ]
