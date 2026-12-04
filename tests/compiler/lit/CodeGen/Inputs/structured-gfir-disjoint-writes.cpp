// SPDX-License-Identifier: BSD-3-Clause
#include "gfsim/SimSystem.h"
#include "pycircuit_system.hpp"

#include <stdexcept>

template <unsigned Width> auto bits(unsigned value, unsigned known, unsigned z = 0) {
  using B = gfsim::Bits<Width>;
  return gfsim::wire<B>::fromPacked(gfsim::FourState<Width>::fromMasks(B{value}, B{known}, B{z}));
}

struct Byte {
  unsigned value, known = 0xff;

  void check(const auto &actual) const {
    auto planes = actual.packed();
    if (planes.knownMask().value() != known || planes.zMask().value() != 0 ||
        (planes.value().value() & known) != (value & known))
      throw std::runtime_error("candidate edit changed a committed byte");
  }
};

int main() {
  pyc_root root("disjoint-writes");
  root.Build();
  root.Reset();
  root.Xfer();
  root.pyc_7079635f727374 = bits<1>(0, 1);
  struct Expected {
    Byte tag, row0, row1, checksum;
  } saved{{0x51}, {0x51}, {0x51}, {0x51}};

  auto sample = [&](bool high, const auto &raw, unsigned data, bool discard = false) {
    root.pyc_7079635f636c6b = bits<1>(high, 1);
    root.raw = raw;
    root.data = bits<8>(data, 0xff);
    root.Work();
    saved.tag.check(root.tag);
    saved.row0.check(root.rows.element(0));
    saved.row1.check(root.rows.element(1));
    Byte{0x51}.check(root.rows.element(2));
    saved.checksum.check(root.checksum);
    gfsim::SimFailureInfo failure;
    if (!root.pyc_validate_checks(failure))
      throw std::runtime_error("unexpected check failure");
    if (discard)
      root.DiscardNext();
    root.Xfer();
  };
  auto cycle = [&](const auto &raw, unsigned data) {
    sample(false, raw, data);
    sample(true, raw, data);
  };

  // The three-bit raw value is out of range, but its masked write index is 1.
  cycle(bits<3>(7, 7), 0x57);
  if (!root.in_range.isFullyKnown() || root.in_range.value().toBool())
    throw std::runtime_error("out-of-range raw lookup");
  saved = {{0x57}, {0x51}, {0x57}, {0x6f}};
  cycle(bits<3>(0, 3, 4), 0x52);
  saved = {{0x52}, {0x52}, {0x57}, {0x6a}};

  // X and Z in the dynamic write index merge only the two compatible rows.
  cycle(bits<3>(4, 6), 0x55);
  saved = {{0x55}, {0x55, 0xf8}, {0x55, 0xfd}, {0x6d}};
  cycle(bits<3>(4, 6, 1), 0x51);
  saved = {{0x51}, {0x51, 0xf8}, {0x51, 0xf9}, {0x69}};

  const auto row0 = bits<3>(0, 7);
  sample(false, row0, 0xe0);
  sample(true, row0, 0xe0, true);
  sample(true, row0, 0xf0); // The same edge accepts a replacement proposal.
  saved = {{0xf0}, {0xf0}, {0x51, 0xf9}, {0xc8}};
  sample(false, row0, 0);
}
