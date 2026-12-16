#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../../.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

touch "$out/unknwn.h"
flags=(-std=c++17 -O1 -g -pthread -fsanitize="${SANITIZER:-address,undefined}" -fno-sanitize-recover=all
  -DWCHAR=wchar_t -I "$out" -I test/native/stubs -I driver/cs -I driver/d3d9 -I driver/mtl)
sed '/mtl_context.h/d; /enum class DxvkCsQueue/,$d' driver/cs/dxvk_cs.h > "$out/chunk.inc"
sed -n '/DxvkCsChunk::DxvkCsChunk()/,/DxvkCsThread::DxvkCsThread(/ { /DxvkCsThread::DxvkCsThread(/!p; }' driver/cs/dxvk_cs.cpp >> "$out/chunk.inc"
echo '}' >> "$out/chunk.inc"
sed -n '/template<typename M, bool AllowFlush = true/,/void EmitCsChunk(/ { /void EmitCsChunk(/!p; }' driver/d3d9/d3d9_device.h > "$out/push.inc"
sed -n '/if (m_csBatch.type == D3D9CmdType::Draw)/,/new (m_csData->first())/p' driver/d3d9/d3d9_device.cpp > "$out/draw.inc"
sed -n '/if (m_csBatch.type == D3D9CmdType::DrawIndexed)/,/new (m_csData->first())/p' driver/d3d9/d3d9_device.cpp > "$out/indexed.inc"
"${CXX:-c++}" "${flags[@]}" test/native/cs_chunk/retry_test.cpp -o "$out/retry"
"$out/retry"

sed '/DxvkCsChunkPool::DxvkCsChunkPool/,$d' driver/cs/dxvk_cs.cpp > "$out/chunk.cpp"
echo '}' >> "$out/chunk.cpp"
"${CXX:-c++}" "${flags[@]}" test/native/cs_chunk/alignment_test.cpp "$out/chunk.cpp" -o "$out/alignment"
"$out/alignment"

echo '#include <atomic>
extern unsigned notifications;
extern std::atomic<unsigned> syncNotifications;' > "$out/thread.cpp"
sed -e 's/m_condOnAdd.notify_one()/(++notifications, m_condOnAdd.notify_one())/' \
    -e 's/m_condOnSync.notify_all()/(syncNotifications.fetch_add(1u, std::memory_order_relaxed), m_condOnSync.notify_all())/' \
    driver/cs/dxvk_cs.cpp >> "$out/thread.cpp"
"${CXX:-c++}" "${flags[@]}" -I driver/util -fno-sanitize=vptr test/native/cs_chunk/thread_test.cpp "$out/thread.cpp" -o "$out/thread"
"$out/thread"
