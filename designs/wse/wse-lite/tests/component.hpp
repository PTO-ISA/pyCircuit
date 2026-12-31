#pragma once
#include "pycircuit_system.hpp"
#include <iostream>
#include <stdexcept>

using gfsim::Bits;
template <unsigned W> auto known(unsigned value) {
  return gfsim::wire<Bits<W>>::known(Bits<W>{value});
}
inline void require(bool condition, const char *message) {
  if (!condition)
    throw std::runtime_error(message);
}

struct Component {
  pyc_dut dut;
  pyc_dut::Inputs pins{};
  Component() {
    dut.system().Build();
    dut.system().Reset();
  }
  auto cycle() {
    dut.drive(pins);
    require(dut.system().Step() == gfsim::SimStepResult::Running,
            "component step failed");
    return dut.sample();
  }
};
