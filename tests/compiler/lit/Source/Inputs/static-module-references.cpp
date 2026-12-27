// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit_system.hpp"
#include <array>
#include <cassert>

int main() {
  pyc_dut dut;
  auto &system = dut.system();
  system.Build();
  for (unsigned reset = 0; reset < 2; ++reset) {
    system.Reset();
    std::array<unsigned, 3> totals{};
    for (unsigned cycle = 0; cycle < 16; ++cycle) {
      pyc_dut::Inputs pins{};
      using Deltas = decltype(pins.deltas);
      Deltas::value_type rows{};
      unsigned first = cycle % 2;
      for (unsigned cell = 0; cell < 3; ++cell) {
        unsigned delta = 7 * cycle + cell + 1;
        rows[cell] = gfsim::Bits<8>{delta};
        if (cell == first || cell == first + 1)
          totals[cell] = (totals[cell] + delta) & 255;
      }
      pins.deltas = Deltas::known(rows);
      pins.choose = decltype(pins.choose)::known(gfsim::Bits<1>{first});
      dut.drive(pins);
      assert(system.Step() == gfsim::SimStepResult::Running);
      auto out = dut.sample();
      assert(out.result_0.isFullyKnown() && out.result_0.value().value() == totals[first]);
      assert(out.result_1.isFullyKnown() && out.result_1.value().value() == totals[first + 1]);
    }
  }
}
