#include "pycircuit_system.hpp"
#include <array>
#include <cstdlib>

int main() {
  using Byte = gfsim::wire<gfsim::Bits<8>>;
  pyc_dut dut;
  dut.system().Build();
  dut.system().Reset();
  pyc_dut::Inputs inputs{};
  std::array<unsigned, 5> rows;
  rows.fill(7);
  bool known = true;
  Byte last = Byte::known(gfsim::Bits<8>{7});
  for (unsigned tick = 0; tick < 31; ++tick) {
    const unsigned index = tick % 7;
    const unsigned delta = (tick * 37 + 5) & 255;
    bool injectZ = tick == 12, reset = tick == 19;
    inputs.delta = injectZ ? Byte::fromPacked(gfsim::FourState<8>::highImpedance())
                           : Byte::known(gfsim::Bits<8>{delta});
    inputs.index = decltype(inputs.index)::known(gfsim::Bits<3>{index});
    inputs.pyc_7079635f727374 = decltype(inputs.pyc_7079635f727374)::known(gfsim::Bits<1>{reset});
    for (bool high : {false, true}) {
      inputs.pyc_7079635f636c6b = decltype(inputs.pyc_7079635f636c6b)::known(gfsim::Bits<1>{high});
      dut.drive(inputs);
      if (dut.system().Step() != gfsim::SimStepResult::Running) std::abort();
      const auto sample = dut.sample();
      const auto q = sample.q.packed();
      const auto gotLast = sample.last.packed();
      if (gotLast.value() != last.packed().value() ||
          gotLast.knownMask() != last.packed().knownMask() ||
          gotLast.zMask() != last.packed().zMask()) std::abort();
      if (known && index < rows.size()) {
        if (!q.isFullyKnown() || q.value().value() != rows[index]) std::abort();
      } else if (q.knownMask().value() || q.zMask().value()) {
        std::abort();
      }
    }
    last = reset ? Byte::known(gfsim::Bits<8>{7}) : inputs.delta;
    if (reset) {
      rows.fill(7);
      known = true;
    } else {
      known &= !injectZ;
      for (unsigned i = 0; i < rows.size(); ++i) rows[i] = ((rows[i] + delta) & 255) ^ i;
    }
  }
}
