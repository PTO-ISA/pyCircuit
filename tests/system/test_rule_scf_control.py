"""Finite loop control preserves reached effects, induction values and else."""

from __future__ import annotations

import hashlib
import json
import os
import shutil

import pytest
from test_anchor_state_reset import _build_native_probe, _simulate_rtl
from test_source_system_execution import (
    FIXTURE,
    _assert_closed_observation_identities,
    _bundle,
    _cli,
    _compile,
    _emit_branch_probe_rtl,
    _install,
    _ok,
    _records,
    _run,
)

pytestmark = pytest.mark.system


FIXED_RANGE_CONTROL = """\
import pycircuit as ac

@ac.module
def Counter(stop: ac.u3) -> ac.u8:
    total: ac.u8 = 3

    @ac.rule
    def advance() -> None:
        for index in range(6):
            total = total + 2
            if index == stop:
                break
            if index == 1:
                continue
            if index == 5:
                continue
            total = total + 1
        else:
            total = total + 40
        for unused in range(0):
            total = total + 100
        else:
            total = total + 2
    return total
"""


FIXED_RANGE_CPP = r"""
#include "pycircuit_system.hpp"
#include <stdexcept>
#include <string>
using Bit = gfsim::wire<gfsim::Bits<1>>;
using Stop = gfsim::wire<gfsim::Bits<3>>;
static Bit bit(unsigned value) { return Bit::known(gfsim::Bits<1>{value}); }
int main() {
  const unsigned rows[][2] = {@ROWS@};
  for (unsigned workers : {1u, 2u}) {
    pyc_dut dut(workers);
    auto drive = [&](unsigned stop, unsigned clock, unsigned reset) {
      dut.drive({Stop::known(gfsim::Bits<3>{stop}), bit(clock), bit(reset)});
    };
    auto step = [&] {
      if (dut.system().Step() != gfsim::SimStepResult::Running)
        throw std::runtime_error("fixed range step failed");
    };
    drive(0, 0, 1);
    dut.system().Build();
    dut.system().Reset();
    drive(0, 1, 1);
    step();
    for (const auto &row : rows) {
      drive(row[0], 0, 0);
      step();
      drive(row[0], 1, 0);
      step();
      // Evaluate the published Q after the rising edge has committed.
      drive(row[0], 0, 0);
      step();
      auto q = dut.sample().@OUTPUT@;
      if (!q.packed().isFullyKnown() || q.value().value() != row[1])
        throw std::runtime_error("fixed range stop " + std::to_string(row[0]) +
                                 " expected " + std::to_string(row[1]) +
                                 " got " + std::to_string(q.value().value()));
    }
    auto unknown = Stop::fromPacked(gfsim::FourState<3>::unknown());
    dut.drive({unknown, bit(0), bit(0)});
    step();
    auto cycle = dut.system().cycle();
    dut.drive({unknown, bit(1), bit(0)});
    if (dut.system().Step() != gfsim::SimStepResult::Failed ||
        dut.system().cycle() != cycle)
      throw std::runtime_error("unknown reached break condition committed a candidate");
  }
}
"""


def test_structured_fixed_range_controls_use_same_cycle_candidates(tmp_path):
    source = tmp_path / "counter.py"
    source.write_text(FIXED_RANGE_CONTROL, encoding="utf-8")
    unit = tmp_path / "unit"
    _ok(
        _cli(
            "compile",
            "--ir",
            "sac",
            "-c",
            str(source),
            "--source-root",
            str(tmp_path),
            "--package-prefix",
            "checks",
            "-o",
            str(unit),
        )
    )
    gfir = tmp_path / "gfir"
    _ok(
        _cli(
            "link",
            "--ir",
            "structured",
            str(unit),
            "--top",
            "checks.counter.Counter",
            "--target",
            "gfir",
            "-o",
            str(gfir),
        )
    )
    assembly = (gfir / "design.gfir.mlir").read_text(encoding="utf-8")
    assert "gfir.loop" in assembly and "break_if" in assembly
    final = tmp_path / "counter.ac"
    _ok(_cli("link", "--from-gfir", str(gfir), "--target", "final", "-o", str(final)))

    total = 3
    rows = []
    for stop in (0, 1, 2, 6, 5, 7, 4, 3, 0, 7):
        for index in range(6):
            total += 2
            if index == stop:
                break
            if index in (1, 5):
                continue
            total += 1
        else:
            total += 40
        total = (total + 2) & 255
        rows.append((stop, total))
    cpp_rows = ",".join("{" + ",".join(map(str, row)) + "}" for row in rows)

    def probe(ports):
        return FIXED_RANGE_CPP.replace("@ROWS@", cpp_rows).replace(
            "@OUTPUT@", ports["outputs"][0]["wire"]
        )

    _build_native_probe(final, tmp_path, probe)
    rtl = tmp_path / "physical"
    _ok(
        _cli(
            "emit",
            str(final),
            "--target",
            "verilog",
            "--rtl-mode",
            "physical",
            "-o",
            str(rtl),
        )
    )
    ports = json.loads((rtl / "ports.json").read_text(encoding="utf-8"))
    wires = {row["name"]: row["wire"] for row in ports["inputs"]}
    output = ports["outputs"][0]["wire"]
    steps = "\n".join(
        f"    clock=0; stop=3'd{stop}; #2; clock=1; #2; "
        f'if (q !== 8\'d{value}) $fatal(1, "fixed range stop {stop}");'
        for stop, value in rows
    )
    bench = tmp_path / "probe.sv"
    bench.write_text(
        f"""
module fixed_range_probe;
  logic clock=0, reset=1;
  logic [2:0] stop=0;
  wire [7:0] q;
  pyc_root dut(.{wires["stop"]}(stop), .{wires["pyc_clk"]}(clock),
    .{wires["pyc_rst"]}(reset), .{output}(q));
  initial begin
    #2; clock=1; #2; clock=0; reset=0; #2;
{steps}
    clock=0; stop=3'bxxx; #2; clock=1; #2;
    if (q !== 8'd{rows[-1][1]}) $fatal(1, "failed range committed a candidate");
    $finish;
  end
endmodule
""",
        encoding="utf-8",
    )
    transcript = _simulate_rtl(rtl, bench, tmp_path / "probe.vvp", "fixed_range_probe")
    prefix = "PYCIRCUIT_FAULT_DETAIL "
    assert transcript.splitlines().count("PYCIRCUIT_PHYSICAL_FAULT") == 1
    details = [
        json.loads(line[len(prefix) :])
        for line in transcript.splitlines()
        if line.startswith(prefix)
    ]
    assert any(
        detail["kind"] == "source_check" and detail["reason"] == "predicate_unknown"
        for detail in details
    )


