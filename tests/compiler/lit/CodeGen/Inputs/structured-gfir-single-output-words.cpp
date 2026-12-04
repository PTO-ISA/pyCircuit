// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit_system.hpp"

#include <cstdint>
#include <stdexcept>

struct Word {
  std::uint32_t value, known = UINT32_MAX, z = 0;

  template <unsigned Width> auto wire() const {
    using B = gfsim::Bits<Width>;
    return gfsim::wire<B>::fromPacked(gfsim::FourState<Width>::fromMasks(
        B{value}, B{known}, B{z}));
  }

  void check(const gfsim::FourState<95> &image, unsigned low, unsigned width) const {
    for (unsigned i = 0; i < width; ++i) {
      const auto bit = std::uint32_t{1} << i;
      const bool knownBit = (known & bit) != 0;
      if (image.knownMask().bit(low + i) != knownBit ||
          image.zMask().bit(low + i) != ((z & bit) != 0) ||
          (knownBit && image.value().bit(low + i) != ((value & bit) != 0)))
        throw std::runtime_error("wide result differs at a packed field");
    }
  }
};

int main() {
  pyc_root root("words");
  root.Build();
  root.Reset();
  root.Xfer();
  auto check = [&](Word a, Word middle, std::uint32_t bottom) {
    root.a = a.wire<32>();
    root.mid = middle.wire<31>();
    root.bottom = Word{bottom}.wire<32>();
    root.Work();
    const auto &image = root.combined.packed();
    Word{bottom}.check(image, 0, 32);
    middle.check(image, 32, 31);
    if (a.known == UINT32_MAX) {
      constexpr std::uint32_t key = 0x81e75439;
      const std::uint32_t mixed = (((a.value ^ key) + bottom) ^ bottom) + key;
      const auto expected = ~((((mixed ^ key) ^ bottom) & 0x00ffffff) ^ bottom);
      Word{expected}.check(image, 63, 32);
    } else {
      // The arithmetic sees all-unknown a. The mask still forces the high
      // byte to zero before the final XOR and inversion.
      Word{~bottom, 0xff000000}.check(image, 63, 32);
    }
    root.Xfer();
  };
  check({0x73621ca1}, {0x4a3c2b01}, 0xfedcba98);
  check({0x9473bf10}, {0x61234567, 0x5ffffff5, 0x20000002}, 0x00010103);
  check({0, 0, UINT32_MAX}, {0x1b333665}, 0x5a781fe3);
}
