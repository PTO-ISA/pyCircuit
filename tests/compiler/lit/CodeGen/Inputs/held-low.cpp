// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit_system.hpp"

#include <array>
#include <cstdlib>
#include <stdexcept>
#include <utility>

void require(bool ok) {
  if (!ok)
    std::abort();
}

template <unsigned W> auto known(unsigned value) {
  return gfsim::wire<gfsim::Bits<W>>::known(gfsim::Bits<W>{value});
}

int main() {
  using Status = gfsim::SimStepResult;
  pyc_dut dut;
  auto &system = dut.system();
  system.Build();
  system.Reset();
  pyc_dut::Inputs in{};
  auto &clock = in.pyc_7079635f636c6b;
  auto &reset = in.pyc_7079635f727374;
  clock = reset = known<1>(0);
  in.raddr = known<8>(0);
  in.waddr = known<8>(0xa6);
  in.data = known<8>(0xa5);
  in.cfg = known<8>(0x0f);
  auto read = [&](int expected, unsigned version) {
    const auto hits = dut.heldLowStats().hits;
    const auto epoch = system.cycle();
    dut.drive(in);
    require(system.Step() == Status::Running && system.cycle() == epoch + 1);
    const auto [row, count] = dut.sample();
    require(count.isFullyKnown() && count.value().word(0) == version);
    if (expected < 0)
      require(!row.packed().knownMask().word(0) && !row.packed().zMask().word(0));
    else
      require(row.isFullyKnown() && row.value().word(0) == unsigned(expected));
    return dut.heldLowStats().hits > hits;
  };

  // The rising edge writes 0xa5 ^ 0x0f to row 0xa6 and advances the version.
  require(!read(0x0f, 0));
  clock = known<1>(1);
  require(!read(0x0f, 0));
  clock = known<1>(0);
  require(!read(0x0f, 1));
  in.raddr = known<8>(0xa6);
  require(read(0xa5, 1));

#ifndef PYC_GFSIM_TWO_STATE
  in.raddr = decltype(in.raddr)::unknown();
  require(read(-1, 1));
  in.raddr = decltype(in.raddr)::fromPacked(gfsim::FourState<8>::highImpedance());
  require(read(-1, 1));
  in.raddr = known<8>(0xa6);
  // X and Z on the write port differ even with identical value planes.
  in.data = decltype(in.data)::unknown();
  require(!read(0xa5, 1));
  require(read(0xa5, 1));
  in.data = decltype(in.data)::fromPacked(gfsim::FourState<8>::highImpedance());
  require(!read(0xa5, 1));
  // Check the raw reset before if_one maps unknowns to inactive.
  reset = decltype(in.pyc_7079635f727374)::unknown();
  require(!read(0xa5, 1));
  reset = known<1>(0);
  in.data = known<8>(0xa5);
  require(!read(0xa5, 1));
#endif

  // Repeating drive before Step must not hide a changed stable input.
  in.cfg = known<8>(0x55);
  dut.drive(in);
  require(!read(0xff, 1));
  // Keep changing the stable key, then hold it fixed and scan all rows.
  const auto backoffs = dut.heldLowStats().backoffs;
  for (unsigned i = 0; i < 64; ++i) {
    const unsigned cfg = i & 1 ? 0x55 : 0x33;
    in.cfg = known<8>(cfg);
    require(!read(0xaa ^ cfg, 1));
  }
  require(dut.heldLowStats().backoffs > backoffs);
  const auto hits = dut.heldLowStats().hits;
  for (unsigned i = 0; i < 256; ++i) {
    in.raddr = known<8>(i);
    read(i == 0xa6 ? 0xff : 0x55, 1);
  }
  require(dut.heldLowStats().hits > hits);

  // Synchronous reset takes effect after the high sample.
  in.raddr = known<8>(0xa6);
  reset = clock = known<1>(1);
  require(!read(0xff, 1));
  reset = clock = known<1>(0);
  require(!read(0x55, 0));
  require(read(0x55, 0));

  // A stale observation fails after a real hit, before publication.
  const auto epoch = system.cycle();
  const auto before = dut.heldLowStats().hits;
  const std::array<gfsim::ObservationDescriptor, 1> desc{{{.groupSize = 1}}};
  gfsim::ObservationSlots slots;
  require(slots.Configure(desc, 1));
  dut.observations() = std::move(slots);
  require(dut.observations().Stage(0, gfsim::SlotValue::Bool(true), true, true,
                                   epoch - 1));
  dut.drive(in);
  require(system.Step() == Status::Failed && dut.heldLowStats().hits > before);
  require(system.failureInfo().phase == gfsim::SimFailurePhase::Check);
  require(system.cycle() == epoch && dut.observations().Events().empty());
  try {
    (void)dut.sample();
    std::abort();
  } catch (const std::logic_error &) {
  }
  system.Reset();
  require(!read(0x55, 0));
  require(read(0x55, 0));

  // Registering a sibling disables reuse but leaves the system runnable.
  gfsim::SimModule sibling("sibling");
  pyc_dut shared;
  require(shared.system().AddModule(sibling));
  shared.system().Build();
  shared.system().Reset();
  shared.drive(in);
  for (unsigned i = 0; i < 2; ++i) {
    require(shared.system().Step() == Status::Running);
    const auto [row, count] = shared.sample();
    require(row.isFullyKnown() && row.value().word(0) == 0x55);
    require(count.isFullyKnown() && count.value().word(0) == 0);
  }
  require(shared.heldLowStats().hits == 0);
}