def test_structured_for_preserves_source_scf_control_columns(tmp_path):
    source = tmp_path / "source"
    source.mkdir()
    filename = "scf_for_control_bench.py"
    shutil.copy2(FIXTURE / filename, source)
    unit = tmp_path / "unit"
    _ok(_compile(source, filename, unit, ir="sac"))
    final = tmp_path / "for-control.ac"
    _ok(
        _cli(
            "link",
            "--ir",
            "structured",
            str(unit),
            "--top",
            "checks.scf_for_control_bench.ExerciseScfForControl",
            "--target",
            "final",
            "-o",
            str(final),
        )
    )
    digest = hashlib.sha256(final.read_bytes()).hexdigest()
    before = 3
    columns = []
    # These are the original scf_control_bench for contribution and binder
    # columns, with the accumulated total driven only by that contribution.
    for amount, last in zip(
        (0, 0, 0, 2, 5, 9, 54, 54), (0, 1, 2, 3, 4, 5, 5, 5), strict=True
    ):
        total = (before + amount) & 255
        columns.append((before, amount, last, total))
        before = total
    transcripts = []
    for target in ("cpp", "verilog"):
        target_root = tmp_path / target
        target_root.mkdir()
        binary = _bundle(final, target_root, target)
        for workers in (1, 2) if target == "cpp" else (1,):
            arguments = (
                ["--cycles", "8", "--workers", str(workers)]
                if target == "cpp"
                else ["+cycles=8"]
            )
            records = _records(_ok(_run([str(binary), *arguments], timeout=30)))
            events = [
                row
                for row in records
                if row["kind"] == "log" and row["spec"]["event"] == "scf for"
            ]
            assert [
                tuple(int(v["value"]) for v in row["values"]) for row in events
            ] == [column for column in columns for _ in range(2)]
            assert [int(row["evaluation_epoch"]) for row in events] == list(range(16))
            _assert_closed_observation_identities(records)
            transcripts.append([row for row in records if row["kind"] != "result"])
    assert transcripts[0] == transcripts[1] == transcripts[2]
    assert hashlib.sha256(final.read_bytes()).hexdigest() == digest


def test_break_continue_and_loop_else_preserve_same_cycle_state(tmp_path):
    source = tmp_path / "scf sources"
    source.mkdir()
    shutil.copy2(FIXTURE / "scf_control_bench.py", source)
    unit = tmp_path / "unit"
    _ok(_compile(source, "scf_control_bench.py", unit, ir="sac"))
    gfir = tmp_path / "gfir"
    final = tmp_path / "scf-control.ac"
    _ok(
        _cli(
            "link",
            "--ir",
            "structured",
            str(unit),
            "--top",
            "checks.scf_control_bench.ExerciseScfControl",
            "--target",
            "gfir",
            "-o",
            str(gfir),
        )
    )
    assembly = (gfir / "design.gfir.mlir").read_text(encoding="utf-8")
    assert assembly.count("gfir.loop") == 2
    assert assembly.count("break_if") == 2
    _ok(_cli("link", "--from-gfir", str(gfir), "--target", "final", "-o", str(final)))
    digest = hashlib.sha256(final.read_bytes()).hexdigest()
    # For contributes 0,0,0,2,5,9,54,54; while contributes
    # 80,81,81,84,88,8,8,8. A break suppresses loop-else, whereas a
    # continue at the last iteration still reaches natural loop exit.
    expected = [
        (3, 80, 0, 0, 83),
        (83, 81, 1, 1, 164),
        (164, 81, 2, 2, 245),
        (245, 86, 3, 3, 75),
        (75, 93, 4, 4, 168),
        (168, 17, 5, 5, 185),
        (185, 62, 5, 5, 247),
        (247, 62, 5, 5, 53),
    ]
    transcripts = []
    for target in ("cpp", "verilog"):
        target_root = tmp_path / target
        target_root.mkdir()
        binary = _bundle(final, target_root, target)
        for workers in (1, 2) if target == "cpp" else (1,):
            args = (
                ["--cycles", "8", "--workers", str(workers)]
                if target == "cpp"
                else ["+cycles=8"]
            )
            records = _records(_ok(_run([str(binary), *args], timeout=30)))
            events = [
                row
                for row in records
                if row["kind"] == "log" and row["spec"]["event"] == "scf control"
            ]
            assert [
                tuple(int(v["value"]) for v in row["values"]) for row in events
            ] == [values for values in expected for _ in range(2)]
            assert [int(row["evaluation_epoch"]) for row in events] == list(range(16))
            _assert_closed_observation_identities(records)
            transcripts.append([row for row in records if row["kind"] != "result"])
    assert transcripts[0] == transcripts[1] == transcripts[2]
    assert hashlib.sha256(final.read_bytes()).hexdigest() == digest


