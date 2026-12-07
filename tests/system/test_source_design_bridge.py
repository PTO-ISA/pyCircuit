"""Native Structured linking and atomic emission from a saved hardware file."""

from __future__ import annotations

import json
import re
import shutil
from pathlib import Path

import pytest
import test_public_emit as public
import test_source_system_execution as execution
from test_control_flow_source_fixtures import _dual_trace

pytestmark = pytest.mark.system
ROOT = Path(__file__).resolve().parents[2]

_BLINKER = """\
import pycircuit as ac

@ac.module
def Blinker(enable: bool) -> ac.u8:
    phase: ac.u8 = 0
    @ac.rule
    def tick():
        if enable:
            phase = (phase + 1) & 255
    return phase
"""

_BENCH = """\
import pycircuit as ac
from bridge.blinker import Blinker

@ac.system
def TestBlinker():
    phase: ac.u8 = 0
    count = Blinker(True)

    @ac.rule
    def fixture():
        if phase == 0:
            ac.log("info", "dut_started", phase)
        if phase == 2:
            ac.report("completed", 1)
        ac.log("info", "two values", phase, count)
        if phase < 3:
            phase = (phase + 1) & 255
"""


def _native_link(units: list[tuple[Path, Path]], top: str, output: Path):
    command = [str(public._native() / "bin/pycircuit-link"), "--ir", "structured"]
    for body, header in units:
        command += ["--body", str(body), "--header", str(header)]
    return execution._run([*command, "--top", top, "--output", str(output)])


@pytest.fixture(scope="module")
def published_designs(
    tmp_path_factory: pytest.TempPathFactory,
) -> tuple[Path, Path, list[tuple[Path, Path]]]:
    directory = tmp_path_factory.mktemp("public-structured-bridge")
    source = directory / "source"
    source.mkdir()
    blinker = source / "blinker.py"
    blinker.write_text(_BLINKER, encoding="utf-8")
    first = directory / "blinker"
    public._cli(
        "compile",
        "--ir",
        "sac",
        "-c",
        str(blinker),
        "--source-root",
        str(source),
        "--package-prefix",
        "bridge",
        "-o",
        str(first),
    )
    design_package = directory / "design-gfir"
    design = directory / "blinker.ac"
    public._cli(
        "link",
        str(first),
        "--top",
        "bridge.blinker.Blinker",
        "--target",
        "gfir",
        "-o",
        str(design_package),
    )
    public._cli(
        "link",
        "--from-gfir",
        str(design_package),
        "--target",
        "final",
        "-o",
        str(design),
    )

    bench = source / "bench.py"
    bench.write_text(_BENCH, encoding="utf-8")
    second = directory / "bench"
    public._cli(
        "compile",
        "--ir",
        "sac",
        "-c",
        str(bench),
        "--source-root",
        str(source),
        "--package-prefix",
        "bridge",
        "-I",
        str(first),
        "-o",
        str(second),
    )
    pairs = [
        (unit / f"{unit.name}.sac", unit / f"{unit.name}.interface.sac")
        for unit in (first, second)
    ]
    shutil.rmtree(source)
    testbench_package = directory / "bench-gfir"
    execution._ok(_native_link(pairs, "bridge.bench.TestBlinker", testbench_package))
    testbench = directory / "test_blinker.ac"
    public._cli(
        "link",
        "--from-gfir",
        str(testbench_package),
        "--target",
        "final",
        "-o",
        str(testbench),
    )
    return design, testbench, pairs


