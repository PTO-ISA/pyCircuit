#include "pycircuit_system.hpp"
#include <cassert>

int main() {
  pyc_dut dut;
  auto &system = dut.system();
  system.Build();
  for (unsigned reset = 0; reset < 2; ++reset) {
    system.Reset();
    unsigned first = 0, middle = 0, last = 0;
    for (unsigned cycle = 0; cycle < 5; ++cycle) {
      pyc_dut::Inputs pins{};
      using Requests = decltype(pins.requests);
      Requests::value_type rows{};
      for (unsigned i = 0; i < rows.size; ++i)
        rows[i] = gfsim::Bits<8>{cycle * 17 + i + 1};
      pins.requests = Requests::known(rows);
      dut.drive(pins);
      assert(system.Step() == gfsim::SimStepResult::Running);
      const auto out = dut.sample();
      auto expect = [](const auto &port, unsigned expected) {
        assert(port.isFullyKnown() && port.value().value() == expected);
      };
      expect(out.result_0, first);
      expect(out.result_1, last);
      expect(out.result_2, cycle * 17 + 1);
      expect(out.result_3, cycle * 17 + rows.size);
      expect(out.result_4, middle);
      first = (first + cycle * 17 + 2) & 255;
      middle = (middle + cycle * 17 + rows.size / 2 + 2) & 255;
      last = (last + cycle * 17 + rows.size + 1) & 255;
    }
  }
}