@pytest.mark.parametrize(
    "filename,system,event,expected",
    [
        (
            "scf_nested_rule",
            "ExerciseNestedRule",
            "nested rule",
            [(240, 246), (246, 12), (12, 50), (50, 118)],
        ),
        (
            "scf_nested_method",
            "ExerciseNestedMethod",
            "nested method",
            [(55,), (117,), (179,), (9,)],
        ),
        (
            "scf_nested_for_bench",
            "ExerciseNestedValues",
            "nested values",
            [
                (14, 15, 50, 25, 16),
                (15, 16, 51, 25, 18),
                (16, 17, 52, 25, 18),
                (17, 18, 53, 25, 18),
            ],
        ),
    ],
)
def test_nested_for_values_bindings_and_nearest_control_from_one_final(
    tmp_path, filename, system, event, expected
):
    source = tmp_path / "nested sources"
    source.mkdir()
    provider_name = "scf_nested_for_provider.py"
    bench_name = filename + ".py"
    for fixture in (provider_name, bench_name):
        shutil.copy2(FIXTURE / fixture, source)
    provider, bench = tmp_path / "provider", tmp_path / "bench"
    providers = []
    if system != "ExerciseNestedRule":
        _ok(_compile(source, provider_name, provider, ir="sac"))
        providers.append(provider)
    _ok(_compile(source, bench_name, bench, providers, ir="sac"))
    final = tmp_path / "nested-for.ac"
    top = f"checks.{filename}.{system}"
    gfir = tmp_path / "gfir"
    _ok(
        _cli(
            "link",
            "--ir",
            "structured",
            *(str(unit) for unit in providers),
            str(bench),
            "--top",
            top,
            "--target",
            "gfir",
            "-o",
            str(gfir),
        )
    )
    assembly = (gfir / "design.gfir.mlir").read_text(encoding="utf-8")
    if system == "ExerciseNestedValues":
        assert assembly.count("gfir.loop") > 3
    else:
        assert assembly.count("gfir.loop") == 3
    if system == "ExerciseNestedMethod":
        assert "gfir.method @advance" in assembly
        assert 'gfir.call @owner["advance"]' in assembly
    assert "break_if" in assembly
    _ok(_cli("link", "--from-gfir", str(gfir), "--target", "final", "-o", str(final)))
    digest = hashlib.sha256(final.read_bytes()).hexdigest()
    # Rule increments are 6/22/38/68; Method increments are 50/62/62/86.
    # Pure helper/module sums are 20/21. Binding adds 16+10+5+10+15=56:
    # zero-trip old binders, nonzero final binders/new local, reused binder.
    # Inner else control targets the outer loop and contributes 13.
    transcripts = []
    for target in ("cpp", "verilog"):
        root = tmp_path / target
        root.mkdir()
        binary = _bundle(final, root, target)
        for workers in (1, 2) if target == "cpp" else (1,):
            arguments = (
                ["--cycles", "4", "--workers", str(workers)]
                if target == "cpp"
                else ["+cycles=4"]
            )
            records = _records(_ok(_run([str(binary), *arguments], timeout=30)))
            events = [
                row
                for row in records
                if row["kind"] == "log" and row["spec"]["event"] == event
            ]
            assert [
                tuple(int(v["value"]) for v in row["values"]) for row in events
            ] == [values for values in expected for _ in range(2)]
            assert [int(row["evaluation_epoch"]) for row in events] == list(range(8))
            _assert_closed_observation_identities(records)
            transcripts.append([row for row in records if row["kind"] != "result"])
    assert transcripts[0] == transcripts[1] == transcripts[2]
    assert hashlib.sha256(final.read_bytes()).hexdigest() == digest


