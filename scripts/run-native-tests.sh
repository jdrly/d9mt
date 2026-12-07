#!/usr/bin/env bash
# run-native-tests.sh — the native unit tests (test/native/*_test.cpp) that build and run with the
# host's clang++: no Wine, no GPU, no game. Every other test there gets a named skip with the
# script or environment that runs it; a test in neither list fails, so the inventory can't drift.
#
#   scripts/run-native-tests.sh
#
# Never starts Wine and never stops a wineserver: ENGINE and WINEPREFIX are not read. The mingw
# tests run under Wine by hand (their source comments give the command); the dedicated scripts
# stay the canonical runners of their tests.
# Writes only under build/native-tests/. Exit status 1 if any test fails or doesn't build.
set -uo pipefail
V2="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$V2/build/native-tests"
mkdir -p "$OUT"
cd "$V2"
fails=0
listed=" "
host() { # <name> <clang++ args...>
  local n=$1; shift
  listed+="$n "
  if ! clang++ -std=c++17 "$@" -o "$OUT/$n" 2> "$OUT/$n.build.log"; then
    echo "$n: FAIL (build, $OUT/$n.build.log)"; fails=$((fails + 1)); return
  fi
  if "$OUT/$n" > "$OUT/$n.log" 2>&1; then echo "$n: ok"; else echo "$n: FAIL ($OUT/$n.log)"; fails=$((fails + 1)); fi
}
skip() { # <name> <owner>
  listed+="$1 "
  echo "$1: skipped, run by $2"
}

host app_profile_test -I driver/mtl test/native/app_profile_test.cpp
host attachment_opt_test -I driver/backend test/native/attachment_opt_test.cpp
host block_fill_test -I driver test/native/block_fill_test.cpp
host buffer_tracking_test -I driver/d3d9 -I driver/mtl test/native/buffer_tracking_test.cpp
host canary_gate_test -I driver/backend test/native/canary_gate_test.cpp
host conditions_duplicate_operand_test -O1 -I third_party/dxbc-spirv test/native/conditions_duplicate_operand_test.cpp \
  third_party/dxbc-spirv/ir/*.cpp third_party/dxbc-spirv/ir/passes/*.cpp third_party/dxbc-spirv/util/*.cpp
host conditions_signed_zero_test -O1 -I third_party/dxbc-spirv test/native/conditions_signed_zero_test.cpp \
  third_party/dxbc-spirv/ir/*.cpp third_party/dxbc-spirv/ir/passes/*.cpp third_party/dxbc-spirv/util/*.cpp
host diag_burn_test -I driver/d3d9 test/native/diag_burn_test.cpp
host diag_burn_test_x64 -arch x86_64 -I driver/d3d9 test/native/diag_burn_test.cpp
host draw_bounds_test -g -fsanitize=address,undefined -fno-sanitize-recover=all -I driver/backend test/native/draw_bounds_test.cpp
host fan_indices_test -g -fsanitize=address,undefined -fno-sanitize-recover=all -I driver/d3d9 test/native/fan_indices_test.cpp
host ds_discard_test -g -fsanitize=address,undefined -fno-sanitize-recover=all -I driver/d3d9 test/native/ds_discard_test.cpp
host fenced_pool_test -I driver/util test/native/fenced_pool_test.cpp
host fill_mode_test -I driver/backend test/native/fill_mode_test.cpp
host frame_cap_test -I driver/d3d9 test/native/frame_cap_test.cpp
host hitch_test -I driver/d3d9 test/native/hitch_test.cpp
host memory_profile_test -I driver/mtl test/native/memory_profile_test.cpp
host pace_test -I driver/d3d9 test/native/pace_test.cpp
host pfv_images_test -I driver/mtl test/native/pfv_images_test.cpp
host pso_gen_test -I driver/backend test/native/pso_gen_test.cpp
host prof_clock_test -I driver/backend test/native/prof_clock_test.cpp
host prof_clock_test_x64 -arch x86_64 -I driver/backend test/native/prof_clock_test.cpp
host present_ring_test -I bridge/unix -I driver/d3d9 test/native/present_ring_test.cpp
host screen_test -I driver/d3d9 test/native/screen_test.cpp
host pso_buffer_layouts_test -I driver/backend test/native/pso_buffer_layouts_test.cpp
host rt_sample_test -I driver/util test/native/rt_sample_test.cpp
host stats_test -I driver/d3d9 test/native/stats_test.cpp
host upload_ring_test -I test/native/stubs -I driver/backend test/native/upload_ring_test.cpp driver/backend/mtl_ring.cpp
host texture_kind_test -I driver/backend test/native/texture_kind_test.cpp
host xfer_stats_test -g -O1 -fsanitize=thread -I driver/d3d9 test/native/xfer_stats_test.cpp

skip fatal_log_test "scripts/test-fatal-log.sh (a mingw exe under Wine)"
skip rt_sample_wine_test "scripts/test-rt-sample.sh (a mingw exe under Wine, Apple Silicon)"
skip lifetime_check_test "hand under Wine (a mingw exe; build line in its source)"
skip submission_retire_test "hand under Wine (a mingw exe; build line in its source)"
skip submission_tracker_test "hand under Wine (a mingw exe; build line in its source)"
skip state_cache_test "scripts/test-state-cache.sh (DXVK's native headers; plain and TSan)"
skip pso_key_hash_test "scripts/test-pso-key-hash.sh (DXVK's native headers)"
skip residency_pso_test "scripts/test-residency.sh (DXVK's native headers; plain, ASan/UBSan and TSan)"
skip pso_residency_test "scripts/test-residency.sh (DXVK's native headers; plain, ASan/UBSan and TSan)"
skip commit_guard_test "scripts/test-residency.sh (extracts the commit path from mtl_context_record.cpp; plain and ASan/UBSan)"
skip submission_abandon_test "scripts/test-residency.sh (DXVK's native headers; plain and ASan/UBSan)"
skip device_teardown_test "scripts/test-residency.sh (extracts the device destructor from mtl_device_impl.cpp; plain and ASan/UBSan)"
skip shadow_pool_test "scripts/test-residency.sh (extracts createImageView and renameShadowTexture; plain, ASan/UBSan and TSan)"
skip upload_copy_test "scripts/test-upload-copy.sh (extracts d3d9_device.cpp; ASan/UBSan)"
skip query_getdata_test "scripts/test-query-getdata.sh (compiles d3d9_query.cpp against fakes, with planted-fault controls; ASan/UBSan)"
skip sampler_lod_bias_test "scripts/test-sampler-lod-bias.sh (extracts createSampler's fill from mtl_device_impl.cpp; ASan/UBSan)"
skip wait_resource_test "scripts/test-wait-resource.sh (extracts WaitForResource from d3d9_device.cpp; ASan/UBSan)"
skip null_kind_test "scripts/test-null-kind.sh (extracts mtl_context_impl.h and mtl_context_transfer.cpp; ASan/UBSan)"
skip pass_barrier_test "scripts/test-pass-barrier.sh (extracts emitProducerBarrier from mtl_context_transfer.cpp; ASan/UBSan)"

for f in test/native/*_test.cpp; do
  n=$(basename "$f" .cpp)
  case "$listed" in
    *" $n "*) ;;
    *) echo "$n: FAIL (not in this script's inventory)"; fails=$((fails + 1)) ;;
  esac
done
[ "$fails" -eq 0 ]
