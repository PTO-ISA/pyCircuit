"""Exercise the shared source Rule writer budgets through the native optimizer."""

from __future__ import annotations

import os
import subprocess
from pathlib import Path

import pytest
from pycircuit._source_capture import _capture_source_file
from pycircuit._source_transport import _emit_source_transport
from test_public_emit import _environment, _native

pytestmark = pytest.mark.system

HEADER = """import pycircuit as ac

@ac.struct
class Out:
    value: ac.u8

"""


def _writer_rules(count: int, *, conditional: bool) -> str:
    if conditional:
        body = "(value, data, enable):\n    if enable:\n        value = data\n"
    else:
        body = "(value, data):\n    value = data\n"
    return "".join(f"@ac.rule\ndef put{i}{body}" for i in range(count))


def _analyze(path: Path, source: str) -> subprocess.CompletedProcess[str]:
    path.write_text(source, encoding="utf-8")
    capture = _emit_source_transport(_capture_source_file(path, source_root=path.parent))
    return subprocess.run(
        [
            _native() / "bin" / "pycircuit-opt",
            "--ac-analyze-rule-writes",
            "-o",
            os.devnull,
        ],
        input=capture,
        env=_environment(),
        text=True,
        capture_output=True,
        check=False,
        timeout=120,
    )


@pytest.mark.parametrize("overflow", (False, True), ids=("exact-cap", "one-past"))
def test_pending_writer_pair_cap(tmp_path: Path, overflow: bool) -> None:
    lines = [
        HEADER,
        _writer_rules(160, conditional=True),
        "@ac.module\ndef Top(p: ac.u1, data: ac.u8) -> Out:\n",
    ]
    lines.extend(f"    v{i}: ac.u8 = 0\n" for i in range(12))
    # C(128, 2) + C(11, 2) + 9 * C(2, 2) = 8192 independent obligations.
    writer = 0
    for owner, writes in enumerate([128, 11] + [2] * (10 if overflow else 9)):
        for _ in range(writes):
            lines.append(f"    put{writer}(v{owner}, data, p)\n")
            writer += 1
    lines.append("    return Out(value=v0)\n")
    result = _analyze(tmp_path / "pairs.py", "".join(lines))
    assert result.returncode == int(overflow), result.stderr
    if overflow:
        assert "pending pair budget exhausted" in result.stderr
    else:
        assert "collected 8192 overlapping writer pairs" in result.stderr


@pytest.mark.parametrize("modules", (1, 4), ids=("fits", "shared-cap"))
def test_source_writer_work_cap_includes_unused_modules(
    tmp_path: Path, modules: int
) -> None:
    lines = [HEADER, _writer_rules(1000, conditional=False)]
    for ordinal in range(modules):
        lines.append(f"@ac.module\ndef Top{ordinal}(data: ac.u8) -> Out:\n")
        lines.extend(f"    v{i}: ac.u8 = 0\n" for i in range(1000))
        lines.extend(f"    put{i}(v{i}, data)\n" for i in range(1000))
        lines.append("    return Out(value=v999)\n")
    result = _analyze(tmp_path / "work.py", "".join(lines))
    assert result.returncode == int(modules != 1), result.stderr
    if modules == 1:
        assert "overlapping writer pairs" not in result.stderr
    else:
        assert "work budget exhausted" in result.stderr
