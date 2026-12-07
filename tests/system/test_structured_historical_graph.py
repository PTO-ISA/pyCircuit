"""Complete historical 14-Queue state and transaction oracle on Structured IR."""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

import pytest
from test_public_emit import ROOT, _native

pytestmark = pytest.mark.system


def test_historical_queue_graph_matches_independent_oracle(tmp_path: Path) -> None:
    verilator = shutil.which("verilator")
    cxx = shutil.which(os.environ.get("CXX", "c++"))
    if not (verilator and cxx):
        pytest.skip("the historical Queue oracle requires a C++ compiler and Verilator")
    native = _native() / "bin"
    fixture = Path(__file__).parent / "fixtures/history_routed/run.py"
    result = subprocess.run(
        [
            sys.executable,
            str(fixture),
            "--repo",
            str(ROOT),
            "--source-compiler",
            str(native / "pycircuit-source-unit"),
            "--linker",
            str(native / "pycircuit-link"),
            "--emitter",
            str(native / "pycircuit-emit"),
            "--cxx",
            cxx,
            "--verilator",
            verilator,
            "--scratch",
            str(tmp_path),
        ],
        cwd=ROOT,
        text=True,
        capture_output=True,
        check=False,
        timeout=3600,
    )
    assert result.returncode == 0, result.stdout + result.stderr
    receipt = json.loads((tmp_path / "receipt.json").read_text(encoding="utf-8"))
    module = [case for case in receipt["cases"] if case["profile"] == "module"]
    systems = [case for case in receipt["cases"] if case["profile"] == "system"]
    assert len(module) == 33
    assert sum(case["attempts"] for case in module) == 1792 * 3
    assert all(case["state_bits"] == 21934 for case in module)
    assert len(systems) == 6
