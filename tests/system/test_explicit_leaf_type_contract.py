"""Verify dependent width and nominal bindings through explicit physical storage."""

from __future__ import annotations

import re
from pathlib import Path

import pytest
from test_source_system_execution import _cli, _ok

pytestmark = pytest.mark.system

HEADER = """from typing import Annotated
import pycircuit as ac
from pycircuit import dff

"""
INTEGER_8 = "Annotated[int, range(1 << (4 + 4))]"


def _leaf(
    actual: str, payload: str, *, output: str | None = None, pins: str = "d=d"
) -> str:
    return f"""@ac.module
def Top(clk: bool, rst: bool, d: {actual}) -> {{"q": {output or payload}}}:
    state = dff(T={payload})
    state(clk=clk, rst=rst, {pins + ", " if pins else ""}init=0)
    return {{"q": state.q}}
"""


def _compile(tmp_path: Path, text: str):
    source = tmp_path / "leaf.py"
    source.write_text(HEADER + text, encoding="utf-8")
    unit = tmp_path / "unit"
    result = _cli(
        "compile",
        "-c",
        str(source),
        "--source-root",
        str(tmp_path),
        "--package-prefix",
        "checks",
        "-o",
        str(unit),
    )
    return result, unit


def _physical(tmp_path: Path, source: str) -> str:
    result, unit = _compile(tmp_path, source)
    _ok(result)
    graph = tmp_path / "saved"
    _ok(
        _cli(
            "link",
            str(unit),
            "--target",
            "gfir",
            "--top",
            "checks.leaf.Top",
            "-o",
            str(graph),
        )
    )
    final = tmp_path / "final.ac"
    _ok(_cli("link", "--from-gfir", str(graph), "--target", "final", "-o", str(final)))
    return final.read_text(encoding="utf-8")


def test_computed_widths_differ_per_register_binding(tmp_path: Path) -> None:
    hardware = _physical(
        tmp_path,
        f"""@ac.module
def Top(clk: bool, rst: bool, d: {INTEGER_8},
        e: Annotated[int, range(1 << 12)]) -> {{"q": {INTEGER_8}, "r": Annotated[int, range(1 << 12)]}}:
    narrow = dff(T=Annotated[int, range(1 << 8)])
    wide = dff(T=Annotated[int, range(1 << 12)])
    narrow(clk=clk, rst=rst, d=d, init=0)
    wide(clk=clk, rst=rst, d=e, init=0)
    return {{"q": narrow.q, "r": wide.q}}
""",
    )
    for name, width in (("narrow", 8), ("wide", 12)):
        pattern = rf'ac\.instance.*instance_name = "{name}".*-> !ac\.bits<{width}>'
        assert re.search(pattern, hardware)


@pytest.mark.parametrize(
    "source",
    (
        _leaf("ac.u8", "ac.bits[4 + 4]"),
        _leaf("ac.bits[4 + 4]", "ac.u8", output="ac.bits[4 + 4]"),
        _leaf("ac.u1", "Annotated[int, range(1 << (2 - 1))]"),
    ),
    ids=("computed-leaf", "computed-result", "computed-one-bit"),
)
def test_closed_explicit_storage_widths_agree(tmp_path: Path, source: str) -> None:
    _physical(tmp_path, source)


@pytest.mark.parametrize(
    "source",
    (
        _leaf("Annotated[int, range(1 << 9)]", INTEGER_8),
        _leaf("Annotated[int, range(1 << 12)]", INTEGER_8),
        _leaf(INTEGER_8, INTEGER_8, pins=""),
        _leaf("ac.u8", "Annotated[int, range(1 << W)]"),
        _leaf("ac.u1", "Annotated[int, range(1 << True)]"),
        _leaf("ac.u1", "ac.bits[0]"),
        _leaf("bool", "Annotated[int, range(1 << (2 - 1))]"),
        _leaf(
            "Annotated[int, range(1 << 9)]",
            "Annotated[int, range(1 << 9)]",
            output=INTEGER_8,
        ),
    ),
    ids=(
        "wrong-input-width",
        "wrong-type-argument",
        "missing-payload",
        "unclosed-width",
        "boolean-width",
        "zero-width",
        "boolean-is-not-integer",
        "narrowed-output",
    ),
)
def test_invalid_explicit_storage_widths_reject_publication(
    tmp_path: Path, source: str
) -> None:
    result, unit = _compile(tmp_path, source)
    assert result.returncode == 1, result.stderr
    assert result.stderr
    assert not unit.exists()