def test_loop_else_boundary_values_and_snapshots_from_one_final(tmp_path):
    source = tmp_path / "else source"
    source.mkdir()
    filename = "scf_else_boundaries.py"
    shutil.copy2(FIXTURE / filename, source)
    unit = tmp_path / "unit"
    _ok(_compile(source, filename, unit, ir="sac"))
    final = tmp_path / "else-boundaries.ac"
    _ok(
        _cli(
            "link",
            "--ir",
            "structured",
            str(unit),
            "--top",
            "checks.scf_else_boundaries.ExerciseLoopElseBoundaries",
            "--target",
            "final",
            "-o",
            str(final),
        )
    )
    # Link reloads the published unit, and each emitter reloads this same final.
    digest = hashlib.sha256(final.read_bytes()).hexdigest()
    expected = [
        (5, 9, 14, 13, 7, 30, 19, 14),
        (14, 9, 23, 13, 7, 31, 28, 23),
        (23, 9, 32, 13, 7, 32, 37, 32),
        (32, 9, 41, 13, 27, 33, 46, 41),
    ]
    transcripts = []
    for target in ("cpp", "verilog"):
        root = tmp_path / target
        root.mkdir()
        binary = _bundle(final, root, target)
        for workers in (1, 2) if target == "cpp" else (1,):
            arguments = (
                ["--cycles", "4", "--workers", str(workers)]
                if target == "cpp"
                else ["+cycles=4"]
            )
            records = _records(_ok(_run([str(binary), *arguments], timeout=30)))
            events = [
                row
                for row in records
                if row["kind"] == "log" and row["spec"]["event"] == "else boundaries"
            ]
            assert [
                tuple(int(v["value"]) for v in row["values"]) for row in events
            ] == [v for v in expected for _ in range(2)]
            assert [int(row["evaluation_epoch"]) for row in events] == list(range(8))
            _assert_closed_observation_identities(records)
            transcripts.append([row for row in records if row["kind"] != "result"])
    assert transcripts[0] == transcripts[1] == transcripts[2]
    assert hashlib.sha256(final.read_bytes()).hexdigest() == digest


@pytest.mark.parametrize(
    "body,diagnostic",
    [
        (
            "    for fresh in range(0):\n        pass\n"
            "    else:\n        value = fresh\n    return value\n",
            "fresh",
        ),
        (
            "    for index in range(2):\n        if value == 0:\n            break\n"
            "    else:\n        fresh = value + 1\n    return fresh\n",
            "fresh",
        ),
        (
            "    for index in range(2):\n        if value == 0:\n            break\n"
            "    else:\n        return value\n    return value\n",
            "return",
        ),
        (
            "    cursor: ac.u2 = 0\n    while cursor < 3:\n"
            "        if value == 0:\n            continue\n"
            "        cursor = cursor + 1\n"
            "    else:\n        value = value + 1\n    return value\n",
            "progress",
        ),
    ],
    ids=[
        "zero-new-binder",
        "conditional-else-local",
        "conditional-else-return",
        "while-continue-no-progress",
    ],
)
def test_loop_else_rejections_preserve_published_unit(tmp_path, body, diagnostic):
    source = tmp_path / "source"
    source.mkdir()
    design = source / "rejected_else.py"
    prefix = "import pycircuit as ac\n@ac.rule\ndef evaluate(value: ac.u8) -> ac.u8:\n"
    suffix = "@ac.module\ndef Top(value: ac.u8) -> ac.u8:\n    return evaluate(value)\n"
    design.write_text(prefix + "    return value\n" + suffix)
    unit = tmp_path / "unit"
    _ok(_compile(source, design.name, unit, ir="sac"))
    before = {
        p.relative_to(unit): p.read_bytes() for p in unit.rglob("*") if p.is_file()
    }
    final = tmp_path / "protected.ac"
    _ok(
        _cli(
            "link",
            "--ir",
            "structured",
            str(unit),
            "--top",
            "checks.rejected_else.Top",
            "--target",
            "final",
            "-o",
            str(final),
        )
    )
    final_before = final.read_bytes()
    design.write_text(prefix + body + suffix)
    rejected = _cli(
        "compile",
        "--ir",
        "sac",
        "-c",
        str(design),
        "--source-root",
        str(source),
        "--package-prefix",
        "checks",
        "-o",
        str(unit),
        "--replace",
    )
    assert rejected.returncode != 0, rejected.stdout + rejected.stderr
    assert diagnostic in rejected.stderr, rejected.stderr
    assert 'loc("rejected_else.py":' in rejected.stderr, rejected.stderr
    assert (
        "Traceback" not in rejected.stderr and "Assertion failed" not in rejected.stderr
    )
    assert {
        p.relative_to(unit): p.read_bytes() for p in unit.rglob("*") if p.is_file()
    } == before
    assert final.read_bytes() == final_before


