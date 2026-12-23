#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
out="$root/.pycircuit_out/driver"
sdk=${PYC_TOOLCHAIN_ROOT:-"$root/../../../.pycircuit_out/install"}
compiler="$sdk/bin/pycircuit"
mkdir -p "$out"

"$compiler" compile -c "$root/kernel.py" --source-root "$root" --package-prefix wse \
  -o "$out/kernel" --replace
"$compiler" compile -c "$root/node.py" --source-root "$root" --package-prefix wse \
  -I "$out/kernel" -o "$out/pair" --replace
"$compiler" link "$out/kernel" "$out/pair" --top wse.node.Pair --target final \
  -o "$out/pair.ac" --replace
"$compiler" emit "$out/pair.ac" --target cpp -o "$out/cpp" --replace

cmake -S "$root/driver" -B "$out" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -Dpycircuit_DIR="$sdk/share/pycircuit/cmake"
cmake --build "$out" --target wse-pair --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-4}"
