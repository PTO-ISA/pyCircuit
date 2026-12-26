// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit_system.hpp"

int main() {
  using B = gfsim::Bits<8>;
  using Rows = gfsim::Table<B, 5>;
  using Part = gfsim::Table<B, 3>;
  pyc_dut dut;
  dut.system().Build();
  dut.system().Reset();
  pyc_dut::Inputs pins;
  pins.rows = decltype(pins.rows)::known(Rows{{B(10), B(20), B(30), B(40), B(250)}});
  pins.bias = decltype(pins.bias)::known(B(9));
  // Rotate right then take every second row: [250,20,40]. A nonzero
  // high word in the last coordinate must not alias element zero.
  const unsigned expected[] = {250, 20, 40, 9, 9};
  for (unsigned i = 0; i < 5; ++i) {
    pins.coord = decltype(pins.coord)::known(
        gfsim::Bits<80>{i == 4 ? 0u : i, i == 4 ? 1u : 0u});
    dut.drive(pins);
    if (dut.system().Step() != gfsim::SimStepResult::Running)
      return 1;
    auto out = dut.sample();
    if (!out.sums.isFullyKnown() || !out.replaced.isFullyKnown() ||
        !out.rotated.isFullyKnown() || !out.index.isFullyKnown() ||
        !out.valid.isFullyKnown() || !out.selected.isFullyKnown() ||
        !out.previous.isFullyKnown())
      return 2;
    if (out.sums.value() != Part{{B(3), B(30), B(51)}} ||
        out.replaced.value() != Part{{B(9), B(20), B(40)}})
      return 3;
    if (out.rotated.value() != Rows{{B(20), B(30), B(40), B(250), B(10)}})
      return 4;
    if (out.index.value().value() != (i < 3 ? i : 3) ||
        out.valid.value().toBool() != (i < 3) ||
        out.selected.value().value() != expected[i] ||
        out.previous.value().value() != (i == 0 ? 0 : 250))
      return 5;
  }
}
