#!/usr/bin/env bash
set -euo pipefail
source "$(dirname "$0")/scripts/env.sh"
case "${1:-}" in
  ""|--emit-only) ;;
  *) echo "usage: bash build.sh [--emit-only]" >&2; exit 2 ;;
esac
cli() { stage "$1" "$PYC_LOCAL_PYTHON" -m pycircuit.cli "${@:2}"; }
out="$PWD/build"
mkdir -p "$out/units"
units=()
imports=()
for unit in config types align memory tx rx reduce compute node calendar router tile mesh; do
  target="$out/units/$unit"
  cli "compile-$unit" compile -c "$unit.py" --source-root "$PWD/model" "${imports[@]}" -o "$target" --replace
  units+=("$target")
  imports+=(-I "$target")
done
cli link link "${units[@]}" --top mesh.Mesh --target gfir -o "$out/structured" --preserve-hierarchy --replace

cpp="$out/behavioral"
stage emit-cpp bash -c '"$PYCIRCUIT_EMITTER" "$1" --input-stage gfir --target cpp > "$2"' \
  _ "$out/structured/design.gfir.mlir" "$cpp.json"
stage unpack "$PYC_LOCAL_PYTHON" "$PYC_LOCAL_ROOT/tests/compiler/lit/CodeGen/Inputs/unpack_bundle.py" "$cpp.json" "$cpp"
if [[ ${1:-} == --emit-only ]]; then exit 0; fi
stage compile-driver "$CXX" -O2 -std=c++20 -pthread -I"$PYC_LOCAL_ROOT/include" \
  -I"$cpp" driver/driver.cpp @"$cpp/sources.rsp" \
  "$PYC_BUILD_DIR/runtime/libpyc6_runtime.a" -o "$cpp/wse-task"
