// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit_system.hpp"
#include <initializer_list>
#include <type_traits>

int main() {
  using wide::model::Kind;
  using wide::model::Mode;
  static_assert(!std::is_same_v<Mode, Kind>);
  pyc_dut dut;
  dut.system().Build();
  dut.system().Reset();
  pyc_dut::Inputs pins;
  pins.word = decltype(pins.word)::known(gfsim::Bits<80>{17, 0xabcd});
  pins.source = decltype(pins.source)::known(gfsim::Bits<64>(0x8000000000000001ULL));
  for (unsigned code : {2u, 3u}) {
    pins.code = decltype(pins.code)::known(gfsim::Bits<2>(code));
    dut.drive(pins);
    if (dut.system().Step() != gfsim::SimStepResult::Running)
      return 1;
    auto out = dut.sample();
    if (!out.previous.isFullyKnown() || !out.extended.isFullyKnown() ||
        !out.mode.isFullyKnown() || !out.valid.isFullyKnown() ||
        !out.raw.isFullyKnown() || !out.wait_mode.isFullyKnown() ||
        !out.wait_kind.isFullyKnown() || !out.pattern.isFullyKnown())
      return 2;
    if (out.previous.value() != (code == 2 ? gfsim::Bits<80>{9, 0x8000}
                                           : gfsim::Bits<80>{17, 0xabcd}))
      return 3;
    if (out.extended.value() != gfsim::Bits<80>{0x8000000000000001ULL, 0xffff})
      return 4;
    if (out.raw.value().value() != code ||
        gfsim::hardware_traits<Mode>::pack(out.mode.value()).value() != code ||
        out.valid.value().toBool() != (code == 2))
      return 5;
    if (out.wait_mode.value() != Mode::WAIT ||
        gfsim::hardware_traits<Mode>::pack(Mode::WAIT).value() != 2 ||
        out.wait_kind.value() != Kind::WAIT ||
        gfsim::hardware_traits<Kind>::pack(Kind::WAIT).value() != 1 ||
        out.pattern.value().value() != 2)
      return 6;
  }
}
