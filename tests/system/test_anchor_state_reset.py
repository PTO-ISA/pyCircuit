"""Exercise saved Structured GFIR and final hardware clock and reset behavior."""

from __future__ import annotations

import hashlib
import json
import os
import sys
from collections import deque
from pathlib import Path

import pytest
from test_public_emit import _tree
from test_source_system_execution import _bundle, _cli, _install, _ok, _records, _run

pytestmark = pytest.mark.system


def _portable_gfir(package, assembly, root, source):
    package.mkdir()
    design = package / "design.gfir.mlir"
    design.write_text(
        assembly.replace(
            "module attributes {",
            'module attributes {gfir.profile = "pycircuit-v1", ',
            1,
        ),
        encoding="utf-8",
    )
    manifest = {
        "kind": "pycircuit-structured-gfir",
        "root": f"@{root}",
        "design": {
            "path": design.name,
            "sha256": hashlib.sha256(design.read_bytes()).hexdigest(),
        },
        "sources": [{"source": {"package": root.split(".", 1)[0], "path": source}}],
    }
    (package / "gfir.json").write_text(json.dumps(manifest), encoding="utf-8")


CPP = r"""
#include "pycircuit_system.hpp"
#include <stdexcept>
using Bit = gfsim::wire<gfsim::Bits<1>>;
static Bit bit(unsigned v) {
  return v < 2 ? Bit::known(gfsim::Bits<1>{v})
               : Bit::fromPacked(gfsim::FourState<1>::unknown());
}
static void require(bool v) { if (!v) throw std::runtime_error("reset-value oracle"); }
int main() {
  for (unsigned workers : {1u, 2u}) {
    pyc_dut dut(workers);
    dut.drive({bit(0), bit(0), bit(0)});
    dut.system().Build();
    dut.system().Reset();
    auto sample = [&](unsigned clk, unsigned rst, unsigned en, unsigned old) {
      dut.drive({bit(en), bit(clk), bit(rst)});
      require(dut.system().Step() == gfsim::SimStepResult::Running);
      const auto q = dut.sample().q.packed();
      require(q.value().value() == old && q.knownMask().value() == 511
              && q.zMask().value() == 0);
    };
    sample(0, 0, 0, 5); // host initialization
    sample(0, 1, 0, 5); // synchronous reset cannot change Q at low clock
    sample(1, 1, 0, 5); // Work observes old Q, then reset commits zero
    sample(0, 0, 0, 0);
    sample(1, 0, 1, 0); // normal increment commits one
    sample(0, 0, 0, 1);
    sample(1, 0, 0, 1); // false guard holds
    sample(0, 0, 0, 1);
    auto epoch = dut.system().cycle();
    dut.drive({bit(2), bit(1), bit(0)});
    require(dut.system().Step() == gfsim::SimStepResult::Failed);
    require(dut.system().cycle() == epoch);
    // Host Reset restores init=5, not the synchronous reset target zero.
    dut.drive({bit(0), bit(0), bit(0)});
    dut.system().Reset();
    sample(0, 0, 0, 5);
  }
}
"""


RTL = r"""
module state_reset_probe;
  logic clk=0, rst=0, enable=0, permit=0;
  logic [2:0] phase=0;
  wire [8:0] q;
  wire complete, sampling_error, error;
  pyc_root dut(.pyc_7079635f636c6b(clk), .pyc_7079635f727374(rst),
    .enable(enable), .q(q), .pyc_phase(phase),
    .pyc_root_commit_ok(permit), .pyc_check_complete(complete),
    .pyc_sampling_error(sampling_error), .pyc_local_error(error));
  task host_reset;
    permit=1; phase=4; #1; phase=2; #1; phase=0; permit=0; #1;
    if(q !== 9'd5) $fatal(1,"host initialization differs");
  endtask
  task step(input logic c, input logic r, input logic e,
            input integer old_q, input integer new_q);
    clk=c; rst=r; enable=e; #1; phase=1; #1;
    if(q !== old_q || error !== 0 || sampling_error !== 0 || complete !== 1)
      $fatal(1,"prepare or old snapshot differs");
    permit=1; phase=2; #1; phase=0; permit=0; #1;
    if(q !== new_q) $fatal(1,"committed value differs");
  endtask
  initial begin
    host_reset();
    step(0,0,0,5,5);
    step(0,1,0,5,5);
    step(1,1,0,5,0);
    step(0,0,0,0,0);
    step(1,0,1,0,1);
    step(0,0,0,1,1);
    step(1,0,0,1,1);
    step(0,0,0,1,1);
    clk=1; enable=1'bx; #1; phase=1; #1;
    if(error !== 1 || q !== 9'd1) $fatal(1,"missing four-state failure");
    permit=0; phase=3; #1; phase=0; #1;
    if(q !== 9'd1) $fatal(1,"failed work changed state");
    // Same high sample after explicit discard remains an uncommitted edge.
    step(1,0,1,1,2);
    clk=0; rst=0; enable=0; host_reset();
    $display("STATE_RESET_VALUE_OK"); $finish;
  end
endmodule
"""


PHYSICAL_RTL = r"""
module state_reset_physical;
  logic clk=0, rst=0, enable=0;
  wire [8:0] q;
  pyc_root dut(.pyc_7079635f636c6b(clk), .pyc_7079635f727374(rst),
    .enable(enable), .q(q));
  task check(input integer expected);
    #1;
    if(q !== expected) $fatal(1,"physical reset-value oracle");
  endtask
  task batch(input logic c,r,e,input integer expected);
    enable=e;#1;clk<=c;rst<=r;check(expected);
  endtask
  initial begin
    check(5);
    batch(0,1,0,5); // synchronous assertion between edges holds
    batch(1,1,0,0);
    batch(0,0,1,0);
    batch(1,0,1,1);
    batch(0,0,0,1);
    batch(1,0,0,1);
    batch(0,0,1'bx,1);
    batch(1,0,1'bx,1); // knownness failure prevents the edge from committing
    batch(0,0,1,1);
    batch(1,0,1,1); // physical failure is sticky
    batch(0,1,1,1);
    batch(1,1,1,1); // physical reset cannot recover a failed simulation
    $display("STATE_RESET_PHYSICAL_OK"); $finish;
  end
endmodule
"""


def _simulate_rtl(generated, bench, binary, top):
    receipt = json.loads((generated / "generated.json").read_text())
    sources = [
        generated / row["path"] for row in receipt["files"] if row["role"] == "rtl"
    ]
    standard = _install() / "include/verilog"
    _ok(
        _run(
            [
                "iverilog",
                "-g2012",
                "-s",
                top,
                "-o",
                str(binary),
                str(standard / "dff.v"),
                str(standard / "dffe.v"),
                *map(str, sources),
                str(bench),
            ]
        )
    )
    return _ok(_run(["vvp", str(binary)]))


ASYNC_CPP = r"""
#include "pycircuit_system.hpp"
#include <stdexcept>
using Bit = gfsim::wire<gfsim::Bits<1>>;
static Bit bit(unsigned v) {
  return v < 2 ? Bit::known(gfsim::Bits<1>{v})
               : Bit::fromPacked(gfsim::FourState<1>::unknown());
}
static void require(bool v) { if (!v) throw std::runtime_error("async oracle"); }
int main() {
  for (unsigned workers : {1u, 2u}) {
    pyc_dut dut(workers);
    dut.drive({bit(0),bit(0),bit(1)});
    dut.system().Build(); dut.system().Reset();
    auto step = [&](unsigned c,unsigned r,unsigned e,unsigned old) {
      dut.drive({bit(e),bit(c),bit(r)});
      require(dut.system().Step()==gfsim::SimStepResult::Running);
      auto q=dut.sample().q.packed();
      require(q.value().value()==old && q.knownMask().value()==511);
    };
    step(1,1,1,5); step(0,1,1,5); // only falling edge increments
    step(0,0,0,6); step(0,1,0,0); // reset without any clock edge
    step(1,1,0,0); step(0,1,0,0); // held by normal admission
    step(1,1,1,0); step(0,1,1,0); step(0,1,0,1);
    auto epoch=dut.system().cycle();
    dut.drive({bit(0),bit(0),bit(2)}); // unknown async reset with no clock event
    require(dut.system().Step()==gfsim::SimStepResult::Failed);
    require(dut.system().cycle()==epoch);
    dut.drive({bit(0),bit(0),bit(1)}); dut.system().Reset();
    step(0,1,0,5);
  }
}
"""


ASYNC_MANAGED_RTL = r"""
module async_state_probe;
  logic clk=0,rst=1,enable=0,permit=0; logic[2:0]phase=0;
  wire[8:0]q; wire complete,sampling_error,error;
  pyc_root dut(.pyc_7079635f636c6b(clk),.pyc_7079635f727374(rst),
    .enable(enable),.q(q),.pyc_phase(phase),.pyc_root_commit_ok(permit),
    .pyc_check_complete(complete),.pyc_sampling_error(sampling_error),.pyc_local_error(error));
  task step(input logic c,r,e,input integer old_q,new_q);
    clk=c;rst=r;enable=e;#1;phase=1;#1;
    if(q!==old_q || error!==0 || sampling_error!==0 || complete!==1)$fatal(1,"async prepare");
    permit=1;phase=2;#1;phase=0;permit=0;#1;
    if(q!==new_q)$fatal(1,"async commit");
  endtask
  initial begin
    permit=1;phase=4;#1;phase=2;#1;phase=0;permit=0;#1;
    if(q!==9'd5)$fatal;
    step(1,1,1,5,5);step(0,1,1,5,6);
    step(0,0,0,6,0);step(0,1,0,0,0);
    step(1,1,0,0,0);step(0,1,0,0,0);
    step(1,1,1,0,0);step(0,1,1,0,1);step(0,1,0,1,1);
    rst=1'bx;#1;phase=1;#1;
    if(error!==1)$fatal(1,"missing asynchronous reset fault");
    phase=3;#1;phase=0;#1;if(q!==9'd1)$fatal;
    $display("ASYNC_STATE_OK");$finish;
  end
endmodule
"""


ASYNC_PHYSICAL_RTL = r"""
module async_state_physical;
  logic clk=0,rst=1,enable=0; wire[8:0]q;
  logic bad_clock=1,bad_reset=0;wire[8:0]bad_q;
  pyc_root dut(.pyc_7079635f636c6b(clk),.pyc_7079635f727374(rst),.enable(enable),.q(q));
  pyc_root invalid_start(.pyc_7079635f636c6b(bad_clock),.pyc_7079635f727374(bad_reset),
    .enable(1'b0),.q(bad_q));
  task batch(input logic c,r,e,input integer expected);
    enable=e;#1;clk<=c;rst<=r;bad_clock<=c;bad_reset<=r;#1;
    if(q!==expected)$fatal(1,"async physical batch");
    if(bad_q!==9'd5)$fatal(1,"startup failure committed asynchronous reset");
  endtask
  initial begin
    #1;if(q!==9'd5 || bad_q!==9'd5)$fatal;
    batch(1,1,1,5);batch(0,1,1,6);
    batch(0,0,0,0);batch(0,1,0,0);
    batch(1,1,0,0);batch(0,1,0,0);
    batch(1,1,1,0);batch(0,1,1,1);
    batch(0,1'bx,0,1); // asynchronous fault without clock edge
    batch(1,1,1,1);batch(0,1,1,1); // sticky fault forbids recovery
    $display("ASYNC_PHYSICAL_OK");$finish;
  end
endmodule
"""


_ASYNC_NEGATIVE_FINAL = (
    Path(__file__).parent / "fixtures/state_reset/async_negative_final.mlir"
)


def _native_reset_fixture(tmp_path, *, boundary=False, retained=False):
    # The native fixture uses a falling-edge Rule with an asynchronous,
    # active-low reset. The Python Rule surface has no such policy.
    # Variants exercise a physical hierarchy or add a reset-free candidate.
    assembly = _ASYNC_NEGATIVE_FINAL.read_text(encoding="utf-8")
    if boundary:
        system = '  "ac.system"() {entry = {callee = @reset_value.fixture.Held,'
        assembly = (
            assembly[: assembly.index(system)]
            + """
  "ac.module"() ({
  ^bb0(%enable: !bit, %clk: !bit, %rst: !bit):
    %q = "ac.instance"(%enable, %clk, %rst) {
      instance_name = "entry", callee = @reset_value.fixture.Held, parameters = [], type_arguments = [],
      occurrence = {site = {definition = @reset_value.fixture.Entry, ast_path = []}, expansion = []},
      ac.domain_bindings = {D = "D"}
    } : (!bit, !bit, !bit) -> !word
    "ac.yield"(%q) : (!word) -> ()
  }) {
    sym_name = "reset_value.fixture.Entry", source_owner = #owner, parameters = [], type_parameters = [],
    function_type = (!bit, !bit, !bit) -> !word, input_names = ["enable", "pyc_clk", "pyc_rst"], output_names = ["q"],
    ac.domain_inputs = {clock = 1 : i64, reset = 2 : i64},
    ac.domain_params = ["D"], ac.default_domain = "D", ac.domain_clock_inputs = {D = 1 : i32}
  } : () -> ()
  "ac.system"() {
    entry = {callee = @reset_value.fixture.Entry, parameters = [], type_arguments = []}, domain = "default"
  } : () -> ()
}
"""
        )
    if retained:
        candidate = "{state = #held_state, data = 0 : i64, enable = 1 : i64}"
        declarations = """
#retained = {site = {definition = @reset_value.fixture.Held, ast_path = [{kind = "index", value = 7 : i64}]}, expansion = []}
#retained_state = {owner = {instance_path = []}, declaration = #retained, element = []}
"""
        allocation = """
    %off = "ac.bits.constant"() {value = #ac.math_int<0>} : () -> !bit
    %retained_q = "ac.instance"(%clk, %off, %retained_enabled, %retained_next, %initial, %retained_q) {
      callee = @pycircuit.__builtins__.dffe_policy, instance_name = "retained", occurrence = #retained,
      parameters = [], type_arguments = [!word], edge = "negedge", init_kind = "explicit", reset_kind = "none"
    } : (!bit, !bit, !bit, !word, !word, !word) -> !word
"""
        for original, updated in (
            ("module attributes", declarations + "module attributes"),
            (
                '    %next, %enabled, %fire, %raw, %reached = "ac.rule"',
                allocation
                + '    %next, %enabled, %retained_next, %retained_enabled, %fire, %raw, %reached = "ac.rule"',
            ),
            (
                '"ac.yield"(%sum, %write, %run, %allow, %one) : (!word, !bit, !bit, !bit, !bit)',
                '"ac.yield"(%sum, %write, %sum, %write, %run, %allow, %one) : (!word, !bit, !word, !bit, !bit, !bit, !bit)',
            ),
            (
                "-> (!word, !bit, !bit, !bit, !bit)",
                "-> (!word, !bit, !word, !bit, !bit, !bit, !bit)",
            ),
            ("fire_result = 2 : i64", "fire_result = 4 : i64"),
            (
                '"ac.yield"(%q) : (!word)',
                '"ac.yield"(%q, %retained_q) : (!word, !word)',
            ),
            (
                "function_type = (!bit, !bit, !bit) -> !word",
                "function_type = (!bit, !bit, !bit) -> (!word, !word)",
            ),
            (
                'output_names = ["q"],\n    ac.domain_inputs',
                'output_names = ["q", "retained"],\n    ac.domain_inputs',
            ),
            ("states = [#held]", "states = [#held, #retained]"),
            (
                candidate,
                candidate
                + ", {state = #retained_state, data = 2 : i64, enable = 3 : i64}",
            ),
        ):
            assert assembly.count(original) == 1, original
            assembly = assembly.replace(original, updated)
    final = tmp_path / "reset.ac"
    final.write_text(assembly, encoding="utf-8")
    suffix = ".exe" if sys.platform == "win32" else ""
    linker = str(_install() / "bin" / f"pycircuit-link{suffix}")
    owner = tmp_path / "entry-owner.json"
    _ok(
        _run(
            [
                linker,
                "--design",
                str(final),
                "--verify-only",
                "--require-final",
                "--entry-owner-out",
                str(owner),
            ]
        )
    )
    return final, json.loads(owner.read_text(encoding="utf-8"))


