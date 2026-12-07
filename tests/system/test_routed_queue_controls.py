"""Exercise atomic Queue admission and portable Structured GFIR."""

from __future__ import annotations

import re
import shutil
import sys

import pytest
from test_source_rule_queues import _execute
from test_source_system_execution import FIXTURE, _cli, _install, _ok, _run

pytestmark = pytest.mark.system
SOURCE = "routed_queue_add.py"
TOP = "checks.routed_queue_add.QueueAdd"


def _compile_queue_add(source, unit):
    _ok(
        _cli(
            "compile",
            "-c",
            str(source / SOURCE),
            "--source-root",
            str(source),
            "--package-prefix",
            "checks",
            "--ir",
            "sac",
            "-o",
            str(unit),
        )
    )


def test_structured_queue_add_waits_for_both_operands(tmp_path):
    unit = tmp_path / "unit"
    _compile_queue_add(FIXTURE, unit)
    linked = tmp_path / "structured"
    _ok(
        _cli(
            "link",
            str(unit),
            "--top",
            TOP,
            "--ir",
            "structured",
            "--target",
            "gfir",
            "-o",
            str(linked),
        )
    )
    final = tmp_path / "final.ac"
    suffix = ".exe" if sys.platform == "win32" else ""
    _ok(
        _run(
            [
                str(_install() / "bin" / f"pycircuit-opt{suffix}"),
                str(linked / "design.gfir.mlir"),
                "--gfir-to-hwir",
                "--ac-verify-hardware",
                "-o",
                str(final),
            ]
        )
    )
    # The left operand waits through cycles 1 and 2. The result is available
    # at cycle 4, held until cycle 5, and then consumed exactly once.
    _execute(final, tmp_path, 8, {"queue result": [(5, 42)]})


def _assert_unconditional_pop_controls(bodies):
    # Inspect published resource slots, not incidental SSA numbers or op totals.
    # The add Rule has two unconditional pops and no observation suffix.
    found = 0
    for rule in bodies.split('"ac.rule"')[1:]:
        resources = [
            ordinal
            for ordinal, kind in re.findall(
                r'control = (\d+) : i64, declaration = .*?, kind = "(queue_\w+)"',
                rule,
            )
            if kind == "queue_valid"
        ]
        if len(resources) != 2 or "observations = []" not in rule:
            continue
        fire = re.search(r"fire_result = (\d+) : i64", rule)
        yielded = re.search(r'"ac.yield"\(([^)]*)\)', rule)
        assert fire and yielded
        values = [value.strip() for value in yielded[1].split(",")]
        for control in resources:
            raw = values[int(fire[1]) + 1 + 2 * int(control)]
            # Raw valid may be a captured Rule block argument.
            definition = re.search(rf'{re.escape(raw)} = "([^"]+)"', rule)
            assert (
                definition is None or definition[1] != "ac.bits.select"
            ), "unconditional Queue pop must publish raw valid directly"
            assert re.search(
                rf'"ac.bits.compare"\({re.escape(raw)}, [^)]*\).*'
                r'predicate = "case_eq"',
                rule,
            ), "raw four-state control must retain known-one admission"
            found += 1
    assert found == 2, "expected the two unconditional QueueAdd pop controls"


def test_saved_queue_add_controls_refine_without_source(tmp_path):
    source = tmp_path / "source"
    source.mkdir()
    shutil.copy2(FIXTURE / SOURCE, source)
    unit = tmp_path / "unit"
    _compile_queue_add(source, unit)
    linked = tmp_path / "structured"
    _ok(
        _cli(
            "link",
            str(unit),
            "--top",
            TOP,
            "--ir",
            "structured",
            "--target",
            "gfir",
            "-o",
            str(linked),
        )
    )
    portable = tmp_path / "relocated" / "structured"
    shutil.copytree(linked, portable)
    original = {path.name: path.read_bytes() for path in portable.iterdir()}
    assert set(original) == {"design.gfir.mlir", "gfir.json"}
    direct = tmp_path / "direct.ac"
    _ok(
        _cli(
            "link",
            str(unit),
            "--top",
            TOP,
            "--ir",
            "structured",
            "--target",
            "final",
            "-o",
            str(direct),
        )
    )
    shutil.rmtree(source)
    shutil.rmtree(unit)
    shutil.rmtree(linked)
    _ok(_cli("link", "--from-gfir", str(portable), "--verify-only"))
    refined = tmp_path / "refined.ac"
    _ok(
        _cli(
            "link",
            "--from-gfir",
            str(portable),
            "--target",
            "final",
            "-o",
            str(refined),
        )
    )
    assert refined.read_bytes() == direct.read_bytes()
    suffix = ".exe" if sys.platform == "win32" else ""
    generic = _ok(
        _run(
            [
                str(_install() / "bin" / f"pycircuit-opt{suffix}"),
                str(refined),
                "--mlir-print-op-generic",
            ]
        )
    )
    _assert_unconditional_pop_controls(generic)
    _execute(refined, tmp_path, 8, {"queue result": [(5, 42)]})
    assert {path.name: path.read_bytes() for path in portable.iterdir()} == original
