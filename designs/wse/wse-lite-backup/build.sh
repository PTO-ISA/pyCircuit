#!/usr/bin/env bash
set -euo pipefail
source "$(dirname "$0")/scripts/env.sh"
target=soc
if [[ ${1:-} == --target ]]; then target=${2:?missing target}; shift 2; fi
case "${1:-}" in
  ""|--emit-only) ;;
  *) echo "usage: bash build.sh [--target core|soc] [--emit-only]" >&2; exit 2 ;;
esac
cli() { stage "$1" "$PYC_LOCAL_PYTHON" -m pycircuit.cli "${@:2}"; }
out="$PWD/build"
sources=(config types core/{memory,pgas,pe,dma,core})
flags=()
case "$target" in
  core) top=core.Core; out="$out/core"; flags+=(-DWSE_CORE_ONLY) ;;
  soc) top=mesh.Mesh; sources+=(calendar/{align,tx,rx,reduce,node,calendar,reservation} soc/{router,mesh}) ;;
  *) echo "expected --target core or soc" >&2; exit 2 ;;
esac
mkdir -p "$out/units"
units=()
imports=()
for source in "${sources[@]}"; do
  unit=${source##*/}
  dir="$out/units/$unit"
  cli "compile-$unit" compile -c "$unit.py" --source-root "$(dirname "$PWD/model/$source")" "${imports[@]}" -o "$dir" --replace
  units+=("$dir")
  imports+=(-I "$dir")
done
cli link link "${units[@]}" --top "$top" --target gfir -o "$out/structured" --replace

cpp="$out/behavioral"
stage emit-cpp bash -c '"$PYCIRCUIT_EMITTER" "$1" --input-stage gfir --target cpp > "$2"' \
  _ "$out/structured/design.gfir.mlir" "$cpp.json"
stage unpack "$PYC_LOCAL_PYTHON" "$PYC_LOCAL_ROOT/tests/compiler/lit/CodeGen/Inputs/unpack_bundle.py" "$cpp.json" "$cpp"
if [[ ${1:-} == --emit-only ]]; then exit 0; fi
stage compile-driver "$CXX" "${flags[@]}" -O3 -std=c++20 -pthread -I"$PYC_LOCAL_ROOT/include" \
  -I"$cpp" driver/driver.cpp @"$cpp/sources.rsp" \
  "$PYC_BUILD_DIR/runtime/libpyc6_runtime.a" -o "$cpp/wse-task"
