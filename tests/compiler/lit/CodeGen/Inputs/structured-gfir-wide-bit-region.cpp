#include "pycircuit_system.hpp"

#include <cstdint>
#include <fstream>
#include <iostream>
#include <string>

template <unsigned W>
gfsim::wire<gfsim::Bits<W>> decode(const std::string &pattern) {
  using B = gfsim::Bits<W>;
  B value{0}, known{0}, z{0};
  for (unsigned bit = 0; bit < W; ++bit) {
    char symbol = pattern[W - 1 - bit];
    unsigned word = bit / 64;
    auto mask = std::uint64_t{1} << (bit % 64);
    if (symbol == '0' || symbol == '1')
      known.setWord(word, known.word(word) | mask);
    if (symbol == '1')
      value.setWord(word, value.word(word) | mask);
    if (symbol == 'z')
      z.setWord(word, z.word(word) | mask);
  }
  return gfsim::wire<B>::fromPacked(gfsim::FourState<W>::fromMasks(value, known, z));
}

template <unsigned W>
bool matches(const gfsim::wire<gfsim::Bits<W>> &observed, const std::string &pattern) {
  const auto &actual = observed.packed();
  const auto expected = decode<W>(pattern).packed();
  return actual.knownMask() == expected.knownMask() &&
         actual.zMask() == expected.zMask() &&
         (actual.value() & actual.knownMask()) == expected.value();
}

int main(int argc, char **argv) {
  if (argc != 2)
    return 1;
  std::ifstream rows(argv[1]);
  pyc_root root("wide_region");
  root.pyc_7079635f636c6b = decode<1>("0");
  root.pyc_7079635f727374 = decode<1>("0");
  root.Reset();
  root.Xfer();

  std::string clock, reset, lhs, rhs, base, pick, store, permit;
  std::string previous, preview, window, less;
  unsigned accepted, count = 0;
  while (rows >> clock >> reset >> lhs >> rhs >> base >> pick >> store >> permit >>
         previous >> preview >> window >> less >> accepted) {
    root.pyc_7079635f636c6b = decode<1>(clock);
    root.pyc_7079635f727374 = decode<1>(reset);
    root.lhs = decode<73>(lhs);
    root.rhs = decode<73>(rhs);
    root.base = decode<129>(base);
    root.pick = decode<1>(pick);
    root.store = decode<1>(store);
    root.permit = decode<1>(permit);
    root.Work();
    if (!matches(root.previous, previous) || !matches(root.preview, preview) ||
        !matches(root.window, window) || !matches(root.less, less)) {
      std::cerr << "output mismatch at row " << count << '\n';
      return 1;
    }
    gfsim::SimFailureInfo failure;
    if (root.pyc_validate_checks(failure) != bool(accepted) ||
        (!accepted && failure.phase != gfsim::SimFailurePhase::Check)) {
      std::cerr << "check mismatch at row " << count << '\n';
      return 1;
    }
    if (!accepted)
      root.DiscardNext();
    root.Xfer();
    ++count;
  }
  return rows.eof() && count != 0 ? 0 : 1;
}
