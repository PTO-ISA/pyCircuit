#include "pycircuit_system.hpp"

#include <cstdint>
#include <stdexcept>
#include <string>

template <unsigned Width> auto known(unsigned value) {
  using Bits = gfsim::Bits<Width>;
  return gfsim::wire<Bits>::known(Bits{value});
}

template <class Wire>
void expect(const char *port, const Wire &wire, unsigned low, unsigned width,
            std::uint64_t value, std::uint64_t knownMask = ~std::uint64_t{0},
            std::uint64_t zMask = 0) {
  const auto &planes = wire.packed();
  for (unsigned i = 0; i < width; ++i) {
    const auto mask = std::uint64_t{1} << i;
    if (planes.value().bit(low + i) != bool(value & mask) ||
        planes.knownMask().bit(low + i) != bool(knownMask & mask) ||
        planes.zMask().bit(low + i) != bool(zMask & mask))
      throw std::runtime_error(std::string(port) + " differs at bit " +
                               std::to_string(low + i));
  }
}

template <class Root> void checkPublication(gfsim::WorkExecutor &executor) {
  using Byte = gfsim::Bits<8>;
  struct Record {
    unsigned upper, boundary, row0, row1;
    unsigned known = 0xff, z = 0;
    unsigned row0Known = 0xff, row1Known = 0xff;
  };
  const Record initial{0xc3, 0x4b, 0x52, 0x52};
  Record old = initial;

  Root root("record-publication", &executor);
  unsigned preview = 0;
  const auto drive = [&](unsigned a, unsigned b, unsigned row, const auto &chunk) {
    // Drive Gray encodings of the independently chosen binary expectations.
    root.ga = known<8>(a ^ (a >> 1));
    root.gb = known<8>(b ^ (b >> 1));
    root.addr = known<1>(row);
    root.chunk = chunk;
    preview = (a << 8) | b;
  };
  const auto published = [&] {
    if constexpr (requires { root.old; }) {
      expect("old", root.old, 76, 64, 0x6d4a93b80f1752c6ULL);
      expect("old", root.old, 68, 8, old.upper);
      expect("old", root.old, 60, 8, old.boundary, old.known, old.z);
      expect("old", root.old, 52, 8, old.row0, old.row0Known);
      expect("old", root.old, 44, 8, old.row1, old.row1Known);
      expect("old", root.old, 0, 44, 0xa5b67c89d1eULL);
    } else {
      expect("rows[0]", root.rows.element(0), 0, 8, old.row0, old.row0Known);
      expect("rows[1]", root.rows.element(1), 0, 8, old.row1, old.row1Known);
    }
    expect("preview", root.preview, 0, 16, preview);
    if constexpr (requires { root.second; })
      expect("second", root.second, 0, 16,
             ((preview & 0xff) << 8) | (preview >> 8));
    expect("boundary", root.boundary, 0, 8, old.boundary, old.known, old.z);
  };
  const auto step = [&](bool high) {
    root.pyc_7079635f636c6b = known<1>(high);
    root.Work();
    published();
    root.Xfer();
    published(); // Only another Work publishes the newly committed state.
  };

  root.Build();
  root.pyc_7079635f727374 = known<1>(0);
  root.Reset();
  root.Xfer();
  drive(0x35, 0x96, 0, known<8>(0xb6));
  step(false);
  step(true);
  old = {0xca, 0xb6, 0x69, 0x52};
  step(false);

  // Public output buffers are writable. A held-clock Work republishes them.
  if constexpr (requires { root.old; })
    root.old = decltype(root.old)::unknown();
  else
    root.rows = decltype(root.rows)::unknown();
  root.preview = decltype(root.preview)::unknown();
  root.boundary = decltype(root.boundary)::unknown();
  step(false);

  root.pyc_7079635f727374 = known<1>(1);
  step(true); // Sampled reset supersedes the preceding known row and scalar writes.
  old = initial;
  root.pyc_7079635f727374 = known<1>(0);
  step(false);

  drive(0xee, 0x22, 0, known<8>(0x89));
  root.pyc_7079635f636c6b = known<1>(1);
  root.Work();
  published();
  root.DiscardNext();
  root.Xfer();
  published();
  drive(0x17, 0x68, 1, known<8>(0x2d));
  step(true); // Same rising edge, different row and scalar edits.
  old = {0xe8, 0x2d, 0x52, 0x97};
  step(false);

  // Bit 63 is X and bit 64 is Z. Both carry one in the raw value plane.
  auto mixed = gfsim::FourState<8>::fromMasks(Byte{0xbd}, Byte{0xe7}, Byte{0x10});
  drive(0x72, 0xe1, 0, decltype(root.chunk)::fromPacked(mixed));
  root.addr = decltype(root.addr)::unknown();
  step(true);
  // Either row may take 0x1e. Only bits equal to the old row remain known.
  old = {0x8d, 0xbd, 0x1e, 0x1e, 0xe7, 0x10, 0xb3, 0x76};
  step(false);

  // Change only the backing value under X/Z, preserving the visible symbols.
  auto changed = gfsim::FourState<8>::fromMasks(Byte{0xa5}, Byte{0xe7}, Byte{0x10});
  if constexpr (requires { root.old; })
    root.old.assignSlice(60, changed);
  else
    root.boundary = decltype(root.boundary)::fromPacked(changed);
  step(false);

  drive(0xb3, 0x25, 1, known<8>(0x5a));
  step(true);
  old = {0x4c, 0x5a, 0x1e, 0xda, 0xff, 0, 0xb3, 0xff};
  step(false);

  root.addr = known<1>(0);
  step(true);
  old = {0x4c, 0x5a, 0xda, 0xda};
  step(false);

  // The next known write must keep the other row produced by the cold path.
  drive(0x85, 0x70, 0, known<8>(0x7e));
  step(true);
  old = {0x7a, 0x7e, 0x8f, 0xda};
  step(false);
}

int main(int argc, char **argv) {
  gfsim::WorkExecutor executor(argc > 1 ? std::stoul(argv[1]) : 1);
  checkPublication<pyc_root>(executor);
}
