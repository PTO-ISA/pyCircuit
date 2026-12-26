// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit_system.hpp"
#include <cassert>

int main() {
  pyc_dut dut;
  auto &system = dut.system();
  system.Build();
  for (unsigned reset = 0; reset < 2; ++reset) {
    system.Reset();
    for (unsigned tick = 0; tick < 8; ++tick) {
      // Three same-cycle additions in reverse index order, including wrap.
      const unsigned value = (253 + 41 * tick + reset) & 255;
      pyc_dut::Inputs pins{};
      pins.value = decltype(pins.value)::known(gfsim::Bits<8>{value});
      dut.drive(pins);
      assert(system.Step() == gfsim::SimStepResult::Running);
      const auto out = dut.sample();
      assert(out.result.isFullyKnown());
      assert(out.result.value().value() == ((value + 3) & 255));
    }
  }
}
