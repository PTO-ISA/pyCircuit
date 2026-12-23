// Typed host for the programmable pair. Each process owns a fresh DUT.
#include "pycircuit_system.hpp"

#include <cstdint>
#include <iostream>
#include <stdexcept>

namespace {
using gfsim::Bits;
using wse::node::ProgramWord;

ProgramWord readWord(unsigned pc) {
  std::uint64_t op, reg, lo, hi, addr, size, counter, spr, mask, target,
      latency;
  if (!(std::cin >> op >> reg >> lo >> hi >> addr >> size >> counter >> spr >>
        mask >> target >> latency))
    throw std::runtime_error("incomplete program word");
  return {Bits<1>(1),
          Bits<5>(pc),
          {Bits<4>(op), Bits<3>(reg), Bits<128>{lo, hi}, Bits<19>(addr),
           Bits<5>(size), Bits<2>(counter), Bits<2>(spr), Bits<4>(mask),
           Bits<5>(target), Bits<8>(latency)}};
}

void report(const wse::node::NodeState &node) {
  std::cout << node.pc.value() << ' ' << node.halted.value();
  for (const auto &count : node.counts.elements)
    std::cout << ' ' << count.value();
  for (const auto &reg : node.regs.elements)
    std::cout << ' ' << reg.word(0) << ' ' << reg.word(1);
  std::cout << '\n';
}

auto level(bool high) { return gfsim::wire<Bits<1>>::known(Bits<1>(high)); }
} // namespace

// ndf: implements=WSE-SPEC-006
int main() try {
  unsigned rows, limit;
  if (!(std::cin >> rows >> limit) || rows == 0 || rows > 32 || limit == 0)
    throw std::runtime_error("invalid program length or cycle limit");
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

  // Work observes committed state at the beginning of this cycle.
  for (unsigned cycle = 0; cycle < limit; ++cycle) {
    auto out = tick({}, {});
    if (!out.result_0.isFullyKnown() || !out.result_1.isFullyKnown())
      throw std::runtime_error("unknown node state");
    const auto &a = out.result_0.value();
    const auto &b = out.result_1.value();
    if (a.halted.toBool() && b.halted.toBool()) {
      std::cout << cycle + 1 << '\n';
      report(a);
      report(b);
      return 0;
    }
    if (cycle + 1 == limit)
      std::cerr << "timeout after " << limit << " cycles at PCs "
                << a.pc.value() << ", " << b.pc.value() << '\n';
  }
  return 1;
} catch (const std::exception &error) {
  std::cerr << error.what() << '\n';
  return 1;
}
