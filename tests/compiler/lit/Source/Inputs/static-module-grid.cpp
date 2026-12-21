// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit_system.hpp"
#include <cassert>

int main() {
  pyc_dut dut;
  auto &system = dut.system();
  system.Build();
  for (unsigned reset = 0; reset < 2; ++reset) {
    system.Reset();
    // Both boundary rows feed their neighbors. All four queues push and
    // pop on every step after the initial fill. Check the previous payload.
    unsigned previous = 0;
    for (unsigned i = 0; i < 16; ++i) {
      const unsigned input = 16 * i + 15;
      pyc_dut::Inputs pins{};
      pins.value = decltype(pins.value)::known(gfsim::Bits<8>{input});
      dut.drive(pins);
      assert(system.Step() == gfsim::SimStepResult::Running);
      const auto out = dut.sample();
      if (i) {
        assert(out.result_0.isFullyKnown() && out.result_1.isFullyKnown());
        assert(out.result_0.value().value() == ((previous + 3) & 255));
        assert(out.result_1.value().value() == ((previous + 2) & 255));
      }
      previous = input;
    }
  }
}
