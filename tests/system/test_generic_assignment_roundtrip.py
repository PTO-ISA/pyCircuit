"""SAC/Structured GFIR register-assignment roundtrips with a reset oracle."""

from __future__ import annotations

import os
import re
import shutil
from pathlib import Path

import pytest
from test_source_system_execution import _bundle, _cli, _install, _ok, _records, _run

pytestmark = pytest.mark.system

TYPES = """\
INITIAL = 254
COPY_VALUE = 3
LITERAL_VALUE = 7
"""

OWNER = """\
import pycircuit as ac
from demo.types import INITIAL, LITERAL_VALUE

@ac.module
def RegisterOwner() -> ac.u8:
    state: ac.u8 = INITIAL

    @ac.method
    def assign(data: ac.u8) -> None:
        state = data

    return state
"""

# Holder receives an explicit reference to the existing owner. Its Rule can
# propose a write to the same physical register through the owner's Method.
COPY_CHILD = (
    OWNER
    + """
@ac.module
def Holder(owner: RegisterOwner, other: ac.u8):
    @ac.rule
    def tick() -> None:
        owner.assign(other)
"""
)

CONSTANT_CHILD = (
    OWNER
    + """
@ac.module
def Holder(owner: RegisterOwner):
    @ac.rule
    def tick() -> None:
        owner.assign(LITERAL_VALUE)
"""
)

BENCH = """\
import pycircuit as ac
from demo.types import COPY_VALUE
from demo.holder import Holder, RegisterOwner

@ac.system
def TestHolder():
    other: ac.u8 = COPY_VALUE
    phase: ac.u3 = 0
    owner, state = RegisterOwner()
    dut = Holder(owner{arguments})

    @ac.rule
    def fixture() -> None:
        assert other == COPY_VALUE, "unmodified sibling state"
        if phase == 0:
            assert state == {reset_value}, "reset value"
        elif phase < 3:
            assert state == {committed_value}, "committed value"
        if phase == 2:
            ac.report("completed", 1)
        if phase < 3:
            ac.log("info", "observed", state)
            phase = phase + 1
"""

TOP = "demo.test_holder.TestHolder"


def _compile(source: Path, *, source_root: Path, output: Path, interfaces=()) -> Path:
    args = [
        "compile",
        "--ir",
        "sac",
        "-c",
        str(source),
        "--source-root",
        str(source_root),
        "--package-prefix",
        "demo",
        "-o",
        str(output),
    ]
    for unit in interfaces:
        args.extend(("-I", str(unit)))
    _ok(_cli(*args))
    return output


def _link(units, output: Path, top: str, *, target="final") -> Path:
    _ok(
        _cli(
            "link",
            "--ir",
            "structured",
            *map(str, units),
            "--top",
            top,
            "--target",
            target,
            "-o",
            str(output),
        )
    )
    return output


def _build_and_link(tmp_path: Path, child: str, bench: str) -> Path:
    source_root = tmp_path / "source"
    source_root.mkdir()
    (tmp_path / "units").mkdir()
    units = []
    for stem, text in (("types", TYPES), ("holder", child), ("test_holder", bench)):
        source = source_root / f"{stem}.py"
        source.write_text(text, encoding="utf-8")
        units.append(
            _compile(
                source,
                source_root=source_root,
                output=tmp_path / "units" / stem,
                interfaces=units,
            )
        )
    gfir = _link(units, tmp_path / "gfir", TOP, target="gfir")
    hashes = {item.name: item.read_bytes() for item in gfir.iterdir()}
    shutil.rmtree(source_root)
    shutil.rmtree(tmp_path / "units")
    _ok(_cli("link", "--from-gfir", str(gfir), "--verify-only"))
    final = tmp_path / "test_holder.ac"
    _ok(_cli("link", "--from-gfir", str(gfir), "--target", "final", "-o", str(final)))
    assert {item.name: item.read_bytes() for item in gfir.iterdir()} == hashes
    return final


