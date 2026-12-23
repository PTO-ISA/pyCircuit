// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit_system.hpp"
#include <gfsim/SystemRunner.h>
#include <array>
#include <cassert>

int main() {
  pyc_dut dut;
  auto &system = dut.system();
  system.Build();
  system.Reset();
  constexpr std::array paths{"root/saved_0", "root/saved_1", "root/First",
                             "root/Second", "root/First__1", "root/Second__1"};
  const auto metadata = dut.metadata();
  assert(metadata.size() == paths.size());
  for (unsigned i = 0; i < paths.size(); ++i) {
    assert(metadata[i].instance == paths[i]);
    assert(metadata[i].kind == "log" && metadata[i].hasValue);
    assert(metadata[i].stableOrdinal == i);
  }

  // Give each site a distinct payload. Second produces before First, while
  // the runtime publishes committed events in the original instance order.
  for (unsigned tick = 0; tick < 2; ++tick) {
    unsigned a = 3 + tick, b = 41 + tick;
    pyc_dut::Inputs pins{};
    using Requests = decltype(pins.requests);
    Requests::value_type rows{};
    rows[0] = gfsim::Bits<8>{a};
    rows[1] = gfsim::Bits<8>{b};
    pins.requests = Requests::known(rows);
    dut.drive(pins);
    assert(system.Step() == gfsim::SimStepResult::Running);
    const std::array expected{a, b, a + 30, a + 10, b + 30, b + 10};
    const auto events = dut.observations().Events();
    assert(events.size() == expected.size());
    for (unsigned i = 0; i < events.size(); ++i) {
      assert(events[i].epoch == tick + 1);
      assert(events[i].descriptor.stableOrdinal == i);
      assert(events[i].value == gfsim::SlotValue::Unsigned(expected[i]));
    }
  }
}
