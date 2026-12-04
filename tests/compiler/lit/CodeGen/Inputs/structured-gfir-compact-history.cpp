// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit_system.hpp"

#include <array>
#include <stdexcept>
#include <string>
#include <string_view>

template <unsigned Width> auto bits(std::string_view text) {
  unsigned value = 0, known = 0, z = 0;
  for (char bit : text) {
    value = 2 * value + unsigned(bit == '1');
    known = 2 * known + unsigned(bit == '0' || bit == '1');
    z = 2 * z + unsigned(bit == 'z');
  }
  using B = gfsim::Bits<Width>;
  return gfsim::wire<B>::fromPacked(gfsim::FourState<Width>::fromMasks(
      B{value}, B{known}, B{z}));
}

static void expect(const auto &wire, std::string_view text) {
  auto want = bits<8>(text).packed();
  const auto &got = wire.packed();
  if (got.knownMask() != want.knownMask() || got.zMask() != want.zMask() ||
      (got.value() & want.knownMask()) != want.value())
    throw std::runtime_error("history differs from the scalar recurrence");
}

static std::string choose(char enable, std::string_view yes, std::string_view no) {
  if (enable == '1') return std::string(yes);
  if (enable == '0') return std::string(no);
  std::string merged(8, 'x');
  for (unsigned i = 0; i < merged.size(); ++i)
    if (yes[i] == no[i]) merged[i] = yes[i];
  return merged;
}

int main() {
  pyc_root root("compact-history");
  root.Build();
  root.Reset();
  root.Xfer();
  const std::string initial = "00010010";
  std::array<std::string, 3> lanes{initial, initial, initial};
  std::string digest = initial;
  bool previousClock = false;
  auto sample = [&](bool high, char enable, std::string_view data, bool reset = false) {
    root.pyc_7079635f636c6b = bits<1>(high ? "1" : "0");
    root.pyc_7079635f727374 = bits<1>(reset ? "1" : "0");
    root.enable = bits<1>(std::string_view(&enable, 1));
    root.data = bits<8>(data);
    root.Work();
    expect(root.first, lanes[0]);
    expect(root.third, lanes[2]);
    expect(root.digest, digest);
    root.Xfer();
    if (high && !previousClock) {
      if (reset) {
        lanes.fill(initial);
        digest = initial;
      } else {
        std::string value(8, 'x');
        for (unsigned i = 0; i < value.size(); ++i)
          if (lanes[0][i] <= '1' && lanes[2][i] <= '1')
            value[i] = lanes[0][i] == lanes[2][i] ? '0' : '1';
        digest = choose(enable, value, digest);
        lanes = {choose(enable, data, lanes[0]), choose(enable, lanes[0], lanes[1]),
                 choose(enable, lanes[1], lanes[2])};
      }
    }
    previousClock = high;
  };
  auto cycle = [&](char enable, std::string_view data) {
    sample(false, '0', "11111111");
    sample(true, enable, data);
    sample(true, '1', "00000000"); // A held-high sample republishes without shifting.
  };

  cycle('1', "11000100");
  cycle('1', "01000011");
  cycle('0', "10101010");
  cycle('1', "01x00z11");
  cycle('x', "01000z11");
  cycle('z', "00x00z11");
  sample(true, '1', "11111111", true);
  sample(false, '0', "11111111", true);
  sample(true, 'x', "11111111", true);
  cycle('1', "00001111");
}
