#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
out="${WSE_BUILD_DIR:-$PWD/../../../.pycircuit_out/wse-lite}"
sdk="${PYC_TOOLCHAIN_ROOT:-$PWD/../../../.pycircuit_out/install}"
cmake -S . -B "$out" -G Ninja -Dpycircuit_DIR="$sdk/share/pycircuit/cmake"
cmake --build "$out" --parallel 4
ctest --test-dir "$out" --output-on-failure --no-tests=error