@pytest.mark.parametrize(
    ("valid_loop", "old", "new", "diagnostic"),
    [
        pytest.param(
            "while index < limit:\n"
            "            if stop:\n"
            "                break\n"
            "            index = index + 1",
            "+ 1",
            "- 1",
            "unconditional unit progress",
            id="wrong-direction",
        ),
        pytest.param(
            "while index < limit:\n"
            "            if stop:\n"
            "                break\n"
            "            index = index + 1",
            "break",
            "continue",
            "unconditional unit progress",
            id="continue-without-advance",
        ),
        pytest.param(
            "for ordinal in range(3):\n" "            index = index + 1",
            "range(3)",
            "range(9223372036854775808)",
            "trip count must be a closed nonnegative integer",
            id="range-overflows-induction-domain",
        ),
    ],
)
def test_nonprogressing_loops_preserve_sac_publication(
    tmp_path, valid_loop, old, new, diagnostic
):
    source = tmp_path / "progress.py"
    text = f"""\
import pycircuit as ac

@ac.module
def Top(limit: ac.u2, stop: ac.u1) -> ac.u2:
    owner: ac.u2 = 0
    @ac.rule
    def work() -> None:
        index: ac.u2 = 0
        {valid_loop}
        owner = index
    return owner
"""
    source.write_text(text)
    unit = tmp_path / "unit"
    _ok(_compile(tmp_path, source.name, unit, ir="sac"))
    graph = tmp_path / "gfir"
    _ok(
        _cli(
            "link",
            "--ir",
            "structured",
            str(unit),
            "--top",
            "checks.progress.Top",
            "--target",
            "gfir",
            "-o",
            str(graph),
        )
    )
    final = tmp_path / "final.ac"
    _ok(_cli("link", "--from-gfir", str(graph), "--target", "final", "-o", str(final)))
    protected = {
        path: path.read_bytes()
        for directory in (unit, tmp_path / ".unit.pycircuit-publication", graph)
        for path in directory.rglob("*")
        if path.is_file()
    }
    protected[final] = final.read_bytes()
    assert text.count(old) == 1
    source.write_text(text.replace(old, new))
    fresh = tmp_path / "rejected"
    for output, replace in ((fresh, ()), (unit, ("--replace",))):
        rejected = _cli(
            "compile",
            "--ir",
            "sac",
            "-c",
            str(source),
            "--source-root",
            str(tmp_path),
            "--package-prefix",
            "checks",
            "-o",
            str(output),
            *replace,
        )
        assert rejected.returncode == 1 and diagnostic in rejected.stderr
        assert "Traceback" not in rejected.stderr, rejected.stderr
    assert not fresh.exists()
    assert {path: path.read_bytes() for path in protected} == protected


def test_loop_else_failure_discards_state_clocks_and_observations(tmp_path):
    source = tmp_path / "source"
    source.mkdir()
    shutil.copy2(FIXTURE / "scf_else_failure.py", source)
    unit = tmp_path / "unit"
    _ok(_compile(source, "scf_else_failure.py", unit, ir="sac"))
    final = tmp_path / "loop-else-failure.ac"
    _ok(
        _cli(
            "link",
            "--ir",
            "structured",
            str(unit),
            "--top",
            "checks.scf_else_failure.LoopElseFailure",
            "--target",
            "final",
            "-o",
            str(final),
        )
    )
    digest = hashlib.sha256(final.read_bytes()).hexdigest()
    cpp = tmp_path / "cpp"
    _ok(_cli("emit", str(final), "--target", "cpp", "-o", str(cpp)))
    for header in cpp.rglob("*.hpp"):
        header.write_text(header.read_text().replace("private:", "public:"))
    shutil.copy2(FIXTURE / "scf_else_failure.cpp", cpp)
    with (cpp / "CMakeLists.txt").open("a") as handle:
        handle.write(
            "\nadd_executable(scf_else_failure scf_else_failure.cpp)\n"
            "target_compile_features(scf_else_failure PRIVATE cxx_std_20)\n"
            "target_link_libraries(scf_else_failure PRIVATE pycircuit_modules)\n"
        )
    build = tmp_path / "build"
    _ok(
        _run(
            [
                "cmake",
                "-S",
                str(cpp),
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
                "scf_else_failure",
                "--parallel",
                os.environ.get("CMAKE_BUILD_PARALLEL_LEVEL", "2"),
            ]
        )
    )
    assert _ok(_run([str(build / "scf_else_failure")], timeout=30)).strip() == (
        "LOOP_ELSE_CPP_OK 16"
    )
    rtl_root = tmp_path / "rtl"
    rtl_root.mkdir()
    _generated, rtl = _emit_branch_probe_rtl(final, rtl_root)
    binary = rtl_root / "scf_else_failure.vvp"
    _ok(
        _run(
            [
                "iverilog",
                "-g2012",
                "-s",
                "scf_else_failure",
                "-o",
                str(binary),
                str(_install() / "include/verilog/dff.v"),
                str(_install() / "include/verilog/dffe.v"),
                str(_install() / "include/verilog/fifo.v"),
                *[str(path) for path in rtl if path.name != "simulation_top.sv"],
                str(FIXTURE / "scf_else_failure.sv"),
            ]
        )
    )
    assert "LOOP_ELSE_RTL_OK 8" in _ok(_run(["vvp", str(binary)], timeout=30))
    assert hashlib.sha256(final.read_bytes()).hexdigest() == digest


