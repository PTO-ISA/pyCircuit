#!/usr/bin/env bash
set -euo pipefail
: "${PTOAS_ROOT:?Set PTOAS_ROOT to the PTOAS source tree}"
: "${LLVM_ROOT:?Set LLVM_ROOT to an LLVM installation with MLIR}"
out=${1:?usage: bash pto/build.sh BUILD_DIR}
cmake -S "$(dirname "$0")" -B "$out" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DPTOAS_ROOT:PATH="$PTOAS_ROOT" -DLLVM_DIR="$LLVM_ROOT/lib/cmake/llvm" \
  -DMLIR_DIR="$LLVM_ROOT/lib/cmake/mlir"
cmake --build "$out" --target linx-import --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-4}"
