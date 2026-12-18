#!/usr/bin/env bash
set -euo pipefail
# Configure a source checkout and its own native build before invoking a command.
cd "$(dirname "${BASH_SOURCE[0]}")/.."
export PYC_LOCAL_ROOT="${PYC_LOCAL_ROOT:-$(cd "../../.." && pwd)}"
export PYC_BUILD_DIR="${PYC_BUILD_DIR:-$PYC_LOCAL_ROOT/.pycircuit_out/build}"
export PYC_LOCAL_BUILD_DIR="$PYC_BUILD_DIR"
export PYC_LOCAL_PYTHON="${PYC_LOCAL_PYTHON:-python3}"
export PYTHONPATH="$PYC_LOCAL_ROOT/python${PYTHONPATH:+:$PYTHONPATH}"
export PYTHONDONTWRITEBYTECODE=1
export PYCIRCUIT_SOURCE_COMPILER="$PYC_BUILD_DIR/bin/pycircuit-source-unit"
export PYCIRCUIT_OPT="$PYC_BUILD_DIR/bin/pycircuit-opt"
export PYCIRCUIT_LINKER="$PYC_BUILD_DIR/bin/pycircuit-link"
export PYCIRCUIT_EMITTER="$PYC_BUILD_DIR/bin/pycircuit-emit"
export PYCIRCUIT_NATIVE_BUILD="$PYC_BUILD_DIR"
export CXX="${CXX:-c++}"
export PATH="$PYC_BUILD_DIR/bin:$PATH"
stage() { "$PYC_LOCAL_PYTHON" scripts/stage.py "$@"; }
