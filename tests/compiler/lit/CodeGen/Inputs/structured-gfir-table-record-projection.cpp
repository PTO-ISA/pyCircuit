// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit_system.hpp"

#include <array>
#include <stdexcept>

using Packet = behavioral_table_record_projection::Packet;

template <unsigned Width> auto known(unsigned value) {
  return gfsim::wire<gfsim::Bits<Width>>::known(gfsim::Bits<Width>{value});
}

int main() {
  pyc_dut dut;
  dut.system().Build();
  dut.system().Reset();
  pyc_dut::Inputs pins{};
  pins.write = known<1>(0);
  pins.index = known<2>(0);
  pins.value = decltype(pins.value)::known(Packet{});
  auto sample = [&](bool high) {
    pins.pyc_7079635f636c6b = known<1>(high);
    dut.drive(pins);
    if (dut.system().Step() != gfsim::SimStepResult::Running)
      throw std::runtime_error("record table sampling failed");
    return dut.sample();
  };
  pins.pyc_7079635f727374 = known<1>(1);
  sample(false);
  sample(true);
  pins.pyc_7079635f727374 = known<1>(0);

  std::array<Packet, 4> expected{};
  auto check = [&](const auto &output, const Packet &wanted) {
    const auto &actual = output.result;
    if (!actual.isFullyKnown() || actual.value().tag != wanted.tag ||
        actual.value().data != wanted.data)
      throw std::runtime_error("indexed read lost a committed record field");
    const auto &mixed = output.mixed;
    if (!mixed.isFullyKnown() ||
        mixed.value().tag.value() != ((wanted.tag.value() ^ wanted.data.value()) & 0xffu) ||
        mixed.value().data.value() != (wanted.tag.value() ^ wanted.data.value()))
      throw std::runtime_error("mapped record did not combine both committed fields");
  };
  for (unsigned step = 0; step < 12; ++step) {
    const unsigned index = (step * 3) % 4;
    Packet next{};
    next.tag = gfsim::Bits<8>{0x11 + step};
    next.data = gfsim::Bits<32>{0x12340000 + step * 0x1011};
    pins.index = known<2>(index);
    pins.value = decltype(pins.value)::known(next);
    pins.write = known<1>(1);
    check(sample(false), expected[index]);
    check(sample(true), expected[index]);
    expected[index] = next;
    pins.write = known<1>(0);
    check(sample(false), expected[index]);
  }
  // Read every retained row without another write or rising edge.
  for (unsigned index = 0; index < 4; ++index) {
    pins.index = known<2>(index);
    check(sample(false), expected[index]);
  }
  using Packed = decltype(pins.value)::packed_type;
  pins.index = known<2>(2);
  pins.value = decltype(pins.value)::fromPacked(Packed::fromMasks(
      gfsim::Bits<40>{0x5a12345678ULL}, gfsim::Bits<40>{0xfff0f0f0f0ULL},
      gfsim::Bits<40>{0x0001010101ULL}));
  pins.write = known<1>(1);
  sample(true);
  pins.write = known<1>(0);
  const auto retained = sample(false).result.packed();
  const auto &wanted = pins.value.packed();
  if (retained.value() != wanted.value() ||
      retained.knownMask() != wanted.knownMask() ||
      retained.zMask() != wanted.zMask())
    throw std::runtime_error("record table projection lost X/Z masks");
}
