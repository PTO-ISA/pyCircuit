// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit_system.hpp"

#include <cstdlib>
#include <string_view>

template <unsigned W> auto word(std::string_view digits) {
  using Bits = gfsim::Bits<W>;
  unsigned value = 0, known = 0, z = 0;
  for (char bit : digits) {
    value = 2 * value + unsigned(bit == '1');
    known = 2 * known + unsigned(bit == '0' || bit == '1');
    z = 2 * z + unsigned(bit == 'z');
  }
  return gfsim::wire<Bits>::fromPacked(
      gfsim::FourState<W>::fromMasks(Bits{value}, Bits{known}, Bits{z}));
}

auto level(bool value) { return word<1>(value ? "1" : "0"); }

void expect(const auto &actual, const auto &expected) {
  if (!actual.packed().parityEquivalent(expected.packed()))
    std::abort();
}

int main() {
  pyc_root root("transfer");
  root.Reset();
  root.Xfer();

  auto drive = [&](bool clock, bool reset, char offer, char useHead, bool take,
                   std::string_view data) {
    root.pyc_7079635f636c6b = level(clock);
    root.pyc_7079635f727374 = level(reset);
    root.offer = word<1>({&offer, 1});
    root.use_head = word<1>({&useHead, 1});
    root.take = level(take);
    root.incoming = word<4>(data);
  };
  bool committedClock = false;
  std::string_view saved = "0000";
  auto step = [&](bool clock, char offer, char useHead, bool take,
                  std::string_view data, std::string_view chosen,
                  std::string_view head = {}, bool reset = false) {
    drive(clock, reset, offer, useHead, take, data);
    root.Work();
    expect(root.chosen, word<4>(chosen));
    expect(root.ready, level(head.empty()));
    expect(root.valid, level(!head.empty()));
    expect(root.head, word<4>(head.empty() ? "0000" : head));
    expect(root.saved, word<4>(saved));
    expect(root.head_bit, word<1>(head.empty() ? "0" : head.substr(2, 1)));
    expect(root.incoming_bit, word<1>(data.substr(2, 1)));
    root.Xfer();
    if (clock && !committedClock)
      saved = reset ? "0000" : data;
    committedClock = clock;
  };

  // A clocked child's combinational result changes on both low samples.
  // Only the later rising edge may store its input or transfer the payload.
  step(false, '1', '0', false, "0101", "0101");
  step(false, 'x', '0', false, "0011", "0011");

  // A low Work replaces an uncommitted high proposal. Its Xfer leaves
  // the FIFO empty and the child's committed input unchanged.
  drive(true, false, '1', '0', false, "1001");
  root.Work();
  step(false, '1', '0', false, "0110", "0110");
  step(true, '1', '0', false, "10zx", "10zx");
  // Committed head is visible after Xfer, even during held high.
  step(true, '1', '1', false, "0000", "10zx", "10zx");
  // An unknown selector merges the two branches, preserving their common Z.
  step(false, '1', 'x', true, "11zx", "1xzx", "10zx");
  // Both externally driven outputs change while the FIFO-only bit stays Z.
  step(false, '1', '0', true, "0010", "0010", "10zx");
  step(true, '1', 'z', true, "11zx", "1xzx", "10zx");
  // Local occupancy blocks enqueue while full even if this edge pops.
  step(false, '0', '0', false, "1010", "1010");

  drive(true, false, 'x', '0', false, "1111");
  bool failed = false;
  try {
    root.Work();
  } catch (const gfsim::FourStateViolation &) {
    failed = true;
  }
  if (!failed)
    std::abort();
  root.DiscardNext();
  root.Xfer();
  // The retry must read the new inputs and can still take the same edge.
  step(true, '1', '0', false, "zx11", "zx11");
  step(false, '1', 'x', false, "zx11", "zx11", "zx11", true);
  step(true, '1', '1', true, "1010", "zx11", "zx11", true);
  step(true, '1', '0', false, "1111", "1111");
}
