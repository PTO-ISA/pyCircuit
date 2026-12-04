"""Register pipeline ownership and replay through saved Structured GFIR."""

from __future__ import annotations

import json
import re
import shutil
from pathlib import Path

import pytest
from test_public_emit import _tree
from test_source_system_execution import _bundle, _cli, _compile, _ok, _records, _run

pytestmark = pytest.mark.system

SOURCES = ("types", "stage", "design_top")
OBSERVATIONS = ("source", "middle", "output", "held")
TOP = "checks.design_top.ExercisePipeline"

HISTORY = [
    [254, 17, 99, 7],
    [255, 254, 17, 7],
    [0, 255, 254, 7],
    [1, 0, 255, 7],
    [2, 0, 0, 7],
    [3, 2, 0, 7],
]
LAST_SAMPLE = [4, 3, 2, 7]
BEFORE_RESET = [5, 4, 3, 7]
TRAINING = ((0, 0), (1, 0)) * 7
SAMPLES = TRAINING + ((0, 1), (1, 1)) + TRAINING

TYPES = """\
import pycircuit as ac

@ac.struct
class Word:
    value: ac.u8
"""

# Both stages share the same update logic and have distinct reset literals.
STAGE = """\
import pycircuit as ac
from checks.types import Word
""" + "".join(
    f"""
@ac.module
def {name}(incoming: Word, enabled: bool) -> Word:
    saved: Word = Word(value={initial})

    @ac.rule(guard=lambda: enabled)
    def advance() -> None:
        saved = incoming

    return saved
"""
    for name, initial in (("StageFirst", 17), ("StageSecond", 99))
)

DESIGN = f"""\
import pycircuit as ac
from checks.stage import StageFirst, StageSecond
from checks.types import Word

@ac.system(samples={SAMPLES!r})
def ExercisePipeline():
    source: Word = Word(value=254)
    held: ac.u8 = 7
    middle = StageFirst(source, source.value != 1)
    output = StageSecond(middle, True)

    @ac.rule
    def advance() -> None:
        source.value = source.value + 1

    @ac.rule
    def observe() -> None:
        ac.report("source", source.value)
        ac.report("middle", middle.value)
        ac.report("output", output.value)
        ac.report("held", held)
"""


def _files(unit: Path) -> dict[str, str]:
    return json.loads((unit / "unit.json").read_text(encoding="utf-8"))["files"]


def _publish(tmp_path: Path) -> Path:
    source = tmp_path / "source"
    source.mkdir()
    for stem, text in zip(SOURCES, (TYPES, STAGE, DESIGN), strict=True):
        (source / f"{stem}.py").write_text(text, encoding="utf-8")

    units = tmp_path / "units"
    units.mkdir()
    types, stage, top = (units / stem for stem in SOURCES)
    _ok(_compile(source, "types.py", types, ir="sac"))
    _ok(_compile(source, "stage.py", stage, [types], ir="sac"))
    provider_bytes = [_tree(unit) for unit in (types, stage)]
    bodies = []
    for stem, unit in (("types", types), ("stage", stage)):
        (source / f"{stem}.py").unlink()
        body = unit / _files(unit)["body"]
        hidden = tmp_path / f"hidden-{stem}.sac"
        body.rename(hidden)
        bodies.append((body, hidden))
    try:
        _ok(_compile(source, "design_top.py", top, [types, stage], ir="sac"))
    finally:
        for body, hidden in bodies:
            hidden.rename(body)
    assert [_tree(unit) for unit in (types, stage)] == provider_bytes

    dependencies = {
        stage: [types],
        top: [types, stage],
    }
    for unit, providers in dependencies.items():
        depfile = (unit / _files(unit)["depfile"]).read_text(encoding="utf-8")
        for provider in providers:
            files = _files(provider)
            assert str(provider / files["interface"]) in depfile
            assert str(provider / "unit.json") in depfile
            assert str(provider / files["body"]) not in depfile

    package = tmp_path / "gfir"
    _ok(
        _cli(
            "link",
            "--ir",
            "structured",
            *map(str, (types, stage, top)),
            "--top",
            TOP,
            "--target",
            "gfir",
            "-o",
            str(package),
        )
    )
    saved = _tree(package)
    assert set(saved) == {"gfir.json", "design.gfir.mlir"}
    manifest = json.loads(saved["gfir.json"])
    assert {entry["source"]["path"] for entry in manifest["sources"]} == {
        f"{stem}.py" for stem in SOURCES
    }
    assembly = saved["design.gfir.mlir"].decode("utf-8")
    assert '"ac.struct"' in assembly and "checks.types.Word" in assembly
    stages = re.findall(
        r"^\s*gfir\.instance @(\w+) of @(checks\.stage\.Stage\w+)",
        assembly,
        re.MULTILINE,
    )
    assert sorted(stages) == [
        ("middle", "checks.stage.StageFirst"),
        ("output", "checks.stage.StageSecond"),
    ]

    shutil.rmtree(source)
    shutil.rmtree(units)
    _ok(_cli("link", "--from-gfir", str(package), "--verify-only"))
    final = tmp_path / "register-pipeline.ac"
    _ok(
        _cli("link", "--from-gfir", str(package), "--target", "final", "-o", str(final))
    )
    assert _tree(package) == saved
    registers = re.findall(
        r"\bac\.instance\(.*\bcallee = @pycircuit\.__builtins__\.dffe?,",
        final.read_text(encoding="utf-8"),
    )
    assert len(registers) == 4
    return final


