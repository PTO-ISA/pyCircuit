#!/usr/bin/env bash
set -euo pipefail
source "$(dirname "$0")/scripts/env.sh"
if [[ ${1:-} == --no-build ]]; then
  shift
else
  bash ./build.sh
fi
if [[ $# -eq 0 ]]; then
  collectives=workloads/collectives
  if [[ -n ${WSE_ACTIVE_ROWS:-} || -n ${WSE_COUNT:-} ]]; then
    collectives=build/collectives
    mkdir -p "$collectives"
    "$PYC_LOCAL_PYTHON" -m tools.generate --active-rows "${WSE_ACTIVE_ROWS:-5}" \
      --count "${WSE_COUNT:-1}" > "$collectives/workload.tsv"
    "$PYC_LOCAL_PYTHON" tools/schedule.py --shared "$collectives/workload.tsv" > "$collectives/calreg.tsv"
  fi
  stage collectives build/behavioral/wse-task --case "$collectives"
  stage multicast build/behavioral/wse-task --case workloads/multicast
  stage broadcast build/behavioral/wse-task --case workloads/broadcast
  stage allreduce build/behavioral/wse-task --case workloads/allreduce --trace build/test-allreduce.json
  stage reduction "$PYC_LOCAL_PYTHON" tests/reduction.py
  stage overlap "$PYC_LOCAL_PYTHON" tests/overlap.py
  stage ffn-allgather "$PYC_LOCAL_PYTHON" tests/ffn.py
  stage receive-fault build/behavioral/wse-task --check-fault
else
  stage functional build/behavioral/wse-task "$@"
fi
