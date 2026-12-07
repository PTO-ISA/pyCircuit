"""The original pipeline and conditional updates execute through saved GFIR."""

from __future__ import annotations

import shutil
from pathlib import Path

import pytest
import test_public_emit as public
import test_source_system_execution as execution

pytestmark = pytest.mark.system

_INCREMENT = """\
import pycircuit as ac

@ac.module
def Increment(enabled: bool, incoming: ac.u8) -> ac.u8:
    outgoing: ac.u8 = 0
    @ac.rule
    def update():
        if enabled and incoming != 0:
            outgoing = (incoming + 1) & 255
    return outgoing
"""

_PIPELINE = """\
import pycircuit as ac
from checks.increment import Increment

@ac.module
def Pipeline(enabled: bool, incoming: ac.u8) -> ac.u8:
    first = Increment(enabled, incoming)
    second = Increment(enabled, first)
    return second
"""

_EXERCISE = """\
import pycircuit as ac
from checks.{provider} import {module}

@ac.system
def Top():
    enabled: bool = True
    incoming: ac.u8 = 1
    phase: ac.u3 = 0
    outgoing = {module}(enabled, incoming)

    @ac.rule
    def fixture():
        ac.log("info", "outgoing", outgoing)
        if phase == 0:
            assert outgoing == 0, "reset output"
            incoming = 4
        elif phase == 1:
            assert outgoing == {first}, "first input"
            incoming = 0
        elif phase == 2:
            assert outgoing == {second}, "second phase"
        elif phase == 3:
            assert outgoing == {final}, "holds after zero input"
            enabled = False
        elif phase == 4:
            assert outgoing == {final}, "final output"
            ac.log("info", "test_complete", outgoing)
            ac.report("completed", 1)
        if phase < 4:
            phase = (phase + 1) & 7
"""


def _build_saved(
    directory: Path, files: list[tuple[str, str, tuple[str, ...]]]
) -> tuple[Path, dict[str, str], str]:
    source = directory / "source"
    source.mkdir()
    units = {}
    source_ir = {}
    for name, content, dependencies in files:
        file = source / f"{name}.py"
        file.write_text(content, encoding="utf-8")
        unit = directory / name
        execution._ok(
            execution._compile(
                source,
                file.name,
                unit,
                [units[dependency] for dependency in dependencies],
                ir="sac",
            )
        )
        units[name] = unit
        source_ir[name] = (unit / f"{name}.sac").read_text(encoding="utf-8")

    package = directory / "structured"
    public._cli(
        "link",
        *(str(unit) for unit in units.values()),
        "--ir",
        "structured",
        "--target",
        "gfir",
        "--top",
        "checks.top.Top",
        "-o",
        str(package),
    )
    for obsolete in (source, *units.values()):
        shutil.rmtree(obsolete)
    final = directory / "final.ac"
    public._cli(
        "link", "--from-gfir", str(package), "--target", "final", "-o", str(final)
    )
    return final, source_ir, (package / "design.gfir.mlir").read_text(encoding="utf-8")


def _dual_trace(final: Path, directory: Path, cycles: int) -> list[dict]:
    traces = []
    for target in ("cpp", "verilog"):
        binary = execution._bundle(final, directory, target)
        args = ["--cycles", str(cycles)] if target == "cpp" else [f"+cycles={cycles}"]
        completed = execution._ok(execution._run([str(binary), *args], timeout=30))
        traces.append(execution._records(completed))
    assert traces[0] == traces[1]
    return traces[0]