def _check_observations(rows) -> None:
    expected = [sample for sample in (*HISTORY, LAST_SAMPLE) for _ in range(2)]
    # Both reset samples observe the disturbed Q. The rising sample then
    # restores the initial contents for replay on the very next low sample.
    expected = expected + [BEFORE_RESET, BEFORE_RESET] + expected
    reports = [row for row in rows if row["kind"] == "report"]
    assert len(reports) == len(expected) * len(OBSERVATIONS)
    actual = []
    for epoch, offset in enumerate(range(0, len(reports), len(OBSERVATIONS))):
        sample = reports[offset : offset + len(OBSERVATIONS)]
        assert [row["spec"]["name"] for row in sample] == list(OBSERVATIONS)
        assert all(
            int(row["evaluation_epoch"]) == epoch
            and int(row["commit_epoch"]) == epoch + 1
            for row in sample
        )
        assert all(
            len(row["values"]) == 1 and row["values"][0]["kind"] == "integer"
            for row in sample
        )
        actual.append([int(row["values"][0]["value"]) for row in sample])
    assert actual == expected
    results = [row for row in rows if row["kind"] == "result"]
    assert len(results) == 1
    assert results[0]["status"] == "TERMINATED"
    assert int(results[0]["epoch_time"]) == len(SAMPLES)


def test_register_pipeline_public_build_and_both_backends(tmp_path: Path) -> None:
    final = _publish(tmp_path)
    baseline = final.read_bytes()
    transcripts = []
    for target in ("cpp", "verilog"):
        binary = _bundle(final, tmp_path, target)
        bundle = tmp_path / target
        receipt = json.loads((bundle / "generated.json").read_text(encoding="utf-8"))
        assert all((bundle / row["path"]).is_file() for row in receipt["files"])
        if target == "cpp":
            groups = {
                row["source"]["path"]: row["files"] for row in receipt["source_groups"]
            }
            assert set(groups) == {f"{stem}.py" for stem in SOURCES}
            assert not any(path.endswith(".cpp") for path in groups["types.py"])
            for stem in ("stage", "design_top"):
                assert any(path.endswith(".cpp") for path in groups[f"{stem}.py"])
        for workers in (1, 2) if target == "cpp" else (1,):
            arguments = ["--workers", str(workers)] if target == "cpp" else []
            rows = _records(_ok(_run([str(binary), *arguments], timeout=30)))
            _check_observations(rows)
            transcripts.append([row for row in rows if row["kind"] != "result"])
    assert transcripts[0] == transcripts[1] == transcripts[2]
    assert final.read_bytes() == baseline
