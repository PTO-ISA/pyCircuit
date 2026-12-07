"""Lexical bindings, Rule registration, and source ownership on the SAC path."""

from __future__ import annotations

import ast
import json
from pathlib import Path

import pytest
import test_public_emit as public
import test_source_system_execution as execution
from test_control_flow_source_fixtures import _build_saved, _dual_trace

pytestmark = pytest.mark.system


def test_ssa_cache_canonical_state_alias_and_inactive_return(
    tmp_path: Path,
) -> None:
    final, units, gfir = _build_saved(
        tmp_path,
        [
            (
                "top",
                """\
import pycircuit as ac

@ac.system
def Top():
    q: ac.u8 = 3
    left: ac.u8 = 0
    right: ac.u8 = 0
    phase: ac.u3 = 0

    @ac.rule
    def transfer(alias=q):
        cached = alias
        reread = q
        slot = phase
        ac.log("info", "before", cached, reread, left, right)
        phase = (phase + 1) & 7
        if slot != 1:
            alias = (alias + 1) & 255
            left = cached
            right = q
            ac.log("info", "after", cached, q)
        return
""",
                (),
            ),
        ],
    )
    assert units["top"].count("sac.state @q ") == 1
    assert "gfir.state @alias " not in gfir
    rows = _dual_trace(final, tmp_path, 4)
    sequences = {}
    for name in ("before", "after"):
        sequences[name] = [
            tuple(int(value["value"]) for value in row["values"])
            for row in rows
            if row["kind"] == "log" and row["spec"]["event"] == name
        ]
    assert sequences["before"] == [
        point
        for point in [(3, 3, 0, 0), (4, 4, 3, 4), (4, 4, 3, 4), (5, 5, 4, 5)]
        for _ in range(2)
    ]
    assert sequences["after"] == [
        point for point in [(3, 4), (4, 5), (5, 6)] for _ in range(2)
    ]


def test_bound_rule_keeps_repeated_actuals_and_lexical_captures(tmp_path: Path) -> None:
    final, _units, gfir = _build_saved(
        tmp_path,
        [
            (
                "top",
                """\
import pycircuit as ac

@ac.module
def Owner(seed: ac.u8, offset: ac.u8) -> tuple[ac.u8, ac.u8]:
    @ac.rule
    def sample(first=seed, second=seed) -> tuple[ac.u8, ac.u8]:
        local = first + 1
        return local, second + offset
    return sample

@ac.system
def Top():
    phase: ac.u8 = 0
    left, right = Owner(phase, 10)
    @ac.rule
    def tick() -> None:
        phase = phase + 1
    @ac.rule
    def observe() -> None:
        ac.log("info", "repeated actual", left, right)
""",
                (),
            ),
        ],
    )
    assert gfir.count("gfir.rule @sample(") == 1
    rows = _dual_trace(final, tmp_path, 3)
    assert [
        tuple(int(value["value"]) for value in row["values"])
        for row in rows
        if row["kind"] == "log"
    ] == [(1, 10), (1, 10), (2, 11), (2, 11), (3, 12), (3, 12)]


def test_shared_rule_template_publishes_distinct_registrations(tmp_path: Path) -> None:
    final, _units, _gfir = _build_saved(
        tmp_path,
        [
            (
                "top",
                """\
import pycircuit as ac

@ac.rule
def sample(value: ac.u8) -> ac.u8:
    ac.log("info", "sample", value)
    return value + 1

@ac.module
def Owner(value: ac.u8) -> tuple[ac.u8, ac.u8]:
    left = sample(value)
    right = sample(value + 10)
    return left, right

@ac.system
def Top():
    phase: ac.u8 = 0
    left, right = Owner(phase)
    @ac.rule
    def tick() -> None:
        phase = phase + 1
    @ac.rule
    def observe() -> None:
        ac.log("info", "pair", left, right)
""",
                (),
            ),
        ],
    )
    rows = _dual_trace(final, tmp_path, 3)
    samples = [
        row for row in rows if row["kind"] == "log" and row["spec"]["event"] == "sample"
    ]
    registrations = {}
    for row in samples:
        registrations.setdefault(row["registration"], []).append(
            int(row["values"][0]["value"])
        )
    assert sorted(registrations.values()) == [
        [0, 0, 1, 1, 2, 2],
        [10, 10, 11, 11, 12, 12],
    ]
    assert [
        tuple(int(value["value"]) for value in row["values"])
        for row in rows
        if row["kind"] == "log" and row["spec"]["event"] == "pair"
    ] == [(1, 11), (1, 11), (2, 12), (2, 12), (3, 13), (3, 13)]