def test_inferred_loop_else_returns_reload_and_execute(tmp_path):
    source = tmp_path / "inferred source"
    source.mkdir()
    filename = "scf_else_returns.py"
    shutil.copy2(FIXTURE / filename, source)
    unit = tmp_path / "unit"
    _ok(_compile(source, filename, unit, ir="sac"))
    final = tmp_path / "else-returns.ac"
    _ok(
        _cli(
            "link",
            "--ir",
            "structured",
            str(unit),
            "--top",
            "checks.scf_else_returns.ExerciseElseReturns",
            "--target",
            "final",
            "-o",
            str(final),
        )
    )
    digest = hashlib.sha256(final.read_bytes()).hexdigest()
    # Independent wrapping-u8 results, including while's 0/1/3/6 increments.
    expected = [
        (250, 253, 255, 5, 12, 7, 11, 13, 17, 23),
        (253, 0, 2, 8, 15, 11, 14, 16, 20, 26),
        (0, 3, 5, 11, 18, 16, 17, 19, 23, 29),
        (3, 6, 8, 14, 21, 22, 20, 22, 26, 32),
    ]
    transcripts = []
    # Remove original source/unit paths while retaining their evidence bytes.
    # Both targets reload only the saved final.
    source.rename(tmp_path / "retained-source")
    unit.rename(tmp_path / "retained-unit")
    for target in ("cpp", "verilog"):
        root = tmp_path / target
        root.mkdir()
        binary = _bundle(final, root, target)
        for workers in (1, 2) if target == "cpp" else (1,):
            arguments = (
                ["--cycles", "4", "--workers", str(workers)]
                if target == "cpp"
                else ["+cycles=4"]
            )
            records = _records(_ok(_run([str(binary), *arguments], timeout=30)))
            events = [
                row
                for row in records
                if row["kind"] == "log" and row["spec"]["event"] == "else returns"
            ]
            assert [
                tuple(int(v["value"]) for v in row["values"]) for row in events
            ] == [v for v in expected for _ in range(2)]
            assert [int(row["evaluation_epoch"]) for row in events] == list(range(8))
            for event in ("bare else", "none else"):
                values = [
                    int(row["values"][0]["value"])
                    for row in records
                    if row["kind"] == "log" and row["spec"]["event"] == event
                ]
                assert values == [value for value in (250, 253, 0, 3) for _ in range(2)]
            _assert_closed_observation_identities(events)
            for event in ("bare else", "none else"):
                nested = [
                    row
                    for row in records
                    if row["kind"] == "log" and row["spec"]["event"] == event
                ]
                assert len({row["site"] for row in nested}) == 1
                identity = json.loads(nested[0]["site"])
                assert set(identity) == {"site", "invocation", "ordinal"}
                assert len(identity["invocation"]) == 1
                assert identity["invocation"][0]["receiver"] == {"instance_path": []}
            transcripts.append([row for row in records if row["kind"] != "result"])
    assert transcripts[0] == transcripts[1] == transcripts[2]
    assert hashlib.sha256(final.read_bytes()).hexdigest() == digest


