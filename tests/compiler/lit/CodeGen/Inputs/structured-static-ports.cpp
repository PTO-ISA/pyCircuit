#include "pycircuit_system.hpp"
#include <cassert>

int main() {
  using gfsim::Bits;
  pyc_dut dut;
  auto &sys = dut.system();
  sys.Build();
  sys.Reset();
  auto step = [&](unsigned data, unsigned expected) {
    pyc_dut::Inputs pins{};
    pins.data = gfsim::wire<Bits<8>>::known(Bits<8>{data});
    dut.drive(pins);
    assert(sys.Step() == gfsim::SimStepResult::Running);
    const auto out = dut.sample();
    assert(out.total.isFullyKnown() && out.total.value().value() == expected);
  };
  step(0, 4);
  step(252, 0);
  step(17, 21);
}
