"""Source Integer assignment boundaries and guarded precommit."""

from pathlib import Path

import pytest
from test_masked_next_register import COUNTER, _final
from test_source_system_execution import _bundle, _cli, _compile, _ok, _records, _run

pytestmark = pytest.mark.system


def _counter(expression: str) -> str:
    return COUNTER.format(other="", update=f"        state = {expression}")


def test_numeric_next_lowering_is_serialization_stable(tmp_path: Path) -> None:
    first, second = tmp_path / "first", tmp_path / "second"
    first.mkdir()
    second.mkdir()
    text = _counter("(state + 1) & 127")
    first_final = _final(first, text)
    second_final = _final(second, text)
    assert first_final.read_bytes() == second_final.read_bytes()
    assert (first / "unit/counter.acir").read_bytes() == (
        second / "unit/counter.acir"
    ).read_bytes()
    assert (first / "gfir/design.gfir.mlir").read_bytes() == (
        second / "gfir/design.gfir.mlir"
    ).read_bytes()


@pytest.mark.parametrize(
    "expression", ["True", "256", "state + 1", "(state + 1) & 511"]
)
def test_numeric_next_rejects_invalid_type_or_unproved_boundary(
    tmp_path: Path, expression: str
) -> None:
    source, unit = tmp_path / "source", tmp_path / "unit"
    source.mkdir()
    path = source / "counter.py"
    path.write_text(_counter("(state + 1) & 255"), encoding="utf-8")
    _ok(_compile(source, path.name, unit))

    before = {file.name: file.read_bytes() for file in unit.iterdir() if file.is_file()}
    path.write_text(_counter(expression), encoding="utf-8")
    result = _cli(
        "compile",
        "-c",
        str(path),
        "--source-root",
        str(source),
        "--package-prefix",
        "checks",
        "-o",
        str(unit),
        "--replace",
    )
    assert result.returncode == 1, result.stdout + result.stderr
    assert any(
        word in result.stderr.lower() for word in ("integer", "range", "fit", "bound")
    )
    assert {
        file.name: file.read_bytes() for file in unit.iterdir() if file.is_file()
    } == before


def test_numeric_next_explicit_overflow_check_prevents_commit(tmp_path: Path) -> None:
    # Exact arithmetic whose destination may overflow is diagnosed by the
    # compiler. A hardware assertion can express the old dynamic check.
    final = _final(
        tmp_path,
        COUNTER.format(
            other="",
            update=(
                '        assert state < 255, "next value exceeds eight bits"\n'
                "        state = (state + 1) & 255"
            ),
        ),
    )
    assert "next value exceeds eight bits" in final.read_text(encoding="utf-8")
    cpp = _bundle(final, tmp_path, "cpp")
    rtl = _bundle(final, tmp_path, "verilog")
    for binary, args in (
        (cpp, ("--cycles", "4", "--workers", "1")),
        (cpp, ("--cycles", "4", "--workers", "2")),
        (rtl, ("+cycles=4",)),
    ):
        result = _run([str(binary), *args])
        assert result.returncode != 0, result.stdout
        rows = _records(result.stdout)
        assert all(
            int(row["values"][0]["value"]) == 254
            for row in rows
            if row["kind"] == "report"
        )
        assert any(row["kind"] == "report" for row in rows)
        output = result.stdout + result.stderr
        if binary == cpp:
            assert "next value exceeds eight bits" in output
        else:
            assert "check failed at epoch 2" in output
