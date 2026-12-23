// Typed host for the programmable mesh. Each process owns a fresh DUT.
#include "pycircuit_system.hpp"

#include <array>
#include <cstdint>
#include <iostream>
#include <stdexcept>

namespace {
using gfsim::Bits;
using wse::node::ProgramWord;

ProgramWord readWord(unsigned pc) {
  std::uint64_t op, reg, lo, hi, x, y, addr, size, counter, spr, mask, target,
      latency;
  if (!(std::cin >> op >> reg >> lo >> hi >> x >> y >> addr >> size >>
        counter >> spr >> mask >> target >> latency))
    throw std::runtime_error("incomplete program word");
  return {Bits<1>(1),
          Bits<5>(pc),
          {Bits<4>(op), Bits<3>(reg), Bits<128>{lo, hi}, Bits<1>(x), Bits<1>(y),
           Bits<19>(addr), Bits<5>(size), Bits<2>(counter), Bits<2>(spr),
           Bits<4>(mask), Bits<5>(target), Bits<8>(latency)}};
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

  auto tick = [&](const std::array<ProgramWord, 4> &words) {
    pins.a = decltype(pins.a)::known(words[0]);
    pins.b = decltype(pins.b)::known(words[1]);
    pins.c = decltype(pins.c)::known(words[2]);
    pins.d = decltype(pins.d)::known(words[3]);
    for (bool high : {false, true}) {
      pins.pyc_7079635f636c6b = level(high);
      dut.drive(pins);
      if (dut.system().Step() != gfsim::SimStepResult::Running)
        throw std::runtime_error("mesh execution failed");
    }
    return dut.sample();
  };

  pins.pyc_7079635f727374 = level(true);
  tick({});
  pins.pyc_7079635f727374 = level(false);
  for (unsigned pc = 0; pc < rows; ++pc) {
    tick({readWord(pc), readWord(pc), readWord(pc), readWord(pc)});
  }

  // Work observes committed state at the beginning of this cycle.
  for (unsigned cycle = 0; cycle < limit; ++cycle) {
    auto out = tick({});
    const std::array nodes{&out.result_0, &out.result_1, &out.result_2,
                           &out.result_3};
    bool done = true;
    for (auto node : nodes) {
      if (!node->isFullyKnown())
        throw std::runtime_error("unknown node state");
      done &= node->value().halted.toBool();
    }
    if (done) {
      std::cout << cycle + 1 << '\n';
      for (auto node : nodes)
        report(node->value());
      return 0;
    }
    if (cycle + 1 == limit) {
      std::cerr << "timeout after " << limit << " cycles at PCs";
      for (auto node : nodes)
        std::cerr << ' ' << node->value().pc.value();
      std::cerr << '\n';
    }
  }
  return 1;
} catch (const std::exception &error) {
  std::cerr << error.what() << '\n';
  return 1;
}
