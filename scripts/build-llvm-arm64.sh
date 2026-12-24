#!/usr/bin/env bash
# build-llvm-arm64.sh: build-llvm-unixside.sh's LLVM 15.0.7 for arm64, for the arm64 bridge
# (ARCH=arm64 scripts/build-bridge.sh), in toolchains/llvm-arm64. A script of its own because the
# other one's hash is the cache key of the x86_64 libraries, which are part of the AIR codegen id.
set -euo pipefail
[ $# -eq 0 ] || { echo "FATAL: unexpected argument '$1' (build-llvm-arm64.sh takes none)" >&2; exit 64; }
V2="$(cd "$(dirname "$0")/.." && pwd)"
export MACOSX_DEPLOYMENT_TARGET="${MACOSX_DEPLOYMENT_TARGET:-27.0}"
TC="$V2/toolchains"
mkdir -p "$TC"
if [ ! -d "$TC/llvm-project" ]; then
  echo "[llvm] cloning llvmorg-15.0.7 (shallow)"
  git clone --depth 1 --branch llvmorg-15.0.7 \
    https://github.com/llvm/llvm-project.git "$TC/llvm-project"
fi

# -ffp-contract=off: see build-bridge.sh
FLAGS="-ffile-prefix-map=$TC/llvm-project=llvm-project -ffp-contract=off"
cmake -B "$TC/llvm-build-arm64" -S "$TC/llvm-project/llvm" \
  -DCMAKE_INSTALL_PREFIX="$TC/llvm-arm64" \
  -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_OSX_DEPLOYMENT_TARGET="$MACOSX_DEPLOYMENT_TARGET" \
  -DLLVM_HOST_TRIPLE=arm64-apple-darwin \
  -DLLVM_ENABLE_ASSERTIONS=Off \
  -DLLVM_ENABLE_ZSTD=Off \
  -DLLVM_ENABLE_ZLIB=Off \
  -DLLVM_ENABLE_LIBXML2=Off \
  -DLLVM_ENABLE_TERMINFO=Off \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_FLAGS="$FLAGS" \
  -DCMAKE_CXX_FLAGS="$FLAGS" \
  -DLLVM_TARGETS_TO_BUILD="" \
  -DLLVM_BUILD_TOOLS=Off \
  -DLLVM_INCLUDE_TESTS=Off \
  -DLLVM_INCLUDE_BENCHMARKS=Off \
  -DLLVM_INCLUDE_EXAMPLES=Off \
  -G Ninja
cmake --build "$TC/llvm-build-arm64"
cmake --install "$TC/llvm-build-arm64"
echo "[llvm] done: $TC/llvm-arm64"
