#include "pycircuit_system.hpp"
#include <cassert>

using gfsim::Bits;

template <unsigned W> auto pin(unsigned n) {
  return gfsim::wire<Bits<W>>::known(Bits<W>{n});
}

struct Pair {
  unsigned a, b;
};

void check(const rows::Entry &entry, Pair expected) {
  assert(entry.a.value() == expected.a && entry.b.value() == expected.b);
}

int main() {
  pyc_dut dut;
  auto &sys = dut.system();
  sys.Build();
  sys.Reset();
  pyc_dut::Inputs in{};

  auto cycle = [&](unsigned at, unsigned a, unsigned b, bool accept,
                   Pair row0, Pair row1, Pair copy0, Pair copy1) {
    in.at = pin<1>(at);
    in.a = pin<8>(a);
    in.b = pin<8>(b);
    in.accept = pin<1>(accept);
    const auto old = at == 0 ? row0 : row1;
    dut.drive(in);
    assert(sys.Step() == gfsim::SimStepResult::Running);
    const auto out = dut.sample();
    assert(out.committed.isFullyKnown() && out.mirror.isFullyKnown());
    const auto committed = out.committed.value();
    const auto copy = out.mirror.value();
    check(committed[0], row0);
    check(committed[1], row1);
    check(copy[0], copy0);
    check(copy[1], copy1);

    // Neither Rule can observe the other's proposal even when both fire.
    assert(out.left.isFullyKnown() == accept);
    if (accept)
      check(out.left.value(), {a + 1, old.b});
    assert(out.right.isFullyKnown());
    check(out.right.value(), {old.a, b});
  };

  cycle(0, 10, 20, true, {}, {}, {}, {});
  // The first write of a=10 survives in the snapshot. The later single-row
  // edit changes only copy[1]. This rejected left must not change either.
  cycle(1, 50, 60, false, {11, 20}, {}, {10, 0}, {11, 0});
  cycle(0, 100, 80, true, {11, 20}, {0, 60}, {10, 0}, {11, 0});
  cycle(1, 21, 22, true, {101, 80}, {0, 60}, {100, 20}, {101, 20});
  cycle(0, 0, 0, false, {101, 80}, {22, 22}, {22, 60}, {21, 60});
  sys.Reset();
  cycle(1, 1, 2, true, {}, {}, {}, {});
}
