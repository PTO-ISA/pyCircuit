#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
out=${WSE_PTO_BUILD:-"$PWD/.pycircuit_out/pto"}
sdk=${PYC_TOOLCHAIN_ROOT:-"$PWD/../../../.pycircuit_out/install"}
bash pto/build.sh "$out"
python3 pto/driver.py pto/copy.pto pto/copy.json --importer "$out/linx-import" -o "$out/workload.json"
python3 pto/replay.py "$out/workload.json" "$out/source"
cmake -S "$out/source" -B "$out/node" -G Ninja -Dpycircuit_DIR="$sdk/share/pycircuit/cmake"
cmake --build "$out/node" --parallel 4
ctest --test-dir "$out/node" --output-on-failure --no-tests=error
python3 verification/pto.py "$out" "$@"
