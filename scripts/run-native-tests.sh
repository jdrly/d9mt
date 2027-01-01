#!/usr/bin/env bash
# run-native-tests.sh: the native unit tests (test/native/*_test.cpp, and the scripts
# test/native/*.sh and test/native/*/run.sh that build their own) that build and run with the
# host C++ compiler (clang++ on macOS; clang++ or g++ on Linux): no Wine, no GPU, no game. Every
# other test there gets a named skip with the script or environment that runs it; a test in neither
# list fails, so the inventory can't drift.
#
#   scripts/run-native-tests.sh [--macos-only]
#
# --macos-only: only the tests that Linux can't stand in for (needs_macos below). CI runs the others
# on Linux.
#
# Never starts Wine and never stops a wineserver: ENGINE and WINEPREFIX are not read. The mingw
# tests run under Wine by hand (their source comments give the command); the dedicated scripts
# stay the canonical runners of their tests.
# Writes only under build/native-tests/. Exit status 1 if any test fails or doesn't build.
set -uo pipefail
shopt -s nullglob
HOST_OS="$(uname -s)"
MACOS_ONLY=0
case "$#:${1:-}" in
  0:) ;;
  1:--macos-only)
    [ "$HOST_OS" = Darwin ] || { echo "FATAL: --macos-only on $HOST_OS leaves out the arm64 code it is for" >&2; exit 64; }
    MACOS_ONLY=1 ;;
  *) echo "usage: scripts/run-native-tests.sh [--macos-only]" >&2; exit 64 ;;
esac
V2="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$V2/build/native-tests"
mkdir -p "$OUT"
cd "$V2" || exit 1

if [ -n "${CXX:-}" ]; then
  HOST_CXX="$CXX"
elif command -v clang++ >/dev/null 2>&1; then
  HOST_CXX="clang++"
elif command -v g++ >/dev/null 2>&1; then
  HOST_CXX="g++"
else
  echo "FATAL: need clang++ or g++" >&2
  exit 1
fi
HOST_IS_CLANG=0
if "$HOST_CXX" --version 2>/dev/null | grep -qi clang; then
  HOST_IS_CLANG=1
fi

DEFAULT_JOBS="$(getconf _NPROCESSORS_ONLN 2>/dev/null || nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)"
JOBS="${D9MT_JOBS:-$DEFAULT_JOBS}"
[[ "$JOBS" =~ ^[1-9][0-9]{0,2}$ ]] || { echo "FATAL: D9MT_JOBS must be a whole number from 1 to 999, not '$JOBS'" >&2; exit 1; }

D9MT_CCACHE=()
CCACHE_BEFORE=""
if [ -f "$V2/scripts/cache-env.sh" ]; then
  # shellcheck source=scripts/cache-env.sh
  source "$V2/scripts/cache-env.sh"
  d9mt_setup_ccache "$V2"
  CCACHE_BEFORE="$(d9mt_ccache_stats)"
fi

fails=0
listed=" "
TEST_ORDER=()
RUNNING=0

wait_slot() {
  while [ "$RUNNING" -ge "$JOBS" ]; do
    wait -n || true
    RUNNING=$((RUNNING - 1))
  done
}