@pytest.mark.parametrize(
    "payload, wrong_kind",
    (
        ("bool", "Annotated[int, range(1 << 1)]"),
        ("Annotated[int, range(1 << 1)]", "bool"),
    ),
    ids=("integer-to-boolean", "boolean-to-integer"),
)
def test_one_bit_dff_pin_keeps_its_logical_kind(
    tmp_path: Path, payload: str, wrong_kind: str
) -> None:
    def source(actual: str) -> str:
        return f"""@ac.module
def Top(clk: bool, rst: bool, data: {actual}, init: {actual}) -> {payload}:
    state = dff(T={payload})
    state(clk=clk, rst=rst, d=data, init=init)
    return state.q
"""

    control = tmp_path / "control"
    control.mkdir()
    _physical(control, source(payload))
    result, unit = _compile(tmp_path, source(wrong_kind))
    assert result.returncode == 1
    assert (
        "source Boolean and Integer kinds cannot be implicitly converted"
        in result.stderr
    )
    assert not unit.exists()


@pytest.mark.parametrize("actual", ("Left", "Right"), ids=("same", "wrong"))
def test_equal_width_leaves_keep_their_nominal_type(
    tmp_path: Path, actual: str
) -> None:
    result, unit = _compile(
        tmp_path,
        """@ac.struct
class Left:
    value: ac.u8

@ac.struct
class Right:
    value: ac.u8

"""
        + _leaf(actual, "Left"),
    )
    if actual == "Left":
        _ok(result)
        assert unit.is_dir()
    else:
        assert result.returncode == 1 and not unit.exists()


@pytest.mark.parametrize("width", ("W", "W - 4"))
def test_register_width_cannot_be_proved_by_a_parameter_default(
    tmp_path: Path, width: str
) -> None:
    source = _leaf("ac.u8", f"ac.bits[{width}]", output="ac.u8")
    default = 8 if width == "W" else 12
    source = source.replace("d: ac.u8)", f"d: ac.u8, *, W: int = {default})")
    result, unit = _compile(tmp_path, source)
    assert result.returncode == 1 and not unit.exists()


@pytest.mark.parametrize("fixed", ("ac.u8", "ac.bits[4 + 4]"))
def test_computed_fixed_boundaries_keep_range_proof(tmp_path: Path, fixed: str) -> None:
    result, _ = _compile(
        tmp_path,
        f"""@ac.struct
class Out:
    value: {fixed}
@ac.module
def Top(value: Annotated[int, range(1 << 8)]) -> Out:
    return Out(value=value)
""",
    )
    _ok(result)


@pytest.mark.parametrize("fixed", ("ac.u1", "ac.bits[2 - 1]"))
def test_explicit_conversion_does_not_retype_the_boolean_alias(
    tmp_path: Path, fixed: str
) -> None:
    source = f"""@ac.struct
class Out:
    value: ac.u1
@ac.rule
def convert(flag) -> Out:
    bound: {fixed} = flag
    return Out(value=ac.popcount(bound))
@ac.module
def Top(flag: bool) -> Out:
    return convert(flag)
"""
    good = tmp_path / "good"
    good.mkdir()
    accepted, _ = _compile(good, source)
    _ok(accepted)
    broken = tmp_path / "broken"
    broken.mkdir()
    rejected, unit = _compile(
        broken, source.replace("popcount(bound)", "popcount(flag)")
    )
    assert rejected.returncode == 1 and not unit.exists()
    assert "explicitly unsigned fixed bits" in rejected.stderr
