#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
if [[ ${WSE_TASK_ENV:-0} != 1 ]]; then
  export WSE_TASK_ENV=1
  exec bash ./env.sh bash ./build.sh "$@"
fi
mkdir -p build/behavioral evidence
stage() { "$PYC_LOCAL_PYTHON" stage.py "$@"; }
stage source-align "$PYC_LOCAL_PYTHON" -m pycircuit.cli compile -c align.py \
  --source-root "$PWD" --ir sac -o "$PWD/build/align-unit" --replace
stage source "$PYC_LOCAL_PYTHON" -m pycircuit.cli compile -c mesh.py \
  --source-root "$PWD" -I "$PWD/build/align-unit" --ir sac -o "$PWD/build/unit" --replace
stage link "$PYC_LOCAL_PYTHON" -m pycircuit.cli link "$PWD/build/align-unit" "$PWD/build/unit" \
  --top mesh.Mesh --ir structured --target gfir -o "$PWD/build/structured" --replace
stage emit-behavioral bash -c '"$PYC_BUILD_DIR/bin/pycircuit-emit" build/structured/design.gfir.mlir --input-stage gfir --target cpp > build/behavioral.json'
stage unpack-behavioral "$PYC_LOCAL_PYTHON" "$PYC_LOCAL_ROOT/tests/compiler/lit/CodeGen/Inputs/unpack_bundle.py" build/behavioral.json build/behavioral
if [[ ${1:-} != --emit-only ]]; then
  stage compile-driver "$CXX" -O2 -std=c++20 -pthread \
    -I"$PYC_LOCAL_ROOT/include" \
    -Ibuild/behavioral driver.cpp @build/behavioral/sources.rsp \
    "$PYC_BUILD_DIR/runtime/libpyc6_runtime.a" -o build/behavioral/wse-task
fi
