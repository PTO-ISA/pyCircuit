#include "pycircuit_system.hpp"
#include <cassert>
#include <stdexcept>

int main() {
  using gfsim::Bits;
  using gfsim::SimStepResult;
  pyc_dut dut;
  pyc_dut::Inputs pins{};
  auto &sys = dut.system();
  sys.Build();
  sys.Reset();
  auto expectNoSample = [&] {
    try {
      (void)dut.sample();
      assert(false);
    } catch (const std::logic_error &) {}
  };
  expectNoSample();
  auto drive = [&](unsigned data, bool enable) {
    pins.enable = gfsim::wire<Bits<1>>::known(Bits<1>{enable});
    pins.data = gfsim::wire<Bits<8>>::known(Bits<8>{data});
    dut.drive(pins);
  };
  auto check = [&](unsigned data, bool enable, unsigned expected) {
    const auto out = dut.sample();
    assert(out.committed.isFullyKnown() && out.committed.value().value() == expected);
    assert(out.sampled.isFullyKnown() == enable);
    if (enable)
      assert(out.sampled.value().value() == data);
  };

  // Reading the proposal twice and abandoning it must not advance the register.
  drive(2, true);
  assert(sys.Evaluate() == SimStepResult::Running);
  check(2, true, 0);
  check(2, true, 0);
  assert(sys.cycle() == 0);
  try {
    dut.drive(pins);
    assert(false);
  } catch (const std::logic_error &) {}
  sys.Discard();
  expectNoSample();
  assert(sys.cycle() == 0);
  drive(3, true);
  assert(sys.Evaluate() == SimStepResult::Running);
  check(3, true, 0);
  assert(sys.Commit() == SimStepResult::Running && sys.cycle() == 1);
  drive(4, true);
  assert(sys.Evaluate() == SimStepResult::Running);
  check(4, true, 3);
  sys.Discard();
  check(3, true, 0); // Last committed sample survives cancellation.

  auto step = [&](unsigned data, bool enable, unsigned expected) {
    drive(data, enable);
    assert(sys.Step() == SimStepResult::Running);
    check(data, enable, expected);
  };
  step(0, false, 3); // Unavailable differs from valid zero.
  step(0, true, 3);
  step(7, true, 0);
  assert(sys.ResetCycle() == SimStepResult::Running && sys.cycle() == 5);
  expectNoSample();
  step(8, true, 0);

  // A two-state model must not silently consume an unknown payload.
  pins.data = {};
  dut.drive(pins);
  assert(sys.Step() == SimStepResult::Failed && sys.cycle() == 6);
  expectNoSample();
}
