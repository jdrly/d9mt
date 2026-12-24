#!/usr/bin/env bash
# ---------------------------------------------------------------------------
# build-driver.sh — compile and link d3d9.dll: the DXVK-3.0-derived D3D9 state
# tracker plus the Metal backend (v2/driver/), with mingw. Every TU must compile,
# and the Vulkan gate must pass.
#
# What compiles (CORE):
#   util/  (the DXVK support lib, Vulkan-clean)   wsi/ (win32 monitor/window)
#   cs/    (deferred-recording arena, retargeted to MtlContext)
#   mtl/   (the MtlContext seam: types, resource, context stub, format stub)
#   d3d9/  (the D3D9 frontend)   backend/ (the Metal 4 backend on the winemetal bridge)
# This mirrors build-air-compiler.sh conventions: per-TU objects, rebuilt when a
# source, header or flag changes, parallel, c++17; i686 mingw, x86_64 with ARCH=x64, or
# llvm-mingw's arm64ec with ARCH=arm64ec.
# ---------------------------------------------------------------------------
set -euo pipefail

usage() {
  cat <<'USAGE'
usage: [ARCH=x86|x64|arm64ec] scripts/build-driver.sh
  ARCH=x86      32-bit d3d9.dll in build/driver (default)
  ARCH=x64      64-bit d3d9.dll in build/driver-x64
  ARCH=arm64ec  64-bit d3d9.dll for an arm64 Wine in build/driver-arm64ec (llvm-mingw)
The script takes no arguments; docs/building.md lists the other variables.
USAGE
}
case "${1-}" in
  -h|--help) usage; exit 0 ;;
esac
[ $# -eq 0 ] || { echo "FATAL: unexpected argument '$1'" >&2; usage >&2; exit 64; }

V2="$(cd "$(dirname "$0")/.." && pwd)"
DRV="$V2/driver"
# ARCH=x64 -> 64-bit driver for 64-bit games; own build dir, x86_64 mingw.
# ARCH=arm64ec -> the 64-bit driver for an arm64 Wine; it loads d9mtmetal.dll, not winemetal.dll.
ARCH="${ARCH:-x86}"
# IMAGE_BASE: fixed, because ld's automatic base hashes the -o path, which would make the DLL
# depend on where the checkout is. Picked from ld's auto-base range, clear of Wine's fixed bases
# and of DXMT's and the bridge's DLLs (build-bridge.sh, build-d9mtair.sh).
case "$ARCH" in
  x64) BUILD="$V2/build/driver-x64"; MINGW_PREFIX=x86_64-w64-mingw32; IMAGE_BASE=0x3a0000000 ;;
  arm64ec)
    BUILD="$V2/build/driver-arm64ec"; MINGW_PREFIX=arm64ec-w64-mingw32; IMAGE_BASE=0x3a0000000
    # Only this build may see llvm-mingw: it has an x86_64-w64-mingw32-g++ too.
    [ -z "${LLVM_MINGW:-}" ] || PATH="$LLVM_MINGW/bin:$PATH" ;;
  x86) BUILD="$V2/build/driver"; MINGW_PREFIX=i686-w64-mingw32; IMAGE_BASE=0x61600000 ;;
  *) echo "FATAL: ARCH must be x86, x64 or arm64ec, not '$ARCH'" >&2; usage >&2; exit 64 ;;
