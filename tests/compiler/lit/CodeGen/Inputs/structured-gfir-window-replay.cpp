// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit_system.hpp"

#include <array>
#include <iostream>
#include <stdexcept>

using gfsim::Bits;
using gfsim::SimFailurePhase;
using gfsim::SimStepResult;
using Input = pyc_dut::Inputs;
using Output = pyc_dut::Outputs;
using Byte = gfsim::wire<Bits<8>>;
using pyc_behavior::level;

static void require(bool value, const char *message) {
  if (!value)
    throw std::runtime_error(message);
}

template <class T> static bool equal(const T &left, const T &right) {
  const auto &a = left.packed();
  const auto &b = right.packed();
  return a.value() == b.value() && a.knownMask() == b.knownMask() &&
         a.zMask() == b.zMask();
}

static bool equal(const Output &a, const Output &b) {
  return equal(a.ready, b.ready) && equal(a.valid, b.valid) &&
         equal(a.WindowInputs, b.WindowInputs) && equal(a.decoded, b.decoded) &&
         equal(a.monitorReady, b.monitorReady) && equal(a.monitorValid, b.monitorValid) &&
         equal(a.monitorHead, b.monitorHead) && equal(a.hostRows, b.hostRows);
}

static constexpr unsigned cycles = 12;
using Schedule = std::array<Input, cycles>;
using Samples = std::array<Output, 2 * cycles>;

static gfsim::SimWindowResult replay(pyc_dut &strict, pyc_dut &batched, const Schedule &rows,
                   unsigned expected, SimStepResult end, unsigned maxWindow = 8) {
  strict.system().Reset();
  batched.system().Reset();

  Output sentinel{};
  sentinel.WindowInputs = Byte::known(Bits<8>{211});
  Samples actual;
  actual.fill(sentinel);
  const auto result = batched.runClockWindow(rows, actual, maxWindow);
  require(result.status == end && result.completedSamples == expected,
          "unexpected replay boundary");
  require(result.previewedCycles <= expected / 2,
          "speculative or partial cycle reported as committed");
  if (end == SimStepResult::Running)
    require(result.previewedCycles == expected / 2,
            "valid cycles did not use closed replay previews");

  std::size_t completed = 0;
  for (unsigned i = 0; i < actual.size(); ++i) {
    auto pins = rows[i / 2];
    pins.pyc_7079635f636c6b = level(i % 2);
    strict.drive(pins);
    const auto status = strict.system().Step();
    if (status != SimStepResult::Running) {
      require(status == end, "different Step status");
      break;
    }
    require(equal(actual[i], strict.sample()), "different four-state sample");
    ++completed;
  }
  require(completed == expected && strict.system().cycle() == expected &&
              batched.system().cycle() == expected, "different commit prefix");
  for (unsigned i = expected; i < actual.size(); ++i)
    require(equal(actual[i], sentinel), "failed replay published its suffix");

  if (end == SimStepResult::Failed) {
    require(strict.system().failureInfo().phase == SimFailurePhase::Evaluate &&
                batched.system().failureInfo().phase == SimFailurePhase::Evaluate,
            "wrong failure phase");
  } else {
    require(equal(actual[2].monitorValid, level(true)) &&
                equal(actual[2].monitorHead, rows[0].fifoWindowLimit),
            "one-cycle monitor output was delayed by a longer actor window");
    require(equal(actual[6].valid, level(true)) &&
                equal(actual[6].WindowInputs, rows[0].fifoWindowLimit),
            "wrong first mature token");
    auto next = rows[0];
    next.fifoWindowLimit = Byte::known(Bits<8>{123});
    for (bool high : {false, true}) {
      next.pyc_7079635f636c6b = level(high);
      for (auto *dut : {&strict, &batched}) {
        dut->drive(next);
        require(dut->system().Step() == SimStepResult::Running,
                "ordinary evaluation did not resume after replay");
      }
      require(equal(strict.sample(), batched.sample()),
              "ordinary evaluation reused a replay sample");
    }
  }
  return result;
}

int main() {
  try {
    Schedule rows{};
    for (unsigned i = 0; i < rows.size(); ++i) {
      rows[i].pyc_7079635f636c6b = level(false);
      rows[i].pyc_7079635f727374 = level(false);
      rows[i].offer = level(i % 5 != 4);
      rows[i].fifoWindowLimit = Byte::known(Bits<8>{i * 17 + 3});
      rows[i].take = level(i % 4 != 0);
      rows[i].monitorTake = level(i % 3 == 0);
    }

    pyc_dut strict(1), batched(2);
    strict.system().Build();
    batched.system().Build();
    rows[0].fifoWindowLimit = Byte::fromPacked(
        gfsim::FourState<8>::fromMasks(Bits<8>{1}, Bits<8>{0xf1}, Bits<8>{6}));
    replay(strict, batched, rows, 2 * cycles, SimStepResult::Running);
    replay(strict, batched, rows, 2 * cycles, SimStepResult::Running, 1);
    auto faulty = rows;
    // The token matures after the third rising edge. Uncertain consumption
    // is irrelevant while empty and fails on the first active rising edge.
    for (unsigned i = 0; i < 4; ++i)
      faulty[i].take = decltype(faulty[i].take)::unknown();
    replay(strict, batched, faulty, 7, SimStepResult::Failed);
    faulty = rows;
    // Production-side controls are checked by the real high sample, after
    // the preceding previewed cycle and this cycle's low sample are committed.
    faulty[1].offer = decltype(faulty[1].offer)::fromPacked(
        gfsim::FourState<1>::highImpedance());
    const auto sendFault = replay(strict, batched, faulty, 3, SimStepResult::Failed);
    require(sendFault.previewedCycles == 1, "producer fault bypassed window acceptance");
    faulty = rows;
    faulty[1].monitorTake = decltype(faulty[1].monitorTake)::unknown();
    const auto monitorFault = replay(strict, batched, faulty, 3, SimStepResult::Failed);
    require(monitorFault.previewedCycles == 1, "monitor fault escaped its own active sample");
    replay(strict, batched, rows, 2 * cycles, SimStepResult::Running);
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
