#!/usr/bin/env bash
set -euo pipefail
source "$(dirname "$0")/scripts/env.sh"
if [[ ${1:-} == --no-build ]]; then
  shift
else
  bash ./build.sh
fi
case "${1:-}" in
  "") stage pypto-tests "$PYC_LOCAL_PYTHON" tests/pypto_replay.py ;;
  --case) stage pypto "$PYC_LOCAL_PYTHON" driver/pypto.py "${2:?missing case directory}/workload.json" "${@:3}" ;;
  --tasks) stage pypto "$PYC_LOCAL_PYTHON" driver/pypto.py "${2:?missing input JSON}" "${@:3}" ;;
  *) echo "usage: bash test.sh [--no-build] [--case DIR | --tasks FILE] [--trace FILE]" >&2; exit 2 ;;
esac
