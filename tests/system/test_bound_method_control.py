"""Exercise cross-instance ordered Method candidates through the public SAC chain."""

import pytest
from test_module_statement_parity import _system_records
from test_source_system_execution import (
    _branch_probe_manual_rtl,
    _cli,
    _compile,
    _emit_branch_probe_rtl,
    _install,
    _ok,
    _run,
)

pytestmark = pytest.mark.system

OWNER = """import pycircuit as ac

@ac.module
def Owner():
    value: ac.u8 = 5

    @ac.method
    def snapshot() -> ac.u8:
        return value

    @ac.method
    def write_next(next_value: ac.u8) -> None:
        value = next_value + 1

    @ac.method
    def finish(next_value: ac.u8, inner: ac.u1) -> None:
        if inner:
            write_next(next_value)

    @ac.method(guard=lambda next_value, outer, inner, allow: allow)
    def compute(next_value: ac.u8, outer: ac.u1, inner: ac.u1, allow: ac.u1) -> ac.u8:
        if outer:
            value = next_value
            finish(next_value, inner)
        else:
            value = next_value + 2
        return value

    @ac.method
    def one_arm(flag: ac.u1, data: ac.u8) -> None:
        if flag:
            value = data

    @ac.method
    def both_arms(flag: ac.u1, data: ac.u8) -> None:
        if flag:
            value = data
        else:
            value = data

    @ac.method
    def prior_write(flag: ac.u1, data: ac.u8) -> None:
        value = value + 1
        if flag:
            value = data
"""


def _program(tmp_path, source):
    source_dir = tmp_path / "source"
    source_dir.mkdir()
    (source_dir / "method.py").write_text(OWNER + source)
    unit = tmp_path / "unit"
    _ok(_compile(source_dir, "method.py", unit, ir="sac"))
    graph = tmp_path / "gf"
    _ok(
        _cli(
            "link",
            "--ir",
            "structured",
            "--target",
            "gfir",
            str(unit),
            "--top",
            "checks.method.Exercise",
            "-o",
            str(graph),
        )
    )
    text = (graph / "design.gfir.mlir").read_text()
    assert "gfir.method" in text
    assert "gfir.if" in text
    assert "gfir.call" in text
    final = tmp_path / "final.ac"
    _ok(_cli("link", "--from-gfir", str(graph), "--target", "final", "-o", str(final)))
    return final


def test_bound_method_known_arms_share_the_receivers_transaction_candidate(tmp_path):
    final = _program(
        tmp_path,
        """
@ac.system(samples=((1, 0),))
def Exercise():
    owner = Owner()
    other = Owner()

    @ac.rule
    def drive():
        on = owner.compute(7, 1, 1, 1)
        then_read = owner.snapshot()
        off = other.compute(10, 0, 1, 1)
        else_read = other.snapshot()
        ac.log("info", "branch result", on, then_read, off, else_read)
""",
    )
    traces = _system_records(final, tmp_path)
    logs = [[row for row in trace if row["kind"] == "log"] for trace in traces]
    assert logs[0] == logs[1] == logs[2]
    assert [[int(value["value"]) for value in row["values"]] for row in logs[0]] == [
        [8, 8, 12, 12]
    ]