@pytest.mark.parametrize(
    "body,diagnostic",
    [
        (
            "    for index in range(1):\n        if value == 0:\n            break\n"
            "    else:\n        return value\n",
            "return in a Method/Rule branch",
        ),
        (
            "    if value == 0:\n        return value\n    return value\n",
            "return in a Method/Rule branch",
        ),
        (
            "    for index in range(0):\n        pass\n"
            "    else:\n        return value\n    value = value + 1\n",
            "after Method/Rule return",
        ),
        (
            "    for index in range(0):\n        pass\n    else:\n        return\n",
            "return contract",
        ),
        (
            "    for index in range(0):\n        pass\n"
            "    else:\n        return None\n",
            "return contract",
        ),
        (
            "    cursor: ac.u2 = 0\n    for outer in range(0):\n        pass\n"
            "    else:\n        while cursor < 2:\n            cursor = cursor + 1\n"
            "    return value\n",
            "while",
        ),
        (
            "    cursor: ac.u2 = 0\n    for outer in range(1):\n        pass\n"
            "    else:\n        while cursor < 2:\n            cursor = cursor + 1\n"
            "    return value\n",
            "while",
        ),
        (
            "    cursor: ac.u2 = 0\n    for outer in range(0):\n        pass\n"
            "    else:\n        if value == 0:\n            while cursor < 2:\n"
            "                cursor = cursor + 1\n    return value\n",
            "while",
        ),
        (
            "    cursor: ac.u2 = 0\n    for outer in range(1):\n        pass\n"
            "    else:\n        match value:\n            case 0:\n"
            "                while cursor < 2:\n                    cursor = cursor + 1\n"
            "            case _:\n                value = value + 2\n"
            "    return value\n",
            "while",
        ),
    ],
    ids=[
        "inferred-conditional-else-return",
        "inferred-ordinary-branch-return",
        "after-else-return",
        "bare-return-as-value",
        "none-return-as-value",
        "while-in-zero-else",
        "while-in-nonzero-else",
        "while-under-if-in-else",
        "while-under-match-in-else",
    ],
)
def test_loop_else_return_and_nesting_rejections_preserve_outputs(
    tmp_path, body, diagnostic
):
    source = tmp_path / "source"
    source.mkdir()
    design = source / "else_admission.py"
    prefix = "import pycircuit as ac\n@ac.rule\ndef evaluate(value: ac.u8):\n"
    suffix = "@ac.module\ndef Top(value: ac.u8) -> ac.u8:\n    return evaluate(value)\n"
    design.write_text(prefix + "    return value\n" + suffix)
    unit = tmp_path / "unit"
    _ok(_compile(source, design.name, unit, ir="sac"))
    final = tmp_path / "protected.ac"
    _ok(
        _cli(
            "link",
            "--ir",
            "structured",
            str(unit),
            "--top",
            "checks.else_admission.Top",
            "--target",
            "final",
            "-o",
            str(final),
        )
    )
    for target in ("cpp", "verilog"):
        _ok(_cli("emit", str(final), "--target", target, "-o", str(tmp_path / target)))
    protected = [
        p
        for directory in (unit, tmp_path / "cpp", tmp_path / "verilog")
        for p in directory.rglob("*")
        if p.is_file()
    ] + [final]
    before = {p: p.read_bytes() for p in protected}
    design.write_text(prefix + body + suffix)
    rejected = _cli(
        "compile",
        "--ir",
        "sac",
        "-c",
        str(design),
        "--source-root",
        str(source),
        "--package-prefix",
        "checks",
        "-o",
        str(unit),
        "--replace",
    )
    assert rejected.returncode != 0, rejected.stdout + rejected.stderr
    expected = (
        "source while in for else is unsupported"
        if diagnostic == "while"
        else diagnostic
    )
    assert expected in rejected.stderr, rejected.stderr
    if diagnostic in ("after Method/Rule return", "return contract"):
        # These existing contract diagnostics are attached to captured transport.
        assert "else_admission.transport.mlir" in rejected.stderr, rejected.stderr
    else:
        assert 'loc("else_admission.py":' in rejected.stderr, rejected.stderr
    assert (
        "Traceback" not in rejected.stderr and "Assertion failed" not in rejected.stderr
    )
    after = {
        p: p.read_bytes()
        for directory in (unit, tmp_path / "cpp", tmp_path / "verilog")
        for p in directory.rglob("*")
        if p.is_file()
    }
    after[final] = final.read_bytes()
    assert after == before


def test_conditional_loop_else_reserves_its_branch_occurrence(tmp_path):
    source = tmp_path / "source"
    source.mkdir()
    design = source / "budget_else.py"
    # The private TableQueryBudget occurrence cap is also locked by the native
    # TableQuerySourceTest. Empty environments avoid exhausting copy slots first.
    # Every ordinary if reserves one occurrence; the final if-break and its
    # conditional else reserve one each. Prefill only this source ledger; later
    # pipeline budgets need not admit an at-capacity source publication.
    occurrence_limit = 4096
    prefix = "import pycircuit as ac\n@ac.rule\ndef evaluate() -> ac.u1:\n"
    finish = (
        "    for index in range(1):\n        if True:\n            break\n"
        "    else:\n        pass\n    return 0\n"
        "@ac.module\ndef Top() -> ac.u1:\n    return evaluate()\n"
    )
    flat_if = "    if True:\n        pass\n"
    design.write_text(prefix + flat_if + finish)
    unit = tmp_path / "unit"
    _ok(_compile(source, design.name, unit, ir="sac"))
    final = tmp_path / "protected.ac"
    _ok(
        _cli(
            "link",
            "--ir",
            "structured",
            str(unit),
            "--top",
            "checks.budget_else.Top",
            "--target",
            "final",
            "-o",
            str(final),
        )
    )
    for target in ("cpp", "verilog"):
        _ok(_cli("emit", str(final), "--target", target, "-o", str(tmp_path / target)))
    before = {
        p: p.read_bytes()
        for directory in (unit, tmp_path / "cpp", tmp_path / "verilog")
        for p in directory.rglob("*")
        if p.is_file()
    }
    before[final] = final.read_bytes()
    design.write_text(prefix + flat_if * (occurrence_limit - 1) + finish)
    rejected = _cli(
        "compile",
        "--ir",
        "sac",
        "-c",
        str(design),
        "--source-root",
        str(source),
        "--package-prefix",
        "checks",
        "-o",
        str(unit),
        "--replace",
    )
    assert rejected.returncode != 0, rejected.stdout + rejected.stderr
    assert (
        "source loop-else branch construction: Table query occurrences budget exhausted"
        in rejected.stderr
    )
    loop_line = 4 + 2 * (occurrence_limit - 1)
    assert f'loc("budget_else.py":{loop_line}:5)' in rejected.stderr
    assert (
        "Traceback" not in rejected.stderr and "Assertion failed" not in rejected.stderr
    )
    after = {
        p: p.read_bytes()
        for directory in (unit, tmp_path / "cpp", tmp_path / "verilog")
        for p in directory.rglob("*")
        if p.is_file()
    }
    after[final] = final.read_bytes()
    assert after == before