def test_child_placement_and_ordinary_queue_names_keep_lexical_identity(
    tmp_path: Path,
) -> None:
    child = """\
import pycircuit as ac

@ac.struct
class Outputs:
    ready: ac.u8
    push: ac.u8

@ac.module
def Child(Queue: ac.u8, FIFO: ac.u8) -> Outputs:
    @ac.rule
    def copy():
        ac.log("info", "written", Queue, FIFO)
        return Outputs(ready=Queue, push=FIFO)
    return copy
"""
    top = """\
import pycircuit as ac
from checks.child import Child

@ac.system
def Top():
    upstream: ac.u8 = 3
    downstream: ac.u8 = 12
    child = Child(upstream, downstream)
    @ac.rule
    def monitor():
        ac.log("info", "read", child.ready, child.push)
"""
    final, units, gfir = _build_saved(
        tmp_path,
        [("child", child, ()), ("top", top, ("child",))],
    )
    assert "sac.queue" not in units["child"] and "gfir.queue" not in gfir
    assert "sac.module.import @checks.child.Child" not in units["child"]
    rows = _dual_trace(final, tmp_path, 3)
    for event in ("written", "read"):
        observed = [
            tuple(int(value["value"]) for value in row["values"])
            for row in rows
            if row["kind"] == "log" and row["spec"]["event"] == event
        ]
        assert observed == [(3, 12)] * 6

    location = ast.parse(top).body[-1].body[2].value
    maps = []
    for target in ("cpp", "verilog"):
        directory = tmp_path / target / "sources/checks"
        maps.append(
            {
                f"{stem}.py": json.loads(
                    (directory / f"{stem}.source-map.json").read_text()
                )
                for stem in ("top", "child")
            }
        )
    parent, child = maps[0]["top.py"], maps[0]["child.py"]
    assert parent["origins"] == maps[1]["top.py"]["origins"]
    assert child["origins"] == maps[1]["child.py"]["origins"]
    assert any(
        row["operation"] == "ac.instance"
        and row["location"]
        == f'loc("top.py":{location.lineno}:{location.col_offset + 1})'
        and '{kind = "field", name = "value"}' in row["origin"]
        and "definition = @checks.top.Top" in row["origin"]
        for row in parent["origins"]
    )
    assert all(
        "definition = @checks.top.Top" not in row["origin"] for row in child["origins"]
    )


@pytest.mark.parametrize(
    ("body", "expected"),
    [
        (
            "@ac.module\nclass Top:\n    def __init__(self):\n        self.q: ac.u8 = 0\n",
            "source top level supports imports, @module, and @system definitions",
        ),
        (
            "@ac.module\ndef Child(data: ac.u8) -> ac.u8:\n    return data\n"
            "@ac.module\ndef Top() -> ac.u8:\n    data: ac.u8 = 0\n    return Child(self.data)\n",
            "self",
        ),
        (
            "@ac.module\ndef Top():\n    q: ac.u8 = 0\n    @ac.rule\n"
            "    def tick():\n        q = (q + 1) & 255\n    tick()\n    tick()\n",
            "Rule",
        ),
    ],
    ids=["retired-class", "retired-self-actual", "duplicate-explicit-registration"],
)
def test_retired_lexical_forms_fail_before_publication(
    tmp_path: Path,
    body: str,
    expected: str,
) -> None:
    source = tmp_path / "top.py"
    source.write_text("import pycircuit as ac\n" + body, encoding="utf-8")
    output = tmp_path / "unit"
    result = public._cli(
        "compile",
        "-c",
        str(source),
        "--source-root",
        str(tmp_path),
        "--package-prefix",
        "checks",
        "--ir",
        "sac",
        "-o",
        str(output),
        expected=1,
    )
    assert expected.casefold() in result.stderr.casefold()
    assert not output.exists()


def test_imported_system_interface_never_authorizes_a_child_instance(
    tmp_path: Path,
) -> None:
    provider = tmp_path / "root.py"
    provider.write_text(
        "import pycircuit as ac\n@ac.system\ndef Root():\n    pass\n",
        encoding="utf-8",
    )
    unit = tmp_path / "root"
    execution._ok(execution._compile(tmp_path, provider.name, unit, [], ir="sac"))
    assert 'root_kind = "system"' in (unit / "root.interface.sac").read_text()
    parent = tmp_path / "top.py"
    parent.write_text(
        "import pycircuit as ac\nfrom checks.root import Root\n"
        "@ac.module\ndef Top() -> {}:\n    child = Root()\n    return {}\n",
        encoding="utf-8",
    )
    output = tmp_path / "top"
    result = execution._compile(tmp_path, parent.name, output, [unit], ir="sac")
    assert result.returncode != 0
    assert (
        "a system is root-only and cannot be a structural child"
        in result.stderr.casefold()
    )
    assert not output.exists()