@pytest.mark.parametrize(
    ("pipeline", "values"),
    [(False, [0, 2, 5, 5, 5]), (True, [0, 0, 3, 6, 6])],
    ids=["one-stage", "two-stage"],
)
def test_original_control_flow_fixtures_and_state_placement(
    tmp_path: Path,
    pipeline: bool,
    values: list[int],
) -> None:
    files = [("increment", _INCREMENT, ())]
    provider, module = "increment", "Increment"
    if pipeline:
        files.append(("pipeline", _PIPELINE, ("increment",)))
        provider, module = "pipeline", "Pipeline"
    files.append(
        (
            "top",
            _EXERCISE.format(
                provider=provider,
                module=module,
                first=values[1],
                second=values[2],
                final=values[-1],
            ),
            ("increment", "pipeline") if pipeline else ("increment",),
        )
    )
    final, source_ir, gfir = _build_saved(tmp_path, files)
    assert source_ir["increment"].count("sac.state ") == 1
    if pipeline:
        assert "sac.state " not in source_ir["pipeline"]
        for text, operation in ((source_ir["pipeline"], "sac"), (gfir, "gfir")):
            instances = [
                line
                for line in text.splitlines()
                if f"{operation}.instance" in line
                and "@checks.increment.Increment" in line
            ]
            assert len(instances) == 2
            assert all(
                any(f"@{name} of" in line for line in instances)
                for name in ("first", "second")
            )
    rows = _dual_trace(final, tmp_path, 5)
    assert [row[2] for row in execution._observations(rows, "log", "outgoing")] == [
        value for value in values for _ in range(2)
    ]
    assert [
        row[2] for row in execution._observations(rows, "log", "test_complete")
    ] == [
        values[-1],
    ] * 2
    assert [row[2] for row in execution._observations(rows, "report", "completed")] == [
        1
    ] * 2


def test_short_circuit_and_branch_proofs_only_touch_the_live_path(
    tmp_path: Path,
) -> None:
    final, source_ir, gfir = _build_saved(
        tmp_path,
        [
            (
                "top",
                """\
import pycircuit as ac

@ac.system
def Top():
    phase: ac.u3 = 0
    enabled: bool = False
    left: ac.u8 = ac.four_state("xxxxxxxx")
    right: ac.u8 = 5
    sink: ac.u8 = 0
    @ac.rule
    def choose():
        ac.log("info", "sink", sink)
        if enabled and left != 0:
            assert left == 3, "only the selected left value is checked"
            sink = (left + 1) & 255
        else:
            assert right == 5, "only the selected right value is checked"
            sink = (right + 1) & 255
        if phase == 0:
            enabled = True
            left = 3
            right = ac.four_state("xxxxxxxx")
        elif phase == 1:
            enabled = True
            left = 0
            right = 5
        phase = (phase + 1) & 7
""",
                (),
            ),
        ],
    )
    assert "sac.if" in source_ir["top"] and "gfir.if" in gfir
    rows = _dual_trace(final, tmp_path, 4)
    assert [row[2] for row in execution._observations(rows, "log", "sink")] == [
        0,
        0,
        6,
        6,
        4,
        4,
        6,
        6,
    ]


def test_ordered_compare_and_wrapping_arithmetic_use_actual_runtime_operands(
    tmp_path: Path,
) -> None:
    final, _, _ = _build_saved(
        tmp_path,
        [
            (
                "top",
                """\
import pycircuit as ac

@ac.system
def Top():
    a: ac.u8 = 0
    b: ac.u8 = 3
    @ac.rule
    def check():
        ac.log("info", "predicates", a < b, a <= b, a > b, a >= b, (a - 1) & 255)
        a = (a + 3) & 255
        b = (b - 3) & 255
""",
                (),
            ),
        ],
    )
    rows = _dual_trace(final, tmp_path, 3)
    observed = [
        tuple(int(value["value"]) for value in row["values"])
        for row in rows
        if row["kind"] == "log" and row["spec"]["event"] == "predicates"
    ]
    assert observed == [
        (1, 1, 0, 0, 255),
        (1, 1, 0, 0, 255),
        (0, 0, 1, 1, 2),
        (0, 0, 1, 1, 2),
        (1, 1, 0, 0, 5),
        (1, 1, 0, 0, 5),
    ]
