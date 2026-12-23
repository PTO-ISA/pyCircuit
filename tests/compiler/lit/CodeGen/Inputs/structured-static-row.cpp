#include "pycircuit_system.hpp"
#include <cassert>

int main() {
  using gfsim::Bits;
  pyc_dut dut;
  auto &sys = dut.system();
  sys.Build();
  sys.Reset();
  for (unsigned i = 0; i < 4; ++i) {
    pyc_dut::Inputs in{};
    in.a = decltype(in.a)::known(Bits<8>{i + 11});
    in.b = decltype(in.b)::known(Bits<8>{i + 21});
    in.i = decltype(in.i)::known(Bits<2>{i});
    dut.drive(in);
    assert(sys.Step() == gfsim::SimStepResult::Running);
    auto out = dut.sample();
    assert(out.first.isFullyKnown() && out.first.value().value.value() == i + 11);
    assert(out.second.isFullyKnown() && out.second.value().value() == i + 21);
    assert(out.safe.isFullyKnown() && out.safe.value().value() == i + (i < 2 ? 21 : 11));
  }
}
