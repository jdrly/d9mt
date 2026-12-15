#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
out=build/native-tests/bridge-bulk
mkdir -p "$out"
src=test/native/bridge_bulk
sed -n '/^MTL4ArgumentTable_initNullBindings(/,/^}/p; /^NSObject_releaseArray(/,/^}/p' bridge/winemetal_thunks.c |
  awk '/^MTL4ArgumentTable_initNullBindings/ {print "bool"} /^NSObject_releaseArray/ {print "void"} {print}' > "$out/pe.h"
sed -n '/^_MTL4ArgumentTable_initNullBindings(/,/^}/p; /^_NSObject_releaseArray(/,/^}/p' bridge/unix/winemetal_unix.c |
  awk '/^_/ {print "static int"} {print}' > "$out/unix.h"
sed -n '/^  void MtlContextImpl::initNullBindings(/,/^  }/p' driver/backend/mtl_context_record.cpp > "$out/init.h"
sed -n '/^  void RetireBatch::run()/,/^  }/p' driver/backend/mtl_device_impl.cpp > "$out/run.h"
sed -n '/static constexpr uint32_t kTableTextures /p; /struct ArgTableShadow {/,/^    };/p; /struct ArgTablePair {/,/^    };/p' \
  driver/backend/mtl_context_impl.h > "$out/pair.h"
python3 -I test/native/null_kind_extract.py driver/backend/mtl_context_impl.h driver/backend/mtl_context_transfer.cpp "$out"
flags=(-Ibridge -I"$out" -Wall -O1 -g '-fsanitize=address,undefined' -fno-sanitize-recover=all)
"${CC:-cc}" -std=gnu2x "${flags[@]}" -c "$src/calls.c" -o "$out/calls.o"
"${CXX:-c++}" -std=c++17 "${flags[@]}" "$src/bulk.cpp" "$out/calls.o" -o "$out/bulk"
"$out/bulk"
if [[ $(uname -sm) == 'Linux x86_64' ]]; then
  "${CC:-cc}" -std=gnu2x -Ibridge -I"$out" -Wall -O2 -m32 -ffreestanding -nostdlib -static "$src/wow64.c" -o "$out/wow64"
  "$out/wow64"
fi
echo 'bridge bulk: ok'
