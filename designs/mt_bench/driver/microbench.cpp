#include "pycircuit_system.hpp"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <utility>
#include <vector>

// Direct per-leaf Work measurement: each leaf is constructed on its own, so no
// pool dispatch or sibling interference is involved. The reported number is the
// median of 15 clock-high Work calls after Reset (the clock-high Work is the one
// that performs the table read-modify-write).

template <unsigned W> auto known(std::uint64_t value) {
  return gfsim::wire<gfsim::Bits<W>>::known(gfsim::Bits<W>{value});
}
static auto bit(bool value) { return known<1>(value ? 1u : 0u); }
using Clock = std::chrono::steady_clock;

template <class T> std::pair<double, double> leaf_work_us(const char *name) {
  gfsim::WorkExecutor executor(1);
  T leaf(std::string(name), &executor);
  leaf.seed = known<32>(0x12345678u);
  leaf.pyc_7079635f636c6b = bit(1);
  leaf.pyc_7079635f727374 = bit(1);
  leaf.Build();
  leaf.Reset();
  leaf.Xfer();
  leaf.pyc_7079635f727374 = bit(0);
  std::vector<double> samples;
  for (unsigned i = 0; i < 27; ++i) {
    const auto t0 = Clock::now();
    leaf.Work();
    const auto t1 = Clock::now();
    leaf.Xfer();
    if (i >= 2) samples.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
  }
  std::sort(samples.begin(), samples.end());
  // The minimum is the least-disturbed estimate of the leaf's Work cost; the
  // median is reported for the distribution.
  return {samples[samples.size() / 2], samples.front()};
}

// One leaf per measurement; the list only repeats the leaf number.
#define PYC_LEAF(N)                                                     \
  {                                                                    \
    auto r = leaf_work_us<mt_bench::leaves::Leaf##N>("Leaf" #N);      \
    std::printf("Leaf" #N ",%.3f,%.3f\n", r.first, r.second);        \
  }

int main() {
  const char *value = std::getenv("PYC_WORKERS");
  const std::size_t workers = value ? std::strtoul(value, nullptr, 10) : 1;
  std::printf("# workers=%zu\n", workers);
  std::printf("leaf,median_us,min_us\n");
  PYC_LEAF(00) PYC_LEAF(01) PYC_LEAF(02) PYC_LEAF(03) PYC_LEAF(04) PYC_LEAF(05)
  PYC_LEAF(06) PYC_LEAF(07) PYC_LEAF(08) PYC_LEAF(09) PYC_LEAF(10) PYC_LEAF(11)
  PYC_LEAF(12) PYC_LEAF(13) PYC_LEAF(14) PYC_LEAF(15) PYC_LEAF(16) PYC_LEAF(17)
  PYC_LEAF(18) PYC_LEAF(19) PYC_LEAF(20) PYC_LEAF(21) PYC_LEAF(22) PYC_LEAF(23)
  PYC_LEAF(24) PYC_LEAF(25) PYC_LEAF(26) PYC_LEAF(27) PYC_LEAF(28) PYC_LEAF(29)
  PYC_LEAF(30) PYC_LEAF(31) PYC_LEAF(32) PYC_LEAF(33) PYC_LEAF(34) PYC_LEAF(35)
  PYC_LEAF(36) PYC_LEAF(37) PYC_LEAF(38) PYC_LEAF(39) PYC_LEAF(40) PYC_LEAF(41)
#undef PYC_LEAF
  return 0;
}
