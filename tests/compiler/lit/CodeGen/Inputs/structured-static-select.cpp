#include "pycircuit_system.hpp"
#include <cassert>
#include <optional>

int main() {
  using gfsim::Bits;
  pyc_dut dut;
  auto &sys = dut.system();
  sys.Build();
  sys.Reset();
  auto step = [&](bool enable, bool choose, unsigned data, unsigned old,
                  std::optional<unsigned> chosen) {
    pyc_dut::Inputs pins{};
    pins.enable = gfsim::wire<Bits<1>>::known(Bits<1>{enable});
    pins.choose = gfsim::wire<Bits<1>>::known(Bits<1>{choose});
    pins.data = gfsim::wire<Bits<8>>::known(Bits<8>{data});
    dut.drive(pins);
    assert(sys.Step() == gfsim::SimStepResult::Running);
    const auto out = dut.sample();
    assert(out.seen.isFullyKnown() && out.seen.value().value() == old);
    assert(out.chosen.isFullyKnown() == chosen.has_value());
    if (chosen)
      assert(out.chosen.value().value() == *chosen);
  };
  step(false, false, 7, 0, 1); // The unselected arm is unavailable.
  step(true, true, 7, 1, 8);
  step(false, true, 9, 8, std::nullopt); // The selected arm is unavailable.
  step(true, false, 9, 8, 1);
  step(true, true, 255, 1, 0); // Available zero.
}