def _run_cpp_probe(final: Path, tmp_path: Path, program: str) -> str:
    generated, build = tmp_path / "cpp", tmp_path / "build-cpp"
    _ok(_cli("emit", str(final), "--target", "cpp", "-o", str(generated)))
    (generated / "probe.cpp").write_text(program, encoding="utf-8")
    with (generated / "CMakeLists.txt").open("a", encoding="utf-8") as cmake:
        cmake.write(
            "\nadd_executable(assignment_probe probe.cpp)\n"
            "target_link_libraries(assignment_probe PRIVATE pycircuit_modules)\n"
        )
    _ok(
        _run(
            [
                "cmake",
                "-S",
                str(generated),
                "-B",
                str(build),
                "-G",
                "Ninja",
                f"-Dpycircuit_DIR={_install() / 'share/pycircuit/cmake'}",
            ]
        )
    )
    _ok(
        _run(
            [
                "cmake",
                "--build",
                str(build),
                "--target",
                "assignment_probe",
                "--parallel",
                os.environ.get("CMAKE_BUILD_PARALLEL_LEVEL", "2"),
            ]
        )
    )
    return _ok(_run([str(next(build.rglob("assignment_probe")))], timeout=30))


RTL_PROBE_RESET = """
  task automatic probe_reset;
    pyc_controls = '0; pyc_epoch = 0; pyc_previous_clock = 0;
    #1; pyc_root_commit_ok = 1; pyc_phase = 4; #1;
    pyc_phase = 2; #1;
    pyc_phase = 0; pyc_root_commit_ok = 0; #1;
  endtask
"""


def _run_rtl_probe(final: Path, tmp_path: Path, stimulus: str) -> str:
    generated = tmp_path / "verilog"
    _ok(_cli("emit", str(final), "--target", "verilog", "-o", str(generated)))
    harness = (generated / "simulation_top.sv").read_text(encoding="utf-8")
    # Use the emitted DUT, observation protocol and publication tasks with
    # a test-owned schedule that can reset a live DUT between runs.
    prefix, separator, _ = harness.partition("\n  initial begin\n")
    assert separator and "task automatic pyc_publish_observations" in prefix
    probe = tmp_path / "probe.sv"
    probe.write_text(
        prefix + "\n" + RTL_PROBE_RESET + stimulus + "\nendmodule\n",
        encoding="utf-8",
    )
    binary = tmp_path / "probe.vvp"
    runtime = _install() / "include/verilog"
    _ok(
        _run(
            [
                "iverilog",
                "-g2012",
                "-s",
                "pycircuit_sim",
                "-o",
                str(binary),
                str(runtime / "dff.v"),
                str(runtime / "dffe.v"),
                str(generated / "design_top.sv"),
                *map(str, sorted((generated / "sources").rglob("*.v"))),
                str(probe),
            ]
        )
    )
    return _ok(_run(["vvp", str(binary)], timeout=30))


def _observed(rows, kind, name):
    name_field = "event" if kind == "log" else "name"
    return [
        (int(row["evaluation_epoch"]), int(row["values"][0]["value"]))
        for row in rows
        if row["kind"] == kind and row["spec"][name_field] == name
    ]


def _check_managed_trace(final: Path, tmp_path: Path, expected: list[int]) -> None:
    tmp_path.mkdir()
    by_target = []
    for target in ("cpp", "verilog"):
        binary = _bundle(final, tmp_path, target)
        arguments = ["--cycles", "3"] if target == "cpp" else ["+cycles=3"]
        rows = _records(_ok(_run([str(binary), *arguments], timeout=30)))
        assert _observed(rows, "log", "observed") == list(
            enumerate(value for value in expected for _ in range(2))
        )
        assert _observed(rows, "report", "completed") == [(4, 1), (5, 1)]
        assert [row["status"] for row in rows if row["kind"] == "result"] == [
            "TERMINATED"
        ]
        by_target.append([row for row in rows if row["kind"] != "result"])
    assert by_target[0] == by_target[1]