def test_body_while_and_sequential_else_release_nesting_budget(tmp_path):
    source = tmp_path / "source"
    source.mkdir()
    filename = "scf_while_controls.py"
    text = (FIXTURE / filename).read_text()
    clause = (
        "    for index in range(1):\n"
        "        if False:\n            break\n"
        "    else:\n        pass\n"
    )
    assert text.count(clause) == 1
    # Sequential shallow clauses must release nesting depth. 130 exceeds the
    # private 128 active-depth cap while remaining small in every cumulative cap.
    repetitions = 130
    (source / filename).write_text(text.replace(clause, clause * repetitions))
    # Admission owns the active-depth cap. Later independent link-proof budgets
    # need not accept this many clauses; execute the small control separately.
    _ok(_compile(source, filename, tmp_path / "many-clauses-unit", ir="sac"))
    (source / filename).write_text(text)
    unit = tmp_path / "unit"
    _ok(_compile(source, filename, unit, ir="sac"))
    gfir = tmp_path / "gfir"
    final = tmp_path / "while-controls.ac"
    _ok(
        _cli(
            "link",
            "--ir",
            "structured",
            str(unit),
            "--top",
            "checks.scf_while_controls.ExerciseWhileControls",
            "--target",
            "gfir",
            "-o",
            str(gfir),
        )
    )
    assembly = (gfir / "design.gfir.mlir").read_text(encoding="utf-8")
    assert assembly.count("gfir.loop range 4") == 2
    _ok(_cli("link", "--from-gfir", str(gfir), "--target", "final", "-o", str(final)))
    digest = hashlib.sha256(final.read_bytes()).hexdigest()
    expected = [(5, 15), (7, 18), (9, 21), (11, 24)]
    transcripts = []
    for target in ("cpp", "verilog"):
        root = tmp_path / target
        root.mkdir()
        binary = _bundle(final, root, target)
        for workers in (1, 2) if target == "cpp" else (1,):
            arguments = (
                ["--cycles", "4", "--workers", str(workers)]
                if target == "cpp"
                else ["+cycles=4"]
            )
            records = _records(_ok(_run([str(binary), *arguments], timeout=30)))
            events = [
                row
                for row in records
                if row["kind"] == "log" and row["spec"]["event"] == "while controls"
            ]
            assert [
                tuple(int(v["value"]) for v in row["values"]) for row in events
            ] == [v for v in expected for _ in range(2)]
            assert [int(row["evaluation_epoch"]) for row in events] == list(range(8))
            _assert_closed_observation_identities(records)
            transcripts.append([row for row in records if row["kind"] != "result"])
    assert transcripts[0] == transcripts[1] == transcripts[2]
    assert hashlib.sha256(final.read_bytes()).hexdigest() == digest


def test_native_conditional_else_charges_active_branch_nesting(tmp_path):
    import ast
    import copy
    from dataclasses import replace

    from pycircuit._source_capture import _capture_source_file
    from pycircuit._source_transport import _emit_source_transport

    source = tmp_path / "nesting_seed.py"
    source.write_text(
        "import pycircuit as ac\n@ac.rule\ndef evaluate() -> ac.u1:\n"
        "    for index in range(1):\n        if True:\n            break\n"
        "    else:\n        pass\n    return 0\n"
        "@ac.module\ndef Top() -> ac.u1:\n    return evaluate()\n"
    )
    captured = _capture_source_file(source, source_root=tmp_path)
    transport = tmp_path / "capture.mlir"
    outputs = [tmp_path / "body.sac", tmp_path / "interface.sac"]
    command = [
        os.environ["PYCIRCUIT_SOURCE_COMPILER"],
        "--ir",
        "sac",
        "--capture",
        str(transport),
        "--package",
        "checks",
        "--path",
        source.name,
        "--body-out",
        str(outputs[0]),
        "--interface-out",
        str(outputs[1]),
    ]

    def ingress(depth):
        syntax = copy.deepcopy(captured.syntax)
        declaration = next(
            node
            for node in syntax.body
            if isinstance(node, ast.FunctionDef) and node.name == "evaluate"
        )
        loop = declaration.body[0]
        seed = loop.orelse[0]
        nested = copy.deepcopy(seed)
        # This is test-owned native captured-AST ingress. All spans refer to
        # the valid seed statement; no 128-indent Python-text admission claim.
        for _ in range(depth):
            condition = ast.copy_location(ast.Constant(value=True), seed)
            nested = ast.copy_location(
                ast.If(test=condition, body=[nested], orelse=[]), seed
            )
        loop.orelse = [nested]
        transport.write_text(_emit_source_transport(replace(captured, syntax=syntax)))
        return _run(command)

    _ok(ingress(2))
    published = {path: path.read_bytes() for path in outputs}
    rejected = ingress(128)
    assert rejected.returncode != 0, rejected.stdout + rejected.stderr
    assert "source branch: Table query nesting budget exhausted" in rejected.stderr
    assert 'loc("nesting_seed.py":8:9)' in rejected.stderr
    assert "publication summary depth" not in rejected.stderr
    assert "callable traversal depth" not in rejected.stderr
    assert {path: path.read_bytes() for path in outputs} == published
