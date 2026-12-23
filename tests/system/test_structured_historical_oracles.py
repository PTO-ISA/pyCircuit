"""Run migrated public-compiler oracles with the installed Structured tools."""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
from pathlib import Path

import pytest
from test_public_emit import ROOT, _install, _native

pytestmark = pytest.mark.system

FIXTURES = ROOT / "tests/compiler/lit/Source/Inputs"


def _run_oracle(tmp_path: Path, name: str, *options: str, backends=()) -> None:
    binaries = _install() / "bin"
    command = [
        sys.executable,
        str(FIXTURES / f"{name}.py"),
        "--repo",
        str(ROOT),
        "--source-compiler",
        str(binaries / "pycircuit-source-unit"),
        "--linker",
        str(binaries / "pycircuit-link"),
        "--emitter",
        str(binaries / "pycircuit-emit"),
        "--scratch",
        str(tmp_path),
        *options,
    ]
    if name != "record-projection-simplification":
        command += ["--optimizer", str(binaries / "pycircuit-opt")]
    for backend in backends:
        tool = shutil.which(
            os.environ.get("CXX", "c++") if backend == "cxx" else backend
        )
        if not tool:
            pytest.skip(f"the {name} oracle requires {backend}")
        command += [f"--{backend}", tool]
    result = subprocess.run(
        command,
        capture_output=True,
        text=True,
        cwd=ROOT,
        check=False,
        timeout=3600,
    )
    assert result.returncode == 0, result.stdout + result.stderr


THREE_BACKENDS = ("cxx", "verilator", "iverilog", "vvp")


@pytest.mark.parametrize("family", ["enum", "table-query"])
def test_historical_enum_and_table(tmp_path: Path, family: str) -> None:
    _run_oracle(
        tmp_path,
        "enum-source",
        "--semantics",
        "--case-family",
        family,
        backends=THREE_BACKENDS,
    )


def test_historical_pure_scalar_helpers(tmp_path: Path) -> None:
    _run_oracle(tmp_path, "pure-scalar-helpers", backends=THREE_BACKENDS)


def test_historical_record_projection(tmp_path: Path) -> None:
    _run_oracle(tmp_path, "record-projection-simplification", backends=THREE_BACKENDS)


def test_historical_serial_methods(tmp_path: Path) -> None:
    _run_oracle(tmp_path, "serial-method-public", backends=("cxx", "iverilog", "vvp"))


@pytest.mark.parametrize(
    "options",
    [
        pytest.param(("--query-checks", "syntax"), id="query-syntax"),
        pytest.param(("--query-checks", "admission"), id="query-admission"),
        pytest.param(("--query-checks", "resources"), id="query-resources"),
        pytest.param(("--method-checks", "publication"), id="method-publication"),
        pytest.param(("--method-checks", "admission"), id="method-admission"),
        pytest.param(("--helper-checks",), id="helper-publication"),
    ],
)
def test_historical_source_interface(tmp_path: Path, options: tuple[str, ...]) -> None:
    _run_oracle(tmp_path, "source_interface_public", *options)


@pytest.mark.parametrize(
    "name",
    ["bits-concat", "bits-popcount", "bits-count-zeros", "bits-priority-encoding"],
)
def test_historical_fixed_bits(tmp_path: Path, name: str) -> None:
    dependency_checker = _native() / "bin/pycircuit-test-field-dependencies"
    assert dependency_checker.is_file(), dependency_checker
    _run_oracle(
        tmp_path,
        name,
        "--dependency-checker",
        str(dependency_checker),
        backends=THREE_BACKENDS,
    )
