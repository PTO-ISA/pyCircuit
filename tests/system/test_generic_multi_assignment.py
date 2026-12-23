"""Check ordered writes to two actual owners through a saved Structured graph."""

import re
from pathlib import Path

import pytest
from test_public_emit import _tree
from test_source_system_execution import _bundle, _cli, _compile, _ok, _records, _run

pytestmark = pytest.mark.system

SCHEDULE = ((0, 0), (1, 0)) * 3 + ((0, 1), (1, 1)) + ((0, 0), (1, 0)) * 3
TOP = "checks.bench.Exercise"

COUNTER = """\
import pycircuit as ac

@ac.module
def Counter():
    count: ac.u8 = 0

    @ac.method
    def tick(incoming: ac.u8) -> ac.u8:
        old = count
        count = incoming
        return {candidate}
"""

BENCH = """\
import pycircuit as ac
from checks.counter import Counter

@ac.system(samples={schedule!r})
def Exercise():
    left = Counter()
    right = Counter()
    left_output: ac.u8 = 100
    right_output: ac.u8 = 200
    phase: ac.u3 = 0

    @ac.rule
    def advance() -> None:
        left_output = left.tick(3)
        right_candidate = right.tick(10)
        if {right_enabled}:
            right_output = right_candidate

    @ac.rule
    def fixture() -> None:
        if phase == 0:
            assert left_output == 100 and right_output == 200, "reset values"
        elif phase == 1:
            assert left_output == {first_left} and right_output == {first_right}
            ac.log("info", "left", left_output)
            ac.log("info", "right", right_output)
        elif phase == 2:
            assert left_output == 3 and right_output == {final_right}, "next commit"
            ac.log("info", "left", left_output)
            ac.log("info", "right", right_output)
            ac.report("completed", 1)
        if phase < 3:
            phase = phase + 1
"""

CASES = {
    "persistent-current-next": ("old", True, (0, 0, 3, 10)),
    "local-candidate-reuse": ("incoming", True, (3, 10, 3, 10)),
    "independent-yield-enables": ("old", False, (0, 200, 3, 200)),
}


def _build(tmp_path: Path, case: str = "persistent-current-next") -> Path:
    candidate, right_enabled, expected = CASES[case]
    source = tmp_path / "source"
    source.mkdir()
    inputs = {
        "counter": COUNTER.format(candidate=candidate),
        "bench": BENCH.format(
            schedule=SCHEDULE,
            right_enabled=right_enabled,
            first_left=expected[0],
            first_right=expected[1],
            final_right=expected[3],
        ),
    }
    units = []
    for name, text in inputs.items():
        (source / (name + ".py")).write_text(text, encoding="utf-8")
        unit = tmp_path / name
        _ok(_compile(source, name + ".py", unit, units))
        units.append(unit)
    package = tmp_path / "saved"
    _ok(
        _cli(
            "link",
            *map(str, units),
            "--top",
            TOP,
            "--target",
            "gfir",
            "-o",
            str(package),
        )
    )
    before = _tree(package)
    final = tmp_path / "design.ac"
    _ok(
        _cli("link", "--from-gfir", str(package), "--target", "final", "-o", str(final))
    )
    assert _tree(package) == before
    return final


@pytest.mark.parametrize("case", CASES)
def test_multi_assignment_saved_final_cpp_and_rtl(tmp_path: Path, case: str) -> None:
    final = _build(tmp_path, case)
    text = final.read_text(encoding="utf-8")
    registers = re.findall(
        r'\bac\.instance\(.*\bcallee = @pycircuit\.__builtins__\.dffe?, instance_name = "([^"]+)"',
        text,
    )
    assert registers == ["count", "left_output", "right_output", "phase"]
    instances = re.findall(
        r'\bac\.instance\(.*\bcallee = @checks\.counter\.Counter, instance_name = "([^"]+)"',
        text,
    )
    assert instances == ["left", "right"]
    _, _, values = CASES[case]
    expected = [
        (epoch, name, value)
        for offset in (0, 8)
        for cycle, pair in enumerate((values[:2], values[2:]), 1)
        for epoch in (offset + 2 * cycle, offset + 2 * cycle + 1)
        for name, value in zip(("left", "right"), pair, strict=True)
    ]
    cpp, rtl = _bundle(final, tmp_path, "cpp"), _bundle(final, tmp_path, "verilog")
    for binary, args in (
        (cpp, ("--workers", "1")),
        (cpp, ("--workers", "2")),
        (rtl, ()),
    ):
        rows = _records(_ok(_run([str(binary), *args])))
        assert [
            (
                int(row["evaluation_epoch"]),
                row["spec"]["event"],
                int(row["values"][0]["value"]),
            )
            for row in rows
            if row["kind"] == "log"
        ] == expected
        assert [
            (int(row["evaluation_epoch"]), int(row["values"][0]["value"]))
            for row in rows
            if row["kind"] == "report" and row["spec"]["name"] == "completed"
        ] == [(epoch, 1) for epoch in (4, 5, 12, 13)]


@pytest.mark.parametrize(
    "mutation", ["redirect-second-owner", "duplicate-second-result-slot"]
)
def test_multi_assignment_writer_proofs_fail_closed(
    tmp_path: Path, mutation: str
) -> None:
    final = _build(tmp_path)
    text = final.read_text(encoding="utf-8")
    (candidate_edges,) = re.findall(
        r"writers = \[\{candidates = \[(.*?)\], ordinary_results = 0 : i64",
        text,
    )
    assert candidate_edges.count("definition = @checks.counter.Counter") == 2
    if mutation == "redirect-second-owner":
        left, right = re.findall(
            r'(name = "child"\}, \{kind = "index", value = \d+ : i64\}], '
            r"definition = @checks\.bench\.Exercise)",
            candidate_edges,
        )
        assert left != right
        corrupt = candidate_edges.replace(right, left, 1)
        diagnostic = "duplicate candidate owner within transaction"
    else:
        assert candidate_edges.count("data = 2 : i64, enable = 3 : i64") == 1
        corrupt = candidate_edges.replace(
            "data = 2 : i64, enable = 3 : i64", "data = 0 : i64, enable = 1 : i64", 1
        )
        diagnostic = "candidate D/E must cover its exact continuous pair"
    assert corrupt != candidate_edges
    final.write_text(text.replace(candidate_edges, corrupt, 1), encoding="utf-8")
    for target in ("cpp", "verilog"):
        output = tmp_path / f"rejected-{target}"
        result = _cli("emit", str(final), "--target", target, "-o", str(output))
        assert result.returncode == 1 and diagnostic in result.stderr, result.stderr
        assert not output.exists()
