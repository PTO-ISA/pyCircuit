#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
out=${WSE_PTO_BUILD:-"$PWD/.pycircuit_out/pto"}
bash pto/build.sh "$out"
python3 verification/pto.py "$out" "$@"