DXBC_LIB="$OUT/libdxbc_ir_host.a"
DXBC_LIB_OK=0
build_dxbc_lib() {
  local objdir="$OUT/dxbc-obj"
  rm -rf "$objdir" "$DXBC_LIB" "$OUT/libdxbc_ir_host.build.log"
  mkdir -p "$objdir"
  local srcs=()
  mapfile -t srcs < <(printf '%s\n' \
    third_party/dxbc-spirv/ir/*.cpp \
    third_party/dxbc-spirv/ir/passes/*.cpp \
    third_party/dxbc-spirv/util/*.cpp | LC_ALL=C sort)
  if [ "${#srcs[@]}" -eq 0 ] || [ ! -f "${srcs[0]}" ]; then
    echo "missing third_party/dxbc-spirv sources (run scripts/fetch-deps.sh)" > "$OUT/libdxbc_ir_host.build.log"
    return 1
  fi
  local objs=()
  local src flat obj
  for src in "${srcs[@]}"; do
    flat="${src//\//_}"
    obj="$objdir/${flat}.o"
    objs+=("$obj")
    wait_slot
    (
      if ! ${D9MT_CCACHE[@]+"${D9MT_CCACHE[@]}"} "$HOST_CXX" -std=c++17 -O1 "-ffile-prefix-map=$V2=." \
           -I third_party/dxbc-spirv -c "$src" -o "$obj" 2> "$obj.log"; then
        printf '1\n' > "$obj.fail"
      fi
    ) &
    RUNNING=$((RUNNING + 1))
  done
  wait || true
  RUNNING=0
  local failed=0
  for obj in "${objs[@]}"; do
    if [ -f "$obj.fail" ] || [ ! -f "$obj" ]; then
      failed=1
      [ -f "$obj.log" ] && cat "$obj.log" >> "$OUT/libdxbc_ir_host.build.log"
    fi
  done
  if [ "$failed" -ne 0 ]; then
    rm -rf "$objdir"
    return 1
  fi
  if ! ar rcs "$DXBC_LIB" "${objs[@]}" 2>> "$OUT/libdxbc_ir_host.build.log"; then
    rm -rf "$objdir"
    return 1
  fi
  rm -rf "$objdir"
  return 0
}

if [ "$MACOS_ONLY" = 0 ] && build_dxbc_lib; then
  DXBC_LIB_OK=1
fi

is_timing_test() {
  case "$1" in
    prof_clock_test|prof_clock_test_x64|frame_cap_test|hitch_test|residency_async_release_test|residency_async_release_test_tsan) return 0 ;;
    *) return 1 ;;
  esac
}

run_host_job() {
  local n="$1" needs_dxbc="$2"; shift 2
  local cflags=() lflags=() srcs=() libs=()
  local has_debug=0 arg
  while [ "$#" -gt 0 ]; do
    arg="$1"; shift
    case "$arg" in
      -I|-isystem)
        cflags+=("$arg" "$1"); shift ;;
      -arch)
        cflags+=("$arg" "$1"); lflags+=("$arg" "$1"); shift ;;
      -g)
        has_debug=1; cflags+=("$arg"); lflags+=("$arg") ;;
      -fsanitize=*|-fno-sanitize-*|-O*|-pthread)
        cflags+=("$arg"); lflags+=("$arg") ;;
      *.a|-l*|-L*|-Wl,*)
        libs+=("$arg") ;;
      -D*|-W*|-f*|-m*)
        cflags+=("$arg") ;;
      *.cpp|*.cc|*.c)
        srcs+=("$arg") ;;
      *)
        cflags+=("$arg"); lflags+=("$arg") ;;
    esac
  done
  if [ "$HOST_OS" != Darwin ]; then
    cflags+=(-pthread)
    lflags+=(-pthread)
  fi

  local objdir="$OUT/obj/$n"
  rm -rf "${objdir:?}" "${OUT:?}/$n" "${OUT:?}/$n.build.log" "${OUT:?}/$n.log" "${OUT:?}/$n.result" "${OUT:?}/$n.rc"
  mkdir -p "$objdir"
  : > "$OUT/$n.build.log"

  if [ "$needs_dxbc" = 1 ] && [ "$DXBC_LIB_OK" != 1 ]; then
    cp "$OUT/libdxbc_ir_host.build.log" "$OUT/$n.build.log" 2>/dev/null || true
    printf '%s: FAIL (build, %s)\n' "$n" "$OUT/$n.build.log" > "$OUT/$n.result"
    printf '1\n' > "$OUT/$n.rc"
    rm -rf "$objdir"
    return
  fi

  local objs=() idx=0 src obj
  for src in "${srcs[@]}"; do
    obj="$objdir/${idx}_$(basename "$src").o"
    idx=$((idx + 1))
    if ! ${D9MT_CCACHE[@]+"${D9MT_CCACHE[@]}"} "$HOST_CXX" -std=c++17 "-ffile-prefix-map=$V2=." \
         "${cflags[@]}" -c "$src" -o "$obj" 2>> "$OUT/$n.build.log"; then
      printf '%s: FAIL (build, %s)\n' "$n" "$OUT/$n.build.log" > "$OUT/$n.result"
      printf '1\n' > "$OUT/$n.rc"
      rm -rf "$objdir"
      return
    fi
    objs+=("$obj")
  done

  if ! "$HOST_CXX" -std=c++17 "${lflags[@]}" "${objs[@]}" "${libs[@]}" -o "$OUT/$n" 2>> "$OUT/$n.build.log"; then
    printf '%s: FAIL (build, %s)\n' "$n" "$OUT/$n.build.log" > "$OUT/$n.result"
    printf '1\n' > "$OUT/$n.rc"
    rm -rf "$objdir"
    return
  fi

  if [ "$HOST_OS" = Darwin ] && [ "$has_debug" = 1 ] && command -v dsymutil >/dev/null 2>&1; then
    dsymutil "$OUT/$n" >/dev/null 2>&1 || true
  fi
  rm -rf "$objdir"

  if is_timing_test "$n"; then
    printf 'READY\n' > "$OUT/$n.rc"
    return
  fi

  # commit_guard_test leaks on purpose, as the driver does after a dropped submit. Linux's ASan
  # looks for leaks by default, macOS's doesn't.
  local asan="${ASAN_OPTIONS:-}"
  [ "$n" != commit_guard_test ] || asan="${asan:+$asan:}detect_leaks=0"
  if ASAN_OPTIONS="$asan" "$OUT/$n" > "$OUT/$n.log" 2>&1; then
    printf '%s: ok\n' "$n" > "$OUT/$n.result"
    printf '0\n' > "$OUT/$n.rc"
  else
    printf '%s: FAIL (%s)\n' "$n" "$OUT/$n.log" > "$OUT/$n.result"
    printf '1\n' > "$OUT/$n.rc"
  fi
}

# The tests of the tick clock (driver/util/util_cheap_clock.h), for arm64 and x86_64. A tick is
# CNTVCT_EL0 on arm64 and the TSC on x86, so a Linux host would leave out the first and test its
# own TSCs, which ran backwards between threads on a hosted runner.
on_macos() {
  case "$1" in
    prof_clock_test|prof_clock_test_x64) return 0 ;;
    *) return 1 ;;
  esac
}

# What a Linux run can't stand in for: the tick clock, the tests that compile an arm64 branch of the
# driver (util_bit.h, util_cheap_clock.h), and those of the bridge's own code, which only ever runs
# on macOS. A new test of either kind belongs here.
needs_macos() {
  case "$1" in
    bitvector_test|copy_split_test|cs_chunk|cs_profile_test|cs_profile_test_tsan|hitch_test) return 0 ;;
    split_cause_test|staging_window_test|stats_test|up_texmap_oom_test|vertex_stride_test) return 0 ;;
    air_checkpoint_test|heat_prof_test|metal_cache_test|present_ring_test|pso_health_test) return 0 ;;
    pso_rotation_test|pso_rotation_test_tsan|screen_test) return 0 ;;
    *) on_macos "$1" ;;
  esac
}

left_to_linux() { # <name>: with --macos-only, records the skip of a test that Linux runs
  [ "$MACOS_ONLY" = 1 ] && ! needs_macos "$1" || return 1
  printf '%s: skipped, run on Linux (--macos-only)\n' "$1" > "$OUT/$1.result"
  printf '0\n' > "$OUT/$1.rc"
}

host() { # <name> <compiler args...>
  local n="$1"; shift
  listed+="$n "
  local needs_dxbc=0 a
  for a in "$@"; do
    [ "$a" = "$DXBC_LIB" ] && needs_dxbc=1
  done
  if on_macos "$n" && [ "$HOST_OS" != Darwin ]; then
    TEST_ORDER+=("$n")
    printf '%s: skipped, run by macOS (the tick clock)\n' "$n" > "$OUT/$n.result"
    printf '0\n' > "$OUT/$n.rc"
    return
  fi
  TEST_ORDER+=("$n")
  left_to_linux "$n" && return
  wait_slot
  run_host_job "$n" "$needs_dxbc" "$@" &
  RUNNING=$((RUNNING + 1))
}

script() { # <name> <path>: a test that builds itself
  listed+="$1 "
  TEST_ORDER+=("$1")
  left_to_linux "$1" && return
  wait_slot
  rm -f "${OUT:?}/$1.result" "${OUT:?}/$1.rc"
  (
    if CXX="$HOST_CXX" "$2" > "$OUT/$1.log" 2>&1; then
      printf '%s: ok\n' "$1" > "$OUT/$1.result"
      printf '0\n' > "$OUT/$1.rc"
    else
      printf '%s: FAIL (%s)\n' "$1" "$OUT/$1.log" > "$OUT/$1.result"
      printf '1\n' > "$OUT/$1.rc"
    fi
  ) &
  RUNNING=$((RUNNING + 1))
}

skip() { # <name> <owner>
  listed+="$1 "
  echo "$1: skipped, run by $2"
}

sed -n '/^    const bool *m_metalFX/,/^    double *m_geomSeenH/p
  /^    void syncLayerGeometry/,/^    }$/ { s/) override {/) {/; p; }' \
  driver/backend/mtl_presenter_impl.cpp > "$OUT/sync.inc" || exit 1
host metalfx_geometry -g -fsanitize=address,undefined -fno-sanitize-recover=all -I "$OUT" test/native/metalfx_geometry.cpp
python3 -I test/native/commit_guard_extract.py driver/backend/mtl_context_record.cpp "$OUT/commit_guard_test.src" || exit 1
host commit_guard_test -g -fsanitize=address,undefined -fno-sanitize-recover=all -I "$OUT/commit_guard_test.src" test/native/commit_guard_test.cpp
python3 -I test/native/inpass_clear_extract.py driver/backend/mtl_context_record.cpp "$OUT/inpass_clear_test.src" || exit 1
host inpass_clear_test -g -fsanitize=address,undefined -fno-sanitize-recover=all -I "$OUT/inpass_clear_test.src" test/native/inpass_clear_test.cpp
python3 -I test/native/pass_replay_extract.py driver/backend "$OUT/pass_replay_test.src" || exit 1
host pass_replay_test -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -I "$OUT/pass_replay_test.src" test/native/pass_replay_test.cpp
host pass_replay_test_tsan -g -O1 -fsanitize=thread -I "$OUT/pass_replay_test.src" test/native/pass_replay_test.cpp
python3 -I test/native/copy_split_extract.py driver/backend "$OUT/copy_split_test.src" || exit 1
host copy_split_test -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -I "$OUT/copy_split_test.src" test/native/copy_split_test.cpp
python3 -I test/native/staging_window_extract.py driver "$OUT/staging_window_test.src" || exit 1
host staging_window_test -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -I "$OUT/staging_window_test.src" test/native/staging_window_test.cpp
python3 -I test/native/buffer_create_extract.py driver "$OUT/buffer_create_test.src" || exit 1
host buffer_create_test -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -I "$OUT/buffer_create_test.src" test/native/buffer_create_test.cpp
python3 -I test/native/up_texmap_oom_extract.py driver "$OUT/up_texmap_oom_test.src" || exit 1
host up_texmap_oom_test -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -I "$OUT/up_texmap_oom_test.src" test/native/up_texmap_oom_test.cpp
python3 -I test/native/presenter_handoff_extract.py driver/backend/mtl_presenter_impl.cpp driver/d3d9/d3d9_swapchain.cpp "$OUT/presenter_handoff_test.src" || exit 1
python3 -I test/native/format_caps_extract.py driver "$OUT/format_caps_test.src" || exit 1
host format_caps_test -g -Wno-missing-braces -fsanitize=address,undefined -fno-sanitize-recover=all -I "$OUT/format_caps_test.src" test/native/format_caps_test.cpp driver/mtl/mtl_format.cpp
host presenter_handoff_test -g -O1 -fsanitize=thread -I "$OUT/presenter_handoff_test.src" test/native/presenter_handoff_test.cpp
python3 -I test/native/vertex_stride_extract.py driver "$OUT/vertex_stride_test.src" || exit 1
host vertex_stride_test -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -I "$OUT/vertex_stride_test.src" test/native/vertex_stride_test.cpp driver/mtl/mtl_state_cache_core.cpp driver/mtl/mtl_format.cpp
# An extractor exits 2 when an anchor is missing or not unique. To test another commit, cut from its files.
mkdir -p "$OUT/upload_copy_test.src" "$OUT/wait_resource_test.src" "$OUT/sampler_lod_bias_test.src" "$OUT/null_kind_test.src" || exit 1
python3 -I test/native/upload_copy_extract.py driver/d3d9/d3d9_device.cpp "$OUT/upload_copy_test.src" || exit 1
host upload_copy_test -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -I "$OUT/upload_copy_test.src" test/native/upload_copy_test.cpp
python3 -I test/native/wait_resource_extract.py driver/d3d9/d3d9_device.cpp "$OUT/wait_resource_test.src" || exit 1
host wait_resource_test -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -I "$OUT/wait_resource_test.src" test/native/wait_resource_test.cpp
python3 -I test/native/sampler_fill_extract.py driver/backend/mtl_device_impl.cpp "$OUT/sampler_lod_bias_test.src" || exit 1
host sampler_lod_bias_test -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -I "$OUT/sampler_lod_bias_test.src" -I bridge -I driver/backend test/native/sampler_lod_bias_test.cpp
python3 -I test/native/null_kind_extract.py driver/backend/mtl_context_impl.h driver/backend/mtl_context_transfer.cpp "$OUT/null_kind_test.src" || exit 1
host null_kind_test -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -I "$OUT/null_kind_test.src" test/native/null_kind_test.cpp
python3 -I test/native/pass_barrier_extract.py driver/backend/mtl_context_transfer.cpp "$OUT/pass_barrier_test.src" || exit 1
host pass_barrier_test -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -I "$OUT/pass_barrier_test.src" test/native/pass_barrier_test.cpp
host app_profile_test -I driver/mtl test/native/app_profile_test.cpp
host attachment_opt_test -I driver/backend test/native/attachment_opt_test.cpp
host bitvector_test -g -fsanitize=address,undefined -fno-sanitize-recover=all -I driver/util test/native/bitvector_test.cpp
host block_fill_test -I driver test/native/block_fill_test.cpp
host buffer_tracking_test -I driver/d3d9 -I driver/mtl test/native/buffer_tracking_test.cpp
host canary_gate_test -I driver/backend test/native/canary_gate_test.cpp
host conditions_duplicate_operand_test -O1 -I third_party/dxbc-spirv test/native/conditions_duplicate_operand_test.cpp "$DXBC_LIB"
host conditions_signed_zero_test -O1 -I third_party/dxbc-spirv test/native/conditions_signed_zero_test.cpp "$DXBC_LIB"
host draw_bounds_test -g -fsanitize=address,undefined -fno-sanitize-recover=all -I driver/backend test/native/draw_bounds_test.cpp
python3 -I test/native/env_parsing_extract.py driver "$OUT/env_parsing_test.src" || exit 1
host env_parsing_test -g -fsanitize=address,undefined -fno-sanitize-recover=all -I "$OUT/env_parsing_test.src" -I driver/d3d9 -I driver/mtl test/native/env_parsing_test.cpp
host fan_indices_test -g -fsanitize=address,undefined -fno-sanitize-recover=all -I driver/d3d9 test/native/fan_indices_test.cpp
host ds_discard_test -g -fsanitize=address,undefined -fno-sanitize-recover=all -I driver/d3d9 test/native/ds_discard_test.cpp
host fenced_pool_test -I driver/util test/native/fenced_pool_test.cpp
host fill_mode_test -I driver/backend test/native/fill_mode_test.cpp
host frame_cap_test -I driver/d3d9 test/native/frame_cap_test.cpp
# Copied beside the stubs: a quoted include looks in the including file's folder first.
rm -rf "$OUT/fps_limiter_test.src"
mkdir -p "$OUT/fps_limiter_test.src" || exit 1
cp -R test/native/fps_limiter_stubs/. driver/util/util_fps_limiter.h driver/util/util_fps_limiter.cpp \
  driver/util/util_sleep.h driver/util/util_sleep.cpp "$OUT/fps_limiter_test.src" || exit 1
host fps_limiter_test -g -fsanitize=address,undefined -fno-sanitize-recover=all -I "$OUT/fps_limiter_test.src" -I driver/util -I driver/d3d9 test/native/fps_limiter_test.cpp
host fps_limiter_test_tsan -g -O1 -fsanitize=thread -I "$OUT/fps_limiter_test.src" -I driver/util -I driver/d3d9 test/native/fps_limiter_test.cpp
host heat_prof_test -rdynamic -I bridge/unix test/native/heat_prof_test.cpp
host hitch_test -I driver/d3d9 test/native/hitch_test.cpp
host memory_profile_test -I driver/mtl test/native/memory_profile_test.cpp
host metal_cache_test -g -fsanitize=address,undefined -fno-sanitize-recover=all -I bridge/unix -I driver/backend test/native/metal_cache_test.cpp
host pace_test -I driver/d3d9 test/native/pace_test.cpp
host present_pacing_test -g -fsanitize=address,undefined -fno-sanitize-recover=all -I driver/d3d9 test/native/present_pacing_test.cpp
host pfv_images_test -I driver/mtl test/native/pfv_images_test.cpp
host pso_gen_test -I driver/backend test/native/pso_gen_test.cpp
host pso_health_test bridge/tests/pso_health_test.c
host pso_rotation_test -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -I bridge/unix test/native/pso_rotation_test.cpp
host pso_rotation_test_tsan -g -O1 -fsanitize=thread -I bridge/unix test/native/pso_rotation_test.cpp
host prof_clock_test -I driver/backend test/native/prof_clock_test.cpp
host prof_clock_test_x64 -arch x86_64 -I driver/backend test/native/prof_clock_test.cpp
if [ "$HOST_IS_CLANG" = 1 ]; then
  host present_ring_test -I bridge/unix -I driver/d3d9 test/native/present_ring_test.cpp
else
  TEST_ORDER+=(present_ring_test)
  listed+="present_ring_test "
  printf 'present_ring_test: skipped, run by clang++ (C11 _Atomic in C++17)\n' > "$OUT/present_ring_test.result"
  printf '0\n' > "$OUT/present_ring_test.rc"
fi
host screen_test -I driver/d3d9 test/native/screen_test.cpp
host pso_buffer_layouts_test -I driver/backend test/native/pso_buffer_layouts_test.cpp
mkdir -p "$OUT/residency_async_release_test.src" || exit 1
: > "$OUT/residency_async_release_test.src/unknwn.h"
RESIDENCY_ASYNC=(-g -O1 -I "$OUT/residency_async_release_test.src" -I test/native/stubs -I driver/backend
  test/native/residency_async_release_test.cpp driver/backend/mtl_residency.cpp)
host residency_async_release_test -fsanitize=address,undefined -fno-sanitize-recover=all "${RESIDENCY_ASYNC[@]}"
host residency_async_release_test_tsan -fsanitize=thread "${RESIDENCY_ASYNC[@]}"
host rt_sample_test -I driver/util test/native/rt_sample_test.cpp
python3 -I test/native/cs_profile_extract.py driver "$OUT/cs_profile_test.src" || exit 1
: > "$OUT/cs_profile_test.src/unknwn.h"
CS_PROFILE=(-g -O1 -DWCHAR=wchar_t -I "$OUT/cs_profile_test.src" -I test/native/stubs test/native/cs_profile_test.cpp
  driver/cs/dxvk_cs.cpp)
# no vptr check: it needs the typeinfo of MtlDevice, whose sources need Wine
host cs_profile_test -fsanitize=address,undefined -fno-sanitize=vptr -fno-sanitize-recover=all "${CS_PROFILE[@]}"
host cs_profile_test_tsan -fsanitize=thread "${CS_PROFILE[@]}"
host sm3_scan_test -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all test/native/sm3_scan_test.cpp driver/mtl/mtl_state_cache_core.cpp driver/util/sha1/sha1_util.cpp driver/util/sha1/sha1.c
if echo '#include <sqlite3.h>' | "$HOST_CXX" -x c++ -E - >/dev/null 2>&1; then
  host air_checkpoint_test -g -fsanitize=address,undefined -fno-sanitize-recover=all test/native/air_checkpoint_test.cpp -lsqlite3
else
  TEST_ORDER+=(air_checkpoint_test)
  listed+="air_checkpoint_test "
  printf 'air_checkpoint_test: skipped, run by macOS (sqlite3.h)\n' > "$OUT/air_checkpoint_test.result"
  printf '0\n' > "$OUT/air_checkpoint_test.rc"
fi
host stats_test -I driver/d3d9 test/native/stats_test.cpp
host split_cause_test -g -fsanitize=address,undefined -fno-sanitize-recover=all -I driver/d3d9 test/native/split_cause_test.cpp
host upload_ring_test -I test/native/stubs -I driver/backend test/native/upload_ring_test.cpp driver/backend/mtl_ring.cpp
host texture_kind_test -I driver/backend test/native/texture_kind_test.cpp
host xfer_stats_test -g -O1 -fsanitize=thread -I driver/d3d9 test/native/xfer_stats_test.cpp
script cs_chunk test/native/cs_chunk/run.sh
script lockrect_readback test/native/lockrect_readback.sh

show_log() { # <name>: a failed test's log, which nobody can open on a CI runner
  local log="$OUT/$1.log"
  [ -n "${GITHUB_ACTIONS:-}" ] || return 0
  [ -f "$log" ] || log="$OUT/$1.build.log"
  echo "::group::$log"
  tail -n 100 "$log"
  echo "::endgroup::"
}

wait || true
RUNNING=0
for n in "${TEST_ORDER[@]}"; do
  rc="$(cat "$OUT/$n.rc" 2>/dev/null || echo 1)"
  if [ "$rc" = READY ]; then
    if "$OUT/$n" > "$OUT/$n.log" 2>&1; then
      printf '%s: ok\n' "$n" > "$OUT/$n.result"
      rc=0
    else
      printf '%s: FAIL (%s)\n' "$n" "$OUT/$n.log" > "$OUT/$n.result"
      rc=1
    fi
    printf '%s\n' "$rc" > "$OUT/$n.rc"
  fi
  if [ -f "$OUT/$n.result" ]; then
    cat "$OUT/$n.result"
    [ "$rc" = 0 ] || { fails=$((fails + 1)); show_log "$n"; }
  else
    echo "$n: FAIL (missing result)"
    fails=$((fails + 1))
  fi
done

skip fatal_log_test "scripts/test-fatal-log.sh (a mingw exe under Wine)"
skip rt_sample_wine_test "scripts/test-rt-sample.sh (a mingw exe under Wine, Apple Silicon)"
skip lifetime_check_test "hand under Wine (a mingw exe; build line in its source)"
skip submission_retire_test "hand under Wine (a mingw exe; build line in its source)"
skip submission_tracker_test "hand under Wine (a mingw exe; build line in its source)"
skip state_cache_test "scripts/test-state-cache.sh (DXVK's native headers; plain and TSan)"
skip pso_key_hash_test "scripts/test-pso-key-hash.sh (DXVK's native headers)"
skip no_fetch4_test "scripts/test-no-fetch4.sh (DXVK's native headers)"
skip residency_pso_test "scripts/test-residency.sh (DXVK's native headers; ASan/UBSan and TSan)"
skip pso_residency_test "scripts/test-residency.sh (DXVK's native headers; ASan/UBSan and TSan)"
skip submission_abandon_test "scripts/test-residency.sh (DXVK's native headers; ASan/UBSan)"
skip device_teardown_test "scripts/test-residency.sh (extracts the device destructor from mtl_device_impl.cpp; ASan/UBSan)"
skip query_getdata_test "scripts/test-query-getdata.sh (compiles d3d9_query.cpp against fakes, with planted-fault controls; ASan/UBSan)"
skip arm64ec_parity_test "scripts/test-arm64ec-parity.sh (DXVK's native headers; x86_64 and arm64)"

for f in test/native/*_test.cpp test/native/*.sh test/native/*/run.sh; do
  case "$f" in
    */run.sh) n=$(basename "$(dirname "$f")") ;;
    *) n=$(basename "${f%.*}") ;;
  esac
  case "$listed" in
    *" $n "*) ;;
    *) echo "$n: FAIL (not in this script's inventory)"; fails=$((fails + 1)) ;;
  esac
done

if [ "${#D9MT_CCACHE[@]}" -gt 0 ]; then
  d9mt_ccache_summary "$CCACHE_BEFORE"
fi

[ "$fails" -eq 0 ]
