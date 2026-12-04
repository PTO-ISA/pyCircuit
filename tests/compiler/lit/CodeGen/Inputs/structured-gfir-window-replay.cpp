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
static constexpr unsigned samplesPerCycle = gfsim::singleEdgeSamples ? 1 : 2;
static constexpr unsigned sampleCount = cycles * samplesPerCycle;
using Schedule = std::array<Input, cycles>;
using Samples = std::array<Output, sampleCount>;

static gfsim::SimWindowResult replay(pyc_dut &ordinary, pyc_dut &batched,
                                    const Schedule &rows, unsigned expected,
                                    SimStepResult end, unsigned maxWindow = 8) {
  ordinary.system().Reset();
  batched.system().Reset();

  Output sentinel{};
  sentinel.WindowInputs = Byte::known(Bits<8>{211});
  Samples actual;
  actual.fill(sentinel);
  const auto result = batched.runClockWindow(rows, actual, maxWindow);
  require(result.status == end && result.completedSamples == expected,
          "unexpected replay boundary");
  require(result.previewedCycles <= expected / samplesPerCycle,
          "speculative or partial cycle reported as committed");
  if (end == SimStepResult::Running)
    require(result.previewedCycles == expected / samplesPerCycle,
            "valid cycles did not use closed replay previews");

  std::size_t completed = 0;
  for (unsigned i = 0; i < actual.size(); ++i) {
    auto pins = rows[i / samplesPerCycle];
    pins.pyc_7079635f636c6b = level(gfsim::singleEdgeSamples || i % samplesPerCycle != 0);
    ordinary.drive(pins);
    const auto status = ordinary.system().Step();
    if (status != SimStepResult::Running) {
      require(status == end, "different Step status");
      break;
    }
    require(equal(actual[i], ordinary.sample()), "different replay sample");
    ++completed;
  }
  require(completed == expected && ordinary.system().cycle() == expected &&
              batched.system().cycle() == expected, "different commit prefix");
  for (unsigned i = expected; i < actual.size(); ++i)
    require(equal(actual[i], sentinel), "failed replay published its suffix");

  if (end == SimStepResult::Failed) {
    const auto ordinaryFailure = ordinary.system().failureInfo();
    const auto batchedFailure = batched.system().failureInfo();
    require(ordinaryFailure.phase == SimFailurePhase::Evaluate &&
                batchedFailure.phase == ordinaryFailure.phase &&
                batchedFailure.code == ordinaryFailure.code &&
                batchedFailure.instance == ordinaryFailure.instance,
            "different first failure");
  } else {
    const auto &monitor = actual[samplesPerCycle];
    require(equal(monitor.monitorValid, level(true)) &&
                equal(monitor.monitorHead, rows[0].fifoWindowLimit),
            "one-cycle monitor output was delayed by a longer actor window");
    const auto &mature = actual[3 * samplesPerCycle];
    require(equal(mature.valid, level(true)) &&
                equal(mature.WindowInputs, rows[0].fifoWindowLimit),
            "wrong first mature token");
    auto next = rows[0];
    next.fifoWindowLimit = Byte::known(Bits<8>{123});
    for (unsigned phase = 0; phase < samplesPerCycle; ++phase) {
      next.pyc_7079635f636c6b = level(gfsim::singleEdgeSamples || phase != 0);
      for (auto *dut : {&ordinary, &batched}) {
        dut->drive(next);
        require(dut->system().Step() == SimStepResult::Running,
                "ordinary evaluation did not resume after replay");
      }
      require(equal(ordinary.sample(), batched.sample()),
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

    pyc_dut ordinary(1), batched(2);
    ordinary.system().Build();
    batched.system().Build();
    replay(ordinary, batched, rows, sampleCount, SimStepResult::Running);
#if defined(PYC_GFSIM_TWO_STATE)
    rows[0].fifoWindowLimit = Byte::fromPacked(
        gfsim::FourState<8>::fromMasks(Bits<8>{0x57}, Bits<8>{0xf0}, Bits<8>{6}));
    rows[1].offer = decltype(rows[1].offer)::fromPacked(
        gfsim::FourState<1>::highImpedance(Bits<1>{1}));
    require(equal(rows[0].fifoWindowLimit, Byte::known(Bits<8>{0x50})) &&
                equal(rows[1].offer, level(false)),
            "two-state replay did not clear hidden bits under X/Z");
    replay(ordinary, batched, rows, sampleCount, SimStepResult::Running, 1);
#else
    rows[0].fifoWindowLimit = Byte::fromPacked(
        gfsim::FourState<8>::fromMasks(Bits<8>{1}, Bits<8>{0xf1}, Bits<8>{6}));
    replay(ordinary, batched, rows, sampleCount, SimStepResult::Running, 1);
    auto faulty = rows;
    // The token matures after the third rising edge. Uncertain consumption
    // is irrelevant while empty and fails on the first active rising edge.
    for (unsigned i = 0; i < 4; ++i)
      faulty[i].take = decltype(faulty[i].take)::unknown();
    replay(ordinary, batched, faulty, 4 * samplesPerCycle - 1,
           SimStepResult::Failed);
    faulty = rows;
    // The preceding cycle commits. The failing cycle commits its low sample
    // only in the two-phase profile.
    faulty[1].offer = decltype(faulty[1].offer)::fromPacked(
        gfsim::FourState<1>::highImpedance());
    const auto sendFault = replay(ordinary, batched, faulty,
                                  2 * samplesPerCycle - 1, SimStepResult::Failed);
    require(sendFault.previewedCycles == 1, "producer fault bypassed window acceptance");
    faulty = rows;
    faulty[1].monitorTake = decltype(faulty[1].monitorTake)::unknown();
    const auto monitorFault = replay(ordinary, batched, faulty,
                                     2 * samplesPerCycle - 1, SimStepResult::Failed);
    require(monitorFault.previewedCycles == 1, "monitor fault escaped its own active sample");
#endif
    replay(ordinary, batched, rows, sampleCount, SimStepResult::Running);
    if constexpr (gfsim::singleEdgeSamples) {
      gfsim::SimModule foreign("foreign");
      pyc_dut open(1);
      require(open.system().AddModule(foreign), "could not add second root");
      open.system().Build();
      open.system().Reset();
      bool rejected = false;
      try {
        open.runClockWindow(rows);
      } catch (const std::invalid_argument &) {
        rejected = true;
      }
      require(rejected && open.system().cycle() == 0,
              "single-edge replay advanced a system with a second root");
    }
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
