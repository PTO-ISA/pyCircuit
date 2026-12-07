"""Publish compact loops without mutating earlier source units on failure."""

from __future__ import annotations

from pathlib import Path

import pytest
from test_source_system_execution import _cli, _ok

pytestmark = pytest.mark.system


def _compile(source: Path, unit: Path, *, replace: bool = False):
    return _cli(
        "compile",
        "-c",
        str(source),
        "--source-root",
        str(source.parent),
        "--package-prefix",
        "checks",
        "-o",
        str(unit),
        *(["--replace"] if replace else []),
    )


def _files(directory: Path) -> dict[Path, bytes]:
    return {
        path.relative_to(directory): path.read_bytes()
        for path in directory.rglob("*")
        if path.is_file()
    }


def test_late_loop_table_index_cannot_replace_a_valid_unit(tmp_path: Path) -> None:
    design = """from pycircuit import module, rule, struct, table, u8
@struct
class Out:
    value: u8
def increment(value: u8) -> u8:
    return value + 1
@struct
class Pair:
    left: u8
    right: u8
@rule
def select(entries: table[2, u8]) -> Out:
    logical = 1 + 2
    fixed: u8 = increment(entries[0])
    pair = Pair(left=fixed, right=entries[1])
    if fixed == 0:
        pair = Pair(left=entries[0], right=pair.right)
    else:
        pair = Pair(left=fixed, right=pair.right)
    assert pair.right == entries[1], "preloop_pair_preserved"
    logical_fixed: u8 = logical
    value: u8 = pair.left + logical_fixed
    for index in range(2):
        value = entries[index]
    return Out(value=value + pair.left + logical_fixed)
@module
def Top(entries: table[2, u8]) -> Out:
    return select(entries)
"""
    path = tmp_path / "loop.py"
    unit = tmp_path / "unit"
    path.write_text(design, encoding="utf-8")
    _ok(_compile(path, unit))
    before = _files(unit)
    path.write_text(design.replace("range(2)", "range(3)"), encoding="utf-8")
    result = _compile(path, unit, replace=True)
    assert result.returncode == 1 and _files(unit) == before
    assert "index" in result.stderr and "range" in result.stderr


@pytest.mark.parametrize(
    "extent, bodies",
    (
        (350000, ("",)),
        (350000, ("    for index in range(1):\n        pass\n",)),
        (180000, ("    for index in range(1):\n        pass\n",) * 2),
        (20000, ("    for index in range(1):\n        saved = capture\n",) * 2),
    ),
    ids=("no-loop", "large-pass", "shared-pass", "alias"),
)
def test_loop_captures_do_not_duplicate_table_payloads(
    tmp_path: Path, extent: int, bodies: tuple[str, ...]
) -> None:
    definition = f"""from pycircuit import module, rule, struct, table, u1, u64
@struct
class Capture:
    lanes: table[{extent}, u64]
@struct
class Out:
    value: u1
"""
    text = [definition]
    for index, body in enumerate(bodies):
        text.append(
            f"""@rule
def probe{index}(capture: Capture) -> Out:
{body}    return Out(value=capture.lanes[0][:1])
@module
def Top{index}(capture: Capture) -> Out:
    return probe{index}(capture)
"""
        )
    path = tmp_path / "capture.py"
    path.write_text("".join(text), encoding="utf-8")
    _ok(_compile(path, tmp_path / "unit"))
