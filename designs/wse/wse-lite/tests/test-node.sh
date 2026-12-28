#!/usr/bin/env bash
set -euo pipefail
source "$(dirname "$0")/../scripts/env.sh"
test_component() {
  local name=$1 top=$2
  shift 2
  local cpp="build/$name-generated"
  stage "$name-link" "$PYC_LOCAL_PYTHON" -m pycircuit.cli link "$@" \
    --top "$top" --target gfir -o "$PWD/build/$name-linked" --preserve-hierarchy --replace
  stage "$name-emit" bash -c '"$PYCIRCUIT_EMITTER" "build/$1-linked/design.gfir.mlir" --input-stage gfir --target cpp > "build/$1-behavioral.json"' _ "$name"
  stage "$name-unpack" "$PYC_LOCAL_PYTHON" "$PYC_LOCAL_ROOT/tests/compiler/lit/CodeGen/Inputs/unpack_bundle.py" "build/$name-behavioral.json" "$cpp"
  stage "$name-compile" "$CXX" -O2 -std=c++20 -pthread \
    -I"$PYC_LOCAL_ROOT/include" -I"$cpp" "tests/${name}_driver.cpp" @"$cpp/sources.rsp" \
    "$PYC_BUILD_DIR/runtime/libpyc6_runtime.a" -o "build/$name-driver"
  stage "$name-run" "build/$name-driver"
}
test_component memory memory.VirtualMemory "$PWD/build/units"/{config,types,memory}
test_component node node.Node "$PWD/build/units"/{config,types,align,memory,tx,rx,reduce,compute,node}
