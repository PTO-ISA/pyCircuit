#!/usr/bin/env bash
set -euo pipefail
: "${PTOAS_ROOT:?Set PTOAS_ROOT to the PTOAS source tree}"
: "${LLVM_ROOT:?Set LLVM_ROOT to an LLVM installation with MLIR}"
root="$(cd "$(dirname "$0")/.." && pwd)"
out=${1:-"$root/.pycircuit_out/pto"}
sdk=${PYC_TOOLCHAIN_ROOT:-"$root/../../../.pycircuit_out/install"}
compiler="$sdk/bin/pycircuit"
mkdir -p "$out"

# Build the fixed hardware independently of any Linx program or deployment.
"$compiler" compile -c "$root/kernel.py" --source-root "$root" --package-prefix wse \
  -o "$out/kernel" --replace
"$compiler" compile -c "$root/node.py" --source-root "$root" --package-prefix wse \
  -I "$out/kernel" -o "$out/pair" --replace
"$compiler" link "$out/kernel" "$out/pair" --top wse.node.Pair --target final \
  -o "$out/pair.ac" --replace
"$compiler" emit "$out/pair.ac" --target cpp -o "$out/cpp" --replace

cmake -S "$root/pto" -B "$out" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -Dpycircuit_DIR="$sdk/share/pycircuit/cmake" -DPTOAS_ROOT:PATH="$PTOAS_ROOT" \
  -DLLVM_DIR="$LLVM_ROOT/lib/cmake/llvm" -DMLIR_DIR="$LLVM_ROOT/lib/cmake/mlir"
cmake --build "$out" --target linx-import wse-pair --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-4}"
