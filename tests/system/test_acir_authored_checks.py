"""Authenticate authored checks before selecting and refining a Source ACIR design."""

from __future__ import annotations

import re
from pathlib import Path

import pytest
from test_source_system_execution import _cli, _compile, _ok

pytestmark = pytest.mark.system

SOURCE = """import pycircuit as ac

@ac.rule
def choose(value: ac.u8) -> ac.u8:
    assert value != 0, "template"
    return value

@ac.module
def Top(value: ac.u8) -> tuple[ac.u8, ac.u8]:
    first = choose(value)
    second = choose(value + 1)

    @ac.method
    def unused(other: ac.u8) -> None:
        assert other != 0, "uncalled"

    return first, second
"""


@pytest.mark.parametrize("message", ("template", "uncalled"))
def test_acir_pair_cannot_drop_any_authored_assertion(
    tmp_path: Path, message: str
) -> None:
    (tmp_path / "probe.py").write_text(SOURCE, encoding="utf-8")
    unit = tmp_path / "unit"
    _ok(_compile(tmp_path, "probe.py", unit))
    graph = tmp_path / "graph"
    arguments = ("link", str(unit), "--top", "checks.probe.Top", "--target", "gfir")
    _ok(_cli(*arguments, "-o", str(graph)))
    before = {
        p.relative_to(graph): p.read_bytes() for p in graph.rglob("*") if p.is_file()
    }

    body = unit / "probe.acir"
    original = body.read_text(encoding="utf-8")
    expression = rf'^[ \t]*ac\.source\.effect assert[^\n]*message = "{message}"[^\n]*\n'
    assert len(re.findall(expression, original, re.M)) == (
        2 if message == "template" else 1
    )
    changed = re.sub(expression, "", original, count=1, flags=re.M)
    body.write_text(changed, encoding="utf-8")
    fresh = tmp_path / "rejected"
    for destination, flags in ((fresh, ()), (graph, ("--replace",))):
        rejected = _cli(*arguments, "-o", str(destination), *flags)
        assert rejected.returncode != 0, rejected.stdout + rejected.stderr
        assert (
            "authored assertion is missing from its Source ACIR callable body"
            in rejected.stderr
        )
        assert f"probe.py\":{5 if message == 'template' else 15}:" in rejected.stderr
    assert not fresh.exists()
    assert {
        p.relative_to(graph): p.read_bytes() for p in graph.rglob("*") if p.is_file()
    } == before
