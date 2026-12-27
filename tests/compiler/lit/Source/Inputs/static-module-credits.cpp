// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit_system.hpp"
#include <array>
#include <cassert>

int main() {
  pyc_dut dut;
  auto &system = dut.system();
  system.Build();
  system.Reset();
  // Fill all three channels and hold for two cycles. Thereafter every
  // successful consumption frees all upstream slots in the very same tick.
  std::array<unsigned, 3> contents{};
  for (unsigned tick = 0; tick < 20; ++tick) {
    bool take = tick >= 5 && tick % 4 != 0;
    unsigned value = tick + 10;
    pyc_dut::Inputs pins{};
    pins.take = decltype(pins.take)::known(gfsim::Bits<1>{unsigned(take)});
    pins.value = decltype(pins.value)::known(gfsim::Bits<8>{value});
    dut.drive(pins);
    assert(system.Step() == gfsim::SimStepResult::Running);
    auto out = dut.sample();
    auto expect = [](auto port, bool valid, unsigned payload) {
      assert(port.isFullyKnown() == valid);
      if (valid)
        assert(port.value().value() == payload);
    };
    bool advance = tick < 3 || take;
    expect(out.result_0, advance, value);
    expect(out.result_1, advance && tick >= 1, contents[0]);
    expect(out.result_2, advance && tick >= 2, contents[1]);
    expect(out.result_3, take, contents[2]);
    if (advance)
      contents = {value, contents[0], contents[1]};
  }
}
