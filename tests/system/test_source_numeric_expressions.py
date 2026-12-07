"""Exact mathematical Integer behavior through SAC and Structured GFIR."""

from pathlib import Path

import pytest
from test_source_system_execution import (
    _bundle,
    _cli,
    _compile,
    _ok,
    _records,
    _run,
)

pytestmark = pytest.mark.system

WORD = "Annotated[int, range(16)]"
WIDE = "Annotated[int, range(1 << 55)]"

SOURCE = f"""\
from typing import Annotated
import pycircuit as ac

def sum7(current: {WORD}) -> {WORD}:
    result: {WORD} = (current + 7) & 15
    return result

def delta7(current: {WORD}) -> {WORD}:
    result: {WORD} = (current - 7) & 15
    return result

def combine(current: {WORD}, other: {WORD}) -> {WORD}:
    result: {WORD} = (current + other * 3) & 15
    return result

def widen(current: {WORD}) -> {WIDE}:
    result: {WIDE} = current + 9007199254740993
    return result

@ac.module
def Calculate(current: {WORD}, other: {WORD}) -> tuple[
    {WIDE}, {WORD}, {WORD}, {WORD}, bool, bool, bool, bool, bool, bool
]:
    return (
        widen(current), sum7(current), delta7(current), combine(current, other),
        current == 7, current != 7, current < 7, current <= 7, current > 7, current >= 7,
    )

@ac.system
def Exercise():
    current: {WORD} = 6
    wide, add, delta, combined, eq, ne, lt, le, gt, ge = Calculate(current, current)

    @ac.rule
    def update() -> None:
        current = (current + 1) & 15

    @ac.rule
    def observe() -> None:
        ac.report("wide", wide)
        ac.report("add", add)
        ac.report("delta", delta)
        ac.report("combined", combined)
        ac.report("eq", eq)
        ac.report("ne", ne)
        ac.report("lt", lt)
        ac.report("le", le)
        ac.report("gt", gt)
        ac.report("ge", ge)
"""

NAMES = ("wide", "add", "delta", "combined", "eq", "ne", "lt", "le", "gt", "ge")


def _build(tmp_path: Path, text: str, unit: Path, *, replace: bool = False):
    source = tmp_path / "source"
    source.mkdir(exist_ok=True)
    (source / "numeric.py").write_text(text, encoding="utf-8")
    if replace:
        return _cli(
            "compile",
            "-c",
            str(source / "numeric.py"),
            "--source-root",
            str(source),
            "--package-prefix",
            "checks",
            "-o",
            str(unit),
            "--replace",
        )
    return _compile(source, "numeric.py", unit)


def test_exact_numeric_inputs_arithmetic_and_boolean_outputs(tmp_path: Path) -> None:
    unit = tmp_path / "unit"
    _ok(_build(tmp_path, SOURCE, unit))
    body = (unit / "numeric.sac").read_text(encoding="utf-8")
    assert "sac.module @checks.numeric.Calculate" in body
    assert "9007199254740993" in body
    assert '"ac.numeric.proof"' not in body

    saved = tmp_path / "structured"
    _ok(
        _cli(
            "link",
            str(unit),
            "--top",
            "checks.numeric.Exercise",
            "--target",
            "gfir",
            "-o",
            str(saved),
        )
    )
    graph = (saved / "design.gfir.mlir").read_text(encoding="utf-8")
    assert graph.count("gfir.module @checks.numeric.Calculate") == 1
    final = tmp_path / "numeric.ac"
    _ok(_cli("link", "--from-gfir", str(saved), "--target", "final", "-o", str(final)))

    expected = []
    for value in range(6, 10):
        expected.append(
            (
                value + 9007199254740993,
                (value + 7) & 15,
                (value - 7) & 15,
                (value * 4) & 15,
                int(value == 7),
                int(value != 7),
                int(value < 7),
                int(value <= 7),
                int(value > 7),
                int(value >= 7),
            )
        )

    cpp = _bundle(final, tmp_path, "cpp")
    rtl = _bundle(final, tmp_path, "verilog")
    for binary, args in (
        (cpp, ("--cycles", "4", "--workers", "1")),
        (cpp, ("--cycles", "4", "--workers", "2")),
        (rtl, ("+cycles=4",)),
    ):
        rows = _records(_ok(_run([str(binary), *args])))
        for name, values in zip(NAMES, zip(*expected, strict=True), strict=True):
            observed = [
                (int(row["evaluation_epoch"]), int(row["values"][0]["value"]))
                for row in rows
                if row["kind"] == "report" and row["spec"]["name"] == name
            ]
            assert observed == list(
                enumerate(value for value in values for _ in range(2))
            ), (name, rows)


@pytest.mark.parametrize(
    ("good", "bad", "type_"),
    [
        ("(current + 7) & 15", "current + 7", WORD),
        ("current", "current + True", WORD),
        ("current < 7", "current < 7 < 9", "bool"),
        ("current", "flag + 1", WORD),
        ("current + 9007199254740993", "current + 36028797018963968", WIDE),
    ],
    ids=("unproved-output", "bool-literal", "chained", "bool-input", "wide-overflow"),
)
def test_invalid_exact_arithmetic_preserves_published_unit(
    tmp_path: Path, good: str, bad: str, type_: str
) -> None:
    template = f"""\
from typing import Annotated
import pycircuit as ac

def checked(current: {WORD}, flag: bool) -> {type_}:
    result: {type_} = {{expression}}
    return result

@ac.module
def Calculate(current: {WORD}, flag: bool) -> {type_}:
    return checked(current, flag)
"""
    unit = tmp_path / "unit"
    _ok(_build(tmp_path, template.format(expression=good), unit))
    before = {path.name: path.read_bytes() for path in unit.iterdir() if path.is_file()}
    rejected = _build(tmp_path, template.format(expression=bad), unit, replace=True)
    assert rejected.returncode != 0
    assert rejected.stderr and "Assertion failed" not in rejected.stderr
    assert {
        path.name: path.read_bytes() for path in unit.iterdir() if path.is_file()
    } == before
