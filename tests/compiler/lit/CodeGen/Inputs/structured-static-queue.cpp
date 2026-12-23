#include "pycircuit_system.hpp"
#include <cassert>
#include <optional>

int main() {
  using gfsim::Bits;
  pyc_dut dut;
  auto &sys = dut.system();
  sys.Build();
  sys.Reset();
  auto step = [&](unsigned data, bool drain, std::optional<unsigned> taken, bool sent) {
    pyc_dut::Inputs pins{};
    pins.data = gfsim::wire<Bits<8>>::known(Bits<8>{data});
    pins.drain = gfsim::wire<Bits<1>>::known(Bits<1>{drain});
    dut.drive(pins);
    assert(sys.Step() == gfsim::SimStepResult::Running);
    const auto out = dut.sample();
    assert(out.taken.isFullyKnown() == taken.has_value());
    if (taken)
      assert(out.taken.value().value() == *taken);
    assert(out.sent.isFullyKnown() == sent);
    if (sent)
      assert(out.sent.value().value() == data);
  };
  step(11, true, std::nullopt, true);
  step(22, true, 11, true); // Full, take frees space for send.
  step(33, false, std::nullopt, false); // Full, no effective pop.
  step(44, true, 22, true);
  step(55, true, 44, true);
}
