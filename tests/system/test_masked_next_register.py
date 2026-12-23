"""Preserve the masked next-value register's complete reachable-state trace."""

from pathlib import Path

import pytest
from test_source_system_execution import _bundle, _cli, _compile, _ok, _records, _run

pytestmark = pytest.mark.system

COUNTER = """\
from typing import Annotated
import pycircuit as ac

@ac.system
def Counter():
    state: Annotated[int, range(256)] = 254
{other}

    @ac.rule
    def advance() -> None:
{update}

    @ac.rule
    def observe() -> None:
        ac.report("state", state)
"""

CASES = {
    "unconditional": ("", "        state = (state + 1) & 255", True),
    "enable-guarded": (
        "    enabled: bool = True",
        "        if enabled:\n            state = (state + 1) & 255",
        True,
    ),
    "false-comparison": (
        "    other: Annotated[int, range(256)] = 3",
        "        if other == 0:\n            state = (state + 1) & 255",
        False,
    ),
}


def _final(tmp_path: Path, source_text: str) -> Path:
    source = tmp_path / "source"
    source.mkdir()
    (source / "counter.py").write_text(source_text, encoding="utf-8")
    unit, package, final = tmp_path / "unit", tmp_path / "gfir", tmp_path / "counter.ac"
    _ok(_compile(source, "counter.py", unit))
    _ok(
        _cli(
            "link",
            str(unit),
            "--top",
            "checks.counter.Counter",
            "--target",
            "gfir",
            "-o",
            str(package),
        )
    )
    _ok(
        _cli("link", "--from-gfir", str(package), "--target", "final", "-o", str(final))
    )
    return final


@pytest.mark.parametrize("case", CASES)
def test_masked_next_counts_every_reachable_state(tmp_path: Path, case: str) -> None:
    other, update, advances = CASES[case]
    final = _final(tmp_path, COUNTER.format(other=other, update=update))
    expected = [(254 + (index if advances else 0)) % 256 for index in range(257)]
    if advances:
        assert len(set(expected)) == 256 and expected[-1] == 254

    cpp = _bundle(final, tmp_path, "cpp")
    rtl = _bundle(final, tmp_path, "verilog")
    for binary, args in (
        (cpp, ("--cycles", "257", "--workers", "1")),
        (cpp, ("--cycles", "257", "--workers", "2")),
        (rtl, ("+cycles=257",)),
    ):
        rows = _records(_ok(_run([str(binary), *args])))
        reports = [row for row in rows if row["kind"] == "report"]
        assert all(row["spec"]["name"] == "state" for row in reports)
        values = [int(row["values"][0]["value"]) for row in reports]
        assert values == [value for value in expected for _ in range(2)]
        assert sum(row["kind"] == "result" for row in rows) == 1