def test_separate_dut_and_testbench_publish_only_their_own_runtime_roles(
    published_designs: tuple[Path, Path, list[tuple[Path, Path]]],
    tmp_path: Path,
) -> None:
    design, testbench, _ = published_designs
    dut = design.read_text(encoding="utf-8")
    bench = testbench.read_text(encoding="utf-8")
    assert "bridge.blinker.Blinker" in dut and "TestBlinker" not in dut
    assert "ac.observe" not in dut and "dut_started" not in dut
    assert all(
        value in bench
        for value in (
            "bridge.blinker.Blinker",
            "TestBlinker",
            "ac.observe",
            "dut_started",
        )
    )

    open_rtl = tmp_path / "open-rtl"
    public._emit(design, "verilog", open_rtl)
    ports = json.loads((open_rtl / "ports.json").read_text(encoding="utf-8"))
    assert ports["inputs"][0]["name"] == "enable"
    assert ports["outputs"][0]["width"] == 8
    assert not (open_rtl / "simulation_top.sv").exists()
    authored = (open_rtl / "design_top.sv").read_text(encoding="utf-8")
    assert "dut_started" not in authored

    before = testbench.read_bytes()
    rows = _dual_trace(testbench, tmp_path, 4)
    assert [row[2] for row in execution._observations(rows, "log", "dut_started")] == [
        0,
        0,
    ]
    assert [row[2] for row in execution._observations(rows, "report", "completed")] == [
        1,
        1,
    ]
    assert [
        tuple(int(value["value"]) for value in row["values"])
        for row in rows
        if row["kind"] == "log" and row["spec"]["event"] == "two values"
    ] == [(0, 0)] * 2 + [(1, 1)] * 2 + [(2, 2)] * 2 + [(3, 3)] * 2
    assert testbench.read_bytes() == before

    rtl = tmp_path / "verilog"
    generated = public._receipt(rtl)
    names = {row["path"] for row in generated["files"]}
    assert "simulation_top.sv" in names and "design_top.sv" in names
    hardware = [
        rtl / name
        for name in names
        if name.endswith((".v", ".sv")) and name != "simulation_top.sv"
    ]
    assert (rtl / "sources/bridge/blinker.v") in hardware
    assert not any("$strobe" in path.read_text(encoding="utf-8") for path in hardware)
    assert "dut_started" in (rtl / "simulation_top.sv").read_text(encoding="utf-8")
    simulator = shutil.which("iverilog")
    assert simulator, "hardware must be compilable without the simulation wrapper"
    primitives = sorted((public._install() / "include/verilog").glob("*.v"))
    assert any(path.name == "dffe.v" for path in primitives)
    execution._ok(
        execution._run(
            [
                simulator,
                "-g2012",
                "-DSYNTHESIS",
                "-s",
                "pyc_root",
                "-o",
                str(tmp_path / "hardware-only"),
                *map(str, primitives),
                str(rtl / "design_top.sv"),
                *(
                    str(path)
                    for path in sorted(hardware)
                    if path.name != "design_top.sv"
                ),
            ]
        )
    )


@pytest.mark.parametrize("case", ["duplicate", "unequal-header", "missing-root"])
def test_native_link_rejects_invalid_source_pairs_before_creating_a_program(
    published_designs: tuple[Path, Path, list[tuple[Path, Path]]],
    tmp_path: Path,
    case: str,
) -> None:
    _, _, pairs = published_designs
    top = "bridge.bench.TestBlinker"
    if case == "duplicate":
        pairs = [*pairs, pairs[0]]
        diagnostic = r"duplicate SAC source owner"
    elif case == "unequal-header":
        pairs = [pairs[0], (pairs[1][0], pairs[0][1])]
        diagnostic = r"interface is stale|owner.*match|source owner"
    else:
        top = "bridge.missing.Top"
        diagnostic = r"top|root|definition"
    output = tmp_path / "rejected"
    result = _native_link(pairs, top, output)
    assert result.returncode == 1 and not result.stdout
    assert re.search(diagnostic, result.stderr, re.I), result.stderr
    assert not output.exists()


@pytest.mark.parametrize("target", ["gfir", "cpp", "verilog"])
@pytest.mark.parametrize("kind", ["file", "directory", "link", "dangling"])
def test_existing_paths_survive_rejected_publication(
    published_designs: tuple[Path, Path, list[tuple[Path, Path]]],
    tmp_path: Path,
    target: str,
    kind: str,
) -> None:
    _, bench, pairs = published_designs
    original = b"existing artifact\x00\xff"
    output, backing = tmp_path / "occupied", tmp_path / "backing"
    if kind == "directory":
        output.mkdir()
        (output / "sentinel").write_bytes(original)
    elif kind == "file":
        output.write_bytes(original)
    else:
        if kind == "link":
            backing.write_bytes(original)
        output.symlink_to(backing)

    if target == "gfir":
        rejected = _native_link(pairs, "bridge.bench.TestBlinker", output)
    else:
        rejected = public._emit(bench, target, output, expected=1)
    assert rejected.returncode == 1 and not rejected.stdout
    assert re.search(
        r"exist|output|publication|directory|symlink", rejected.stderr, re.I
    )
    if kind == "file":
        assert output.read_bytes() == original
    elif kind == "directory":
        assert list(output.iterdir()) == [output / "sentinel"]
        assert (output / "sentinel").read_bytes() == original
    else:
        assert output.is_symlink() and output.readlink() == backing
        if kind == "link":
            assert backing.read_bytes() == original
        else:
            assert not backing.exists()


