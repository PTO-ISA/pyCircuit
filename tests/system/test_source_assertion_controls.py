"""Actual source assertion paths and reset on generated C++ and RTL."""

from __future__ import annotations

import re
from pathlib import Path

import pytest
from test_generic_assignment_roundtrip import (
    _compile,
    _link,
    _observed,
    _run_cpp_probe,
    _run_rtl_probe,
)
from test_source_system_execution import _records

pytestmark = pytest.mark.system

SOURCE = """\
import pycircuit as ac

@ac.system
def AssertControls():
    ok: bool = True
    condition: bool = {condition}
    gate: bool = False
    sink: bool = False

    @ac.rule
    def step() -> None:
        if ok:
            assert ok, "aliased condition and path"
        if gate and ok:
            assert ok and condition, "actual active condition"
        ac.log("info", "observed", sink)
        sink = ok
        gate = ok
"""

CPP_DRIVER = r"""
#include "pycircuit_system.hpp"
#include <iostream>
int main() {
  using Bit = gfsim::wire<gfsim::Bits<1>>;
  auto bit = [](bool v) { return Bit::known(gfsim::Bits<1>{v}); };
  pyc_dut dut(2);
  dut.drive({bit(false), bit(false)});
  dut.system().Build();
  for (unsigned run = 0; run < 2; ++run) {
    dut.drive({bit(false), bit(false)});
    dut.system().Reset();
    if (dut.system().cycle() != 0 || !dut.observations().Events().empty())
      return 4;
    for (unsigned epoch = 0; epoch < 3; ++epoch) {
      dut.drive({bit(epoch != 1), bit(false)});
      auto step = dut.system().Step();
      if (step == gfsim::SimStepResult::InvalidState) return 5;
      if (step == gfsim::SimStepResult::Failed &&
          dut.system().failureInfo().phase != gfsim::SimFailurePhase::Check)
        return 6;
      std::cout << "ERR " << run << " " << epoch << " "
                << (step == gfsim::SimStepResult::Failed) << "\n";
      for (const auto &event : dut.observations().Events())
        std::cout << "EV " << run << " " << event.epoch << " "
                  << event.value.bits << "\n";
    }
  }
}
"""

RTL_DRIVER = """
  initial begin
    for (integer run = 0; run < 2; run = run + 1) begin
      if (run == 0) probe_reset();
      // Sample reset while the prior run's check is still active. Discard
      // this prepare so subsequent host reset independently restores state.
      pyc_controls = 2'b11; #1; pyc_phase = 1; #1;
      $display("RESET_ERR %0d", pyc_local_error);
      pyc_phase = 3; #1; pyc_phase = 0; #1;
      probe_reset();
      $display("RUN %0d", run);
      for (integer epoch = 0; epoch < 3; epoch = epoch + 1) begin
        pyc_controls = epoch == 1 ? 2'b00 : 2'b10;
        #1; pyc_phase = 1; #1;
        if (pyc_check_complete !== 1'b1 || pyc_sampling_error !== 1'b0)
          $fatal(1, "unexpected sample failure");
        $display("ERR %0d %0d %0d", run, epoch, pyc_local_error);
        if (pyc_local_error !== 1'b0) begin
          pyc_phase = 3; #1;
        end else begin
          pyc_validate_observations(pyc_observation_groups_ok);
          if (!pyc_observation_groups_ok) $fatal(1, "inconsistent observation");
          pyc_root_commit_ok = 1; pyc_phase = 2; #1;
          pyc_publish_observations();
          pyc_epoch = pyc_epoch + 1;
        end
        pyc_phase = 0; pyc_root_commit_ok = 0; #1;
      end
    end
    $finish;
  end
"""


@pytest.mark.parametrize("condition", [True, False], ids=["active-pass", "active-fail"])
@pytest.mark.parametrize("target", ["cpp", "verilog"])
def test_source_assertion_actual_paths_and_reset(
    tmp_path: Path, condition: bool, target: str
) -> None:
    source = tmp_path / "controls.py"
    source.write_text(SOURCE.format(condition=condition), encoding="utf-8")
    unit = _compile(source, source_root=tmp_path, output=tmp_path / "unit")
    final = _link([unit], tmp_path / "controls.ac", "demo.controls.AssertControls")
    stdout = (
        _run_cpp_probe(final, tmp_path, CPP_DRIVER)
        if target == "cpp"
        else _run_rtl_probe(final, tmp_path, RTL_DRIVER)
    )
    # The first rising Work commits gate. The next Work evaluates the
    # now-active assertion, and a failed epoch cannot publish sink changes.
    errors = list(re.finditer(r"^ERR (\d+) (\d+) ([01])$", stdout, re.M))
    expected_errors = [0, 0, 0] if condition else [0, 1, 1]
    assert [tuple(map(int, match.groups())) for match in errors] == [
        (run, epoch, failure)
        for run in (0, 1)
        for epoch, failure in enumerate(expected_errors)
    ], stdout
    expected = [(0, 0), (1, 1), (2, 1)] if condition else [(0, 0)]
    if target == "cpp":
        committed = [(epoch + 1, value) for epoch, value in expected]
        for run in (0, 1):
            events = [
                (int(epoch), int(value))
                for epoch, value in re.findall(rf"^EV {run} (\d+) (\d+)$", stdout, re.M)
            ]
            # Failed Step retains the preceding committed observation view.
            assert events == (committed if condition else committed * 3), stdout
    else:
        assert re.findall(r"^RESET_ERR ([01])$", stdout, re.M) == ["0", "0"], stdout
        runs = stdout.split("RUN ")[1:]
        assert len(runs) == 2
        for run in runs:
            assert _observed(_records(run), "log", "observed") == expected, stdout