def test_bound_method_reached_unknown_rolls_back_before_any_state_commit(tmp_path):
    final = _program(
        tmp_path,
        """
@ac.system
def Exercise():
    outer: ac.u1 = 0
    inner: ac.u1 = 0
    allow: ac.u1 = 1
    candidate: ac.u8 = 17
    owner = Owner()

    @ac.rule
    def drive():
        candidate = candidate + 1
        owner.compute(7, outer, inner, allow)
""",
    )
    _, rtl = _emit_branch_probe_rtl(final, tmp_path)
    manual = tmp_path / "bound.sv"
    manual.write_text(
        r"""
module bound;
  logic clk=0, rst=0, permit=0;
  logic [2:0] phase=0;
  wire complete, sampling_error, error;
  pyc_root dut(.pyc_7079635f636c6b(clk), .pyc_7079635f727374(rst),
    .pyc_phase(phase), .pyc_root_commit_ok(permit),
    .pyc_check_complete(complete), .pyc_sampling_error(sampling_error),
    .pyc_local_error(error));
  `define ROOT dut.dut
  `define OWNER `ROOT.pyc_instance_owner.pyc_instance_value
  `define CALLER `ROOT.pyc_instance_candidate
  `define OUTER `ROOT.pyc_instance_outer
  `define INNER `ROOT.pyc_instance_inner
  `define ALLOW `ROOT.pyc_instance_allow

  task automatic reset_model;
    clk=0; rst=0; permit=1; phase=4; #1; phase=2; #1;
    phase=0; permit=0; #1;
  endtask
  task automatic prepare;
    clk=1; #1; phase=1; #1;
    if (sampling_error !== 0 || complete !== 1) $fatal(1, "incomplete Work");
  endtask
  task automatic commit;
    permit=1; phase=2; #1; phase=0; permit=0; #1;
  endtask
  task automatic discard;
    permit=0; phase=2; #1; phase=3; #1; phase=0; #1;
  endtask
  task automatic check_state(input logic [7:0] owner, caller, input logic clock);
    if (`OWNER.q_current !== owner || `CALLER.q_current !== caller ||
        `OWNER.managed.clock_current !== clock || `CALLER.managed.clock_current !== clock)
      $fatal(1, "wrong state or sampled clock after commit/discard");
  endtask

  initial begin
    #1;
    for (integer high_z=0; high_z<2; high_z=high_z+1) begin
      reset_model();
      `OUTER.q_current=0; `INNER.q_current=high_z ? 1'bz : 1'bx;
      prepare();
      if (error !== 0) $fatal(1, "untaken nested unknown reported a failure");
      commit(); check_state(9, 18, 1);

      reset_model();
      `OUTER.q_current=1; `INNER.q_current=high_z ? 1'bz : 1'bx;
      prepare();
      if (error !== 1) $fatal(1, "reached nested unknown was accepted");
      discard(); check_state(5, 17, 0);

      reset_model();
      `ALLOW.q_current=0; `OUTER.q_current=high_z ? 1'bz : 1'bx;
      prepare();
      if (error !== 0) $fatal(1, "false Method guard did not mask its body");
      commit(); check_state(5, 17, 1);

      reset_model();
      `ALLOW.q_current=high_z ? 1'bz : 1'bx; `OUTER.q_current=1;
      prepare();
      if (error !== 1) $fatal(1, "unknown Method guard was accepted");
      discard(); check_state(5, 17, 0);
    end
    $display("BOUND_METHOD_CONTROL_OK");
    $finish;
  end
endmodule
"""
    )
    binary = tmp_path / "bound"
    _ok(
        _run(
            [
                "iverilog",
                "-g2012",
                "-s",
                "bound",
                "-o",
                str(binary),
                str(_install() / "include/verilog/dff.v"),
                str(_install() / "include/verilog/dffe.v"),
                *(str(path) for path in rtl if path.name != "simulation_top.sv"),
                str(manual),
            ]
        )
    )
    assert "BOUND_METHOD_CONTROL_OK" in _ok(_run(["vvp", str(binary)]))


@pytest.mark.parametrize(
    ("mode", "method"),
    [("one", "one_arm"), ("both", "both_arms"), ("prior", "prior_write")],
)
def test_bound_method_data_branch_preserves_common_four_state_bits(
    tmp_path, mode, method
):
    final = _program(
        tmp_path,
        f"""
@ac.system
def Exercise():
    selector: ac.u1 = 0
    data: ac.u8 = 9
    owner = Owner()

    @ac.rule
    def drive():
        owner.{method}(selector, data)
""",
    )
    _branch_probe_manual_rtl(final, tmp_path, mode)
