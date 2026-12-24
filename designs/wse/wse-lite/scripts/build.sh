#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
mesh=${1:-mesh_3x3}
out="$root/.pycircuit_out/$mesh"
sdk=${PYC_TOOLCHAIN_ROOT:-"$root/../../../.pycircuit_out/install"}
compiler="$sdk/bin/pycircuit"
mkdir -p "$out"

units=()
imports=()
for name in isa router ssa sha sram bsp core node "$mesh"; do
  "$compiler" compile -c "$root/model/$name.py" --source-root "$root" --package-prefix wse \
    "${imports[@]}" -o "$out/$name" --replace
  units+=("$out/$name")
  imports+=(-I "$out/$name")
done
"$compiler" link "${units[@]}" --top "wse.model.$mesh.Mesh" --target gfir \
  -o "$out/gfir" --replace
"$sdk/bin/pycircuit-emit" "$out/gfir/design.gfir.mlir" --input-stage gfir --target cpp > "$out/cpp.json"
python3 "$root/../../../tests/compiler/lit/CodeGen/Inputs/unpack_bundle.py" "$out/cpp.json" "$out/cpp"

cmake -S "$root/scripts" -B "$out" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DWSE_MESH="$mesh" -Dpycircuit_DIR="$sdk/share/pycircuit/cmake"
cmake --build "$out" --target wse-mesh --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-4}"