def test_bad_register_type_is_rejected_by_native_and_public_emitters(
    published_designs: tuple[Path, Path, list[tuple[Path, Path]]],
    tmp_path: Path,
) -> None:
    _, bench, _ = published_designs
    valid = bench.read_text(encoding="utf-8")
    line = next(
        line
        for line in valid.splitlines()
        if "callee = @pycircuit.__builtins__.dffe" in line
        and "type_arguments = [!ac.bits<8>]" in line
    )
    invalid = tmp_path / "wrong-register.ac"
    invalid.write_text(
        valid.replace(
            line,
            line.replace(
                "type_arguments = [!ac.bits<8>]", "type_arguments = [!ac.bits<7>]"
            ),
            1,
        )
    )
    diagnostic = "instance wire type does not match bound callee signature"
    for target in ("cpp", "verilog"):
        native = execution._run(
            [
                str(public._native() / "bin/pycircuit-emit"),
                str(invalid),
                "--target",
                target,
            ],
        )
        assert native.returncode == 1 and not native.stdout
        assert diagnostic in native.stderr
        destination = tmp_path / target
        public._emit(bench, target, destination)
        preserved = public._tree(destination)
        rejected = public._emit(invalid, target, destination, replace=True, expected=1)
        assert diagnostic in rejected.stderr
        assert public._tree(destination) == preserved


def test_private_regression_fixtures_do_not_leak_into_shipped_surfaces() -> None:
    for path in (ROOT / "compiler").rglob("*"):
        if path.suffix in {".cpp", ".h"}:
            text = path.read_text(encoding="utf-8")
            for fixture in (
                "TestIncrement",
                "TestPipeline",
                "ComposedFixture",
                "TestBlinker",
            ):
                assert fixture not in text, path


@pytest.mark.parametrize(
    ("tool", "arguments", "diagnostic"),
    [
        (
            "link",
            [
                "--body",
                "BODY",
                "--top",
                "bridge.bench.TestBlinker",
                "--output",
                "OUTPUT",
            ],
            "matching nonempty",
        ),
        (
            "link",
            [
                "--verify-only",
                "--design",
                "FINAL",
                "--body",
                "BODY",
                "--header",
                "HEADER",
            ],
            "requires either --design",
        ),
        ("emit", ["FINAL"], "usage: pycircuit-emit"),
        ("emit", ["FINAL", "--target", "final"], "usage: pycircuit-emit"),
        (
            "emit",
            ["FINAL", "--target", "cpp", "--target", "verilog"],
            "usage: pycircuit-emit",
        ),
        (
            "emit",
            ["FINAL", "--target", "verilog", "--glue-output", "OUTPUT"],
            "usage: pycircuit-emit",
        ),
    ],
    ids=[
        "incomplete-pair",
        "mixed-verifier",
        "missing-target",
        "invalid-target",
        "duplicate-target",
        "retired-glue",
    ],
)
def test_native_entrypoints_refuse_mixed_or_incomplete_options(
    published_designs: tuple[Path, Path, list[tuple[Path, Path]]],
    tmp_path: Path,
    tool: str,
    arguments: list[str],
    diagnostic: str,
) -> None:
    _, bench, pairs = published_designs
    output = tmp_path / "rejected"
    body, header = pairs[0]
    paths = {
        "BODY": str(body),
        "HEADER": str(header),
        "FINAL": str(bench),
        "OUTPUT": str(output),
    }
    command = [str(public._native() / f"bin/pycircuit-{tool}")]
    rejected = execution._run([*command, *(paths.get(arg, arg) for arg in arguments)])
    assert rejected.returncode == 2 and not rejected.stdout
    assert diagnostic in rejected.stderr
    assert not output.exists()