esac
# D9MT_JOBS: the most compiles running at once (both batch loops below); 1 compiles one TU at a
# time, for a build that must stay within a memory budget.
JOBS="${D9MT_JOBS:-12}"
[[ "$JOBS" =~ ^[1-9][0-9]{0,2}$ ]] || { echo "FATAL: D9MT_JOBS must be a whole number from 1 to 999, not '$JOBS'" >&2; exit 1; }
if [ -n "${D3D9DEF:-}" ] && [[ "$D3D9DEF" != /* ]]; then
  D3D9DEF="$PWD/$D3D9DEF"
fi
D9MT_CCACHE=()
if [ -f "$V2/scripts/cache-env.sh" ]; then
  # shellcheck source=scripts/cache-env.sh
  source "$V2/scripts/cache-env.sh"
  d9mt_setup_ccache "$V2"
  # llvm-mingw's compilers are one shell wrapper, the same in every release
  [ "$ARCH" != arm64ec ] || export CCACHE_COMPILERTYPE=clang CCACHE_COMPILERCHECK="%compiler% --version"
fi
cd "$V2"
OBJ="$BUILD/obj"
mkdir -p "$OBJ"
# Every embedded metallib comes in two builds: one for the SDK's newest Metal language (MSL
# 4.1 / air64_v29-apple-macosx27.0.0 with Xcode 27), and a "Compat" one for the oldest macOS
# we run on (README: Requirements), which rejects the newer language. The driver loads the
# newest and falls back to Compat (MtlDeviceImpl::createShaderFunction).
MACOS_MIN="${MACOSX_DEPLOYMENT_TARGET:-26.0}"
METAL_TARGET=(-mmacosx-version-min="$MACOS_MIN")
# metal_pair <src.metal> <out> [metal flags...]: <out>.metallib (newest) and
# <out>-compat.metallib (MACOS_MIN).
metal_pair() {
  local src=$1 out=$2; shift 2
  xcrun -sdk macosx metal -O2 "$@" -c "$src" -o "$out.air"
  xcrun -sdk macosx metallib "$out.air" -o "$out.metallib"
  xcrun -sdk macosx metal -O2 "$@" -c "${METAL_TARGET[@]}" "$src" -o "$out-compat.air"
  xcrun -sdk macosx metallib "$out-compat.air" -o "$out-compat.metallib"
}
# metallib_array <name> <file>: a byte array <name> and <name>Size for the header.
metallib_array() {
  echo "static const unsigned char $1[] = {"
  xxd -i < "$2"
  echo '};'
  echo "static const unsigned long ${1}Size = sizeof($1);"
}

# xcode-select may point at CommandLineTools, which has no Metal toolchain; the
# metallib steps below would then keep stale headers. Fall back to Xcode.app.
if [ -z "${DEVELOPER_DIR:-}" ] && ! xcrun -sdk macosx --find metal >/dev/null 2>&1 \
   && [ -d /Applications/Xcode.app/Contents/Developer ]; then
  export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer
fi

# --- Fixed-function MSL ubershaders -> metallib -> embedded byte-array header --
# The full FF pipeline is AUTO-CONVERTED from DXVK 3.0's GLSL ubershaders (kept,
# lightly v2-adapted, under driver/d3d9/shaders/) rather than hand-written:
#   glslangValidator  GLSL/vert/frag -> SPIR-V
#   spirv-cross       SPIR-V -> MSL  (--msl-version 30000, entry renamed to
#                     ffVsMain/ffFsMain since Metal reserves "main")
#   post-process      pin each CBV/push/texture/sampler [[buffer/texture/sampler(n)]]
#                     index to the v2 argument-table slots (matched in
#                     d3d9_fixed_function.cpp cbvSlotMap + flushResources):
#                       VS: SpecConsts=0 ShaderData=1 ClipPlanes=2 VertexBlend=22
#                           RenderStates=20 (kPushConstantIndex)
#                       FS: SpecConsts=0 SharedData=1 RenderStates=20
#                           t2d=texture(0) tcube=8 t3d=16 (+shadow arrays 24/32, unused):
#                           stage s's texture at the slot of its kind (#152,
#                           MtlShaderFunction::ffStageTextures)
#                           samplers=sampler(0)
#   xcrun metal+metallib  MSL -> .metallib, embedded as g_ffVsMetallib/g_ffFsMetallib.
#   A second fragment shader, d3d9_fixed_function_frag_flat.frag (FF_FLAT: flat colour
#   inputs, D3DSHADE_FLAT), the same way: entry ffFsMainFlat, g_ffFsFlatMetallib.
# The committed headers record a SHA-256 of their sources; they are regenerated
# only when the sources change (not by mtime, which is arbitrary in a fresh
# clone), so a build never swaps a committed metallib for toolchain-dependent
# output by accident. METALLIB_REGEN=1 forces regeneration, e.g. after
# changing the conversion recipe below.
# The build recipe is part of the hash: changing the target regenerates the metallibs.
src_sha256() { { cat "$@"; echo "newest + compat macos-min $MACOS_MIN"; } | shasum -a 256 | cut -d' ' -f1; }
FFSHADERS="$DRV/d3d9/shaders"
FFHDR="$DRV/d3d9/d3d9_ff_metallib.h"
FFVSRC="$FFSHADERS/d3d9_fixed_function_vert.vert"
FFFSRC="$FFSHADERS/d3d9_fixed_function_frag.frag"
FFFLATSRC="$FFSHADERS/d3d9_fixed_function_frag_flat.frag"
# The FF VS is compiled with -fpreserve-invariance (its `invariant gl_Position`, as SM3
# vertex shaders' position, so FF and SM3 passes over the same geometry get the same
# depth); the flag is part of the recipe, so it's in the hash.
FFVSFLAGS=(-fpreserve-invariance)
FFHASH="$(src_sha256 "$FFVSRC" "$FFFSRC" "$FFFLATSRC" <(echo "ff vs ${FFVSFLAGS[*]}") \
           "$FFSHADERS/d3d9_fixed_function_frag.glsl" \
           "$FFSHADERS/d3d9_fixed_function_common.glsl")"
ff_stale=0
grep -q "^// sources-sha256: $FFHASH\$" "$FFHDR" 2>/dev/null || ff_stale=1
[ "${METALLIB_REGEN:-0}" = 1 ] && ff_stale=1
if [ -f "$FFVSRC" ] && [ "$ff_stale" = 1 ]; then
  if command -v glslangValidator >/dev/null && command -v spirv-cross >/dev/null && xcrun -sdk macosx --find metal >/dev/null 2>&1; then
    echo "=== [driver] convert DXVK FF GLSL -> SPIR-V -> MSL -> metallib ==="
    FFTMP="$OBJ/ff"; mkdir -p "$FFTMP"

    glslangValidator --target-env vulkan1.3 -I"$FFSHADERS" -V "$FFVSRC" -o "$FFTMP/vs.spv"
    glslangValidator --target-env vulkan1.3 -I"$FFSHADERS" -V "$FFFSRC" -o "$FFTMP/fs.spv"
    glslangValidator --target-env vulkan1.3 -I"$FFSHADERS" -V "$FFFLATSRC" -o "$FFTMP/fs_flat.spv"

    spirv-cross --msl --msl-version 30000 --rename-entry-point main ffVsMain vert \
      "$FFTMP/vs.spv" --output "$FFTMP/vs.metal"
    spirv-cross --msl --msl-version 30000 --rename-entry-point main ffFsMain frag \
      "$FFTMP/fs.spv" --output "$FFTMP/fs.metal"
    spirv-cross --msl --msl-version 30000 --rename-entry-point main ffFsMainFlat frag \
      "$FFTMP/fs_flat.spv" --output "$FFTMP/fs_flat.metal"

    # Pin resource slots. spirv-cross only emits [[buffer/texture/sampler(n)]] on
    # the entry-point signature; internal helpers take by-ref params (no attrs), so
    # these type-anchored rewrites are safe and localized.
    perl -0pi -e '
      s/(SpecConsts& \w+ )\[\[buffer\(\d+\)\]\]/${1}[[buffer(0)]]/;
      s/(ShaderData& \w+ )\[\[buffer\(\d+\)\]\]/${1}[[buffer(1)]]/;
      s/(ClipPlanes& \w+ )\[\[buffer\(\d+\)\]\]/${1}[[buffer(2)]]/;
      s/(VertexBlendData& \w+ )\[\[buffer\(\d+\)\]\]/${1}[[buffer(22)]]/;
      s/(RenderStates& \w+ )\[\[buffer\(\d+\)\]\]/${1}[[buffer(20)]]/;
    ' "$FFTMP/vs.metal"
    grep -q 'VertexBlendData& [A-Za-z0-9_]* \[\[buffer(22)\]\]' "$FFTMP/vs.metal" \
      || { echo "FATAL: FF VS VertexBlendData slot pin (buffer 22) did not apply" >&2; exit 1; }
    perl -0pi -e '
      s/(SpecConsts& \w+ )\[\[buffer\(\d+\)\]\]/${1}[[buffer(0)]]/;
      s/(SharedData& \w+ )\[\[buffer\(\d+\)\]\]/${1}[[buffer(1)]]/;
      s/(RenderStates& \w+ )\[\[buffer\(\d+\)\]\]/${1}[[buffer(20)]]/;
      s/(> t2d )\[\[texture\(\d+\)\]\]/${1}[[texture(0)]]/;
      s/(> tcube )\[\[texture\(\d+\)\]\]/${1}[[texture(8)]]/;
      s/(> t3d )\[\[texture\(\d+\)\]\]/${1}[[texture(16)]]/;
      s/(> t2dShadow )\[\[texture\(\d+\)\]\]/${1}[[texture(24)]]/;
      s/(> tcubeShadow )\[\[texture\(\d+\)\]\]/${1}[[texture(32)]]/;
      s/(> samplers )\[\[sampler\(\d+\)\]\]/${1}[[sampler(0)]]/;
    ' "$FFTMP/fs.metal" "$FFTMP/fs_flat.metal"
    for f in "$FFTMP/fs.metal" "$FFTMP/fs_flat.metal"; do
      for pin in 't2d \[\[texture(0)\]\]' 'tcube \[\[texture(8)\]\]' 't3d \[\[texture(16)\]\]'; do
        grep -q "$pin" "$f" || { echo "FATAL: FF FS texture slot pin ($pin) did not apply in $f" >&2; exit 1; }
      done
    done
    grep -q '\[\[user(locn9), flat\]\]' "$FFTMP/fs_flat.metal" && grep -q '\[\[user(locn10), flat\]\]' "$FFTMP/fs_flat.metal" \
      || { echo "FATAL: FF flat FS: the colour inputs (locn9, locn10) aren't flat" >&2; exit 1; }

    grep -q '\[\[position, invariant\]\]' "$FFTMP/vs.metal" \
      || { echo "FATAL: FF VS: spirv-cross's MSL has no [[position, invariant]]" >&2; exit 1; }
    metal_pair "$FFTMP/vs.metal" "$FFTMP/vs" "${FFVSFLAGS[@]}"
    metal_pair "$FFTMP/fs.metal" "$FFTMP/fs"
    metal_pair "$FFTMP/fs_flat.metal" "$FFTMP/fs_flat"
    {
      echo '// GENERATED by scripts/build-driver.sh: DXVK FF GLSL -> spirv-cross MSL -> metallib. DO NOT EDIT.'
      echo "// sources-sha256: $FFHASH"
      echo '#pragma once'
      echo 'namespace dxvk {'
      metallib_array g_ffVsMetallib "$FFTMP/vs.metallib"
      metallib_array g_ffVsMetallibCompat "$FFTMP/vs-compat.metallib"
      metallib_array g_ffFsMetallib "$FFTMP/fs.metallib"
      metallib_array g_ffFsMetallibCompat "$FFTMP/fs-compat.metallib"
      metallib_array g_ffFsFlatMetallib "$FFTMP/fs_flat.metallib"
      metallib_array g_ffFsFlatMetallibCompat "$FFTMP/fs_flat-compat.metallib"
      echo '}'
    } > "$FFHDR"
    echo "  -> $FFHDR ($(wc -c < "$FFHDR") bytes)"
  else
    echo "  [warn] glslang/spirv-cross/xcrun missing; keeping existing $FFHDR" >&2
    [ -f "$FFHDR" ] || { echo "FATAL: FF toolchain missing and no $FFHDR" >&2; exit 1; }
  fi
fi

# --- Meta-blit MSL -> metallib -> embedded byte-array header -------------------
# blitTextureView's sampled fullscreen-triangle pipeline (mtl_context_transfer.cpp,
# mtl_context.h §6.6). Hand-authored MSL with entry points blitVsMain/blitFsMain
# (Metal reserves "main"), embedded as g_blitMetallib. Regenerated when the
# source's SHA-256 differs from the one recorded in the header (or with
# METALLIB_REGEN=1).
BLITSRC="$DRV/backend/shaders/mtl_blit.metal"
BLITHDR="$DRV/backend/mtl_blit_metallib.h"
BLITHASH="$(src_sha256 "$BLITSRC")"
blit_stale=0
grep -q "^// sources-sha256: $BLITHASH\$" "$BLITHDR" 2>/dev/null || blit_stale=1
[ "${METALLIB_REGEN:-0}" = 1 ] && blit_stale=1
if [ -f "$BLITSRC" ] && [ "$blit_stale" = 1 ]; then
  if xcrun -sdk macosx --find metal >/dev/null 2>&1; then
    echo "=== [driver] compile meta-blit MSL -> metallib ==="
    BLITTMP="$OBJ/blit"; mkdir -p "$BLITTMP"
    metal_pair "$BLITSRC" "$BLITTMP/blit"
    {
      echo '// GENERATED by scripts/build-driver.sh: backend/shaders/mtl_blit.metal -> metallib. DO NOT EDIT.'
      echo "// sources-sha256: $BLITHASH"
      echo '#pragma once'
      echo 'namespace dxvk {'
      metallib_array g_blitMetallib "$BLITTMP/blit.metallib"
      metallib_array g_blitMetallibCompat "$BLITTMP/blit-compat.metallib"
      echo '}'
    } > "$BLITHDR"
    echo "  -> $BLITHDR ($(wc -c < "$BLITHDR") bytes)"
  else
    echo "  [warn] xcrun missing; keeping existing $BLITHDR" >&2
    [ -f "$BLITHDR" ] || { echo "FATAL: metal toolchain missing and no $BLITHDR" >&2; exit 1; }
  fi
fi

MINGW="${MINGW:-$MINGW_PREFIX-g++}"
command -v "$MINGW" >/dev/null || { echo "FATAL: need $MINGW" >&2; exit 1; }

# -O2: the release optimization level (upstream DXVK ships mingw PE builds at
# -O2). The driver shipped at -O1 until 2026-07-17 — under Rosetta translation
# un-optimized code pays double, so this is a whole-driver speedup.
# -fno-strict-aliasing: the PE<->unix boundary structs and wmtcmd stream do
# type punning that -O2's aliasing assumptions would otherwise miscompile.
# -ffile-prefix-map: no absolute build paths in __FILE__/asserts or debug info.
FLAGS=(-std=c++17 -O2 -fno-strict-aliasing -g "-ffile-prefix-map=$V2=." -DDXVK_WSI_WIN32 -Wno-unused-parameter)
if [ "$ARCH" = arm64ec ]; then
  # -ffp-contract=off: clang fuses a*b+c into one rounding on ARM, the x86 builds never do.
  # -Wno-microsoft-exception-spec: llvm-mingw declares the COM methods nothrow, DXVK's overrides
  # don't; GCC doesn't diagnose it.
  FLAGS+=(-ffp-contract=off -Wno-microsoft-exception-spec)
else
  FLAGS+=(-msse -msse2 -mfpmath=sse)
fi
# STATE_CACHE_TESTING=1: a test build of the pipeline state cache (fault injection and
# D9MT_STATE_CACHE_TEST_* switches, docs/state-cache.md); never for release.
[ "${STATE_CACHE_TESTING:-0}" = 1 ] && FLAGS+=(-DD9MT_STATE_CACHE_TESTING) && echo "=== [driver] STATE_CACHE_TESTING=1: test build ==="

# --- PROFILE_INSTRUMENT=1 — per-function CPU profiler build mode -------------
# Compiles the TUs named in INSTRUMENT_TUS with GCC -finstrument-functions
# (mingw-GCC has no clang -after-inlining variant) and adds the hook TU
# backend/mtl_instrument.cpp (itself NEVER instrumented).
# Instrumented objects get a distinct .prof-<hash>.o name so the normal build's cached
# objects — and its link input list — are byte-for-byte unaffected when the
# flag is unset. Runtime is additionally gated on D9MT_PROFILE_INSTRUMENT=1 in
# the environment (hooks return immediately otherwise).
PROFILE_INSTRUMENT="${PROFILE_INSTRUMENT:-0}"
[ "$PROFILE_INSTRUMENT" != 1 ] || [ "$ARCH" != arm64ec ] \
  || { echo "FATAL: PROFILE_INSTRUMENT=1 needs rdtsc and GCC: x86 and x64 only" >&2; exit 1; }
# INSTRUMENT_TUS: file names (no path) of the TUs to instrument, separated by spaces. The default
# is the backend's CS-thread draw loop; a front-end build names e.g. d3d9_device.cpp
# d3d9_constant_buffer.cpp d3d9_stateblock.cpp dxvk_cs.cpp (docs/configuration.md).
INSTRUMENT_TUS=" ${INSTRUMENT_TUS:-mtl_context_record.cpp mtl_context_transfer.cpp mtl_pso_cache.cpp mtl_submission.cpp mtl_device_impl.cpp mtl_ring.cpp mtl_residency.cpp} "
# GCC instruments pre-inline, so trivial getters (std::array::operator[],
# Rc<>::operator->, MtlBufferSlice::defined, ...) each cost two hook calls that
# land in their CALLER's self time (400k+ calls/10s observed in GTA IV; on the front end about
# 20 ns a call under Rosetta on an M1 with macOS 27, and 168 calls per bench_draws draw on the
# game thread before the list below grew, 2026-11-14). The exclude list is GCC's stand-in for
# clang's -finstrument-functions-after-inlining: comma-separated substrings of the qualified name
# without parameters
# (dxvk::Rc<dxvk::Foo>::operator->); mangled names never match. The first line is the backend's,
# the second the front end's and the CS chunk's trivial helpers. INSTRUMENT_EXCLUDE replaces the
# whole list.
INSTRUMENT_EXCLUDE_DEFAULT="std::,__gnu_cxx::,dxvk::Rc,MtlBufferSlice,operator->,operator new"
INSTRUMENT_EXCLUDE_DEFAULT+=",dxvk::Com<,dxvk::bit::,dxvk::Flags<,dxvk::align<,dxvk::static_item<,D3D9DeviceLock,::LockDevice,D3D9Multithread::AcquireLock,D3D9SpecData::set<,MtlRasterizerState::set,computeConstantCount,DxvkCsCmd::,DxvkCsDataBlock::,DxvkCsChunk::append,DxvkCsChunk::alloc<"
INSTRUMENT_EXCLUDE="${INSTRUMENT_EXCLUDE:-$INSTRUMENT_EXCLUDE_DEFAULT}"
# The exclude list is part of an instrumented object's name: a changed list rebuilds those objects.
PROF_SUFFIX=".prof-$(printf '%s' "$INSTRUMENT_EXCLUDE" | shasum -a 256 | cut -c1-8)"
[ "$PROFILE_INSTRUMENT" = 1 ] && echo "=== [driver] PROFILE_INSTRUMENT=1: instrumenting$INSTRUMENT_TUS(excluding $INSTRUMENT_EXCLUDE) ==="
# dxbc-spirv (sm3 IR parser) include root — the SM3->IR analysis passes
# (d3d9_shader_analysis / real d3d9_shader) include <sm3/...> and <util/...> from
# it. These are -I includes (third-party headers), exempt from the driver Vulkan
# gate, which scans driver/ only. third_party/dxbc-spirv is a symlink to the
# populated DXVK-3.0-uptsream/subprojects/dxbc-spirv submodule.
DXBC="$V2/third_party/dxbc-spirv"
if [ "${#D9MT_CCACHE[@]}" -gt 0 ]; then
  FLAGS+=(-I./third_party/dxbc-spirv)
else
  FLAGS+=(-I"$DXBC")
fi
# d3d9.dll compiles the sm3 converter: never without patches/dxbc-spirv.
bash "$V2/scripts/check-deps.sh"
# airlib/ holds the pure-C AIR compile ABI header (d9mtair.h) that the real
# shader module (d3d9_shader_compiler.cpp) marshals into. Header-only include;
# the D9MTAir* thunk symbols resolve through the winemetal import lib below.
if [ "${#D9MT_CCACHE[@]}" -gt 0 ]; then
  FLAGS+=(-I./airlib)
else
  FLAGS+=(-I"$V2/airlib")
fi

# --- CORE source list (must compile) --------------------------------------
# util: everything except TUs pulling not-yet-ported deps.
#   util_unmap.cpp        -> ../dxvk/dxvk_allocator.h (Phase C)
#   com/com_guid.cpp      -> ../../d3d11 + ../../dxgi (not ported)
#   com/com_destruction_notifier.cpp -> broken ../util/thread.h path in this layout
CORE=()
for f in "$DRV"/util/*.cpp "$DRV"/util/sync/*.cpp "$DRV"/util/log/*.cpp \
         "$DRV"/util/config/*.cpp "$DRV"/util/com/*.cpp "$DRV"/util/sha1/*.cpp; do
  case "$f" in
    */com_guid.cpp|*/com_destruction_notifier.cpp) continue ;;
  esac
  CORE+=("$f")
done
# wsi: monitor/window only (wsi_edid.cpp needs libdisplay-info — Phase C).
CORE+=("$DRV"/wsi/wsi_platform.cpp "$DRV"/wsi/win32/wsi_monitor_win32.cpp \
       "$DRV"/wsi/win32/wsi_platform_win32.cpp "$DRV"/wsi/win32/wsi_window_win32.cpp)
# cs + mtl seam.
CORE+=("$DRV"/cs/dxvk_cs.cpp)
# dxvk_allocator: the page/pool allocator backing MemoryFilePool (util_unmap.cpp).
# Vulkan-free (pure bit/page math); copied from upstream to the driver tree.
CORE+=("$DRV"/dxvk/dxvk_allocator.cpp)
CORE+=("$DRV"/mtl/mtl_context_stub.cpp "$DRV"/mtl/mtl_format.cpp \
       "$DRV"/mtl/mtl_presenter_stub.cpp "$DRV"/mtl/mtl_device_stub.cpp \
       "$DRV"/mtl/mtl_memory_profile.cpp)
# Pipeline state cache (docs/state-cache.md): file format/index core + threads.
CORE+=("$DRV"/mtl/mtl_state_cache_core.cpp "$DRV"/mtl/mtl_state_cache.cpp)
# backend/ — the real winemetal-backed Metal 3 backend (MtlContextImpl +
# device/ring/submission/pso-cache/presenter). These override the seam-base
# stub methods; the stubs still supply the MtlContext/MtlDevice base vtable
# bodies for the few methods the impl leaves to the base. mtl_pso_cache.cpp
# includes v2/bridge/winemetal.h (superset of third_party's, shared
# _WINEMETAL_H guard) for the vertex-descriptor pipeline entry (code 153,
# MTLDevice_newRenderPipelineStateWithVertexDescriptor); that import symbol
# lives in the bridge thunks and shows as an expected undefined in the
# non-fatal d3d9.dll link until a bridge import lib is wired for shipping.
CORE+=("$DRV"/backend/mtl_context_record.cpp "$DRV"/backend/mtl_context_transfer.cpp \
       "$DRV"/backend/mtl_pso_cache.cpp "$DRV"/backend/mtl_presenter_impl.cpp \
       "$DRV"/backend/mtl_device_impl.cpp "$DRV"/backend/mtl_ring.cpp \
       "$DRV"/backend/mtl_submission.cpp "$DRV"/backend/mtl_residency.cpp \
       "$DRV"/backend/mtl_lifetime.cpp)
# PROFILE_INSTRUMENT: the __cyg_profile_func_enter/exit hook TU (not instrumented).
[ "$PROFILE_INSTRUMENT" = 1 ] && CORE+=("$DRV"/backend/mtl_instrument.cpp)
# d3d9 — Phase-C ported ADAPT retypes + Phase-D neutral stubs that compile now.
#   d3d9_util        : enum-decoder retype (Vk*->Mtl*), ADAPT.
#   d3d9_names       : enum->string debug tables, KEEP (util_enum include fixed).
#   d3d9_format      : D3D9_MTL_FORMAT_MAPPING table, ADAPT.
#   d3d9_shader      : PHASE-D neutral ID3D9MetalShaderBackend (air-free).
#   d3d9_fixed_function : PHASE-D FF module-set stub (keys kept, lookup stubbed).
CORE+=("$DRV"/d3d9/d3d9_util.cpp "$DRV"/d3d9/d3d9_names.cpp \
       "$DRV"/d3d9/d3d9_format.cpp "$DRV"/d3d9/d3d9_shader.cpp \
       "$DRV"/d3d9/d3d9_shader_compiler.cpp \
       "$DRV"/d3d9/d3d9_fixed_function.cpp)
# Phase C-3 additions (compile-verified):
#   d3d9_constant_copy    : backend-neutral constant-layout/copy (0 Vk, util-only).
#   d3d9_shader_analysis  : SM3->IR analysis pass; needs -I dxbc-spirv (sm3 parser).
#     VkImageViewType -> MtlTextureViewType; the only Vk touch. dxbc-spirv headers
#     are third-party -I includes, exempt from the driver Vulkan gate.
CORE+=("$DRV"/d3d9/d3d9_constant_copy.cpp "$DRV"/d3d9/d3d9_shader_analysis.cpp)
# Phase C-6 STAGE-2 ported .cpp bodies (promoted to fatal CORE as each compiles):
CORE+=("$DRV"/d3d9/d3d9_common_buffer.cpp "$DRV"/d3d9/d3d9_common_texture.cpp)
CORE+=("$DRV"/d3d9/d3d9_buffer.cpp "$DRV"/d3d9/d3d9_surface.cpp \
       "$DRV"/d3d9/d3d9_volume.cpp "$DRV"/d3d9/d3d9_texture.cpp \
       "$DRV"/d3d9/d3d9_cursor.cpp)
CORE+=("$DRV"/d3d9/d3d9_swvp_emu.cpp "$DRV"/d3d9/d3d9_annotation.cpp)
CORE+=("$DRV"/d3d9/d3d9_query.cpp "$DRV"/d3d9/d3d9_initializer.cpp)
CORE+=("$DRV"/d3d9/d3d9_constant_buffer.cpp)
# Phase C-8 STAGE-2 bodies (compile fatal; resolve link-frontier symbols):
#   d3d9_adapter             : caps tables onto MtlAdapter/MtlDeviceInfo (MtlGpuVendor
#                              seam add; CheckDeviceVkFormat dropped, MSAA via maxSampleCount).
#   d3d9_multithread         : LockContested via sync::spin (util/sync).
#   d3d9_stateblock          : Vulkan-clean KEEP body.
#   d3d9_vertex_declaration  : Vulkan-clean KEEP body.
# d3d9_format_helpers is now a header-only neutral stub (YUV converter dead — all
# conversion formats map to MtlFormat::Invalid); its .cpp is not compiled.
CORE+=("$DRV"/d3d9/d3d9_adapter.cpp "$DRV"/d3d9/d3d9_multithread.cpp \
       "$DRV"/d3d9/d3d9_stateblock.cpp "$DRV"/d3d9/d3d9_vertex_declaration.cpp \
       "$DRV"/d3d9/d3d9_monitor.cpp)
# Phase C-9 STAGE-2: the device linchpin (semantic port onto the Mtl seam) + the
# swapchain (MtlPresenter) + interface/main (the 20 d3d9.def COM exports).
CORE+=("$DRV"/d3d9/d3d9_device.cpp "$DRV"/d3d9/d3d9_debug.cpp)
# Phase C-10 link-frontier resolvers (promoted to fatal CORE):
#   d3d9_state       : D3D9State<dynamic_item>/<static_item> ctor/dtor instantiation.
#   d3d9_options     : D3D9Options ctor ported off DxvkDevice->MtlDevice (VK_DRIVER_ID
#                      driver-quirk probe neutered — no Metal analogue).
#   d3d9_bridge      : DxvkD3D8Bridge/InterfaceBridge (VkOffset3D->MtlOrigin).
#   d3d9_window      : HookWindowProc/ResetWindowProc/D3D9WindowMessageFilter/
#                      ActivateFocusWindow used by swapchain + interface.
#   d3d9_com_guid    : minimal local logQueryInterfaceError/operator<<(GUID) firewall
#                      (util/com/com_guid.cpp stays excluded — pulls d3d11/dxgi).
CORE+=("$DRV"/d3d9/d3d9_state.cpp "$DRV"/d3d9/d3d9_options.cpp \
       "$DRV"/d3d9/d3d9_bridge.cpp "$DRV"/d3d9/d3d9_window.cpp \
       "$DRV"/d3d9/d3d9_com_guid.cpp "$DRV"/d3d9/d3d9_shader_validator.cpp)
# swapchain (MtlPresenter) + interface/main (the 20 d3d9.def COM exports).
[ -f "$DRV"/d3d9/d3d9_swapchain.cpp ] && CORE+=("$DRV"/d3d9/d3d9_swapchain.cpp)
[ -f "$DRV"/d3d9/d3d9_interface.cpp ] && CORE+=("$DRV"/d3d9/d3d9_interface.cpp)
[ -f "$DRV"/d3d9/d3d9_main.cpp ] && CORE+=("$DRV"/d3d9/d3d9_main.cpp)

echo "=== [driver] CORE compile (${#CORE[@]} TUs) ==="
OBJS=(); PIDS=(); RC=0
compile_one() {
  local src="$1" obj="$2"; shift 2
  local csrc="$src"
  [ "${#D9MT_CCACHE[@]}" -gt 0 ] && csrc="$(d9mt_relpath "$V2" "$src")"
  ${D9MT_CCACHE[@]+"${D9MT_CCACHE[@]}"} "$MINGW" "${FLAGS[@]}" "$@" -MMD -MP -MF "$obj.d" -c "$csrc" -o "$obj"
}
# wait_batch <pid>...: wait for every compile of a batch; nonzero when any of them failed. A
# single `wait <pid>...` returns only the last pid's status.
wait_batch() {
  local p rc=0
  for p in "$@"; do wait "$p" || rc=1; done
  return "$rc"
}
# The compile flags are a dependency too (-D switches such as STATE_CACHE_TESTING, -O, the
# compiler): a hash of them in $OBJ/.flags; when it changes, every object is stale. Written
# once all objects compiled, so a failed build with new flags stays all-stale.
FLAGS_HASH=$(printf '%s\n' "$MINGW" "${FLAGS[@]}" | shasum -a 256 | cut -c1-16)
FLAGS_STALE=0
[ "$(cat "$OBJ/.flags" 2>/dev/null)" = "$FLAGS_HASH" ] || FLAGS_STALE=1
[ "$FLAGS_STALE" = 1 ] && [ -f "$OBJ/.flags" ] && echo "=== [driver] compile flags changed: rebuilding every object ==="
# stale <obj> <src>: rebuild when the flags changed, the object is missing or older than its
# source or than any file its dependency file (-MMD, <obj>.d) lists, one of those files is
# gone (a header moved or deleted), or the object has no dependency file.
stale() {
  local obj="$1" src="$2" d f
  [ "$FLAGS_STALE" = 0 ] && [ -f "$obj" ] && [ -f "$obj.d" ] && [ ! "$src" -nt "$obj" ] || return 0
  # "obj: dep dep \" with continuation lines and -MP's "dep:" lines; "\ " is a space in a path
  d=$(<"$obj.d")
  d=${d//\\$'\n'/ }
  d=${d#*:}
  d=${d//\\ /$'\001'}
  local -a deps
  IFS=$' \t\n' read -r -d '' -a deps <<< "$d" || true
  for f in "${deps[@]}"; do
    case "$f" in *:) continue ;; esac
    f=${f//$'\001'/ }
    [ -e "$f" ] || return 0
    [ "$f" -nt "$obj" ] && return 0
  done
  return 1
}
# A name in INSTRUMENT_TUS that is no TU of this build would leave a profile without it.
if [ "$PROFILE_INSTRUMENT" = 1 ]; then
  for tu in $INSTRUMENT_TUS; do
    printf '%s\n' "${CORE[@]##*/}" | grep -qxF "$tu" || { echo "FATAL: INSTRUMENT_TUS: $tu is no TU of d3d9.dll" >&2; exit 1; }
  done
fi
for src in "${CORE[@]}"; do
  psuffix=""; pflags=()
  if [ "$PROFILE_INSTRUMENT" = 1 ]; then
    case "$INSTRUMENT_TUS" in
      *" $(basename "$src") "*) psuffix="$PROF_SUFFIX"; pflags=(-finstrument-functions "-finstrument-functions-exclude-function-list=$INSTRUMENT_EXCLUDE") ;;
    esac
  fi
  obj="$OBJ/$(echo "${src#$DRV/}" | tr '/' '_')$psuffix.o"
  OBJS+=("$obj")
  if stale "$obj" "$src"; then
    echo "[cc] ${src#$DRV/}${pflags[*]:+ (${pflags[*]})}"
    compile_one "$src" "$obj" ${pflags[@]+"${pflags[@]}"} & PIDS+=($!)
    if [ "${#PIDS[@]}" -ge "$JOBS" ]; then wait_batch "${PIDS[@]}" || RC=1; PIDS=(); fi
  fi
done
[ "${#PIDS[@]}" -gt 0 ] && { wait_batch "${PIDS[@]}" || RC=1; }
[ "$RC" -eq 0 ] || { echo "FATAL: CORE compile failed" >&2; exit 1; }

# sha1.c — the C SHA-1 core backing Sha1Hash (referenced by config.cpp). Compiled
# with the C compiler and folded into the archive so the link resolves it.
SHA1C_OBJ="$OBJ/util_sha1_sha1.c.o"
if stale "$SHA1C_OBJ" "$DRV/util/sha1/sha1.c"; then
  echo "[cc] util/sha1/sha1.c"
  SHA1C_SRC="$DRV/util/sha1/sha1.c"
  [ "${#D9MT_CCACHE[@]}" -gt 0 ] && SHA1C_SRC="./driver/util/sha1/sha1.c"
  ${D9MT_CCACHE[@]+"${D9MT_CCACHE[@]}"} "${MINGW/g++/gcc}" -std=c11 -O2 -g -ffile-prefix-map="$V2"=. -MMD -MP -MF "$SHA1C_OBJ.d" \
    -c "$SHA1C_SRC" -o "$SHA1C_OBJ"
fi
OBJS+=("$SHA1C_OBJ")

echo "=== [driver] archive libdriver_core.a ==="
rm -f "$BUILD/libdriver_core.a"
"$MINGW_PREFIX-ar" rcsD "$BUILD/libdriver_core.a" "${OBJS[@]}"
echo "  -> $BUILD/libdriver_core.a ($(wc -c < "$BUILD/libdriver_core.a") bytes)"

# --- Vulkan gate ------------------------------------------------------------
# ZERO Vulkan rule: no Vk* types / vulkan headers in real code. Only comment/doc
# hits, the winevulkan.dll module-presence string, and the whitelisted Phase-C
# ADAPT transitive-dep header may remain. Anything else fails the build.
echo "=== [driver] Vulkan gate ==="
WL="$V2/scripts/build-driver.vulkan-whitelist"   # one grep -E pattern per line
raw="$(grep -rnE 'vulkan|Vk[A-Z]' --include='*.h' --include='*.cpp' "$DRV" || true)"
# Strip comments from each hit line (trailing // …, block /* …, and doc * lines),
# then keep only lines whose *code* portion still holds a Vk/vulkan token. This is
# the "must return only comment/doc hits" rule: Vk in a comment passes, Vk in code
# fails. The winevulkan.dll module-presence string and whitelisted Phase-C ADAPT
# transitive-dep headers are then removed as documented exceptions.
filtered="$(printf '%s\n' "$raw" | while IFS= read -r line; do
  [ -z "$line" ] && continue
  content="${line#*:}"; content="${content#*:}"   # strip path: and linenum: prefix
  # Whole-line comments (// …, block continuation * …, /* …) are doc hits -> skip.
  printf '%s' "$content" | grep -qE '^[[:space:]]*(//|\*|/\*)' && continue
  code="${content%%//*}"                            # drop trailing // comment
  code="$(printf '%s' "$code" | sed 's:/\*.*::')"   # drop block-comment start
  printf '%s' "$code" | grep -qE 'vulkan|Vk[A-Z]' && printf '%s\n' "$line" || true
done | grep -vE 'winevulkan' || true)"
if [ -f "$WL" ]; then
  while IFS= read -r pat; do
    [ -z "$pat" ] && continue
    case "$pat" in \#*) continue ;; esac
    filtered="$(printf '%s\n' "$filtered" | grep -vE "$pat" || true)"
  done < "$WL"
fi
filtered="$(printf '%s\n' "$filtered" | grep -vE '^[[:space:]]*$' || true)"
if [ -n "$filtered" ]; then
  echo "FATAL: Vulkan gate found real-code Vk/vulkan references:" >&2
  printf '%s\n' "$filtered" >&2
  exit 1
fi
echo "  Vulkan gate: PASS (only comment/doc + whitelisted hits)"

# --- d3d9.dll link ATTEMPT (non-fatal; reports unresolved symbols) ---------
# Links libdriver_core.a + the winemetal32 import lib against the upstream d3d9.def
# exports. The COM export TUs (d3d9_main / d3d9_interface / d3d9_device …) are not
# yet ported, so this is EXPECTED to fail with undefined references until the
# device/interface graph lands — the unresolved list is the Phase-C/D worklist.
echo "=== [driver] d3d9.dll link ATTEMPT (non-fatal) ==="
# --- libdxbcsm3.a — the SM3 IR parser the analysis TUs reference -----------
# d3d9_shader_analysis references dxbc_spv::sm3::{Parser,IoMap,...}. The sm3
# parser + the ir/util .cpp it pulls compile standalone under mingw; archived so
# the linker extracts only the referenced objects (task C-4 step 6).
DXBCSM3_LIB="$BUILD/libdxbcsm3.a"
DXBCSM3_OBJ="$OBJ/dxbcsm3"
mkdir -p "$DXBCSM3_OBJ"
SM3_OBJS=(); SM3_PIDS=(); SM3_RC=0
while IFS= read -r f; do
  o="$DXBCSM3_OBJ/$(echo "${f#$DXBC/}" | tr '/' '_').o"
  SM3_OBJS+=("$o")
  if stale "$o" "$f"; then
    cf="$f"
    [ "${#D9MT_CCACHE[@]}" -gt 0 ] && cf="$(d9mt_relpath "$V2" "$f")"
    ${D9MT_CCACHE[@]+"${D9MT_CCACHE[@]}"} "$MINGW" "${FLAGS[@]}" -MMD -MP -MF "$o.d" -c "$cf" -o "$o" & SM3_PIDS+=($!)
    if [ "${#SM3_PIDS[@]}" -ge "$JOBS" ]; then wait_batch "${SM3_PIDS[@]}" || SM3_RC=1; SM3_PIDS=(); fi
  fi
done < <(find -L "$DXBC/sm3" "$DXBC/ir" "$DXBC/util" -name '*.cpp' | sort)
[ "${#SM3_PIDS[@]}" -gt 0 ] && { wait_batch "${SM3_PIDS[@]}" || SM3_RC=1; }
[ "$SM3_RC" -eq 0 ] || { echo "FATAL: libdxbcsm3 compile failed" >&2; exit 1; }
printf '%s\n' "$FLAGS_HASH" > "$OBJ/.flags"
rm -f "$DXBCSM3_LIB"
"$MINGW_PREFIX-ar" rcsD "$DXBCSM3_LIB" "${SM3_OBJS[@]}"
echo "  libdxbcsm3.a: $DXBCSM3_LIB ($(wc -c < "$DXBCSM3_LIB") bytes, ${#SM3_OBJS[@]} objs)"

# winemetal import lib: the export list is generated from the bridge headers
# (scripts/gen-bridge-def.sh, the same step build-bridge.sh runs), so the
# driver links without building the bridge first.
BRIDGE=winemetal
[ "$ARCH" != arm64ec ] || BRIDGE=d9mtmetal
WMDEF="$BUILD/$BRIDGE.def"
bash "$V2/scripts/gen-bridge-def.sh" "$BRIDGE.dll" > "$WMDEF"
WMIMP="$BUILD/lib$BRIDGE.a"
# d3d9.def: DXVK's export list (zlib, committed; undecorated, fits x86 and x64).
D3D9DEF="${D3D9DEF:-$DRV/d3d9/d3d9.def}"
if command -v "$MINGW_PREFIX-dlltool" >/dev/null && [ -f "$WMDEF" ]; then
  # From inside $BUILD with relative names: dlltool names the import library's symbols after
  # its -l path, which would put the build directory into the DLL.
  DLLTOOL_FLAGS=(--deterministic-libraries)
  [ "$ARCH" != arm64ec ] || DLLTOOL_FLAGS=(-m arm64ec)  # LLVM's: always deterministic
  (cd "$BUILD" && "$MINGW_PREFIX-dlltool" "${DLLTOOL_FLAGS[@]}" -d "${WMDEF##*/}" -l "${WMIMP##*/}" --dllname "$BRIDGE.dll") 2>/dev/null \
    && echo "  $BRIDGE import lib: $WMIMP ($(wc -c < "$WMIMP") bytes, from ${WMDEF#$V2/})"
fi
# check_pe_arch <file> <x64|x86|arm64ec>: the file is a PE image whose COFF header names that
# machine. ARM64EC images name x64's; their CHPE metadata tells them apart.
check_pe_arch() {
  local want off got
  case "$2" in x64|arm64ec) want=8664 ;; x86) want=014c ;; esac
  off="$(od -An -tu4 -j60 -N4 "$1" | tr -d '[:space:]')"   # e_lfanew
  got="$(od -An -tx2 -j"${off:-0}" -N6 "$1" | tr -d '[:space:]')"   # "PE\0\0", then Machine
  [ "$got" = "45500000$want" ] \
    || { echo "FATAL: $1 is not a PE image for $2 (signature and machine '$got', want '45500000$want')" >&2; return 1; }
  [ "$2" != arm64ec ] || python3 -I "$V2/scripts/check-arm64ec.py" "$1"
}
LINK_LOG="$BUILD/d3d9-link.log"
# Phase C-10: the link is now FATAL. The full CORE graph (device/swapchain/
# interface/main + seam resolvers) links d3d9.dll with all 20 d3d9.def exports;
# the winemetal MTLDevice_* imports resolve via the bridge import lib above.
if "$MINGW" -shared -static -static-libgcc -static-libstdc++ -o "$BUILD/d3d9.dll" \
      -Wl,--enable-stdcall-fixup -Wl,--no-insert-timestamp -Wl,--image-base,"$IMAGE_BASE" \
      "$D3D9DEF" "${OBJS[@]}" "$DXBCSM3_LIB" "$WMIMP" \
      -lgdi32 -luser32 -lole32 -lsetupapi 2>"$LINK_LOG"; then
  echo "  d3d9.dll LINKED: $BUILD/d3d9.dll ($(wc -c < "$BUILD/d3d9.dll") bytes)"
  if [ "$ARCH" != arm64ec ]; then  # check-arm64ec.py prints that build's
    nexp="$("$MINGW_PREFIX-objdump" -p "$BUILD/d3d9.dll" | grep -cE 'Export RVA' || true)"
    echo "  d3d9.dll exports (Export Address Table RVA entries): $nexp"
  fi
else
  undef="$( { grep -oE 'undefined reference to [`'"'"'"][^'"'"'\"\`]+' "$LINK_LOG" || true; } | sed 's/.*to .//' | sort -u)"
  noexp="$( { grep -oE 'cannot export [A-Za-z0-9_]+' "$LINK_LOG" || true; } | sed 's/cannot export //' | sort -u)"
  nu="$(printf '%s\n' "$undef" | grep -c . || true)"
  ne="$(printf '%s\n' "$noexp" | grep -c . || true)"
  echo "  d3d9.dll link: FAILED — $ne unexported d3d9.def entries, $nu undefined references." >&2
  echo "    --- d3d9.def exports still undefined: ---" >&2
  printf '%s\n' "$noexp" | sed 's/^/    /' >&2
  echo "    --- undefined references: ---" >&2
  printf '%s\n' "$undef" | head -40 | sed 's/^/    /' >&2
  echo "FATAL: d3d9.dll link failed" >&2
  exit 1
fi
check_pe_arch "$BUILD/d3d9.dll" "$ARCH" || exit 1

echo "=== [driver] build OK ==="
