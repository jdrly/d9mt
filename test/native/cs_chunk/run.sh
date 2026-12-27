#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../../.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

touch "$out/unknwn.h"
flags=(-std=c++17 -O1 -g -pthread -fsanitize="${SANITIZER:-address,undefined}" -fno-sanitize-recover=all
  -DWCHAR=wchar_t -I "$out" -I test/native/stubs -I driver/cs -I driver/d3d9 -I driver/mtl)
sed '/DxvkCsChunkPool::DxvkCsChunkPool/,$d' driver/cs/dxvk_cs.cpp > "$out/chunk.cpp"
echo '}' >> "$out/chunk.cpp"
"${CXX:-c++}" "${flags[@]}" test/native/cs_chunk/alignment_test.cpp "$out/chunk.cpp" -o "$out/alignment"
"$out/alignment"

# before thread: that binary would hide <thread> (-I "$out")
"${CXX:-c++}" "${flags[@]}" -DULONG=unsigned -DSTDMETHODCALLTYPE= -I driver/util \
  -fno-sanitize=vptr -fno-access-control \
  test/native/cs_chunk/detach_test.cpp driver/cs/dxvk_cs.cpp -o "$out/detach"
"$out/detach"

echo 'extern unsigned notifications;' > "$out/thread.cpp"
sed 's/m_condOnAdd.notify_one()/(++notifications, m_condOnAdd.notify_one())/' \
    driver/cs/dxvk_cs.cpp >> "$out/thread.cpp"
"${CXX:-c++}" "${flags[@]}" -I driver/util -fno-sanitize=vptr test/native/cs_chunk/thread_test.cpp "$out/thread.cpp" -o "$out/thread"
"$out/thread"