CPP_DRIVER = r"""
#include "pycircuit_system.hpp"
#include <iostream>
int main() {
  using Bit = gfsim::wire<gfsim::Bits<1>>;
  auto bit = [](bool v) { return Bit::known(gfsim::Bits<1>{v}); };
  pyc_dut dut(2);
  dut.drive({bit(false),bit(false)});
  dut.system().Build();
  for (unsigned run = 0; run < 2; ++run) {
    dut.drive({bit(false),bit(false)});
    dut.system().Reset();
    if (dut.system().cycle() != 0 || !dut.observations().Events().empty())
      return 1;
    for (unsigned cycle = 0; cycle < 3; ++cycle) {
      if (cycle) {
        dut.drive({bit(false),bit(false)});
        if (dut.system().Step() != gfsim::SimStepResult::Running) return 2;
      }
      dut.drive({bit(true),bit(false)});
      if (dut.system().Step() != gfsim::SimStepResult::Running) return 3;
      auto events = dut.observations().Events();
      if (events.size() != 1) return 4;
      std::cout << run << " " << events.front().epoch << " "
                << events.front().value.bits << "\n";
    }
    auto gauges = dut.observations().Gauges();
    if (gauges.size() != 1 || gauges.front().value.bits != 1 ||
        gauges.front().lastUpdate != dut.system().cycle())
      return 5;
  }
}
"""

RTL_DRIVER = """
  initial begin
    for (integer run = 0; run < 2; run = run + 1) begin
      probe_reset();
      $display("RUN %0d", run);
      for (integer cycle = 0; cycle < 3; cycle = cycle + 1) begin
        if (cycle != 0) pyc_step(2'b00);
        pyc_step(2'b10);
      end
    end
    $finish;
  end
"""

GENERIC_CASES = {
    "constant": (CONSTANT_CHILD, "", [254, 7, 7]),
    "register-copy": (COPY_CHILD, ", other", [254, 3, 3]),
}


@pytest.mark.parametrize("case", sorted(GENERIC_CASES))
def test_generic_assignment_roundtrip_both_backends(tmp_path: Path, case: str) -> None:
    child, arguments, expected = GENERIC_CASES[case]
    bench = BENCH.format(
        arguments=arguments, reset_value=expected[0], committed_value=expected[1]
    )
    final = _build_and_link(tmp_path, child, bench)
    baseline = final.read_bytes()
    # Holder writes the existing RegisterOwner state. There are three state
    # cells in the source graph, including the testbench's other and phase.
    gfir = (tmp_path / "gfir" / "design.gfir.mlir").read_text(encoding="utf-8")
    assert gfir.count("gfir.var ") == 3
    registers = re.findall(
        r"\bac\.instance\(.*\bcallee = @pycircuit\.__builtins__\.dffe?,",
        baseline.decode("utf-8"),
    )
    assert len(registers) == 3

    cpp = _run_cpp_probe(final, tmp_path, CPP_DRIVER)
    assert cpp.splitlines() == [
        f"{run} {2 * phase + 1} {value}"
        for run in range(2)
        for phase, value in enumerate(expected)
    ]
    rtl = _run_rtl_probe(final, tmp_path, RTL_DRIVER)
    runs = rtl.split("RUN ")[1:]
    assert len(runs) == 2
    for run in runs:
        rows = _records(run)
        assert _observed(rows, "log", "observed") == list(
            enumerate([expected[0], expected[1], expected[1], expected[2], expected[2]])
        )
        assert _observed(rows, "report", "completed") == [(3, 1), (4, 1)]
    assert final.read_bytes() == baseline


