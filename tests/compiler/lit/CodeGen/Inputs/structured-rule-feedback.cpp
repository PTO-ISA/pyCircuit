#include "pycircuit_system.hpp"
#include <cassert>

int main() {
  using gfsim::Bits;
  pyc_dut dut;
  auto &sys = dut.system();
  sys.Build();
  sys.Reset();
  auto step = [&](unsigned seed, bool enable, unsigned stored) {
    pyc_dut::Inputs pins{};
    pins.seed = gfsim::wire<Bits<8>>::known(Bits<8>{seed});
    pins.enable = gfsim::wire<Bits<1>>::known(Bits<1>{enable});
    dut.drive(pins);
    assert(sys.Step() == gfsim::SimStepResult::Running);
    const auto out = dut.sample();
    assert(out.stored.isFullyKnown() && out.stored.value().value() == stored);
    assert(out.reply.isFullyKnown() == enable);
    if (enable)
      assert(out.reply.value().value() == ((seed + 1) & 255));
  };
  step(6, true, 0);
  step(19, false, 7);
  step(255, true, 7); // The absent response held state. A valid zero updates it.
  step(3, true, 0);
}
