// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit_system.hpp"
#include <gfsim/SystemRunner.h>

int main() {
  using gfsim::SimStepResult;
  pyc_dut dut;
  auto &sys = dut.system();
  sys.Build();
  sys.Reset();
  const auto metadata = dut.metadata();
  if (metadata.size() != 1 || metadata[0].kind != "log" ||
      metadata[0].instance != "root" || !metadata[0].hasValue)
    return 1;

  // The aborted increment must leave both the counter and the log untouched.
  dut.drive({});
  if (sys.Evaluate() != SimStepResult::Running ||
      !dut.observations().Events().empty())
    return 2;
  sys.Discard();
  if (sys.cycle() != 0 || !dut.observations().Events().empty())
    return 3;

  for (unsigned cycle = 0; cycle < 2; ++cycle) {
    dut.drive({});
    if (sys.Step() != SimStepResult::Running)
      return 4;
    const auto events = dut.observations().Events();
    if (events.size() != 1 || events[0].epoch != cycle + 1 ||
        events[0].descriptor.stableOrdinal != metadata[0].stableOrdinal ||
        events[0].value != gfsim::SlotValue::Unsigned(cycle))
      return 5;
  }
}