@pytest.fixture(scope="module")
def guarded_assignment_final(tmp_path_factory):
    root = tmp_path_factory.mktemp("guarded-assignment")
    holder = (
        OWNER
        + """
@ac.module
def Holder(owner: RegisterOwner, other: ac.u8, enabled: ac.u1):
    @ac.rule(guard=lambda: enabled)
    def tick() -> None:
        owner.assign(other)
"""
    )
    # A real dynamic guard keeps the candidate witness in final HWIR.
    bench = BENCH.format(
        arguments=", other, phase != 2", reset_value=254, committed_value=3
    )
    return _build_and_link(root, holder, bench)


@pytest.mark.parametrize(
    ("original", "replacement", "diagnostic"),
    [
        (
            "data = 0 : i64",
            "data = 1 : i64",
            "candidate D/E must cover its exact continuous pair",
        ),
        (
            "enable = 1 : i64",
            "enable = 2 : i64",
            "candidate D/E must cover its exact continuous pair",
        ),
        (
            "value = 2 : i64",
            "value = 0 : i64",
            "StateID terminal owner is missing its matching inventory",
        ),
        (
            None,
            "candidates = []",
            "transaction candidate slots must precede fire in exact result layout",
        ),
    ],
    ids=["redirect-data", "redirect-enable", "redirect-owner", "remove-candidate"],
)
def test_generic_assignment_final_witnesses_are_verified(
    tmp_path, guarded_assignment_final, original, replacement, diagnostic
):
    text = guarded_assignment_final.read_text(encoding="utf-8")
    guarded_writers = [
        match
        for match in re.finditer(
            r"candidates = \[\{data = \d+ : i64, enable = \d+ : i64, state = "
            r".*?instance_path = \[\]\}\}\}\]",
            text,
        )
        if 'kind = "index", value = 2 : i64' in match.group()
    ]
    (writer,) = guarded_writers
    inventory = writer.group()
    if original is not None:
        assert inventory.count(original) == 1
        replacement = inventory.replace(original, replacement)
    assert replacement != inventory
    candidate = tmp_path / "invalid.ac"
    candidate.write_text(
        text[: writer.start()] + replacement + text[writer.end() :],
        encoding="utf-8",
    )
    native = _run(
        [
            str(_install() / "bin/pycircuit-opt"),
            str(candidate),
            "--ac-verify-hardware",
            "--mlir-print-op-on-diagnostic=false",
        ]
    )
    assert native.returncode != 0 and diagnostic in native.stderr, native.stderr
    output = tmp_path / "unpublished"
    public = _cli("emit", str(candidate), "--target", "verilog", "-o", str(output))
    assert public.returncode != 0 and diagnostic in public.stderr, public.stderr
    assert not output.exists()


SYSTEM_GENERIC = """\
import pycircuit as ac

@ac.system
def GenericUses():
    source: ac.u8 = 3
    direct_out: ac.u8 = 0
    literal_out: ac.u8 = 0

    @ac.rule
    def direct() -> None:
        direct_out = source

    @ac.rule
    def literal() -> None:
        literal_out = 7

    @ac.rule
    def observe() -> None:
        ac.log("info", "values", direct_out, literal_out)
"""


def test_system_root_generic_rules_link_and_emit(tmp_path: Path) -> None:
    source = tmp_path / "generic.py"
    source.write_text(SYSTEM_GENERIC, encoding="utf-8")
    unit = _compile(source, source_root=tmp_path, output=tmp_path / "unit")
    final = _link([unit], tmp_path / "generic.ac", "demo.generic.GenericUses")
    for target in ("cpp", "verilog"):
        binary = _bundle(final, tmp_path, target)
        arguments = ["--cycles", "2"] if target == "cpp" else ["+cycles=2"]
        rows = _records(_ok(_run([str(binary), *arguments], timeout=30)))
        assert [
            tuple(int(value["value"]) for value in row["values"])
            for row in rows
            if row["kind"] == "log"
        ] == [(0, 0), (0, 0), (3, 7), (3, 7)]
