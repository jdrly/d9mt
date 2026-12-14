#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../../.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

touch "$out/unknwn.h"
sed '/DxvkCsChunkPool::DxvkCsChunkPool/,$d' driver/cs/dxvk_cs.cpp > "$out/chunk.cpp"
echo '}' >> "$out/chunk.cpp"
"${CXX:-c++}" -std=c++17 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
  -DWCHAR=wchar_t -I "$out" -I test/native/stubs -I driver/cs \
  test/native/cs_chunk/alignment_test.cpp "$out/chunk.cpp" -o "$out/test"
"$out/test"
