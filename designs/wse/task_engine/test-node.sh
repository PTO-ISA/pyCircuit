#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
if [[ ${WSE_TASK_ENV:-0} != 1 ]]; then
  export WSE_TASK_ENV=1
  exec bash ./env.sh bash ./test-node.sh
fi
stage() { "$PYC_LOCAL_PYTHON" stage.py "$@"; }
stage final-node-link "$PYC_LOCAL_PYTHON" -m pycircuit.cli link "$PWD/build/align-unit" "$PWD/build/unit" \
  --top mesh.Node --ir structured --target gfir -o "$PWD/build/node-linked" --replace
stage final-node-emit bash -c '"$PYCIRCUIT_EMITTER" build/node-linked/design.gfir.mlir --input-stage gfir --target cpp > build/node-behavioral.json'
stage final-node-unpack "$PYC_LOCAL_PYTHON" "$PYC_LOCAL_ROOT/tests/compiler/lit/CodeGen/Inputs/unpack_bundle.py" build/node-behavioral.json build/node-generated
stage final-node-compile "$CXX" -O2 -std=c++20 -pthread \
  -I"$PYC_LOCAL_ROOT/include" \
  -Ibuild/node-generated probes/node_driver.cpp @build/node-generated/sources.rsp \
  "$PYC_BUILD_DIR/runtime/libpyc6_runtime.a" -o build/node-driver
stage final-node-run build/node-driver
