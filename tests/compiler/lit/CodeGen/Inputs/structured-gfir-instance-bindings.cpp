// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit_system.hpp"

#include <cstdlib>

template <unsigned W> auto known(unsigned value) {
  return gfsim::wire<gfsim::Bits<W>>::known(gfsim::Bits<W>{value});
}

int main() {
  pyc_dut dut;
  dut.system().Build();
  dut.system().Reset();
  pyc_dut::Inputs in{};
  auto cycle = [&](unsigned x, unsigned y, bool takeLeft, bool takeRight,
                   unsigned left, unsigned right, bool reset = false) {
    in.x = known<8>(x);
    in.y = known<8>(y);
    in.take_left = known<1>(takeLeft);
    in.take_right = known<1>(takeRight);
    in.pyc_7079635f727374 = known<1>(reset);
    for (bool high : {false, true}) {
      in.pyc_7079635f636c6b = known<1>(high);
      dut.drive(in);
      if (dut.system().Step() != gfsim::SimStepResult::Running)
        std::abort();
      const auto out = dut.sample();
      if (out.inner_delta.value().word(0) != ((right - 0x40) & 0xff) ||
          out.outer_delta.value().word(0) != ((0x40 - left) & 0xff))
        std::abort();
    }
  };
  // Both phases see the same old heads. A full slot can pop but cannot refill.
  cycle(3, 8, false, false, 0, 0);
  cycle(5, 9, true, false, 3, 8);
  cycle(2, 10, false, true, 0, 8);
  cycle(7, 11, false, false, 2, 0);
  cycle(3, 4, false, false, 2, 11, true);
  cycle(5, 6, false, false, 0, 0);
}
