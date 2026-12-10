#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
if [[ ${WSE_TASK_ENV:-0} != 1 ]]; then
  export WSE_TASK_ENV=1
  exec bash ./env.sh bash ./test.sh "$@"
fi
if [[ ${1:-} == --no-build ]]; then
  shift
else
  bash ./build.sh
fi
"$PYC_LOCAL_PYTHON" stage.py functional build/behavioral/wse-task "$@"
