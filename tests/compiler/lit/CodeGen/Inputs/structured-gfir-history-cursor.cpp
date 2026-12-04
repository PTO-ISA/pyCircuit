#include "pycircuit_system.hpp"

#include <algorithm>
#include <array>
#include <stdexcept>

struct Byte {
  unsigned value, known = 255, z = 0;

  void check(const gfsim::wire<gfsim::Bits<8>> &wire) const {
    const auto &got = wire.packed();
    if (got.knownMask().value() != known || got.zMask().value() != z ||
        (got.value().value() & known) != (value & known))
      throw std::runtime_error("history differs from its logical rows");
  }
};

template <unsigned Width>
auto bits(unsigned value, unsigned known, unsigned z = 0) {
  using B = gfsim::Bits<Width>;
  return gfsim::wire<B>::fromPacked(gfsim::FourState<Width>::fromMasks(B{value}, B{known}, B{z}));
}

int main() {
  pyc_root root("history");
  root.Build();
  root.Reset();
  root.Xfer();
  const Byte initial{7};
  std::array<Byte, 5> rows;
  rows.fill(initial);
  Byte last = initial, received{};
  auto check = [&] {
    for (unsigned i = 0; i < rows.size(); ++i) rows[i].check(root.rows.element(i));
    last.check(root.last);
    received.check(root.received);
  };
  auto sample = [&](bool high, bool discard = false) {
    root.pyc_7079635f636c6b = bits<1>(high, 1);
    root.Work();
    check();
    if (discard) root.DiscardNext();
    root.Xfer();
    check();
  };
  for (unsigned tick = 0; tick != 19; ++tick) {
    unsigned index = (tick * 3) % 7;
    const bool reset = tick == 14, enable = tick != 5;
    root.enable = bits<1>(enable, 1);
    root.pyc_7079635f727374 = bits<1>(reset, 1);
    unsigned indexMask = tick == 11 ? 6 : 7;
    root.index = bits<3>(index, indexMask);
    Byte data = tick == 8 ? Byte{0x85, 0xe7, 0x10} : Byte{19 * tick % 256};
    received = {255u ^ data.value, data.known};
    root.data = bits<8>(data.value, data.known, data.z);
    sample(false);
    if (tick == 6) {
      sample(true, true);
      index = 3;
      root.index = bits<3>(index, 7);
    }
    sample(true);
    if (reset) {
      rows.fill(initial);
      last = initial;
    } else if (enable) {
      std::rotate(rows.begin(), rows.begin() + 1, rows.end());
      for (unsigned i = 0; i < rows.size(); ++i) {
        if (((i ^ index) & indexMask) != 0) continue;
        if (indexMask == 7) {
          rows[i] = data;
        } else {
          // Either branch is possible. Equal known bits and equal Z bits survive.
          auto &old = rows[i];
          old.known &= data.known & ~(old.value ^ data.value);
          old.z &= data.z;
        }
      }
      last = received;
    }
  }
  sample(false);
}
