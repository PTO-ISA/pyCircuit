// Typed host for the programmable mesh. Each process owns a fresh DUT.
#include "pycircuit_system.hpp"

#include <array>
#include <cstdint>
#include <iostream>
#include <stdexcept>

namespace {
using gfsim::Bits;
using wse::model::node::ProgramWord;

ProgramWord readWord(unsigned pc) {
  std::uint64_t op, reg, lo, hi, x, y, addr, size, counter, spr, mask, target,
      latency, fromSram, src;
  if (!(std::cin >> op >> reg >> lo >> hi >> x >> y >> addr >> size >>
        counter >> spr >> mask >> target >> latency >> fromSram >> src))
    throw std::runtime_error("incomplete program word");
  return {Bits<1>(1),
          Bits<5>(pc),
          {Bits<4>(op), Bits<3>(reg), Bits<128>{lo, hi}, Bits<2>(x), Bits<2>(y),
           Bits<27>(addr), Bits<11>(size), Bits<2>(counter), Bits<2>(spr),
           Bits<4>(mask), Bits<5>(target), Bits<8>(latency), Bits<1>(fromSram),
           Bits<27>(src)}};
}

void report(const wse::model::node::NodeState &node) {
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

  auto tick = [&](const std::array<ProgramWord, 9> &words) {
    pins.p0 = decltype(pins.p0)::known(words[0]);
    pins.p1 = decltype(pins.p1)::known(words[1]);
    pins.p2 = decltype(pins.p2)::known(words[2]);
    pins.p3 = decltype(pins.p3)::known(words[3]);
    pins.p4 = decltype(pins.p4)::known(words[4]);
    pins.p5 = decltype(pins.p5)::known(words[5]);
    pins.p6 = decltype(pins.p6)::known(words[6]);
    pins.p7 = decltype(pins.p7)::known(words[7]);
    pins.p8 = decltype(pins.p8)::known(words[8]);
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
    std::array<ProgramWord, 9> words;
    for (auto &word : words)
      word = readWord(pc);
    tick(words);
  }

  // Work observes committed state at the beginning of this cycle.
  for (unsigned cycle = 0; cycle < limit; ++cycle) {
    auto out = tick({});
    const std::array nodes{&out.result_0, &out.result_1, &out.result_2,
                           &out.result_3, &out.result_4, &out.result_5,
                           &out.result_6, &out.result_7, &out.result_8};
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