@pytest.mark.parametrize("boundary", [False, True], ids=["direct", "native_wrapper"])
def test_native_contract_async_negative_public_consumers(tmp_path, boundary):
    final, owner = _native_reset_fixture(tmp_path, boundary=boundary)
    root = "Entry" if boundary else "Held"
    assert owner == {
        "source": {"package": "reset_value", "path": "fixture.py"},
        "definition": f'@"reset_value.fixture.{root}"',
    }
    identity = hashlib.sha256(final.read_bytes()).hexdigest()
    cpp = tmp_path / "cpp"
    _ok(_cli("emit", str(final), "--target", "cpp", "-o", str(cpp)))
    (cpp / "async_probe.cpp").write_text(ASYNC_CPP)
    with (cpp / "CMakeLists.txt").open("a") as cmake:
        cmake.write(
            "\nadd_executable(async_probe async_probe.cpp)\ntarget_link_libraries(async_probe PRIVATE pycircuit_modules)\n"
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
    _ok(_run(["cmake", "--build", str(build), "--target", "async_probe"]))
    _ok(_run([str(next(build.rglob("async_probe")))]))
    for mode, bench_text, top, marker in (
        ("managed", ASYNC_MANAGED_RTL, "async_state_probe", "ASYNC_STATE_OK"),
        ("physical", ASYNC_PHYSICAL_RTL, "async_state_physical", "ASYNC_PHYSICAL_OK"),
    ):
        generated = tmp_path / mode
        _ok(
            _cli(
                "emit",
                str(final),
                "--target",
                "verilog",
                "--rtl-mode",
                mode,
                "-o",
                str(generated),
            )
        )
        ports = json.loads((generated / "ports.json").read_text())
        assert ports["schema_version"] == 2
        q_port = next(row for row in ports["outputs"] if row["name"] == "q")
        assert (q_port["domain"], q_port["clock_input"]) == ("D", 1)
        assert "reset" in ports["inputs"][2]["roles"]
        endpoints = ports["domains"]["endpoints"]
        assert endpoints and all(row["edge"] == "negedge" for row in endpoints)
        for row in endpoints:
            assert row["clock_input"] == 1
            assert row["resets"]
            for reset in row["resets"]:
                assert (reset["kind"], reset["polarity"], reset["input_ordinal"]) == (
                    "async",
                    "low",
                    2,
                )
                assert reset["input_dependencies"] == [2]
        if mode == "physical":
            _compile_synthesis(generated, tmp_path / "synthesis.vvp")
        bench = tmp_path / f"{mode}.sv"
        bench.write_text(bench_text)
        transcript = _simulate_rtl(generated, bench, tmp_path / f"{mode}.vvp", top)
        assert marker in transcript
        if mode == "physical":
            assert transcript.count("PYCIRCUIT_PHYSICAL_FAULT") == 2
    assert hashlib.sha256(final.read_bytes()).hexdigest() == identity


def _fifo_rows():
    rows = [(0, 0, 1), (0, 0, 0)]
    stopped_release = set()
    for phase in range(7):
        if phase == 4:
            rows.extend([(0, 0, 1), (0, 0, 0)])
        for _ in range(32 if phase == 3 else 12):
            if phase == 4:
                stopped_release.update((len(rows), len(rows) + 1))
            rows.append((0, 0, 0))
            rows.append(
                (1, 0, 0)
                if phase in (1, 4)
                else (0, 1, 0) if phase in (2, 6) else (1, 1, 0)
            )
    return rows, stopped_release


def _build_native_probe(final, root, source):
    generated = root / "cpp"
    _ok(_cli("emit", str(final), "--target", "cpp", "-o", str(generated)))
    if callable(source):
        source = source(json.loads((generated / "ports.json").read_text()))
    (generated / "probe.cpp").write_text(source)
    with (generated / "CMakeLists.txt").open("a") as cmake:
        cmake.write(
            "\nadd_executable(probe probe.cpp)\ntarget_link_libraries(probe PRIVATE pycircuit_modules)\n"
        )
    build = root / "build"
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
    _ok(_run(["cmake", "--build", str(build), "--target", "probe"]))
    return _ok(_run([str(next(build.rglob("probe")))]))


MIXED_CPP = r"""
#include "pycircuit_system.hpp"
#include <stdexcept>
using Bit=gfsim::wire<gfsim::Bits<1>>;
static Bit b(unsigned x){return Bit::known(gfsim::Bits<1>{x});}
static void require(bool v){if(!v)throw std::runtime_error("mixed reset oracle");}
int main(){for(unsigned workers:{1u,2u}){
 pyc_dut dut(workers);dut.drive({b(0),b(0),b(1)});dut.system().Build();dut.system().Reset();
 auto step=[&](unsigned c,unsigned r,unsigned e,unsigned a,unsigned held){
  dut.drive({b(e),b(c),b(r)});require(dut.system().Step()==gfsim::SimStepResult::Running);
  auto q=dut.sample();require(q.q.isFullyKnown()&&q.retained.isFullyKnown());
  require(q.q.value().value()==a&&q.retained.value().value()==held);
 };
 step(1,1,1,5,5);step(0,1,1,5,5);step(0,1,0,6,6);
 step(0,0,1,6,6);step(1,0,1,0,6);step(0,0,1,0,6);
 step(1,1,1,0,6);step(0,1,1,0,6);step(0,1,0,1,1);
}}
"""


def _mixed_rtl(physical):
    ports = (
        ""
        if physical
        else ",.pyc_phase(phase),.pyc_root_commit_ok(permit),.pyc_check_complete(complete),.pyc_sampling_error(sampling_error),.pyc_local_error(error)"
    )
    action = (
        "enable=e;#1;clk<=c;rst<=r;#1;"
        if physical
        else "enable=e;clk=c;rst=r;#1;phase=1;#1;if(error!==0||sampling_error!==0||complete!==1)$fatal;permit=1;phase=2;#1;phase=0;permit=0;#1;"
    )
    initialize = (
        "#1;" if physical else "permit=1;phase=4;#1;phase=2;#1;phase=0;permit=0;#1;"
    )
    return f"""module mixed_reset_probe;
logic clk=0,rst=1,enable=0,permit=0;logic[2:0]phase=0;
wire[8:0]q,retained;wire complete,sampling_error,error;
pyc_root dut(.pyc_7079635f636c6b(clk),.pyc_7079635f727374(rst),.enable(enable),.q(q),.retained(retained){ports});
task step(input logic c,r,e,input integer a,held);
 {action}
 if(q!==a||retained!==held)$fatal(1,"mixed reset committed values");
endtask
initial begin
 {initialize}
 if(q!==9'd5||retained!==9'd5)$fatal;
 step(1,1,1,5,5);step(0,1,1,6,6);step(0,1,0,6,6);
 step(0,0,1,0,6);step(1,0,1,0,6);step(0,0,1,0,6);
 step(1,1,1,0,6);step(0,1,1,1,1);
 $display("MIXED_RESET_OK");$finish;
end
endmodule
"""


def test_mixed_reset_whole_transaction_public_consumers(tmp_path):
    final, _ = _native_reset_fixture(tmp_path, retained=True)
    digest = hashlib.sha256(final.read_bytes()).hexdigest()
    _build_native_probe(final, tmp_path, MIXED_CPP)
    for mode in ("managed", "physical"):
        generated = tmp_path / mode
        _ok(
            _cli(
                "emit",
                str(final),
                "--target",
                "verilog",
                "--rtl-mode",
                mode,
                "-o",
                str(generated),
            )
        )
        if mode == "physical":
            _compile_synthesis(generated, tmp_path / "synthesis.vvp")
        bench = tmp_path / f"{mode}.sv"
        bench.write_text(_mixed_rtl(mode == "physical"))
        assert "MIXED_RESET_OK" in _simulate_rtl(
            generated, bench, tmp_path / f"{mode}.vvp", "mixed_reset_probe"
        )
    assert hashlib.sha256(final.read_bytes()).hexdigest() == digest


def _fifo_scoreboard(
    records, *, zero_payload=False, push_instance=None, pop_event="fifo pop", capacity=4
):
    rows, stopped_release = _fifo_rows()
    observations = {}
    for record in records:
        if record.get("kind") != "log":
            continue
        event = record["spec"]["event"]
        if event not in ("fifo push", pop_event):
            continue
        if event == "fifo push" and push_instance is not None:
            if record["instance"] != push_instance:
                continue
        values = tuple(int(value["value"]) for value in record["values"])
        if event == pop_event:
            event = "fifo pop"
        key = (int(record["evaluation_epoch"]), event)
        assert key not in observations
        observations[key] = values
    queue = deque()
    previous = (0, 0, 0)
    next_token = pushes = pops = max_depth = 0
    for epoch, row in enumerate(rows):
        if row[2]:
            queue.clear()
            next_token = 0
        push = observations.get((epoch, "fifo push"))
        pop = observations.get((epoch, "fifo pop"))
        if epoch in stopped_release:
            assert push is None and pop is None, "stopped peer must prevent release"
        # Process reads against the old queue: same-epoch writes cannot bypass.
        if pop is not None:
            if pop_event == "scalar fifo pop":
                value, clock, reset = pop
            else:
                value, checksum, clock, reset = pop
            assert (clock, reset) == (row[1], row[2])
            if clock and not previous[1] and not reset:
                assert queue, "accepted read from an empty queue"
                assert value == queue.popleft(), "FIFO reordered or duplicated data"
                if pop_event != "scalar fifo pop":
                    expected_checksum = 0 if zero_payload else value ^ 511
                    assert (
                        checksum == expected_checksum
                    ), "FIFO corrupted a separate payload field"
                pops += 1
        if push is not None:
            value, clock, reset = push
            assert (clock, reset) == (row[0], row[2])
            if clock and not previous[0] and not reset:
                assert (
                    value == next_token
                ), "producer advanced without a successful push"
                next_token = (next_token + 1) & 511
                queue.append(0 if zero_payload else value)
                pushes += 1
                assert len(queue) <= capacity
                max_depth = max(max_depth, len(queue))
        previous = row
    assert pushes > 20 and pops > 16, "resource failed to make progress or wrap"
    assert (
        max_depth == capacity
    ), "write-only phase did not exercise capacity/backpressure"
    assert not queue, "final read-only phase failed to drain accepted data"
    return observations


STRUCTURED_FIFO_SYSTEM = r"""
!bit = !ac.bits<1>
!word = !ac.bits<9>
!packet = !ac.struct<"cdc.scoreboard.Packet">
!t = !ac.type_param<@pycircuit.__builtins__.dffe, "T">
#owner = {package = "cdc", path = "scoreboard.py"}
#site = {site = {definition = @cdc.scoreboard.Top, ast_path = []}, expansion = []}
#span = {path = "scoreboard.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}
module attributes {gfir.contract = 1 : i64, ac.source_units = [#owner]} {
  "ac.struct"() {sym_name = "cdc.scoreboard.Packet", ac.source_owner = #owner,
    fields = [{name = "sequence", type = !word}, {name = "checksum", type = !word}]} : () -> ()
  "ac.module.import"() {
    sym_name = "pycircuit.__builtins__.dffe", source_owner = {package = "pycircuit", path = "__builtins__.py"},
    parameters = [], type_parameters = ["T"], function_type = (!bit, !bit, !bit, !t, !t, !t) -> !t,
    input_names = ["clk", "rst", "en", "d", "init", "reset_value"], output_names = ["q"],
    semantic_kind = "hardware", primitive_kind = "dffe", ac.register_contract = 3 : i64,
    dependency_summary = [{output = {port = 0 : i64, path = []}, inputs = []}]
  } : () -> ()
@MONITORS@
  gfir.module @cdc.scoreboard.Top(%wclk: !bit, %rclk: !bit, %rst: !bit) -> ()
      attributes {source_owner = #owner, input_names = ["write_clock", "pyc_clk", "pyc_rst"],
        output_names = [], domains = ["W", "R"]} {
    %zero = "ac.bits.constant"() {value = #ac.math_int<0>} : () -> !word
    %one = "ac.bits.constant"() {value = #ac.math_int<1>} : () -> !word
    %yes = "ac.bits.constant"() {value = #ac.math_int<1>} : () -> !bit
@LANES@
    gfir.yield
  }
  gfir.root @cdc.scoreboard.Top kind "system" {
    domains = [{name = "W", edge = "rising", clock = {input = 0 : i64}, reset = {input = 2 : i64}},
      {name = "R", edge = "rising", clock = {input = 1 : i64}, reset = {input = 2 : i64}}],
    system_samples = {inputs = [0 : i32, 1 : i32, 2 : i32], rows = [@ROWS@], origin = #site, location = #span}
  }
}
"""


def _fifo_monitor(symbol, event, size):
    words = [f"data{index}" for index in range(size)]
    capture_names = ["valid", *words, "clock"]
    capture_types = ["!bit", *(["!word"] * size), "!bit"]
    args = ", ".join(
        f"%{name}: {type_}"
        for name, type_ in zip(capture_names, capture_types, strict=True)
    )
    formal = ", ".join(
        f"%arg_{name}: {type_}"
        for name, type_ in zip(capture_names, capture_types, strict=True)
    )
    inputs = ", ".join(f"%{name}" for name in capture_names)
    signature = ", ".join(capture_types)
    values = ", ".join([*(f"%arg_{name}" for name in words), "%arg_clock", "%inactive"])
    value_types = ", ".join(capture_types[1:] + ["!bit"])
    items = ", ".join(
        f'{{kind = "value", ordinal = {i} : i32}}' for i in range(size + 2)
    )
    return f"""
  gfir.module @cdc.scoreboard.{symbol}({args}) -> ()
      attributes {{source_owner = #owner, input_names = {json.dumps(capture_names)},
        output_names = [], domains = ["default"], reset_kind = "async"}} {{
    "gfir.rule"({inputs}) ({{
    ^bb0({formal}):
      gfir.guard %arg_valid : !bit
      %inactive = "ac.bits.constant"() {{value = #ac.math_int<0>}} : () -> !bit
      gfir.effect log({values}) {{spec = {{level = "info", event = "{event}", items = [{items}]}}}} : ({value_types})
      gfir.yield
    }}) {{sym_name = "publish", function_type = ({signature}) -> ()}} : ({signature}) -> ()
    gfir.yield
  }}
"""


FIFO_FORWARD_PUSH = """
  gfir.module @cdc.scoreboard.ForwardPush(%valid: !bit, %data: !word, %clock: !bit) -> ()
      attributes {source_owner = #owner, input_names = ["valid", "data", "clock"], output_names = [], domains = ["default"]} {
    gfir.instance @fifo of @cdc.scoreboard.Push {domains = {default = "default"}}
    gfir.call @fifo(%valid, %data, %clock) : (!bit, !word, !bit) -> ()
    gfir.yield
  }
"""


def _fifo_system_lane(lane, instance, *, zero_payload, capacity, scalar, forward=False):
    writer = "ForwardPush" if forward else "Push"
    datum = "%zero" if zero_payload else f"%{lane}_sequence"
    if scalar:
        payload_type = "!word"
        payload = ""
        value = datum
        read = ""
        pop = f"%{lane}_head"
        monitor = "ScalarPop"
        fields = "!word"
    else:
        payload_type = "!packet"
        value = f"%{lane}_packet"
        checksum = "%zero" if zero_payload else f"%{lane}_checksum"
        payload = f"""
    %{lane}_checksum = "ac.bits.unary"(%{lane}_sequence) {{opcode = "not"}} : (!word) -> !word
    {value} = "ac.struct.create"({datum}, {checksum}) : (!word, !word) -> !packet
"""
        read = f"""
    %{lane}_data = "ac.struct.get"(%{lane}_head) {{field = "sequence"}} : (!packet) -> !word
    %{lane}_tag = "ac.struct.get"(%{lane}_head) {{field = "checksum"}} : (!packet) -> !word
"""
        pop = f"%{lane}_data, %{lane}_tag"
        monitor = "PacketPop"
        fields = "!word, !word"
    return f"""
    %{lane}_sequence = "gfir.register"(%wclk, %rst, %{lane}_write, %{lane}_next, %zero, %zero) {{
      instance_name = "{lane}_sequence",
      occurrence = {{site = {{definition = @cdc.scoreboard.Top, ast_path = [{{kind = "field", name = "{lane}_sequence"}}]}}, expansion = []}},
      callee = @pycircuit.__builtins__.dffe,
      type_arguments = [!word], edge = "posedge", reset_kind = "async", reset_polarity = "high", init_kind = "explicit"
    }} : (!bit, !bit, !bit, !word, !word, !word) -> !word
    %{lane}_next = "ac.bits.binary"(%{lane}_sequence, %one) {{opcode = "add"}} : (!word, !word) -> !word
{payload}
    %{lane}_head, %{lane}_write, %{lane}_read = "gfir.async_fifo"(%wclk, %rclk, %rst, %rst, {value}, %yes, %yes) {{
      instance_name = "{lane}_cdc", occurrence = {{site = {{definition = @cdc.scoreboard.Top, ast_path = [{{kind = "field", name = "{lane}"}}]}}, expansion = []}},
      depth = {capacity} : i64, write_domain = "W", read_domain = "R", write_edge = "posedge",
      read_edge = "posedge", write_reset_polarity = "high", read_reset_polarity = "high"
    }} : (!bit, !bit, !bit, !bit, {payload_type}, !bit, !bit) -> ({payload_type}, !bit, !bit)
{read}
    gfir.instance @{instance} of @cdc.scoreboard.{writer} {{domains = {{default = "W"}}}}
    gfir.call @{instance}(%{lane}_write, %{lane}_sequence, %wclk) : (!bit, !word, !bit) -> ()
    gfir.instance @{lane}_pop of @cdc.scoreboard.{monitor} {{domains = {{default = "R"}}}}
    gfir.call @{lane}_pop(%{lane}_read, {pop}, %rclk) : (!bit, {fields}, !bit) -> ()
"""


def _saved_fifo_system(tmp_path, *, zero_payload, mixed=False, bound=False):
    rows, _ = _fifo_rows()
    samples = ", ".join(json.dumps("".join(map(str, row))) for row in rows)
    monitors = _fifo_monitor("Push", "fifo push", 1) + _fifo_monitor(
        "PacketPop", "fifo pop", 2
    )
    lanes = _fifo_system_lane(
        "packet", "generic_fifo", zero_payload=zero_payload, capacity=4, scalar=False
    )
    if mixed:
        monitors += _fifo_monitor("ScalarPop", "scalar fifo pop", 1)
        if bound:
            monitors += FIFO_FORWARD_PUSH
        lanes += _fifo_system_lane(
            "scalar",
            "scalar_fifo",
            zero_payload=True,
            capacity=8 if bound else 4,
            scalar=True,
            forward=bound,
        )
    assembly = (
        STRUCTURED_FIFO_SYSTEM.replace("@MONITORS@", monitors)
        .replace("@LANES@", lanes)
        .replace("@ROWS@", samples)
    )
    anchor = tmp_path / "saved-gfir"
    _portable_gfir(anchor, assembly, "cdc.scoreboard.Top", "scoreboard.py")
    original = _tree(anchor)
    _ok(_cli("link", "--from-gfir", str(anchor), "--verify-only"))
    final = tmp_path / "fifo.ac"
    _ok(_cli("link", "--from-gfir", str(anchor), "--target", "final", "-o", str(final)))
    assert _tree(anchor) == original
    return final


@pytest.mark.parametrize("generic", [False, True], ids=["packet", "generic_packet"])
def test_fifo_system_saved_gfir_independent_scoreboard(tmp_path, generic):
    final = _saved_fifo_system(tmp_path, zero_payload=generic)
    digest = hashlib.sha256(final.read_bytes()).hexdigest()
    traces = [
        _fifo_scoreboard(records, zero_payload=generic)
        for records in _system_target_records(final, tmp_path)
    ]
    assert traces[0] == traces[1] == traces[2]
    assert hashlib.sha256(final.read_bytes()).hexdigest() == digest


@pytest.mark.parametrize("bound", [False, True], ids=["same_depth", "bound_depths"])
def test_mixed_actual_fifo_saved_gfir_independent_scoreboards(tmp_path, bound):
    final = _saved_fifo_system(tmp_path, zero_payload=True, mixed=True, bound=bound)
    digest = hashlib.sha256(final.read_bytes()).hexdigest()
    traces = []
    for records in _system_target_records(final, tmp_path):
        packet = _fifo_scoreboard(
            records, zero_payload=True, push_instance="root/generic_fifo"
        )
        scalar = _fifo_scoreboard(
            records,
            zero_payload=True,
            push_instance="root/scalar_fifo/fifo" if bound else "root/scalar_fifo",
            pop_event="scalar fifo pop",
            capacity=8 if bound else 4,
        )
        # Each scoreboard independently requires pushes, reads, wrap, full,
        # backpressure and final drain; an unused shared instance cannot pass.
        traces.append((packet, scalar))
    assert traces[0] == traces[1] == traces[2]
    assert hashlib.sha256(final.read_bytes()).hexdigest() == digest


def _system_target_records(final, tmp_path):
    cpp = tmp_path / "cpp"
    cpp.mkdir()
    executable = _bundle(final, cpp, "cpp")
    traces = []
    for workers in (1, 2):
        records = _records(_ok(_run([str(executable), "--workers", str(workers)])))
        traces.append(records)
    rtl = tmp_path / "rtl"
    _ok(_cli("emit", str(final), "--target", "verilog", "-o", str(rtl)))
    # Use the generated System driver and its finite multi-domain rows, with a
    # true four-state engine regardless of the current trace's known payloads.
    receipt = json.loads((rtl / "generated.json").read_text())
    sources = [rtl / row["path"] for row in receipt["files"] if row["role"] == "rtl"]
    drivers = [
        rtl / row["path"]
        for row in receipt["files"]
        if Path(row["path"]).name == "simulation_top.sv"
    ]
    assert len(drivers) == 1
    sources.extend(drivers)
    executable_rtl = tmp_path / "system.vvp"
    standard = _install() / "include/verilog"
    _ok(
        _run(
            [
                "iverilog",
                "-g2012",
                "-s",
                "pycircuit_sim",
                "-o",
                str(executable_rtl),
                str(standard / "dff.v"),
                str(standard / "dffe.v"),
                *map(str, sources),
            ]
        )
    )
    traces.append(_records(_ok(_run(["vvp", str(executable_rtl)]))))
    return traces


def _async_reg_schedule():
    # Source clock stays low for every row. Stable-level eventual visibility is
    # independent of that clock and does not assert an internal stage count.
    rows = [(0, 0, 0, 1), (0, 0, 0, 0)]
    checkpoints = []
    for phase in range(4):
        if phase == 2:
            rows.extend([(0, 0, 0, 1), (0, 0, 0, 0)])
        if phase == 3:
            rows.extend([(1, 0, 0, 0), (0, 0, 0, 0)])
        for _ in range(10):
            level = int(phase == 1)
            rows.extend([(level, 0, 0, 0), (level, 0, 1, 0)])
        checkpoints.append((len(rows) - 1, int(phase == 1)))
    return rows, checkpoints


def _assert_async_reg_trace(observed):
    rows, checkpoints = _async_reg_schedule()
    for epoch, (value, clock, reset) in observed.items():
        assert (clock, reset) == rows[epoch][2:]
        assert value in (0, 1)
    for epoch, expected in checkpoints:
        assert epoch in observed, "target observation made no progress"
        assert observed[epoch][0] == expected
    # A short pulse with no target edge is not a queued event.
    pulse_start = checkpoints[2][0] + 1
    assert all(
        value[0] == 0 for epoch, value in observed.items() if epoch >= pulse_start
    )


def _async_reg_trace(records):
    observed = {}
    for record in records:
        if record.get("kind") != "log" or record["spec"]["event"] != "async level":
            continue
        epoch = int(record["evaluation_epoch"])
        assert epoch not in observed
        observed[epoch] = tuple(int(value["value"]) for value in record["values"])
    _assert_async_reg_trace(observed)
    return observed


STRUCTURED_ASYNC_SYSTEM = r"""
!b = !ac.bits<1>
#owner = {package = "cdc", path = "level_system.py"}
#site = {site = {definition = @cdc.level_system.Top, ast_path = []}, expansion = []}
#span = {path = "level_system.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}
module attributes {gfir.contract = 1 : i64, ac.source_units = [#owner]} {
  gfir.module @cdc.level_system.Monitor(%value: !b, %clock: !b) -> ()
      attributes {source_owner = #owner, input_names = ["value", "clock"], output_names = [], domains = ["default"], reset_kind = "async"} {
    %inactive_reset = "ac.bits.constant"() {value = #ac.math_int<0>} : () -> !b
    "gfir.rule"(%value, %clock, %inactive_reset) ({
    ^bb0(%level: !b, %sample_clock: !b, %sample_reset: !b):
      gfir.effect log(%level, %sample_clock, %sample_reset) {
        spec = {level = "info", event = "async level", items = [{kind = "value", ordinal = 0 : i32},
          {kind = "value", ordinal = 1 : i32}, {kind = "value", ordinal = 2 : i32}]}
      } : (!b, !b, !b)
      gfir.yield
    }) {sym_name = "observe_level", function_type = (!b, !b, !b) -> ()} : (!b, !b, !b) -> ()
    gfir.yield
  }
  gfir.module @cdc.level_system.Top(%data: !b, %wclk: !b, %rclk: !b, %rst: !b) -> ()
      attributes {source_owner = #owner, input_names = ["source_bit", "write_clock", "pyc_clk", "pyc_rst"], output_names = [], domains = ["W", "R"]} {
    %q = "gfir.async_reg"(%wclk, %rclk, %rst, %data) {
      instance_name = "level", occurrence = #site, source_domain = "W", target_domain = "R", target_edge = "posedge", reset_polarity = "high"
    } : (!b, !b, !b, !b) -> !b
    gfir.instance @monitor of @cdc.level_system.Monitor {domains = {default = "R"}}
    gfir.call @monitor(%q, %rclk) : (!b, !b) -> ()
    gfir.yield
  }
  gfir.root @cdc.level_system.Top kind "system" {
    domains = [{name = "W", edge = "rising", clock = {input = 1 : i64}, reset = {input = 3 : i64}},
      {name = "R", edge = "rising", clock = {input = 2 : i64}, reset = {input = 3 : i64}}],
    system_samples = {inputs = [0 : i32, 1 : i32, 2 : i32, 3 : i32], rows = [@ROWS@], origin = #site, location = #span}
  }
}
"""


def test_async_reg_system_saved_gfir_independent_trace(tmp_path):
    rows, _ = _async_reg_schedule()
    samples = ", ".join(json.dumps("".join(map(str, row))) for row in rows)
    anchor = tmp_path / "saved-gfir"
    assembly = STRUCTURED_ASYNC_SYSTEM.replace("@ROWS@", samples)
    _portable_gfir(anchor, assembly, "cdc.level_system.Top", "level_system.py")
    original = _tree(anchor)
    _ok(_cli("link", "--from-gfir", str(anchor), "--verify-only"))
    final = tmp_path / "async_reg.ac"
    _ok(_cli("link", "--from-gfir", str(anchor), "--target", "final", "-o", str(final)))
    assert "ac.routed_contract" not in final.read_text(encoding="utf-8")
    digest = hashlib.sha256(final.read_bytes()).hexdigest()
    traces = [
        _async_reg_trace(records) for records in _system_target_records(final, tmp_path)
    ]
    assert traces[0] == traces[1] == traces[2]
    assert hashlib.sha256(final.read_bytes()).hexdigest() == digest
    assert _tree(anchor) == original

    fewer_inputs = assembly.replace("2 : i32, 3 : i32], rows", "2 : i32], rows")
    fewer_rows = ", ".join(json.dumps("".join(map(str, row[:3]))) for row in rows)
    wide_input = assembly.replace(
        "%rclk: !b, %rst: !b) -> ()",
        "%rclk: !b, %rst: !b, %unused: !ac.bits<2>) -> ()",
    ).replace(
        '"pyc_clk", "pyc_rst"], output_names',
        '"pyc_clk", "pyc_rst", "unused"], output_names',
    )
    wide_input = wide_input.replace("3 : i32], rows", "3 : i32, 4 : i32], rows")
    wide_rows = ", ".join(json.dumps("".join(map(str, row)) + "0") for row in rows)
    for label, invalid, diagnostic in (
        (
            "incomplete",
            fewer_inputs.replace(samples, fewer_rows),
            "explicit System samples must cover its closed logical input boundary",
        ),
        (
            "out-of-range",
            assembly.replace("3 : i32], rows", "4 : i32], rows"),
            "System sample inputs require unique logical input ordinals",
        ),
        (
            "wide",
            wide_input.replace(samples, wide_rows),
            "System sample controls require one-bit logical inputs",
        ),
    ):
        invalid_package = tmp_path / label
        _portable_gfir(
            invalid_package, invalid, "cdc.level_system.Top", "level_system.py"
        )
        rejected = _cli(
            "link",
            "--from-gfir",
            str(invalid_package),
            "--target",
            "final",
            "-o",
            str(final),
            "--replace",
        )
        assert (
            rejected.returncode != 0 and diagnostic in rejected.stderr
        ), rejected.stderr
        assert hashlib.sha256(final.read_bytes()).hexdigest() == digest


STRUCTURED_ASYNC_REG = r"""
!b = !ac.bits<1>
#owner = {package = "cdc", path = "level.py"}
#site = {site = {definition = @cdc.level.Sync, ast_path = [{kind = "index", value = 0 : i64}]}, expansion = []}
module attributes {gfir.contract = 1 : i64, ac.source_units = [#owner]} {
  gfir.module @cdc.level.Sync(%data: !b, %wclk: !b, %rclk: !b, %rst: !b) -> (!b)
      attributes {source_owner = #owner, input_names = ["source_bit", "write_clock", "read_clock", "reset"], output_names = ["q"], domains = ["W", "R"], ac.port_domains = {outputs = {q = "R"}}} {
    %q = "gfir.async_reg"(%wclk, %rclk, %rst, %data) {instance_name = "level", occurrence = #site, source_domain = "W", target_domain = "R", target_edge = "posedge", reset_polarity = "high"} : (!b, !b, !b, !b) -> !b
    gfir.yield %q : !b
  }
  gfir.root @cdc.level.Sync kind "module" {domains = [{name = "W", edge = "rising", clock = {input = 1 : i64}, reset = {input = 3 : i64}}, {name = "R", edge = "rising", clock = {input = 2 : i64}, reset = {input = 3 : i64}}]}
}
"""


STRUCTURED_ASYNC_REG_CPP = r"""
#include "pycircuit_system.hpp"
#include <iostream>
#include <stdexcept>
using Bit = gfsim::wire<gfsim::Bits<1>>;
static Bit bit(unsigned v) { return Bit::known(gfsim::Bits<1>{v}); }
int main() {
  const unsigned rows[][4] = {@ROWS@};
  for (unsigned workers : {1u, 2u}) {
    pyc_dut dut(workers);
    dut.drive({bit(0), bit(0), bit(0), bit(1)});
    dut.system().Build();
    dut.system().Reset();
    unsigned epoch = 0;
    for (const auto &row : rows) {
      dut.drive({bit(row[0]), bit(row[1]), bit(row[2]), bit(row[3])});
      if (dut.system().Step() != gfsim::SimStepResult::Running)
        throw std::runtime_error("async register step failed");
      auto q = dut.sample().q.packed();
      if (q.knownMask().value() != 1 || q.zMask().value() != 0)
        throw std::runtime_error("async register output is unknown");
      std::cout << workers << ' ' << epoch++ << ' ' << q.value().value() << '\n';
    }
  }
}
"""


def test_structured_async_reg_preserves_stable_levels_and_loses_unclocked_pulse(
    tmp_path,
):
    design = tmp_path / "level.gfir.mlir"
    design.write_text(STRUCTURED_ASYNC_REG, encoding="utf-8")
    suffix = ".exe" if sys.platform == "win32" else ""
    optimizer = str(_install() / "bin" / f"pycircuit-opt{suffix}")
    final = tmp_path / "level.ac"
    _ok(
        _run(
            [
                optimizer,
                str(design),
                "--gfir-to-hwir",
                "--ac-verify-hardware",
                "-o",
                str(final),
            ]
        )
    )
    hardware = final.read_text(encoding="utf-8")
    assert "ac.cdc.refinement" in hardware
    assert "ac.routed_contract" not in hardware
    _ok(_run([optimizer, str(final), "--ac-verify-hardware", "-o", os.devnull]))

    wrong = tmp_path / "wrong.gfir.mlir"
    wrong.write_text(
        STRUCTURED_ASYNC_REG.replace(
            "(%wclk, %rclk, %rst, %data)", "(%data, %rclk, %rst, %data)", 1
        ),
        encoding="utf-8",
    )
    rejected = _run([optimizer, str(wrong), "--gfir-to-hwir"])
    assert rejected.returncode == 1, rejected.stdout + rejected.stderr
    assert "pins must match their declared domain inputs" in rejected.stderr
    wrong_final = tmp_path / "wrong-domain.ac"
    port_domain = 'outputs = {q = "R"}'
    assert port_domain in hardware
    wrong_final.write_text(
        hardware.replace(port_domain, 'outputs = {q = "W"}', 1), encoding="utf-8"
    )
    rejected = _run([optimizer, str(wrong_final), "--ac-verify-hardware"])
    assert rejected.returncode == 1, rejected.stdout + rejected.stderr
    assert "ordinary data/control connection crosses actual" in rejected.stderr

    rows, _ = _async_reg_schedule()
    cpp = STRUCTURED_ASYNC_REG_CPP.replace(
        "@ROWS@", ",".join("{" + ",".join(map(str, row)) + "}" for row in rows)
    )
    cpp_stdout = _build_native_probe(final, tmp_path, cpp)
    native = {1: {}, 2: {}}
    for line in cpp_stdout.splitlines():
        workers, epoch, value = map(int, line.split())
        assert epoch not in native[workers]
        native[workers][epoch] = (value, *rows[epoch][2:])
    assert native[1] == native[2]

    rtl = tmp_path / "rtl"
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
    bench = tmp_path / "probe.sv"
    stimuli = "\n".join(
        f"    {{data, wclk, rclk, reset}} <= 4'b{''.join(map(str, row))}; #2; "
        f'$display("{epoch} %b", q);'
        for epoch, row in enumerate(rows)
    )
    bench.write_text(
        "module async_reg_probe;\n"
        "  logic data=0, wclk=0, rclk=0, reset=0;\n"
        "  wire q;\n"
        "  pyc_root dut(.source_bit(data), .write_clock(wclk),\n"
        "               .read_clock(rclk), .reset(reset), .q(q));\n"
        "  initial begin\n" + stimuli + "\n    $finish;\n  end\nendmodule\n",
        encoding="utf-8",
    )
    observed_rtl = {}
    stdout = _simulate_rtl(rtl, bench, tmp_path / "level.vvp", "async_reg_probe")
    for line in stdout.splitlines():
        fields = line.split()
        if fields and fields[0].isdigit():
            epoch = int(fields[0])
            assert epoch not in observed_rtl
            observed_rtl[epoch] = (int(fields[1], 2), *rows[epoch][2:])

    for observed in (native[1], observed_rtl):
        assert set(observed) == set(range(len(rows)))
        _assert_async_reg_trace(observed)
        for epoch, row in enumerate(rows):
            if row[3]:
                assert observed[epoch + 1][0] == 0


PHYSICAL_BARRIER_RTL = r"""
module physical_barrier_probe;
  logic af=0,aslow=0,bf=0,bslow=0,rst=0;
  logic bad_fast=1,bad_slow=0;
  pyc_root a(.write_clock(af),.pyc_7079635f636c6b(aslow),.pyc_7079635f727374(rst));
  pyc_root b(.write_clock(bf),.pyc_7079635f636c6b(bslow),.pyc_7079635f727374(rst));
  pyc_root invalid_start(.write_clock(bad_fast),.pyc_7079635f636c6b(bad_slow),.pyc_7079635f727374(rst));
  task check(input integer expected);
    if(a.dut.pyc_instance_fast.q!==expected || a.dut.pyc_instance_slow.q!==expected ||
       b.dut.pyc_instance_fast.q!==expected || b.dut.pyc_instance_slow.q!==expected)
      $fatal(1,"multi-domain commit barrier or drive order changed observable Q");
    if(invalid_start.dut.pyc_instance_fast.q!==9'd5 ||
       invalid_start.dut.pyc_instance_slow.q!==9'd5)
      $fatal(1,"invalid initial clock committed state");
  endtask
  task batch(input logic level,input integer expected);
    #1;af<=level;aslow<=level; // same-region batch, fast written first
    bslow<=level;bf<=level;   // equivalent batch, slow written first
    bad_fast<=level;bad_slow<=level; // rejected startup remains frozen
    #1;check(expected);
  endtask
  initial begin
    #1;check(5);
    batch(1,6);batch(0,6);batch(1,7);batch(0,7);
    batch(1,7); // only slow has X guard; fast must not commit eight
    batch(0,7);batch(1,7); // sticky failure freezes both domains
    $display("PHYSICAL_BARRIER_OK");$finish;
  end
endmodule
"""


BARRIER_CPP = r"""
#include "pycircuit_system.hpp"
#include <stdexcept>
using Bit=gfsim::wire<gfsim::Bits<1>>;
static Bit b(unsigned x){return Bit::known(gfsim::Bits<1>{x});}
int main(){for(unsigned workers:{1u,2u}){
  pyc_dut dut(workers);dut.drive({b(0),b(0),b(0)});
  dut.system().Build();dut.system().Reset();
  for(unsigned level:{0u,1u,0u,1u,0u}){
    dut.drive({b(level),b(level),b(0)});
    if(dut.system().Step()!=gfsim::SimStepResult::Running)
      throw std::runtime_error("early multi-domain failure");
  }
  auto epoch=dut.system().cycle();dut.drive({b(1),b(1),b(0)});
  if(dut.system().Step()!=gfsim::SimStepResult::Failed || dut.system().cycle()!=epoch)
    throw std::runtime_error("failed multi-domain epoch committed");
}}
"""


MANAGED_BARRIER_RTL = r"""
module managed_barrier_probe;
  logic fast=0,slow=0,rst=0,permit=0;
  logic[2:0]phase=0;wire complete,sampling_error,error;
  pyc_root dut(.write_clock(fast),.pyc_7079635f636c6b(slow),.pyc_7079635f727374(rst),
    .pyc_phase(phase),.pyc_root_commit_ok(permit),.pyc_check_complete(complete),
    .pyc_sampling_error(sampling_error),.pyc_local_error(error));
  task check(input integer expected);
    if(dut.dut.pyc_instance_fast.q!==expected || dut.dut.pyc_instance_slow.q!==expected)
      $fatal(1,"managed multi-domain Q differs");
  endtask
  task commit;
    permit=1;phase=2;#1;phase=0;permit=0;#1;
  endtask
  task step(input logic level,input integer expected);
    fast=level;slow=level;#1;phase=1;#1;
    if(error!==0 || sampling_error!==0 || complete!==1)$fatal(1,"prepare failed");
    commit();check(expected);
  endtask
  initial begin
    phase=4;#1;commit();check(5);
    step(0,5);step(1,6);step(0,6);step(1,7);step(0,7);
    fast=1;slow=1;#1;phase=1;#1;
    if(error!==1)$fatal(1,"slow X guard did not fail");
    check(7);phase=3;#1;phase=0;#1;check(7);
    // Retry the same high levels with synchronous reset. If either clock
    // history committed on failure, that child's reset edge would be lost.
    rst=1;step(1,0);
    $display("MANAGED_BARRIER_OK");$finish;
  end
endmodule
"""


def _verify_two_domain_event_consumers(final, tmp_path):
    digest = hashlib.sha256(final.read_bytes()).hexdigest()
    _build_native_probe(final, tmp_path, BARRIER_CPP)
    for mode, source, top, marker in (
        ("managed", MANAGED_BARRIER_RTL, "managed_barrier_probe", "MANAGED_BARRIER_OK"),
        (
            "physical",
            PHYSICAL_BARRIER_RTL,
            "physical_barrier_probe",
            "PHYSICAL_BARRIER_OK",
        ),
    ):
        generated = tmp_path / mode
        _ok(
            _cli(
                "emit",
                str(final),
                "--target",
                "verilog",
                "--rtl-mode",
                mode,
                "-o",
                str(generated),
            )
        )
        ports = json.loads((generated / "ports.json").read_text())
        assert ports["schema_version"] == 2
        assert {row["clock_input"] for row in ports["domains"]["endpoints"]} == {0, 1}
        if mode == "physical":
            _compile_synthesis(generated, tmp_path / "synthesis.vvp")
        bench = tmp_path / f"{mode}.sv"
        bench.write_text(source)
        transcript = _simulate_rtl(generated, bench, tmp_path / f"{mode}.vvp", top)
        assert marker in transcript
        if mode == "physical":
            assert transcript.count("PYCIRCUIT_PHYSICAL_FAULT") == 3
    assert hashlib.sha256(final.read_bytes()).hexdigest() == digest


STRUCTURED_BARRIER_LANE = r"""
  gfir.module @cdc.barrier.@LANE@() -> (!word)
      attributes {source_owner = #owner, input_names = [], output_names = ["q"], domains = ["default"]} {
    %initial = "ac.bits.constant"() {value = #ac.math_int<5>} : () -> !word
    %reset_value = "ac.bits.constant"() {value = #ac.math_int<0>} : () -> !word
    gfir.var @count init %initial reset(%reset_value : !word) : !word
    "gfir.rule"() ({
      %old = gfir.read @count : !word
      %limit = "ac.bits.constant"() {value = #ac.math_int<7>} : () -> !word
      %one = "ac.bits.constant"() {value = #ac.math_int<1>} : () -> !word
      %yes = "ac.bits.constant"() {value = #ac.math_int<1>} : () -> !bit
      %poison = "ac.bits.constant4"() {pattern = "@POISON@"} : () -> !bit
      %at_limit = "ac.bits.compare"(%old, %limit) {predicate = "case_eq"} : (!word, !word) -> !bit
      %enable = "ac.bits.select"(%at_limit, %poison, %yes) : (!bit, !bit, !bit) -> !bit
      gfir.guard %enable : !bit
      %next = "ac.bits.binary"(%old, %one) {opcode = "add"} : (!word, !word) -> !word
      "gfir.write"(%next) {state = @count} : (!word) -> ()
      gfir.yield
    }) {sym_name = "advance", function_type = () -> ()} : () -> ()
    %q = gfir.read @count : !word
    gfir.yield %q : !word
  }
"""


STRUCTURED_TWO_DOMAIN_BARRIER = r"""
!bit = !ac.bits<1>
!word = !ac.bits<9>
#owner = {package = "cdc", path = "barrier.py"}
module attributes {gfir.contract = 1 : i64, ac.source_units = [#owner]} {
@LANES@
  gfir.module @cdc.barrier.Top(%fast: !bit, %slow: !bit, %reset: !bit) -> ()
      attributes {source_owner = #owner, input_names = ["write_clock", "pyc_clk", "pyc_rst"], output_names = [], domains = ["W", "R"]} {
    gfir.instance @fast of @cdc.barrier.Fast {domains = {default = "W"}}
    gfir.instance @slow of @cdc.barrier.Slow {domains = {default = "R"}}
    %fast_q = gfir.call @fast() : () -> !word
    %slow_q = gfir.call @slow() : () -> !word
    gfir.yield
  }
  gfir.root @cdc.barrier.Top kind "module" {domains = [{name = "R", edge = "rising", clock = {input = 1 : i64}, reset = {input = 2 : i64}}, {name = "W", edge = "rising", clock = {input = 0 : i64}, reset = {input = 2 : i64}}]}
}
"""


def test_structured_two_domain_event_batch_has_one_commit_barrier(tmp_path):
    lanes = [
        STRUCTURED_BARRIER_LANE.replace("@LANE@", name).replace("@POISON@", guard)
        for name, guard in (("Fast", "1"), ("Slow", "x"))
    ]
    design = tmp_path / "barrier.gfir.mlir"
    design.write_text(
        STRUCTURED_TWO_DOMAIN_BARRIER.replace("@LANES@", "".join(lanes)),
        encoding="utf-8",
    )
    suffix = ".exe" if sys.platform == "win32" else ""
    optimizer = str(_install() / "bin" / f"pycircuit-opt{suffix}")
    final = tmp_path / "barrier.ac"
    _ok(
        _run(
            [
                optimizer,
                str(design),
                "--gfir-to-hwir",
                "--ac-verify-hardware",
                "-o",
                str(final),
            ]
        )
    )
    assert "ac.routed_contract" not in final.read_text(encoding="utf-8")
    _ok(_run([optimizer, str(final), "--ac-verify-hardware", "-o", os.devnull]))
    _verify_two_domain_event_consumers(final, tmp_path)


STRUCTURED_RESET_VALUE = r"""
!bit = !ac.bits<1>
!word = !ac.bits<9>
#owner = {package = "reset_value", path = "fixture.py"}
module attributes {gfir.contract = 1 : i64, ac.source_units = [#owner]} {
  gfir.module @reset_value.fixture.Held(%enable: !bit) -> !word
      attributes {source_owner = #owner, input_names = ["enable"], output_names = ["q"], domains = ["default"]} {
    %initial = "ac.bits.constant"() {value = #ac.math_int<5>} : () -> !word
    %reset_value = "ac.bits.constant"() {value = #ac.math_int<0>} : () -> !word
    gfir.var @count init %initial reset(%reset_value : !word) : !word
    "gfir.rule"(%enable) ({
    ^bb0(%allow: !bit):
      gfir.guard %allow : !bit
      %old = gfir.read @count : !word
      %one = "ac.bits.constant"() {value = #ac.math_int<1>} : () -> !word
      %next = "ac.bits.binary"(%old, %one) {opcode = "add"} : (!word, !word) -> !word
      "gfir.write"(%next) {state = @count} : (!word) -> ()
      gfir.yield
    }) {sym_name = "advance", function_type = (!bit) -> ()} : (!bit) -> ()
    %q = gfir.read @count : !word
    gfir.yield %q : !word
  }
  gfir.root @reset_value.fixture.Held kind "module" {domains = [{name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}]}
}
"""


def test_saved_gfir_reset_value_public_consumers(tmp_path):
    anchor = tmp_path / "saved-gfir"
    _portable_gfir(
        anchor, STRUCTURED_RESET_VALUE, "reset_value.fixture.Held", "fixture.py"
    )
    original = _tree(anchor)
    _ok(_cli("link", "--from-gfir", str(anchor), "--verify-only"))
    final = tmp_path / "final.ac"
    _ok(_cli("link", "--from-gfir", str(anchor), "--target", "final", "-o", str(final)))
    identity = hashlib.sha256(final.read_bytes()).hexdigest()
    cpp = tmp_path / "cpp"
    _ok(_cli("emit", str(final), "--target", "cpp", "-o", str(cpp)))
    (cpp / "state_reset_probe.cpp").write_text(CPP)
    with (cpp / "CMakeLists.txt").open("a") as cmake:
        cmake.write(
            "\nadd_executable(state_reset_probe state_reset_probe.cpp)\n"
            "target_link_libraries(state_reset_probe PRIVATE pycircuit_modules)\n"
        )
    consumer = tmp_path / "consumer-build"
    _ok(
        _run(
            [
                "cmake",
                "-S",
                str(cpp),
                "-B",
                str(consumer),
                "-G",
                "Ninja",
                f"-Dpycircuit_DIR={_install() / 'share/pycircuit/cmake'}",
            ]
        )
    )
    _ok(_run(["cmake", "--build", str(consumer), "--target", "state_reset_probe"]))
    _ok(_run([str(next(consumer.rglob("state_reset_probe")))]))
    rtl = tmp_path / "rtl"
    _ok(_cli("emit", str(final), "--target", "verilog", "-o", str(rtl)))
    bench = tmp_path / "state_reset_probe.sv"
    bench.write_text(RTL)
    binary = tmp_path / "state_reset_probe.vvp"
    assert "STATE_RESET_VALUE_OK" in _simulate_rtl(
        rtl, bench, binary, "state_reset_probe"
    )
    physical = tmp_path / "physical"
    _ok(
        _cli(
            "emit",
            str(final),
            "--target",
            "verilog",
            "--rtl-mode",
            "physical",
            "-o",
            str(physical),
        )
    )
    physical_bench = tmp_path / "state_reset_physical.sv"
    physical_bench.write_text(PHYSICAL_RTL)
    transcript = _simulate_rtl(
        physical, physical_bench, tmp_path / "physical.vvp", "state_reset_physical"
    )
    assert "STATE_RESET_PHYSICAL_OK" in transcript
    assert transcript.count("PYCIRCUIT_PHYSICAL_FAULT") == 1
    assert hashlib.sha256(final.read_bytes()).hexdigest() == identity
    assert _tree(anchor) == original


CDC_ROLLBACK_CPP = r"""
#include "pycircuit_system.hpp"
#include <stdexcept>
using Bit=gfsim::wire<gfsim::Bits<1>>;
static Bit bit(unsigned x){return x<2 ? Bit::known(gfsim::Bits<1>{x}) :
  Bit::fromPacked(gfsim::FourState<1>::unknown());}
static void require(bool v){if(!v)throw std::runtime_error("CDC rollback oracle");}
int main(){for(unsigned workers:{1u,2u}){
  gfsim::WorkExecutor executor(workers);
  pyc_root reference("reference",&executor),replay("replay",&executor);
  auto pins=[](pyc_root &root,unsigned clock,unsigned reset,unsigned enable){
    root.PYC_CLOCK=bit(clock);root.PYC_RESET=bit(reset);root.PYC_ENABLE=bit(enable);
  };
  pins(reference,0,1,0);pins(replay,0,1,0);
  reference.Reset();replay.Reset();reference.Xfer();replay.Xfer();
  auto epoch=[&](unsigned rc,unsigned tc,unsigned reset,unsigned re,unsigned te,bool fail=false){
    pins(reference,rc,reset,re);pins(replay,tc,reset,te);
    reference.Work();replay.Work();
    require(reference.q.packed().parityEquivalent(replay.q.packed()));
    require(reference.synced.packed().parityEquivalent(replay.synced.packed()));
    gfsim::SimFailureInfo referenceFailure{},replayFailure{};
    require(reference.pyc_validate_checks(referenceFailure));
    require(replay.pyc_validate_checks(replayFailure)!=fail);
    reference.Xfer();if(fail)replay.DiscardNext();else replay.Xfer();
  };
  epoch(0,0,0,0,0);epoch(1,1,1,1,1);
  epoch(0,0,1,1,1);epoch(1,1,1,1,1);
  epoch(1,0,1,1,2,true); // failed second release event
  epoch(0,0,1,1,1);      // replay that exact event
  for(unsigned i=0;i<10;++i){epoch(1,1,1,1,1);epoch(0,0,1,1,1);}
  epoch(1,1,1,1,1);require(reference.synced.packed().isFullyKnown());
  require(reference.synced.value().value()==1);
  epoch(1,0,1,1,2,true); // failed X data capture after release
  epoch(0,0,1,0,0);
  for(unsigned i=0;i<10;++i){epoch(1,1,1,0,0);epoch(0,0,1,0,0);}
  epoch(1,1,1,0,0);require(reference.synced.packed().isFullyKnown());
  require(reference.synced.value().value()==0);
}}
"""


def _cdc_rollback_cpp(ports):
    names = {row["name"]: row["wire"] for row in ports["inputs"]}
    return (
        CDC_ROLLBACK_CPP.replace("PYC_CLOCK", names["pyc_clk"])
        .replace("PYC_RESET", names["pyc_rst"])
        .replace("PYC_ENABLE", names["enable"])
    )


CDC_ROLLBACK_RTL = r"""
module cdc_rollback_probe;
  logic rc=0,tc=0,rst=1,re=0,te=0,rpermit=0,tpermit=0;
  logic[2:0]rp=0,tp=0;wire[8:0]rq,tq;wire rs,ts;
  wire rcomplete,tcomplete,rerror,terror,rsampling,tsampling;
  pyc_root reference(.pyc_7079635f636c6b(rc),.pyc_7079635f727374(rst),.enable(re),.q(rq),.synced(rs),
    .pyc_phase(rp),.pyc_root_commit_ok(rpermit),.pyc_check_complete(rcomplete),
    .pyc_sampling_error(rsampling),.pyc_local_error(rerror));
  pyc_root replay(.pyc_7079635f636c6b(tc),.pyc_7079635f727374(rst),.enable(te),.q(tq),.synced(ts),
    .pyc_phase(tp),.pyc_root_commit_ok(tpermit),.pyc_check_complete(tcomplete),
    .pyc_sampling_error(tsampling),.pyc_local_error(terror));
  task same;
    if(rq!==tq || rs!==ts)$fatal(1,"discarded CDC epoch changed later behavior");
  endtask
  task epoch(input logic rclock,tclock,reset,ren,ten,failed=0);
    rc=rclock;tc=tclock;rst=reset;re=ren;te=ten;#1;rp=1;tp=1;#1;
    same();
    if(rerror!==0 || rsampling!==0 || rcomplete!==1 || tcomplete!==1)
      $fatal(1,"incomplete CDC work");
    if(terror!==failed || tsampling!==0)$fatal(1,"unexpected CDC precheck result");
    rpermit=1;rp=2;tpermit=!failed;tp=failed?3:2;#1;
    rp=0;tp=0;rpermit=0;tpermit=0;#1;same();
  endtask
  initial begin
    rp=4;tp=4;#1;rpermit=1;tpermit=1;rp=2;tp=2;#1;
    rp=0;tp=0;rpermit=0;tpermit=0;#1;same();
    epoch(0,0,0,0,0);epoch(1,1,1,1,1);
    epoch(0,0,1,1,1);epoch(1,1,1,1,1);
    epoch(1,0,1,1,1'bx,1);epoch(0,0,1,1,1);
    repeat(10)begin epoch(1,1,1,1,1);epoch(0,0,1,1,1);end
    if(rs!==1)$fatal(1,"CDC failed to release and convey stable one");
    epoch(1,1,1,1,1);epoch(1,0,1,1,1'bx,1);epoch(0,0,1,0,0);
    repeat(10)begin epoch(1,1,1,0,0);epoch(0,0,1,0,0);end
    if(rs!==0)$fatal(1,"CDC failed to convey stable zero");
    $display("CDC_ROLLBACK_OK");$finish;
  end
endmodule
"""


def test_cdc_release_and_data_rollback_match_successful_replay(tmp_path):
    anchor = tmp_path / "saved-gfir"
    synchronizer = STRUCTURED_ASYNC_REG.replace(
        'target_edge = "posedge", reset_polarity = "high"',
        'target_edge = "negedge", reset_polarity = "low"',
    )
    _portable_gfir(anchor, synchronizer, "cdc.level.Sync", "level.py")
    original = _tree(anchor)
    refined = tmp_path / "synchronizer.ac"
    _ok(
        _cli(
            "link", "--from-gfir", str(anchor), "--target", "final", "-o", str(refined)
        )
    )
    hardware = refined.read_text(encoding="utf-8")
    first_module = hardware.index("\n") + 1
    entry = hardware.index('  "ac.system"')
    component = hardware[first_module:entry]
    component = component.replace(', ac.port_domains = {outputs = {q = "R"}}', "")
    component = component.replace(', ac.default_domain = "W"', "")
    assert "ac.cdc.refinement" in component
    assert 'sym_name = "pycircuit.__builtins__.dffe_policy"' not in component

    # The original native sampled Rule uses falling-edge/active-low policy.
    # Its CDC inputs were both bound to the same actual clock. Keep that
    # binding while taking the complete synchronizer from Structured lowering.
    native = _ASYNC_NEGATIVE_FINAL.read_text(encoding="utf-8")
    native = native.replace(
        "ac.source_units = [#owner]",
        'ac.source_units = [{package = "cdc", path = "level.py"}, #owner]',
    )
    begin = native.index('  "ac.module.import"')
    native = native[:begin] + component + native[begin:]
    clocked_call = """
    %synced = "ac.instance"(%enable, %clk, %clk, %rst) {
      callee = @cdc.level.Sync, instance_name = "synchronizer", parameters = [], type_arguments = [],
      occurrence = {site = {definition = @reset_value.fixture.Held, ast_path = [{kind = "index", value = 8 : i64}]}, expansion = []},
      ac.domain_bindings = {W = "D", R = "D"}
    } : (!bit, !bit, !bit, !bit) -> !bit
    "ac.yield"(%q, %synced) : (!word, !bit) -> ()
"""
    native = native.replace('    "ac.yield"(%q) : (!word) -> ()', clocked_call)
    native = native.replace(
        "function_type = (!bit, !bit, !bit) -> !word,",
        "function_type = (!bit, !bit, !bit) -> (!word, !bit),",
    ).replace(
        'output_names = ["q"],\n    ac.domain_inputs',
        'output_names = ["q", "synced"],\n    ac.domain_inputs',
    )
    final = tmp_path / "rollback.ac"
    final.write_text(native, encoding="utf-8")
    digest = hashlib.sha256(final.read_bytes()).hexdigest()
    _build_native_probe(final, tmp_path, _cdc_rollback_cpp)
    generated = tmp_path / "rtl"
    _ok(_cli("emit", str(final), "--target", "verilog", "-o", str(generated)))
    bench = tmp_path / "rollback.sv"
    bench.write_text(CDC_ROLLBACK_RTL)
    assert "CDC_ROLLBACK_OK" in _simulate_rtl(
        generated, bench, tmp_path / "rollback.vvp", "cdc_rollback_probe"
    )
    assert hashlib.sha256(final.read_bytes()).hexdigest() == digest
    assert _tree(anchor) == original


def test_unsupported_fifo_capacity_preserves_existing_public_output(tmp_path):
    package = tmp_path / "supported"
    _portable_gfir(package, STRUCTURED_ASYNC_FIFO, "cdc.fifo.Buffer", "fifo.py")
    _ok(_cli("link", "--from-gfir", str(package), "--verify-only"))
    final = tmp_path / "protected.ac"
    _ok(
        _cli("link", "--from-gfir", str(package), "--target", "final", "-o", str(final))
    )
    before = final.read_bytes()

    invalid = tmp_path / "invalid"
    assembly = STRUCTURED_ASYNC_FIFO.replace("depth = 4", "depth = 3", 1)
    _portable_gfir(invalid, assembly, "cdc.fifo.Buffer", "fifo.py")
    rejected = _cli(
        "link",
        "--from-gfir",
        str(invalid),
        "--target",
        "final",
        "-o",
        str(final),
        "--replace",
    )
    assert rejected.returncode != 0
    assert "depth must be a power of two at least two" in rejected.stderr
    assert final.read_bytes() == before


def _compile_synthesis(generated, binary):
    """Elaborate the synthesis branch; this is not a functional simulation."""
    receipt = json.loads((generated / "generated.json").read_text())
    sources = [
        generated / row["path"] for row in receipt["files"] if row["role"] == "rtl"
    ]
    standard = _install() / "include/verilog"
    _ok(
        _run(
            [
                "iverilog",
                "-g2012",
                "-DSYNTHESIS",
                "-s",
                "pyc_root",
                "-o",
                str(binary),
                str(standard / "dff.v"),
                str(standard / "dffe.v"),
                *map(str, sources),
            ]
        )
    )


def test_table_selected_reset_retains_index_dependency_in_managed_metadata(tmp_path):
    # The original negative-edge native Rule samples the same selected reset
    # as storage. The independent metadata oracle checks that real path.
    assembly = (
        _ASYNC_NEGATIVE_FINAL.read_text(encoding="utf-8")
        .replace(
            "!word = !ac.bits<9>",
            """!word = !ac.bits<9>
#two = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<2>}}>
!reset_table = !ac.table<[#two], !bit>""",
        )
        .replace(
            "    %initial =",
            """    %off = "ac.bits.constant"() {value = #ac.math_int<0>} : () -> !bit
    %on = "ac.bits.constant"() {value = #ac.math_int<1>} : () -> !bit
    %levels = "ac.table.create"(%off, %on) : (!bit, !bit) -> !reset_table
    %selected = "ac.table.read"(%levels, %enable) : (!reset_table, !bit) -> !bit
    %initial =""",
        )
    )
    for original in ("%clk, %rst,", "%clk, %rst)"):
        assembly = assembly.replace(original, original.replace("%rst", "%selected"))
    final = tmp_path / "table-reset.ac"
    final.write_text(assembly, encoding="utf-8")
    generated = tmp_path / "managed"
    _ok(
        _cli(
            "emit",
            str(final),
            "--target",
            "verilog",
            "--rtl-mode",
            "managed",
            "-o",
            str(generated),
        )
    )
    ports = json.loads((generated / "ports.json").read_text())
    inputs = {row["name"]: row for row in ports["inputs"]}
    assert inputs["enable"]["ordinal"] == 0
    assert "reset" in inputs["enable"]["roles"]
    assert "reset" not in inputs["pyc_rst"]["roles"]
    resets = [
        reset
        for endpoint in ports["domains"]["endpoints"]
        for reset in endpoint["resets"]
    ]
    assert resets
    for reset in resets:
        assert reset["input_ordinal"] is None
        assert reset["input_dependencies"] == [0]
        assert (reset["kind"], reset["polarity"]) == ("async", "low")


FIFO_PAYLOAD_CPP = r"""
#include "pycircuit_system.hpp"
#include <stdexcept>
using Bit=gfsim::wire<gfsim::Bits<1>>;
using Word=gfsim::wire<gfsim::Bits<9>>;
static Bit bit(unsigned v){return Bit::known(gfsim::Bits<1>{v});}
static void require(bool v){if(!v)throw std::runtime_error("FIFO external X/Z payload oracle");}
int main(){for(unsigned workers:{1u,2u}){
  gfsim::WorkExecutor executor(workers);pyc_root dut("root",&executor);
  // 9'b10xz01zx1: separate known value, known mask and Z mask.
  const auto expected=gfsim::FourState<9>::fromMasks(
    gfsim::Bits<9>{0x109},gfsim::Bits<9>{0x199},gfsim::Bits<9>{0x24});
  auto pins=[&](unsigned clock,unsigned reset){
    dut.PYC_WRITE_CLOCK=bit(clock);dut.PYC_READ_CLOCK=bit(clock);
    dut.PYC_RESET=bit(reset);dut.data=Word::fromPacked(expected);
  };
  pins(0,1);dut.Reset();dut.Xfer();unsigned reads=0;
  for(unsigned cycle=0;cycle<32;++cycle)for(unsigned clock:{0u,1u}){
    pins(clock,cycle==0);dut.Work();
    gfsim::SimFailureInfo failure{};require(dut.pyc_validate_checks(failure));
    require(dut.available.packed().isFullyKnown());
    if(cycle && dut.available.value().value()){
      require(dut.head.packed().parityEquivalent(expected));reads+=clock;
    }else require(dut.head.packed().parityEquivalent(
      gfsim::FourState<9>::known(gfsim::Bits<9>{0})));
    dut.Xfer();
  }
  require(reads>12);
}}
"""


def _fifo_payload_cpp(ports):
    names = {row["name"]: row["wire"] for row in ports["inputs"]}
    return (
        FIFO_PAYLOAD_CPP.replace("PYC_WRITE_CLOCK", names["write_clock"])
        .replace("PYC_READ_CLOCK", names["pyc_clk"])
        .replace("PYC_RESET", names["pyc_rst"])
    )


FIFO_PAYLOAD_RTL = r"""
module fifo_payload_probe;
  logic clock=0,rst=1,permit=0;logic[2:0]phase=0;
  logic[8:0]data=9'b10xz01zx1;wire[8:0]head;
  wire available,complete,error,sampling;integer reads=0;
  pyc_root dut(.write_clock(clock),.pyc_7079635f636c6b(clock),
    .pyc_7079635f727374(rst),.data(data),.head(head),.available(available),
    .pyc_phase(phase),.pyc_root_commit_ok(permit),.pyc_check_complete(complete),
    .pyc_sampling_error(sampling),.pyc_local_error(error));
  task commit;
    permit=1;phase=2;#1;phase=0;permit=0;#1;
  endtask
  task step(input logic level,reset);
    clock=level;rst=reset;#1;phase=1;#1;
    if(error!==0 || sampling!==0 || complete!==1)$fatal(1,"FIFO payload work failed");
    if(!reset && available===1)begin
      if(head!==9'b10xz01zx1)$fatal(1,"FIFO lost external payload X/Z planes");
      if(level)reads=reads+1;
    end else if(available!==0 || head!==9'b0)$fatal(1,"FIFO empty head differs");
    commit();
  endtask
  initial begin
    phase=4;#1;commit();
    for(integer cycle=0;cycle<32;cycle=cycle+1)begin
      step(0,cycle==0);step(1,cycle==0);
    end
    if(reads<=12)$fatal(1,"FIFO X/Z payload did not traverse storage");
    $display("FIFO_PAYLOAD_XZ_OK");$finish;
  end
endmodule
"""


STRUCTURED_FIFO_EXTERNAL_PAYLOAD = r"""
!bit = !ac.bits<1>
!word = !ac.bits<9>
!packet = !ac.struct<"cdc.fifo_payload.Packet">
#owner = {package = "cdc", path = "fifo_payload.py"}
#site = {site = {definition = @cdc.fifo_payload.Buffer, ast_path = []}, expansion = []}
module attributes {gfir.contract = 1 : i64, ac.source_units = [#owner]} {
  "ac.struct"() {
    sym_name = "cdc.fifo_payload.Packet",
    fields = [{name = "sequence", type = !word}, {name = "checksum", type = !word}],
    ac.source_owner = #owner
  } : () -> ()
  gfir.module @cdc.fifo_payload.Buffer(%data: !word, %wclk: !bit, %rclk: !bit, %rst: !bit) -> (!word, !bit)
      attributes {source_owner = #owner, input_names = ["data", "write_clock", "pyc_clk", "pyc_rst"], output_names = ["head", "available"], domains = ["W", "R"], ac.port_domains = {outputs = {head = "R", available = "R"}}} {
    %yes = "ac.bits.constant"() {value = #ac.math_int<1>} : () -> !bit
    %checksum = "ac.bits.unary"(%data) {opcode = "not"} : (!word) -> !word
    %packet = "ac.struct.create"(%data, %checksum) : (!word, !word) -> !packet
    %front, %ready, %valid = "gfir.async_fifo"(%wclk, %rclk, %rst, %rst, %packet, %yes, %yes) {
      instance_name = "requests", occurrence = #site, depth = 4 : i64,
      write_domain = "W", read_domain = "R", write_edge = "posedge", read_edge = "posedge",
      write_reset_polarity = "high", read_reset_polarity = "high"
    } : (!bit, !bit, !bit, !bit, !packet, !bit, !bit) -> (!packet, !bit, !bit)
    %head = "ac.struct.get"(%front) {field = "sequence"} : (!packet) -> !word
    gfir.yield %head, %valid : !word, !bit
  }
  gfir.root @cdc.fifo_payload.Buffer kind "module" {
    domains = [{name = "W", edge = "rising", clock = {input = 1 : i64}, reset = {input = 3 : i64}}, {name = "R", edge = "rising", clock = {input = 2 : i64}, reset = {input = 3 : i64}}]
  }
}
"""


def test_fifo_external_payload_preserves_x_and_z(tmp_path):
    anchor = tmp_path / "saved-gfir"
    _portable_gfir(
        anchor,
        STRUCTURED_FIFO_EXTERNAL_PAYLOAD,
        "cdc.fifo_payload.Buffer",
        "fifo_payload.py",
    )
    original = _tree(anchor)
    _ok(_cli("link", "--from-gfir", str(anchor), "--verify-only"))
    final = tmp_path / "payload.ac"
    _ok(_cli("link", "--from-gfir", str(anchor), "--target", "final", "-o", str(final)))
    digest = hashlib.sha256(final.read_bytes()).hexdigest()
    _build_native_probe(final, tmp_path, _fifo_payload_cpp)
    generated = tmp_path / "rtl"
    _ok(_cli("emit", str(final), "--target", "verilog", "-o", str(generated)))
    bench = tmp_path / "payload.sv"
    bench.write_text(FIFO_PAYLOAD_RTL)
    assert "FIFO_PAYLOAD_XZ_OK" in _simulate_rtl(
        generated, bench, tmp_path / "payload.vvp", "fifo_payload_probe"
    )
    assert hashlib.sha256(final.read_bytes()).hexdigest() == digest
    assert _tree(anchor) == original


STRUCTURED_RESET_FREE = r"""
!bit = !ac.bits<1>
!word = !ac.bits<9>
!t = !ac.type_param<@pycircuit.__builtins__.dffe, "T">
#owner = {package = "reset_value", path = "fixture.py"}
#site = {site = {definition = @reset_value.fixture.Held, ast_path = []}, expansion = []}
module attributes {gfir.contract = 1 : i64, ac.source_units = [#owner]} {
  "ac.module.import"() {
    sym_name = "pycircuit.__builtins__.dffe", source_owner = {package = "pycircuit", path = "__builtins__.py"},
    parameters = [], type_parameters = ["T"], function_type = (!bit, !bit, !bit, !t, !t, !t) -> !t,
    input_names = ["clk", "rst", "en", "d", "init", "reset_value"], output_names = ["q"],
    semantic_kind = "hardware", primitive_kind = "dffe", ac.register_contract = 3 : i64,
    dependency_summary = [{output = {port = 0 : i64, path = []}, inputs = []}]
  } : () -> ()
  gfir.module @reset_value.fixture.Held(%enable: !bit, %clk: !bit, %rst: !bit) -> !word
      attributes {source_owner = #owner, input_names = ["enable", "pyc_clk", "pyc_rst"], output_names = ["q"], domains = ["D"]} {
    %off = "ac.bits.constant"() {value = #ac.math_int<0>} : () -> !bit
    %initial = "ac.bits.constant"() {value = #ac.math_int<5>} : () -> !word
    %q = "gfir.register"(%clk, %off, %off, %q, %initial, %q) {
      callee = @pycircuit.__builtins__.dffe, instance_name = "held", occurrence = #site,
      type_arguments = [!word], edge = "posedge", init_kind = "explicit", reset_kind = "none"
    } : (!bit, !bit, !bit, !word, !word, !word) -> !word
    gfir.yield %q : !word
  }
  gfir.root @reset_value.fixture.Held kind "module" {domains = [{name = "D", edge = "rising", clock = {input = 1 : i64}, reset = {input = 2 : i64}}]}
}
"""


def test_unchecked_reset_free_storage_exports_endpoints(tmp_path):
    anchor = tmp_path / "saved-gfir"
    _portable_gfir(
        anchor, STRUCTURED_RESET_FREE, "reset_value.fixture.Held", "fixture.py"
    )
    final = tmp_path / "final.ac"
    _ok(_cli("link", "--from-gfir", str(anchor), "--verify-only"))
    _ok(_cli("link", "--from-gfir", str(anchor), "--target", "final", "-o", str(final)))
    for target, mode in (
        ("cpp", "managed"),
        ("verilog", "managed"),
        ("verilog", "physical"),
    ):
        generated = tmp_path / f"{target}-{mode}"
        options = ["--rtl-mode", mode] if target == "verilog" else []
        _ok(
            _cli("emit", str(final), "--target", target, *options, "-o", str(generated))
        )
        ports = json.loads((generated / "ports.json").read_text())
        assert ports["schema_version"] == 2
        endpoints = ports["domains"]["endpoints"]
        assert len(endpoints) == 1
        endpoint = endpoints[0]
        assert endpoint["instance"] == "held"
        assert (endpoint["clock_input"], endpoint["edge"], endpoint["resets"]) == (
            1,
            "posedge",
            [],
        )
        if mode == "physical":
            _compile_synthesis(generated, tmp_path / "unchecked-storage.vvp")


def test_saved_gfir_reloads_deep_hardware_hierarchy(tmp_path):
    # The transport must carry a real instance chain beyond the old manifest's
    # generic 32-level limit, including a clocked leaf.
    levels = []
    for level in range(34):
        if level < 33:
            body = (
                f"    gfir.instance @child of @cdc.deep.N{level + 1} "
                '{domains = {default = "default"}}\n'
                "    gfir.call @child() : () -> ()"
            )
        else:
            body = """
    %initial = "ac.bits.constant"() {value = #ac.math_int<0>} : () -> !ac.bits<1>
    gfir.var @held init %initial : !ac.bits<1>
    "gfir.rule"() ({
      %old = gfir.read @held : !ac.bits<1>
      %next = "ac.bits.unary"(%old) {opcode = "not"} : (!ac.bits<1>) -> !ac.bits<1>
      "gfir.write"(%next) {state = @held} : (!ac.bits<1>) -> ()
      gfir.yield
    }) {sym_name = "toggle", function_type = () -> ()} : () -> ()
"""
        levels.append(
            f"""
  gfir.module @cdc.deep.N{level}() -> ()
      attributes {{source_owner = #owner, input_names = [], output_names = [], domains = ["default"]}} {{
{body}
    gfir.yield
  }}
"""
        )
    assembly = (
        """
#owner = {package = "cdc", path = "deep.py"}
module attributes {gfir.contract = 1 : i64, ac.source_units = [#owner]} {
"""
        + "".join(levels)
        + """
  gfir.root @cdc.deep.N0 kind "module" {
    domains = [{name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}]
  }
}
"""
    )
    package = tmp_path / "saved-gfir"
    _portable_gfir(package, assembly, "cdc.deep.N0", "deep.py")
    original = _tree(package)
    _ok(_cli("link", "--from-gfir", str(package), "--verify-only"))
    final = tmp_path / "deep.ac"
    _ok(
        _cli("link", "--from-gfir", str(package), "--target", "final", "-o", str(final))
    )
    hardware = final.read_text(encoding="utf-8")
    assert hardware.count('instance_name = "child"') == 33
    for level in range(1, 34):
        assert f"callee = @cdc.deep.N{level}," in hardware
    assert _tree(package) == original


PORT_DOMAIN_CPP = r"""
#include "pycircuit_system.hpp"
#include <stdexcept>
using Bit=gfsim::wire<gfsim::Bits<1>>;
static Bit bit(unsigned v){
  if(v<2)return Bit::known(gfsim::Bits<1>{v});
  return Bit::fromPacked(v==2 ? gfsim::FourState<1>::unknown()
                             : gfsim::FourState<1>::highImpedance());
}
static void require(bool v){if(!v)throw std::runtime_error("port domain CDC oracle");}
int main(){for(unsigned workers:{1u,2u}){
  // The public adapter handles plain roots and checks primitive Work failures.
  pyc_dut dut(workers);
  unsigned wc=0,rc=0,reset=1,a=0,b=0;
  auto pins=[&]{dut.drive({bit(a),bit(wc),bit(rc),bit(reset),bit(b)});};
  auto step=[&]{pins();require(dut.system().Step()==gfsim::SimStepResult::Running);};
  auto check=[&](unsigned expected_a,unsigned expected_b){
    step();const auto output=dut.sample();
    require(output.aq2_data.packed().parityEquivalent(bit(expected_a).packed()));
    require(output.bq2_data.packed().parityEquivalent(bit(expected_b).packed()));
    require(output.aq2_available.packed().parityEquivalent(bit(1).packed()));
    require(output.bq2_available.packed().parityEquivalent(bit(1).packed()));
  };
  auto pulse=[&](bool write){for(unsigned i=0;i<8;++i){
    (write?wc:rc)=0;step();(write?wc:rc)=1;step();
  }(write?wc:rc)=0;step();};
  pins();dut.system().Build();dut.system().Reset();step();check(0,0);
  reset=0;a=1;b=1;step();pulse(true);check(1,0);
  pulse(false);check(1,1);
  a=2;b=0;step();pulse(true);check(0,1);
  pulse(false);check(0,2);
  a=3;b=1;step();pulse(true);check(1,2);
  pulse(false);check(1,3);
  reset=1;step();check(0,0); // asynchronous reset without either edge
  reset=0;a=1;step();pulse(true);check(1,0);
  pulse(false);check(1,1);
}}
"""


PORT_DOMAIN_PHYSICAL_RTL = r"""
module port_domain_probe;
  logic wclk=0,rclk=0,rst=1,adata=0,bdata=0;
  wire aq2_data,bq2_data,aq2_available,bq2_available;
  pyc_root dut(.wclk(wclk),.rclk(rclk),.rst(rst),.adata(adata),.bdata(bdata),
    .aq2_data(aq2_data),.bq2_data(bq2_data),
    .aq2_available(aq2_available),.bq2_available(bq2_available));
  task check(input logic a,b);
    #1;if(aq2_data!==a || bq2_data!==b || aq2_available!==1 || bq2_available!==1)
      $fatal(1,"independent W/R port domain oracle");
  endtask
  task pulse(input bit write_side);
    repeat(8)begin
      if(write_side)wclk<=0;else rclk<=0;#2;
      if(write_side)wclk<=1;else rclk<=1;#2;
    end
    if(write_side)wclk<=0;else rclk<=0;#2;
  endtask
  initial begin
    check(0,0);rst<=0;adata<=1;bdata<=1;#2;
    pulse(1);check(1,0);pulse(0);check(1,1);
    adata<=1'bx;bdata<=0;#2;
    pulse(1);check(0,1);pulse(0);check(0,1'bx);
    adata<=1'bz;bdata<=1;#2;
    pulse(1);check(1,1'bx);pulse(0);check(1,1'bz);
    rst<=1;check(0,0); // reset between clock edges flushes both synchronizers
    rst<=0;adata<=1;#2;
    pulse(1);check(1,0);pulse(0);check(1,1);
    $display("PORT_DOMAIN_CDC_OK");$finish;
  end
endmodule
"""


def _assert_port_domain_metadata(ports):
    inputs = {row["name"]: row for row in ports["inputs"]}
    outputs = {row["name"]: row for row in ports["outputs"]}
    for rows, name, domain, clock in (
        (inputs, "adata", "W", 1),
        (inputs, "bdata", "R", 2),
        (outputs, "aq2_data", "W", 1),
        (outputs, "bq2_data", "R", 2),
    ):
        assert (rows[name]["domain"], rows[name]["clock_input"]) == (domain, clock)
    controls = {row["wire"]: row for row in ports["controls"]}
    for name, domain, clock in (("aq2_data", "W", 1), ("bq2_data", "R", 2)):
        companion = controls[outputs[name]["availability"]]
        assert companion["role"] == "availability"
        assert (companion["domain"], companion["clock_input"]) == (domain, clock)


STRUCTURED_PORT_DOMAIN_CDC = r"""
!b = !ac.bits<1>
#owner = {package = "cdc", path = "ports.py"}
#wa = {site = {definition = @cdc.ports.Top, ast_path = [{kind = "index", value = 0 : i64}]}, expansion = []}
#rb = {site = {definition = @cdc.ports.Top, ast_path = [{kind = "index", value = 1 : i64}]}, expansion = []}
module attributes {gfir.contract = 1 : i64, ac.source_units = [#owner]} {
  gfir.module @cdc.ports.Top(%adata: !b, %wclk: !b, %rclk: !b, %rst: !b, %bdata: !b) -> (!b, !b, !b, !b)
      attributes {source_owner = #owner, input_names = ["adata", "wclk", "rclk", "rst", "bdata"],
        output_names = ["aq2_data", "bq2_data", "aq2_available", "bq2_available"], domains = ["W", "R"],
        ac.port_domains = {inputs = {adata = "W", bdata = "R"}, outputs = {aq2_data = "W", bq2_data = "R"}}} {
    %a = "gfir.async_reg"(%rclk, %wclk, %rst, %bdata)
      {instance_name = "to_w", occurrence = #wa, source_domain = "R", target_domain = "W", target_edge = "posedge", reset_polarity = "high"} : (!b, !b, !b, !b) -> !b
    %b = "gfir.async_reg"(%wclk, %rclk, %rst, %adata)
      {instance_name = "to_r", occurrence = #rb, source_domain = "W", target_domain = "R", target_edge = "posedge", reset_polarity = "high"} : (!b, !b, !b, !b) -> !b
    %yes = "ac.bits.constant"() {value = #ac.math_int<1>} : () -> !b
    gfir.yield %a, %b, %yes, %yes : !b, !b, !b, !b
  }
  gfir.root @cdc.ports.Top kind "module" {
    domains = [{name = "W", edge = "rising", clock = {input = 1 : i64}, reset = {input = 3 : i64}},
      {name = "R", edge = "rising", clock = {input = 2 : i64}, reset = {input = 3 : i64}}]
  }
}
"""


PORT_DOMAIN_WRAPPER = r"""
  "ac.module"() ({
  ^bb0(%a: !ac.bits<1>, %w: !ac.bits<1>, %r: !ac.bits<1>, %rst: !ac.bits<1>, %b: !ac.bits<1>):
    %x:4 = "ac.instance"(%a, %w, %r, %rst, %b) {
      callee = @cdc.ports.Top, instance_name = "entry", parameters = [], type_arguments = [],
      occurrence = {site = {definition = @cdc.ports.Entry, ast_path = []}, expansion = []},
      ac.domain_bindings = {W = "W", R = "R"}
    } : (!ac.bits<1>, !ac.bits<1>, !ac.bits<1>, !ac.bits<1>, !ac.bits<1>) -> (!ac.bits<1>, !ac.bits<1>, !ac.bits<1>, !ac.bits<1>)
    "ac.yield"(%x#0, %x#1, %x#2, %x#3) : (!ac.bits<1>, !ac.bits<1>, !ac.bits<1>, !ac.bits<1>) -> ()
  }) {
    sym_name = "cdc.ports.Entry", source_owner = {package = "cdc", path = "ports.py"}, parameters = [], type_parameters = [],
    function_type = (!ac.bits<1>, !ac.bits<1>, !ac.bits<1>, !ac.bits<1>, !ac.bits<1>) -> (!ac.bits<1>, !ac.bits<1>, !ac.bits<1>, !ac.bits<1>),
    input_names = ["adata", "wclk", "rclk", "rst", "bdata"], output_names = ["aq2_data", "bq2_data", "aq2_available", "bq2_available"],
    ac.domain_params = ["W", "R"], ac.default_domain = "W", ac.domain_clock_inputs = {W = 1 : i32, R = 2 : i32},
    ac.port_domains = {inputs = {adata = "W", bdata = "R"}, outputs = {aq2_data = "W", bq2_data = "R"}}, @AVAILABILITY@
  } : () -> ()
"""


@pytest.mark.parametrize("boundary", [False, True], ids=["direct", "native_wrapper"])
def test_port_domain_cdc_public_consumers(tmp_path, boundary):
    anchor = tmp_path / "saved-gfir"
    _portable_gfir(anchor, STRUCTURED_PORT_DOMAIN_CDC, "cdc.ports.Top", "ports.py")
    original = _tree(anchor)
    _ok(_cli("link", "--from-gfir", str(anchor), "--verify-only"))
    refined = tmp_path / "refined.ac"
    _ok(
        _cli(
            "link", "--from-gfir", str(anchor), "--target", "final", "-o", str(refined)
        )
    )

    # The old fixture declares two always-available outputs. Pair these actual
    # data and companion ports using the final hardware interface contract.
    availability = (
        "ac.internal_ports = {source_inputs = 5 : i64, source_outputs = 2 : i64, root_inputs = []}, "
        "ac.output_validity = [2 : i64, 3 : i64]"
    )
    hardware = refined.read_text(encoding="utf-8")
    marker = "}) {ac.default_domain"
    assert hardware.count(marker) == 1
    hardware = hardware.replace(marker, f"}}) {{{availability}, ac.default_domain")
    if boundary:
        # The public wrapper states the two port domains. The internal module
        # derives its data domains from those actual connections.
        hardware = hardware.replace(
            ', ac.port_domains = {inputs = {adata = "W", bdata = "R"}, outputs = {aq2_data = "W", bq2_data = "R"}}',
            "",
        ).replace(', ac.default_domain = "W"', "")
        start = hardware.index('  "ac.system"')
        hardware = (
            hardware[:start]
            + PORT_DOMAIN_WRAPPER.replace("@AVAILABILITY@", availability)
            + hardware[start:].replace("@cdc.ports.Top", "@cdc.ports.Entry")
        )
    final = tmp_path / "domains.ac"
    final.write_text(hardware, encoding="utf-8")
    digest = hashlib.sha256(final.read_bytes()).hexdigest()
    _build_native_probe(final, tmp_path, PORT_DOMAIN_CPP)
    cpp = tmp_path / "cpp"
    _assert_port_domain_metadata(json.loads((cpp / "ports.json").read_text()))
    rtl = tmp_path / "rtl"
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
    _assert_port_domain_metadata(json.loads((rtl / "ports.json").read_text()))
    bench = tmp_path / "domains.sv"
    bench.write_text(PORT_DOMAIN_PHYSICAL_RTL)
    assert "PORT_DOMAIN_CDC_OK" in _simulate_rtl(
        rtl, bench, tmp_path / "domains.vvp", "port_domain_probe"
    )
    # The declaration cannot cast an R result into W. Failed replacement must
    # leave a complete previously emitted target intact.
    wrong = tmp_path / "wrong.ac"
    correct_map = 'bq2_data = "R"'
    assert correct_map in final.read_text()
    wrong.write_text(final.read_text().replace(correct_map, 'bq2_data = "W"'))
    before = {p.relative_to(cpp): p.read_bytes() for p in cpp.rglob("*") if p.is_file()}
    rejected = _cli("emit", str(wrong), "--target", "cpp", "-o", str(cpp), "--replace")
    assert rejected.returncode != 0, rejected.stderr
    assert (
        "ordinary data/control connection crosses actual clock domains"
        in rejected.stderr
    )
    assert before == {
        p.relative_to(cpp): p.read_bytes() for p in cpp.rglob("*") if p.is_file()
    }
    assert hashlib.sha256(final.read_bytes()).hexdigest() == digest
    assert _tree(anchor) == original


def _independent_reset_fifo_rows():
    """Literal transfer/reset expectations; no emitted graph or DUT values."""
    rows = []
    pins = {"wclk": 0, "rclk": 0, "wrst": 1, "rrst": 0, "data": 0, "push": 0, "pop": 0}

    def step(expected=(-1, -1, -1), failure=False, **changes):
        pins.update(changes)
        rows.append((*pins.values(), *expected, failure))

    def pulse(side=None, blocked=False):
        for _ in range(8):
            expected = (0, 0, 0) if blocked else (-1, -1, -1)
            step(expected, wclk=0, rclk=0)
            step(expected, wclk=int(side != "read"), rclk=int(side != "write"))
        step(expected, wclk=0, rclk=0)

    def enqueue(value):
        step((1, -1, -1), data=value, push=1)
        step(wclk=1)
        step(wclk=0, push=0)

    def consume(value):
        pulse()
        step((1, 1, value))
        step(rclk=1, pop=1)
        step(rclk=0, pop=0)
        pulse()
        step((1, 0, 0))  # one fresh token, consumed once; no stale/duplicate head

    step((0, 0, 0))
    step(wrst=0)
    pulse()
    enqueue(11)
    enqueue(22)
    pulse()
    step((1, 1, 11))
    step((0, 0, 0), rrst=1)  # read-only reset, no clock event
    step((0, 0, 0), rrst=0)
    pulse("write", blocked=True)  # stopped read clock prevents both releases
    pulse()
    step((1, 0, 0))
    enqueue(33)
    consume(33)
    enqueue(44)
    enqueue(55)
    pulse()
    step((1, 1, 44))
    step((0, 0, 0), wrst=1)  # write-only reset, no clock event
    step((0, 0, 0), wrst=0)
    pulse("read", blocked=True)  # stopped write clock also prevents recovery
    pulse()
    step((1, 0, 0))
    enqueue(66)
    consume(66)
    enqueue(77)
    pulse()
    step((1, 1, 77))
    # Both intents are zero. Strict raw-pin knownness is autonomous, including
    # when the asserted peer would mask X in a simple Boolean reset OR.
    step(failure=True, wrst=1, rrst=2)
    step((1, 1, 77), wrst=0, rrst=0)  # discarded flush preserves queued data
    return rows


INDEPENDENT_RESET_FIFO_CPP = r"""
#include "pycircuit_system.hpp"
#include <stdexcept>
#include <string>
using Bit=gfsim::wire<gfsim::Bits<1>>;
using Word=gfsim::wire<gfsim::Bits<9>>;
static Bit bit(unsigned v){return v<2 ? Bit::known(gfsim::Bits<1>{v}) :
  Bit::fromPacked(gfsim::FourState<1>::unknown());}
static unsigned row_index;
static void require(bool ok){if(!ok)throw std::runtime_error(
  "independent FIFO reset oracle at row "+std::to_string(row_index));}
struct Row{unsigned wc,rc,wr,rr,data,push,pop;int wa,ra,head;bool failure;};
static const Row rows[]={PYC_ROWS};
int main(){for(unsigned workers:{1u,2u}){
  gfsim::WorkExecutor executor(workers);pyc_root dut("root",&executor);
  auto pins=[&](const Row &r){dut.wclk=bit(r.wc);dut.rclk=bit(r.rc);
    dut.wrst=bit(r.wr);dut.rrst=bit(r.rr);dut.push=bit(r.push);dut.pop=bit(r.pop);
    dut.data=Word::known(gfsim::Bits<9>{r.data});};
  auto check=[](auto value,int expected){if(expected<0)return;
    require(value.packed().isFullyKnown());require(value.value().value()==unsigned(expected));};
  pins(rows[0]);dut.Reset();dut.Xfer();
  for(row_index=0;row_index<sizeof(rows)/sizeof(rows[0]);++row_index){
    const auto &r=rows[row_index];pins(r);bool accepted=false;
    // Strict primitive controls may fail before the root Check phase.
    try{
      dut.Work();gfsim::SimFailureInfo failure{};
      accepted=dut.pyc_validate_checks(failure);
    }catch(const gfsim::FourStateViolation &){}
    require(accepted!=r.failure);
    if(r.failure){dut.DiscardNext();continue;}
    check(dut.write_available,r.wa);check(dut.read_available,r.ra);check(dut.head,r.head);
    dut.Xfer();
  }
}}
"""


def _independent_reset_fifo_rtl(rows, *, physical):
    controls = (
        ""
        if physical
        else r"""
    ,.pyc_phase(phase),.pyc_root_commit_ok(permit),.pyc_check_complete(complete),
    .pyc_sampling_error(sampling),.pyc_local_error(error)
"""
    )
    prepare = "#2;" if physical else "#1;phase=1;#1;"
    validate = (
        ""
        if physical
        else r"""
    if(error!==failed || complete!==1 || $isunknown(sampling) || (!failed && sampling!==0))
      $fatal(1,"FIFO reset check status at row %0d",row_index);
"""
    )
    finish = (
        ""
        if physical
        else r"""
    permit=!failed;phase=failed?3:2;#1;phase=0;permit=0;#1;
"""
    )
    initialize = (
        "#2;" if physical else "phase=4;#1;permit=1;phase=2;#1;phase=0;permit=0;#1;"
    )
    calls = []
    for wc, rc, wr, rr, data, push, pop, wa, ra, head, failure in rows:
        calls.append(
            f"step(1'b{wc},1'b{rc},1'b{wr},1'b{'x' if rr == 2 else rr},"
            f"9'd{data},1'b{push},1'b{pop},{wa},{ra},{head},1'b{int(failure)});"
        )
    return f"""
module independent_reset_fifo_probe;
  logic wclk=0,rclk=0,wrst=1,rrst=0,push=0,pop=0,permit=0;
  logic[8:0]data=0;logic[2:0]phase=0;
  wire[8:0]head;wire write_available,read_available,complete,sampling,error;
  integer row_index=0;
  pyc_root dut(.wclk(wclk),.rclk(rclk),.wrst(wrst),.rrst(rrst),.data(data),
    .push(push),.pop(pop),.head(head),.write_available(write_available),
    .read_available(read_available){controls});
  task step(input logic wc,rc,wr,rr,input logic[8:0]value,input logic pi,po,
            input integer wa,ra,h,input bit failed);
    data=value;push=pi;pop=po;#1;
    wclk<=wc;rclk<=rc;wrst<=wr;rrst<=rr;{prepare}{validate}
    if(!failed)begin
      if(wa>=0 && write_available!==wa[0])$fatal(1,"FIFO write availability at row %0d",row_index);
      if(ra>=0 && read_available!==ra[0])$fatal(1,"FIFO read availability at row %0d",row_index);
      if(h>=0 && head!==h[8:0])$fatal(1,"FIFO flush/recovery/order oracle at row %0d",row_index);
    end
    {finish}
    row_index=row_index+1;
  endtask
  initial begin
    {initialize}
    {''.join(calls)}
    $display("INDEPENDENT_RESET_FIFO_OK");$finish;
  end
endmodule
"""


def _verify_independent_reset_fifo_consumers(final, tmp_path):
    digest = hashlib.sha256(final.read_bytes()).hexdigest()
    rows = _independent_reset_fifo_rows()
    cpp_rows = ",".join("{" + ",".join(str(int(v)) for v in row) + "}" for row in rows)
    _build_native_probe(
        final, tmp_path, INDEPENDENT_RESET_FIFO_CPP.replace("PYC_ROWS", cpp_rows)
    )
    for mode in ("managed", "physical"):
        generated = tmp_path / mode
        _ok(
            _cli(
                "emit",
                str(final),
                "--target",
                "verilog",
                "--rtl-mode",
                mode,
                "-o",
                str(generated),
            )
        )
        ports = json.loads((generated / "ports.json").read_text())
        for name in ("wrst", "rrst"):
            assert (
                "reset"
                in next(row for row in ports["inputs"] if row["name"] == name)["roles"]
            )
        bench = tmp_path / f"{mode}.sv"
        bench.write_text(_independent_reset_fifo_rtl(rows, physical=mode == "physical"))
        transcript = _simulate_rtl(
            generated, bench, tmp_path / f"{mode}.vvp", "independent_reset_fifo_probe"
        )
        assert "INDEPENDENT_RESET_FIFO_OK" in transcript
        if mode == "physical":
            assert transcript.count("PYCIRCUIT_PHYSICAL_FAULT") == 1
    assert hashlib.sha256(final.read_bytes()).hexdigest() == digest


STRUCTURED_ASYNC_FIFO = (
    Path(__file__).parent / "fixtures/state_reset/async_fifo_structured.mlir"
).read_text(encoding="utf-8")


def _structured_async_fifo_hardware(tmp_path, assembly):
    design = tmp_path / "fifo.gfir.mlir"
    design.write_text(assembly, encoding="utf-8")
    suffix = ".exe" if sys.platform == "win32" else ""
    optimizer = str(_install() / "bin" / f"pycircuit-opt{suffix}")
    final = tmp_path / "fifo.ac"
    _ok(
        _run(
            [
                optimizer,
                str(design),
                "--gfir-to-hwir",
                "--ac-verify-hardware",
                "-o",
                str(final),
            ]
        )
    )
    hardware = final.read_text(encoding="utf-8")
    assert "ac.cdc.refinement" in hardware
    assert hardware.count('"ac.rule"') == 2
    assert "ac.routed_contract" not in hardware
    _ok(_run([optimizer, str(final), "--ac-verify-hardware", "-o", os.devnull]))
    return optimizer, final


def test_structured_async_fifo_flush_recovery_and_fault_rollback(tmp_path):
    optimizer, final = _structured_async_fifo_hardware(tmp_path, STRUCTURED_ASYNC_FIFO)

    wrong = tmp_path / "invalid-depth.gfir.mlir"
    wrong.write_text(
        STRUCTURED_ASYNC_FIFO.replace("depth = 4", "depth = 3", 1),
        encoding="utf-8",
    )
    rejected = _run([optimizer, str(wrong), "--gfir-to-hwir"])
    assert rejected.returncode == 1, rejected.stdout + rejected.stderr
    assert "depth must be a power of two at least two" in rejected.stderr
    package = tmp_path / "portable"
    _portable_gfir(package, STRUCTURED_ASYNC_FIFO, "cdc.fifo.Buffer", "fifo.py")
    before = _tree(package)
    _ok(_cli("link", "--from-gfir", str(package), "--verify-only"))
    reloaded = final.with_name("fifo-reloaded.ac")
    _ok(
        _cli(
            "link",
            "--from-gfir",
            str(package),
            "--target",
            "final",
            "-o",
            str(reloaded),
        )
    )
    _verify_independent_reset_fifo_consumers(reloaded, tmp_path)
    assert _tree(package) == before


STRUCTURED_SHARED_RESET_FIFO = r"""
!bit = !ac.bits<1>
!word = !ac.bits<9>
!packet = !ac.struct<"cdc.shared.Packet">
#owner = {package = "cdc", path = "shared.py"}
#site = {site = {definition = @cdc.shared.Buffer, ast_path = [{kind = "index", value = 0 : i64}]}, expansion = []}
module attributes {gfir.contract = 1 : i64, ac.source_units = [#owner]} {
  "ac.struct"() {sym_name = "cdc.shared.Packet", fields = [{name = "sequence", type = !word}, {name = "checksum", type = !word}], ac.source_owner = #owner} : () -> ()
  gfir.module @cdc.shared.Buffer(%data: !word, %push: !bit, %pop: !bit, %wclk: !bit, %rclk: !bit, %reset: !bit) -> (!word, !word, !bit, !bit)
      attributes {source_owner = #owner, input_names = ["data", "push", "pop", "wclk", "rclk", "reset"], output_names = ["head", "checksum", "write_ready", "read_ready"], domains = ["W", "R"], ac.port_domains = {inputs = {pop = "R"}, outputs = {head = "R", checksum = "R", read_ready = "R"}}} {
    %checksum = "ac.bits.unary"(%data) {opcode = "not"} : (!word) -> !word
    %packet = "ac.struct.create"(%data, %checksum) : (!word, !word) -> !packet
    %front, %write_ready, %read_ready = "gfir.async_fifo"(%wclk, %rclk, %reset, %reset, %packet, %push, %pop)
        {instance_name = "requests", occurrence = #site, depth = 4 : i64, write_domain = "W", read_domain = "R", write_edge = "posedge", read_edge = "posedge", write_reset_polarity = "high", read_reset_polarity = "high"} : (!bit, !bit, !bit, !bit, !packet, !bit, !bit) -> (!packet, !bit, !bit)
    %head = "ac.struct.get"(%front) {field = "sequence"} : (!packet) -> !word
    %tag = "ac.struct.get"(%front) {field = "checksum"} : (!packet) -> !word
    gfir.yield %head, %tag, %write_ready, %read_ready : !word, !word, !bit, !bit
  }
  gfir.root @cdc.shared.Buffer kind "module" {domains = [{name = "W", edge = "rising", clock = {input = 3 : i64}, reset = {input = 5 : i64}}, {name = "R", edge = "rising", clock = {input = 4 : i64}, reset = {input = 5 : i64}}]}
}
"""


SHARED_RESET_FIFO_CPP = r"""
#include "pycircuit_system.hpp"
#include <iostream>
#include <stdexcept>
using Bit = gfsim::wire<gfsim::Bits<1>>;
using Word = gfsim::wire<gfsim::Bits<9>>;
static Bit bit(unsigned value) { return Bit::known(gfsim::Bits<1>{value}); }
int main() {
  const unsigned rows[][6] = {@ROWS@};
  for (unsigned workers : {1u, 2u}) {
    gfsim::WorkExecutor executor(workers);
    pyc_root dut("root", &executor);
    dut.wclk = bit(0);
    dut.rclk = bit(0);
    dut.reset = bit(1);
    dut.push = bit(0);
    dut.pop = bit(0);
    dut.data = Word::known(gfsim::Bits<9>{0});
    dut.Reset();
    dut.Xfer();
    unsigned epoch = 0;
    for (const auto &row : rows) {
      dut.wclk = bit(row[0]);
      dut.rclk = bit(row[1]);
      dut.reset = bit(row[2]);
      dut.data = Word::known(gfsim::Bits<9>{row[3]});
      dut.push = bit(row[4]);
      dut.pop = bit(row[5]);
      dut.Work();
      gfsim::SimFailureInfo failure{};
      if (!dut.pyc_validate_checks(failure) ||
          !dut.write_ready.packed().isFullyKnown() ||
          !dut.read_ready.packed().isFullyKnown() ||
          !dut.head.packed().isFullyKnown() ||
          !dut.checksum.packed().isFullyKnown())
        throw std::runtime_error("FIFO controls or packed payload were unknown");
      std::cout << workers << ' ' << epoch++ << ' ' << dut.write_ready.value().value()
                << ' ' << dut.read_ready.value().value() << ' ' << dut.head.value().value()
                << ' ' << dut.checksum.value().value() << '\n';
      dut.Xfer();
    }
  }
}
"""


def _shared_reset_fifo_rows():
    rows = [(0, 0, 1, 0, 0, 0)]

    def pulses(count, wclk=1, rclk=1, push=0, pop=0):
        for _ in range(count):
            data = len(rows) // 2
            rows.extend(((0, 0, 0, data, push, pop), (wclk, rclk, 0, data, push, pop)))

    pulses(12)
    pulses(16, rclk=0, push=1)
    pulses(16, wclk=0, pop=1)
    pulses(48, push=1, pop=1)
    pulses(16, rclk=0, push=1)
    rows.append((0, 0, 1, 0, 0, 0))
    pulses(12, rclk=0, push=1)
    pulses(12)
    pulses(16, rclk=0, push=1)
    pulses(16, wclk=0, pop=1)
    return rows


def _verify_shared_reset_fifo_scoreboard(rows, outputs):
    assert len(outputs) == len(rows)
    queue = []
    previous_write = previous_read = 0
    pushes = pops = max_depth = 0
    accepted = []
    for epoch, (pins, result) in enumerate(zip(rows, outputs, strict=True)):
        write, read, reset, data, push, pop = pins
        write_ready, read_ready, head, checksum = result
        assert write_ready in (0, 1) and read_ready in (0, 1)
        if reset:
            if epoch:
                assert queue, "shared reset must flush outstanding packets"
            queue.clear()
        else:
            if read and not previous_read and read_ready and pop:
                assert queue, f"phantom read at row {epoch}"
                expected = queue.pop(0)
                assert (head, checksum) == (expected, expected ^ 511), epoch
                accepted.append((epoch, "pop", head))
                pops += 1
            if write and not previous_write and write_ready and push:
                queue.append(data)
                accepted.append((epoch, "push", data))
                pushes += 1
                assert len(queue) <= 4, f"FIFO exceeded its capacity at row {epoch}"
                max_depth = max(max_depth, len(queue))
        previous_write, previous_read = write, read
    assert max_depth == 4 and pushes > 20 and pops > 16
    assert not queue, "final read-only phase failed to drain the FIFO"
    return accepted


def _shared_reset_fifo_rtl(rows, *, physical):
    connections = (
        ""
        if physical
        else ", .pyc_phase(phase), .pyc_root_commit_ok(permit),\n"
        "    .pyc_check_complete(complete), .pyc_sampling_error(sampling), .pyc_local_error(error)"
    )
    init = "" if physical else "phase=4; #1; permit=1; phase=2; #1; phase=0; permit=0;"
    prepare = (
        ""
        if physical
        else "wclk=wc; rclk=rc; #1; phase=1; #1;"
        'if(error!==0 || sampling!==0 || complete!==1) $fatal(1,"FIFO sampling failed");'
    )
    commit = (
        "wclk=wc; rclk=rc; #2;"
        if physical
        else "permit=1; phase=2; #1; phase=0; permit=0; #1;"
    )
    calls = "\n".join("    step(" + ",".join(map(str, row)) + ");" for row in rows)
    return f"""
module shared_reset_fifo_probe;
  logic wclk=0, rclk=0, reset=1, push=0, pop=0, permit=0;
  logic [2:0] phase=0;
  logic [8:0] data=0;
  wire [8:0] head, checksum;
  wire write_ready, read_ready, complete, error, sampling;
  integer epoch=0;
  pyc_root dut(.data(data), .push(push), .pop(pop), .wclk(wclk), .rclk(rclk),
    .reset(reset), .head(head), .checksum(checksum), .write_ready(write_ready),
    .read_ready(read_ready){connections});
  task step(input bit wc, rc, rst, input logic [8:0] d, input bit pi, po);
    reset=rst; data=d; push=pi; pop=po; #1;
    {prepare}
    $display("%0d %0d %0d %0d %0d", epoch, write_ready, read_ready, head, checksum);
    epoch=epoch+1;
    {commit}
  endtask
  initial begin
    {init}
{calls}
    $finish;
  end
endmodule
"""


def test_structured_async_fifo_shared_reset_nominal_scoreboard(tmp_path):
    optimizer, final = _structured_async_fifo_hardware(
        tmp_path, STRUCTURED_SHARED_RESET_FIFO
    )
    assert 'logical_kind = "async_fifo"' in final.read_text()
    invalid = tmp_path / "inconsistent-polarities.gfir.mlir"
    invalid.write_text(
        STRUCTURED_SHARED_RESET_FIFO.replace(
            'read_reset_polarity = "high"', 'read_reset_polarity = "low"'
        ),
        encoding="utf-8",
    )
    rejected = _run([optimizer, str(invalid), "--gfir-to-hwir"])
    assert rejected.returncode == 1, rejected.stdout + rejected.stderr
    assert "shared reset requires the same polarity" in rejected.stderr

    rows = _shared_reset_fifo_rows()
    cpp_rows = ",".join("{" + ",".join(map(str, row)) + "}" for row in rows)
    stdout = _build_native_probe(
        final, tmp_path, SHARED_RESET_FIFO_CPP.replace("@ROWS@", cpp_rows)
    )
    native = {1: [], 2: []}
    for line in stdout.splitlines():
        workers, epoch, *data = map(int, line.split())
        assert epoch == len(native[workers])
        native[workers].append(data)
    assert native[1] == native[2]
    transfers = _verify_shared_reset_fifo_scoreboard(rows, native[1])
    for mode in ("managed", "physical"):
        generated = tmp_path / mode
        _ok(
            _cli(
                "emit",
                str(final),
                "--target",
                "verilog",
                "--rtl-mode",
                mode,
                "-o",
                str(generated),
            )
        )
        bench = tmp_path / f"{mode}.sv"
        bench.write_text(
            _shared_reset_fifo_rtl(rows, physical=mode == "physical"),
            encoding="utf-8",
        )
        rtl_out = _simulate_rtl(
            generated, bench, tmp_path / f"{mode}.vvp", "shared_reset_fifo_probe"
        )
        observed = []
        for line in rtl_out.splitlines():
            fields = line.split()
            if fields and fields[0].isdigit():
                epoch, *data = map(int, fields)
                assert epoch == len(observed)
                observed.append(data)
        assert _verify_shared_reset_fifo_scoreboard(rows, observed) == transfers


def _derived_clock_rows(initial_high, *, late_fault=True):
    """Independent divider/counter recurrence over committed macrosteps."""
    rows = []
    previous_clock = 0
    count, phase, child = 0, int(initial_high), 0
    echo = 0

    def step(clock, limit, guard=1, reset=0, failure=False):
        nonlocal previous_clock, count, phase, child, echo
        next_count, next_phase, next_child = count, phase, child
        if reset:
            next_count, next_phase, next_child = 0, 0, 0
        elif clock and not previous_clock:
            if count == limit:
                next_count, next_phase = 0, 1 - phase
                if not phase:
                    assert (guard == 2) == failure
                    if guard == 1:
                        next_child = (child + 1) & 511
            else:
                next_count = (count + 1) & 255
        if not failure:
            previous_clock = clock
            count, phase, child = next_count, next_phase, next_child
            echo = limit
        rows.append(
            (clock, reset, limit, guard, phase * 256 + count, child, echo, failure)
        )

    step(0, 0)  # an initially-high derived source is history, not a new edge
    for limit_index, limit in enumerate((0, 2, 1, 0)):
        for cycle in range(8):
            step(1, limit)
            if limit_index == 0 and cycle == 0:
                step(1, 2)  # idle combinational echo follows data immediately
            step(1, limit)  # held root level cannot produce another child event
            step(0, limit)
    # A dormant child's X guard does not fault until a real derived edge.
    step(0, 0, guard=2 if late_fault else 1)
    if phase:
        step(1, count)  # falling derived edge, no child write
        step(0, 0)
    # Publish a different combinational value on an actual root-clock event.
    # The next failure changes limit, and must retain this committed echo.
    committed_limit = (count + 2) & 255
    step(1, committed_limit)
    step(0, committed_limit)
    assert count != committed_limit
    # Parent is ready to toggle 0->1. The late child failure must discard the
    # parent counter/phase and root-clock history along with the child's state.
    if late_fault:
        step(1, count, guard=2, failure=True)
    step(1, count, guard=1)  # retry exactly the same root edge
    step(1, 0)
    step(0, 0)
    step(0, 0, reset=1)  # asynchronous reset with both clocks stopped
    step(0, 0)
    step(1, 0)
    step(1, 0)
    step(0, 0)
    return rows


DERIVED_CLOCK_CPP = r"""
#include "pycircuit_system.hpp"
#include <stdexcept>
#include <string>
using Bit=gfsim::wire<gfsim::Bits<1>>;
static Bit bit(unsigned v){return v<2 ? Bit::known(gfsim::Bits<1>{v}) :
  Bit::fromPacked(gfsim::FourState<1>::unknown());}
struct Row{unsigned clock,reset,limit,guard,divider,child,echo;bool failed;};
static const Row rows[]={PYC_ROWS};
int main(){for(unsigned workers:{1u,2u}){
  gfsim::WorkExecutor executor(workers);pyc_root dut("root",&executor);
  auto pins=[&](const Row &r){dut.clock=bit(r.clock);dut.reset=bit(r.reset);
    dut.guard=bit(r.guard);dut.limit=gfsim::wire<gfsim::Bits<8>>::known(gfsim::Bits<8>{r.limit});};
  pins(rows[0]);dut.Reset();dut.Xfer();
  for(unsigned i=0;i<sizeof(rows)/sizeof(rows[0]);++i){
    const auto &r=rows[i];
    auto require=[&](bool ok){if(!ok)throw std::runtime_error(
      "derived clock oracle at row "+std::to_string(i));};
    auto expect=[&](const Row &snapshot){
      require(dut.divider.isFullyKnown() && dut.divider.value().value()==snapshot.divider);
      require(dut.child_q.isFullyKnown() && dut.child_q.value().value()==snapshot.child);
      require(dut.echo.isFullyKnown() && dut.echo.value().value()==snapshot.echo);
    };
    // At the first rising edge, prepare a different limit before the real Work.
    if(i==1){auto preview=r;preview.limit=2;pins(preview);dut.Work();
      require(dut.CanXfer());expect(rows[0]);}
    pins(r);bool accepted=false;
    try{dut.Work();gfsim::SimFailureInfo failure{};
      accepted=dut.pyc_validate_checks(failure) && dut.CanXfer();
    }catch(const gfsim::FourStateViolation &){}
    require(accepted!=r.failed);
    if(i==1)expect(rows[0]);
    if(r.failed)dut.DiscardNext();else dut.Xfer();
    expect(r);
  }
}}
"""


def _derived_clock_rtl(rows, *, physical):
    # Physical discards the same late failure, then remains sticky. Managed and
    # native instead discard/retry and commit the exact same root edge.
    selected = rows
    failure = next((i for i, row in enumerate(rows) if row[-1]), None)
    if physical and failure is not None:
        selected = []
        previous_event, published = rows[0][:2], rows[0][4:7]
        for i, row in enumerate(rows):
            if i >= failure:
                selected.append((*row[:4], *published, row[-1]))
                continue
            event = row[:2]
            if event != previous_event:
                published = row[4:7]
            previous_event = event
            # Settled idle outputs remain live; only failure restores the last
            # successful event snapshot, which remains sticky thereafter.
            selected.append(row)
    controls = (
        ""
        if physical
        else (
            ",.pyc_phase(phase),.pyc_root_commit_ok(permit),"
            ".pyc_check_complete(complete),.pyc_sampling_error(sampling),.pyc_local_error(error)"
        )
    )
    initialize = (
        "#2;"
        if physical
        else ("#1;phase=4;#2;permit=1;phase=2;#2;phase=0;permit=0;#2;")
    )
    prepare = "#2;" if physical else "#1;phase=1;#2;"
    finish = (
        ""
        if physical
        else r"""
    if(complete!==1 || error!==failed || $isunknown(sampling) || (!failed && sampling!==0))
      $fatal(1,"derived clock check status at row %0d",row_index);
    permit=!failed;phase=failed?3:2;#2;phase=0;permit=0;#2;
"""
    )
    calls = []
    for clock, reset, limit, guard, divider, child, echo, failed in selected:
        calls.append(
            f"step(1'b{clock},1'b{reset},8'd{limit},"
            f"1'b{'x' if guard == 2 else guard},9'd{divider},9'd{child},8'd{echo},1'b{int(failed)});"
        )
    return f"""
module derived_clock_probe;
  logic clock=0,reset=0,guard=1,permit=0;logic[7:0]limit=0;logic[2:0]phase=0;
  wire[8:0]divider,child_q;wire[7:0]echo;wire complete,sampling,error;integer row_index=0;
  pyc_root dut(.clock(clock),.reset(reset),.limit(limit),.guard(guard),
    .divider(divider),.child_q(child_q),.echo(echo){controls});
  task step(input logic c,r,input logic[7:0]threshold,input logic g,
            input logic[8:0]expected_divider,expected_child,
            input logic[7:0]expected_echo,input bit failed);
    limit=threshold;guard=g;#1;clock<=c;reset<=r;{prepare}{finish}
    if(divider!==expected_divider || child_q!==expected_child || echo!==expected_echo)
      $fatal(1,"derived clock counter/rollback oracle at row %0d",row_index);
    row_index=row_index+1;
  endtask
  initial begin
    {initialize}
    {''.join(calls)}
    $display("DERIVED_CLOCK_OK");$finish;
  end
endmodule
"""


STRUCTURED_DERIVED_CLOCK = r"""
!bit = !ac.bits<1>
!count = !ac.bits<8>
!state = !ac.bits<9>
!t = !ac.type_param<@pycircuit.__builtins__.dff, "T">
#low = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<0>}}>
#offset = #ac.static_expr<{kind = "literal", value = {kind = "integer", value = #ac.math_int<8>}}>
#owner = {package = "cdc", path = "divider.py"}
#producer = {site = {definition = @cdc.divider.Top, ast_path = [{kind = "index", value = 0 : i64}]}, expansion = []}
#source = {site = {definition = @cdc.divider.Top, ast_path = [{kind = "index", value = 1 : i64}]}, expansion = []}
#consumer = {site = {definition = @cdc.divider.Top, ast_path = [{kind = "index", value = 2 : i64}]}, expansion = []}
module attributes {gfir.contract = 1 : i64, ac.source_units = [#owner]} {
  "ac.module.import"() {sym_name = "pycircuit.__builtins__.dff", source_owner = {package = "pycircuit", path = "__builtins__.py"}, parameters = [], type_parameters = ["T"], function_type = (!bit, !bit, !t, !t, !t) -> !t, input_names = ["clk", "rst", "d", "init", "reset_value"], output_names = ["q"], semantic_kind = "hardware", primitive_kind = "dff", ac.register_contract = 3 : i64, dependency_summary = [{output = {port = 0 : i64, path = []}, inputs = []}]} : () -> ()
@CHILD_DEFINITIONS@
  gfir.module @cdc.divider.Top(%limit: !count, %clock: !bit, %reset: !bit, %guard: !bit) -> (!state, !state, !count)
      attributes {source_owner = #owner, input_names = ["limit", "clock", "reset", "guard"], output_names = ["divider", "child_q", "echo"], domains = ["D", "S"], ac.port_domains = {inputs = {guard = "S"}, outputs = {child_q = "S"}}} {
    %initial = "ac.bits.constant"() {value = #ac.math_int<@INIT@>} : () -> !state
    %zero_state = "ac.bits.constant"() {value = #ac.math_int<0>} : () -> !state
    %zero_count = "ac.bits.constant"() {value = #ac.math_int<0>} : () -> !count
    %one_count = "ac.bits.constant"() {value = #ac.math_int<1>} : () -> !count
    %one_state = "ac.bits.constant"() {value = #ac.math_int<1>} : () -> !state
    %q = "gfir.register"(%clock, %reset, %next, %initial, %zero_state)
        {instance_name = "producer", callee = @pycircuit.__builtins__.dff, type_arguments = [!state], occurrence = #producer, edge = "posedge", reset_kind = "async", reset_polarity = "high", init_kind = "explicit"}
        : (!bit, !bit, !state, !state, !state) -> !state
    %count = "ac.bits.extract"(%q) {low = #low} : (!state) -> !count
    %phase = "ac.bits.extract"(%q) {low = #offset} : (!state) -> !bit
    %hit = "ac.bits.compare"(%count, %limit) {predicate = "eq"} : (!count, !count) -> !bit
    %inc = "ac.bits.binary"(%count, %one_count) {opcode = "add"} : (!count, !count) -> !count
    %next_count = "ac.bits.select"(%hit, %zero_count, %inc) : (!bit, !count, !count) -> !count
    %next_phase = "ac.bits.binary"(%phase, %hit) {opcode = "xor"} : (!bit, !bit) -> !bit
    %next = "ac.bits.concat"(%next_phase, %next_count) : (!bit, !count) -> !state
    %slow = "gfir.clock_source"(%phase) {domain = "S", source_domain = "D", occurrence = #source} : (!bit) -> !bit
@CHILD_CALL@
    gfir.yield %q, %child, %limit : !state, !state, !count
  }
  gfir.root @cdc.divider.Top kind "module" {domains = [{name = "D", edge = "rising", clock = {input = 1 : i64}, reset = {input = 2 : i64}}]}
}
"""


REGISTERED_COUNTER_BODY = r"""
    %child = "gfir.register"(%slow, %reset, %child_next, %zero_state, %zero_state)
        {instance_name = "consumer", callee = @pycircuit.__builtins__.dff, type_arguments = [!state], occurrence = #consumer, edge = "posedge", reset_kind = "async", reset_polarity = "high", init_kind = "explicit"}
        : (!bit, !bit, !state, !state, !state) -> !state
    %child_inc = "ac.bits.binary"(%child, %one_state) {opcode = "add"} : (!state, !state) -> !state
    %child_next = "ac.bits.select"(%guard, %child_inc, %child) : (!bit, !state, !state) -> !state
"""


SAMPLED_COUNTER_MODULES = r"""
  gfir.module @cdc.divider.Counter(%guard: !bit) -> (!state)
      attributes {source_owner = #owner, input_names = ["guard"], output_names = ["q"], domains = ["default"], reset_kind = "async"} {
    %zero = "ac.bits.constant"() {value = #ac.math_int<0>} : () -> !state
    gfir.var @value init %zero : !state
    "gfir.rule"(%guard) ({
    ^bb0(%enable: !bit):
      gfir.guard %enable : !bit
      %old = gfir.read @value : !state
      %one = "ac.bits.constant"() {value = #ac.math_int<1>} : () -> !state
      %next = "ac.bits.binary"(%old, %one) {opcode = "add"} : (!state, !state) -> !state
      "gfir.write"(%next) {state = @value} : (!state) -> ()
      gfir.yield
    }) {sym_name = "advance", function_type = (!bit) -> ()} : (!bit) -> ()
    %q = gfir.read @value : !state
    gfir.yield %q : !state
  }
  gfir.module @cdc.divider.Forward(%guard: !bit) -> (!state)
      attributes {source_owner = #owner, input_names = ["guard"], output_names = ["q"], domains = ["default"]} {
    gfir.instance @counter of @cdc.divider.Counter {domains = {default = "default"}}
    %q = gfir.call @counter(%guard) : (!bit) -> !state
    gfir.yield %q : !state
  }
"""


def _registered_clock_assembly(initial_high, *, hierarchical):
    child = (
        '    gfir.instance @forward of @cdc.divider.Forward {domains = {default = "S"}}\n'
        "    %child = gfir.call @forward(%guard) : (!bit) -> !state"
        if hierarchical
        else REGISTERED_COUNTER_BODY
    )
    return (
        STRUCTURED_DERIVED_CLOCK.replace("@INIT@", "256" if initial_high else "0")
        .replace("@CHILD_DEFINITIONS@", SAMPLED_COUNTER_MODULES if hierarchical else "")
        .replace("@CHILD_CALL@", child)
    )


def _structured_registered_clock(tmp_path, initial_high, *, hierarchical):
    assembly = _registered_clock_assembly(initial_high, hierarchical=hierarchical)
    design = tmp_path / "divider.gfir.mlir"
    design.write_text(assembly, encoding="utf-8")
    suffix = ".exe" if sys.platform == "win32" else ""
    optimizer = str(_install() / "bin" / f"pycircuit-opt{suffix}")
    final = tmp_path / "divider.ac"
    _ok(
        _run(
            [
                optimizer,
                str(design),
                "--gfir-to-hwir",
                "--ac-verify-hardware",
                "-o",
                str(final),
            ]
        )
    )
    hardware = final.read_text(encoding="utf-8")
    assert '"ac.clock.source"' in hardware
    assert "ac.routed_contract" not in hardware
    _ok(_run([optimizer, str(final), "--ac-verify-hardware", "-o", os.devnull]))
    return optimizer, assembly, final


@pytest.mark.parametrize("initial_high", [False, True], ids=["low", "high"])
def test_structured_registered_clock_requires_physical_parent(tmp_path, initial_high):
    optimizer, assembly, final = _structured_registered_clock(
        tmp_path, initial_high, hierarchical=False
    )
    invalid = tmp_path / "unregistered-clock.gfir.mlir"
    invalid.write_text(
        assembly.replace('"gfir.clock_source"(%phase)', '"gfir.clock_source"(%guard)'),
        encoding="utf-8",
    )
    rejected = _run([optimizer, str(invalid), "--gfir-to-hwir"])
    assert rejected.returncode == 1, rejected.stdout + rejected.stderr
    assert "clock source:" in rejected.stderr

    _verify_derived_clock_consumers(
        final, tmp_path, _derived_clock_rows(initial_high, late_fault=False)
    )


@pytest.mark.parametrize("initial_high", [False, True], ids=["low", "high"])
def test_structured_registered_clock_hierarchy_rolls_back(tmp_path, initial_high):
    _, _, final = _structured_registered_clock(
        tmp_path, initial_high, hierarchical=True
    )
    hardware = final.read_text(encoding="utf-8")
    assert 'ac.domain_bindings = {default = "S"}' in hardware
    assert "reset_masked = true" in hardware
    _verify_derived_clock_consumers(final, tmp_path, _derived_clock_rows(initial_high))


def _verify_derived_clock_consumers(final, tmp_path, rows):
    cpp_rows = ",".join("{" + ",".join(str(int(v)) for v in row) + "}" for row in rows)
    _build_native_probe(
        final, tmp_path, DERIVED_CLOCK_CPP.replace("PYC_ROWS", cpp_rows)
    )
    for mode in ("managed", "physical"):
        generated = tmp_path / mode
        _ok(
            _cli(
                "emit",
                str(final),
                "--target",
                "verilog",
                "--rtl-mode",
                mode,
                "-o",
                str(generated),
            )
        )
        bench = tmp_path / f"{mode}.sv"
        bench.write_text(_derived_clock_rtl(rows, physical=mode == "physical"))
        transcript = _simulate_rtl(
            generated, bench, tmp_path / f"{mode}.vvp", "derived_clock_probe"
        )
        assert "DERIVED_CLOCK_OK" in transcript
        faults = int(mode == "physical" and any(row[-1] for row in rows))
        assert transcript.count("PYCIRCUIT_PHYSICAL_FAULT") == faults


@pytest.mark.parametrize("initial_high", [False, True], ids=["low", "high"])
def test_saved_gfir_programmable_derived_clock_cascades_and_rolls_back(
    tmp_path, initial_high
):
    assembly = _registered_clock_assembly(initial_high, hierarchical=True)
    if initial_high:
        begin = assembly.index("    %initial =")
        end = assembly.index("    %slow =", begin)
        producer = assembly[begin:end].replace(
            "occurrence = #producer",
            "occurrence = {site = {definition = @cdc.divider.Producer, ast_path = []}, expansion = []}",
        )
        declaration = (
            """
  gfir.module @cdc.divider.Producer(%limit: !count, %clock: !bit, %reset: !bit) -> !state
      attributes {source_owner = #owner, input_names = ["limit", "clock", "reset"], output_names = ["q"]} {
"""
            + producer
            + """
    gfir.yield %q : !state
  }
"""
        )
        use = """
    gfir.instance @producer of @cdc.divider.Producer
    %q = gfir.call @producer(%limit, %clock, %reset) : (!count, !bit, !bit) -> !state
    %phase = "ac.bits.extract"(%q) {low = #offset} : (!state) -> !bit
"""
        assembly = assembly[:begin] + use + assembly[end:]
        start = assembly.index("  gfir.module @cdc.divider.Top")
        assembly = assembly[:start] + declaration + assembly[start:]

    package = tmp_path / "saved-gfir"
    _portable_gfir(package, assembly, "cdc.divider.Top", "divider.py")
    original = _tree(package)
    _ok(_cli("link", "--from-gfir", str(package), "--verify-only"))
    final = tmp_path / "saved-divider.ac"
    _ok(
        _cli("link", "--from-gfir", str(package), "--target", "final", "-o", str(final))
    )
    hardware = final.read_text(encoding="utf-8")
    assert '"ac.clock.source"' in hardware
    if initial_high:
        assert "callee = @cdc.divider.Producer" in hardware
    digest = hashlib.sha256(final.read_bytes()).hexdigest()
    _verify_derived_clock_consumers(final, tmp_path, _derived_clock_rows(initial_high))
    assert hashlib.sha256(final.read_bytes()).hexdigest() == digest
    assert _tree(package) == original
