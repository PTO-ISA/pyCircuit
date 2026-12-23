// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit_system.hpp"
#include <cassert>

int main() {
  pyc_dut dut;
  auto &system = dut.system();
  system.Build();
  system.Reset();
  for (unsigned tick = 0; tick != 12; ++tick) {
    unsigned mask = tick & 3;
    pyc_dut::Inputs pins{};
    pins.enable = decltype(pins.enable)::known(gfsim::Bits<2>{mask});
    pins.value = decltype(pins.value)::known(gfsim::Bits<8>{tick});
    dut.drive(pins);
    assert(system.Step() == gfsim::SimStepResult::Running);
    auto outputs = dut.sample();
    auto check = [&](unsigned lane, auto valid, auto data) {
      bool enabled = (mask >> lane) & 1;
      assert(valid.isFullyKnown() && valid.value().value() == enabled);
      assert(data.isFullyKnown() == enabled);
      if (enabled)
        assert(data.value().value() == tick);
    };
    check(0, outputs.result_0, outputs.result_2);
    check(1, outputs.result_1, outputs.result_3);
  }
}
