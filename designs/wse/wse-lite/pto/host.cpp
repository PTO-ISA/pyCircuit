// Typed host for the programmable pair. Each process owns a fresh DUT.
#include "pycircuit_system.hpp"

#include <cstdint>
#include <iostream>
#include <stdexcept>

namespace {
using gfsim::Bits;
using wse::node::ProgramWord;

ProgramWord readWord(unsigned pc) {
  std::uint64_t op, reg, lo, hi, addr, size, counter, spr;
  if (!(std::cin >> op >> reg >> lo >> hi >> addr >> size >> counter >> spr))
    throw std::runtime_error("incomplete program word");
  return {Bits<1>(1),
          Bits<5>(pc),
          {Bits<4>(op), Bits<3>(reg), Bits<128>{lo, hi}, Bits<19>(addr),
           Bits<5>(size), Bits<2>(counter), Bits<2>(spr)}};
}

auto level(bool high) { return gfsim::wire<Bits<1>>::known(Bits<1>(high)); }
} // namespace

int main() try {
  unsigned rows;
  if (!(std::cin >> rows) || rows == 0 || rows > 32)
    throw std::runtime_error("program does not fit the instruction tables");
  pyc_dut dut;
  pyc_dut::Inputs pins{};
  dut.system().Build();
  dut.system().Reset();

  auto tick = [&](ProgramWord a, ProgramWord b) {
    pins.a = decltype(pins.a)::known(a);
    pins.b = decltype(pins.b)::known(b);
    for (bool high : {false, true}) {
      pins.pyc_7079635f636c6b = level(high);
      dut.drive(pins);
      if (dut.system().Step() != gfsim::SimStepResult::Running)
        throw std::runtime_error("pair execution failed");
    }
    return dut.sample();
  };

  pins.pyc_7079635f727374 = level(true);
  tick({}, {});
  pins.pyc_7079635f727374 = level(false);
  for (unsigned pc = 0; pc < rows; ++pc) {
    auto a = readWord(pc);
    auto b = readWord(pc);
    tick(a, b);
  }

  // Successful Work samples expose state at the beginning of each cycle.
  for (unsigned cycle = 0; cycle < 256; ++cycle) {
    auto out = tick({}, {});
    if (!out.result_0.isFullyKnown() || !out.result_1.isFullyKnown())
      throw std::runtime_error("unknown node state");
    const auto &a = out.result_0.value();
    const auto &b = out.result_1.value();
    std::cout << a.pc.value() << ' ' << b.pc.value();
    for (auto count : a.counts.elements)
      std::cout << ' ' << count.value();
    for (auto count : b.counts.elements)
      std::cout << ' ' << count.value();
    for (unsigned r = 1; r <= 4; ++r)
      std::cout << ' ' << b.regs[r].value();
    std::cout << '\n';
    if (a.halted.toBool() && b.halted.toBool())
      return 0;
  }
  throw std::runtime_error("nodes did not reach both halt addresses");
} catch (const std::exception &error) {
  std::cerr << error.what() << '\n';
  return 1;
}
