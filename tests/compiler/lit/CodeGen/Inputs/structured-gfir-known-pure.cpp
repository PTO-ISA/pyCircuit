// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit_system.hpp"
#include <cstdint>
#include <cstdlib>

int main() {
  using Byte = gfsim::Bits<8>;
  using Row = gfsim::wire<Byte>;
  pyc_root root("lookup");
  root.rows.element(0) = Row::known(Byte{42});
  constexpr unsigned payload = 0xa55a5aa5;
  constexpr std::uint64_t inRangePacked = (std::uint64_t{1} << 32) | payload;
  // The numeric carrier is 8 bits, the GFIR index is 2 bits.
  pyc_root::pyc_known_inputs inputs{root.rows, 4, payload};
  pyc_root::pyc_known_outputs outputs{};
  if (!pyc_root::pyc_try_evaluate_known(inputs, outputs) ||
      outputs.selected != 42 || outputs.in_range != 1 ||
      outputs.flagged_payload != inRangePacked)
    std::abort();
  root.rows.element(0) = Row::known(Byte{17});
  if (!pyc_root::pyc_try_evaluate_known(inputs, outputs) || outputs.selected != 17)
    std::abort();

  using Index = decltype(root.index);
  root.index = Index::known(gfsim::Bits<2>{0});
  root.payload = decltype(root.payload)::known(gfsim::Bits<32>{payload});
  root.Work();
  if (!root.flagged_payload.isFullyKnown() ||
      root.flagged_payload.value().value() != inRangePacked)
    std::abort();
  root.rows.element(1) = Row::fromPacked(
      gfsim::FourState<8>::fromMasks(Byte{0x24}, Byte{0xfc}, Byte{1}));
  for (unsigned index : {1u, 3u}) {
    inputs.index = index;
    if (pyc_root::pyc_try_evaluate_known(inputs, outputs) ||
        outputs.selected != 17 || outputs.in_range != 1)
      std::abort();
    root.index = Index::known(gfsim::Bits<2>{index});
    root.Work();
    auto selected = root.selected.packed();
    if (selected.value() != Byte{index == 1 ? 0x24u : 0u} ||
        selected.knownMask() != Byte{index == 1 ? 0xfcu : 0u} ||
        selected.zMask() != Byte{index == 1 ? 1u : 0u} ||
        !root.in_range.isFullyKnown() || root.in_range.value().value() != (index == 1) ||
        !root.flagged_payload.isFullyKnown() ||
        root.flagged_payload.value().value() != (index == 1 ? inRangePacked : payload))
      std::abort();
  }
}
