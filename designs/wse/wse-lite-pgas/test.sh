#!/usr/bin/env bash
set -euo pipefail
source "$(dirname "$0")/scripts/env.sh"
target=soc
build=yes
selection=()
while [[ $# -gt 0 ]]; do
  case "$1" in
    --core-id) selection=(--core-id "${2:?missing Core ID}"); shift 2 ;;
    --no-build) build=no; shift ;;
    --target) target=${2:?missing target}; shift 2 ;;
    *) break ;;
  esac
done
if [[ "$build" == yes ]]; then bash ./build.sh --target "$target"; fi
case "${1:-}" in
  "")
    if (( ${#selection[@]} )); then echo "--core-id requires a case or tasks" >&2; exit 2; fi
    if [[ "$target" == soc ]]; then
      stage pypto-tests "$PYC_LOCAL_PYTHON" tests/pypto_replay.py
    fi
    stage "pto-$target" "$PYC_LOCAL_PYTHON" tests/pto_replay.py "$target" ;;
  --case|--tasks) stage pypto "$PYC_LOCAL_PYTHON" driver/pypto.py "${2:?missing input}" --target "$target" "${selection[@]}" "${@:3}" ;;
  *) echo "usage: bash test.sh [--no-build] [--target core|soc] [--case DIR | --tasks FILE] [--core-id N] [--trace FILE]" >&2; exit 2 ;;
esac
