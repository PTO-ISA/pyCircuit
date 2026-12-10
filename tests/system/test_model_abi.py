"""The installed Runtime header is usable by an independent C11 consumer."""

from __future__ import annotations

import shutil
import subprocess
from pathlib import Path

import pytest
import test_source_preview_workflow as preview

pytestmark = pytest.mark.system


_PROBE = r"""
#include <stddef.h>
#include "gfsim/model_api.h"

_Static_assert(PYCIRCUIT_MODEL_ABI_V1 == 1u, "unexpected API version");
_Static_assert(sizeof(PycircuitModelApiV1) == 64, "API table size");
_Static_assert(sizeof(PycircuitModelBufferV1) == 16, "borrowed buffer size");
_Static_assert(sizeof(PycircuitModelStepResultV1) == 24, "step result size");

_Static_assert(offsetof(PycircuitModelApiV1, struct_size) == 0, "struct size");
_Static_assert(offsetof(PycircuitModelApiV1, abi_version) == 4, "version");
_Static_assert(offsetof(PycircuitModelApiV1, create) == 8, "create");
_Static_assert(offsetof(PycircuitModelApiV1, destroy) == 16, "destroy");
_Static_assert(offsetof(PycircuitModelApiV1, configure_json) == 24, "configure");
_Static_assert(offsetof(PycircuitModelApiV1, reset) == 32, "reset");
_Static_assert(offsetof(PycircuitModelApiV1, step) == 40, "step");
_Static_assert(offsetof(PycircuitModelApiV1, statistics_json) == 48, "statistics");
_Static_assert(offsetof(PycircuitModelApiV1, last_error) == 56, "error");
_Static_assert(offsetof(PycircuitModelBufferV1, size) == 8, "buffer count");
_Static_assert(offsetof(PycircuitModelStepResultV1, epoch_time) == 8, "time");
_Static_assert(offsetof(PycircuitModelStepResultV1, epoch_delta) == 16, "delta");
_Static_assert(offsetof(PycircuitModelStepResultV1, reserved) == 20, "reserved");

_Static_assert(_Generic(&pycircuit_model_query_v1,
                       PycircuitModelQueryV1: 1, default: 0), "query type");

int main(void) {
  return PYCIRCUIT_MODEL_STATUS_V1_OK != 0 ||
         PYCIRCUIT_MODEL_STATUS_V1_INVALID_ARGUMENT != 1 ||
         PYCIRCUIT_MODEL_STATUS_V1_ABI_MISMATCH != 2 ||
         PYCIRCUIT_MODEL_STATUS_V1_INVALID_STATE != 3 ||
         PYCIRCUIT_MODEL_STATUS_V1_RUNTIME_FAILURE != 4 ||
         PYCIRCUIT_MODEL_STEP_V1_RUNNING != 0 ||
         PYCIRCUIT_MODEL_STEP_V1_QUIESCENT != 1 ||
         PYCIRCUIT_MODEL_STEP_V1_TERMINATED != 2 ||
         PYCIRCUIT_MODEL_STEP_V1_FAILED != 3;
}
"""


def test_installed_model_api_header_preserves_c11_types_and_layout(
    tmp_path: Path,
) -> None:
    compiler = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
    assert compiler is not None, "a C compiler is required"
    header_root = preview._runtime_prefix() / "include"
    assert (header_root / "gfsim/model_api.h").is_file(), header_root
    source = tmp_path / "layout.c"
    source.write_text(_PROBE, encoding="utf-8")
    output = tmp_path / "layout"
    for build_flags in ([], ["-DPYCIRCUIT_MODEL_BUILD"]):
        compiled = subprocess.run(
            [
                compiler,
                "-std=c11",
                "-Wall",
                "-Wextra",
                "-Werror",
                *build_flags,
                "-I",
                str(header_root),
                str(source),
                "-o",
                str(output),
            ],
            text=True,
            capture_output=True,
            check=False,
            timeout=60,
        )
        assert compiled.returncode == 0, compiled.stdout + compiled.stderr
        assert subprocess.run([str(output)], check=False, timeout=20).returncode == 0
