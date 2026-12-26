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
    // Two independent reverse chains. First fill every link, then enable
    // different lanes. Bit 0 always requests a pop so no FIFO accumulates.
    unsigned previous = 0;
    for (unsigned i = 0; i < 24; ++i) {
      const unsigned sends = i < 16 ? 15 : (1u | (1u << (1 + i % 3)));
      const unsigned input = (16 * i + sends) & 255;
      pyc_dut::Inputs pins{};
      pins.value = decltype(pins.value)::known(gfsim::Bits<8>{input});
      dut.drive(pins);
      assert(system.Step() == gfsim::SimStepResult::Running);
      const auto out = dut.sample();
      const auto expect = [](const auto &port, unsigned expected) {
        assert(port.isFullyKnown() && port.value().value() == expected);
      };
      const std::array data{out.result_0, out.result_1, out.result_2,
                            out.result_3, out.result_4, out.result_5};
      for (unsigned lane = 0; lane < data.size(); ++lane)
        expect(data[lane], (input + 3 - lane % 3) & 255);
      const std::array valid{out.result_6, out.result_7, out.result_8,
                             out.result_9};
      const std::array edges{out.result_10, out.result_11, out.result_12,
                             out.result_13};
      for (unsigned link = 0; link < 4; ++link) {
        const bool present = (previous >> link) & 1;
        expect(valid[link], present);
        if (present)
          expect(edges[link], (previous + 3 - link % 2) & 255);
      }
      previous = input;
    }
  }
}
