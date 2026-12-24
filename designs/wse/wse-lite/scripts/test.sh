#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
root="$(cd ../../.. && pwd)"
bash scripts/build.sh
python3 scripts/verify.py

# Standalone Link and BSP checks, independent of the node programs.
out="${WSE_BUILD_DIR:-$root/.pycircuit_out/wse-lite-link}"
sdk="${PYC_TOOLCHAIN_ROOT:-$root/.pycircuit_out/install}"
cmake -S . -B "$out" -G Ninja -Dpycircuit_DIR="$sdk/share/pycircuit/cmake"
cmake --build "$out" --target gfir/gfir.json
cpp="$out/behavioral"
"$sdk/bin/pycircuit-emit" "$out/gfir/design.gfir.mlir" --input-stage gfir --target cpp > "$cpp.json"
python3 "$root/tests/compiler/lit/CodeGen/Inputs/unpack_bundle.py" "$cpp.json" "$cpp"
"${CXX:-c++}" -std=c++20 -pthread -I"$sdk/include" -I"$cpp" "$cpp/simulation_main.cpp" \
  @"$cpp/sources.rsp" "$sdk"/lib*/libpyc6_runtime.a -o "$cpp/run"
"$cpp/run" --config "$cpp/config.json" --cycles 22
