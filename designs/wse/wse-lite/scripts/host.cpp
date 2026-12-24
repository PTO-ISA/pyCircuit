// Typed host for the programmable mesh. Each process owns a fresh DUT.
#include "pycircuit_system.hpp"

#include <array>
#include <cstdint>
#include <iostream>
#include <stdexcept>

namespace {
using gfsim::Bits;
using wse::model::isa::ProgramWord;

ProgramWord readWord(unsigned pc, unsigned groups) {
  std::uint64_t op, reg, lo, hi, x, y, addr, size, counter, spr, mask, target,
      latency, fromSram, src, slot;
  if (!(std::cin >> op >> reg >> lo >> hi >> x >> y >> addr >> size >>
        counter >> spr >> mask >> target >> latency >> fromSram >> src >> slot))
    throw std::runtime_error("incomplete program word");
  return {Bits<1>(1),
          Bits<5>(pc),
          {Bits<4>(op), Bits<3>(reg), Bits<128>{lo, hi}, Bits<3>(x), Bits<3>(y),
           Bits<27>(addr), Bits<11>(size), Bits<2>(counter), Bits<2>(spr),
           Bits<4>(mask), Bits<5>(target), Bits<8>(latency), Bits<1>(fromSram),
           Bits<27>(src), Bits<3>(slot)},
          Bits<8>(groups)};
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

  const std::array programs{
      &pins.p0,  &pins.p1,  &pins.p2,  &pins.p3,  &pins.p4,  &pins.p5,
      &pins.p6,  &pins.p7,  &pins.p8,
#ifdef WSE_MESH_5X8
      &pins.p9,  &pins.p10, &pins.p11, &pins.p12, &pins.p13, &pins.p14,
      &pins.p15, &pins.p16, &pins.p17, &pins.p18, &pins.p19, &pins.p20,
      &pins.p21, &pins.p22, &pins.p23, &pins.p24, &pins.p25, &pins.p26,
      &pins.p27, &pins.p28, &pins.p29, &pins.p30, &pins.p31, &pins.p32,
      &pins.p33, &pins.p34, &pins.p35, &pins.p36, &pins.p37, &pins.p38,
      &pins.p39,
#endif
  };
  std::array<unsigned, programs.size()> groups{};
  for (auto &mask : groups)
    if (!(std::cin >> mask) || mask > 255)
      throw std::runtime_error("invalid BSP membership");

  auto tick = [&](int pc = -1) {
    for (unsigned i = 0; i < programs.size(); ++i)
      *programs[i] = decltype(pins.p0)::known(
          pc < 0 ? ProgramWord{} : readWord(pc, groups[i]));
    for (bool high : {false, true}) {
      pins.pyc_7079635f636c6b = level(high);
      dut.drive(pins);
      if (dut.system().Step() != gfsim::SimStepResult::Running)
        throw std::runtime_error("mesh execution failed");
    }
    return dut.sample();
  };

  pins.pyc_7079635f727374 = level(true);
  tick();
  pins.pyc_7079635f727374 = level(false);
  for (unsigned pc = 0; pc < rows; ++pc)
    tick(pc);

  // Work observes committed state at the beginning of this cycle.
  for (unsigned cycle = 0; cycle < limit; ++cycle) {
    auto out = tick();
    const std::array nodes{
        &out.result_0,  &out.result_1,  &out.result_2,  &out.result_3,
        &out.result_4,  &out.result_5,  &out.result_6,  &out.result_7,
        &out.result_8,
#ifdef WSE_MESH_5X8
        &out.result_9,  &out.result_10, &out.result_11, &out.result_12,
        &out.result_13, &out.result_14, &out.result_15, &out.result_16,
        &out.result_17, &out.result_18, &out.result_19, &out.result_20,
        &out.result_21, &out.result_22, &out.result_23, &out.result_24,
        &out.result_25, &out.result_26, &out.result_27, &out.result_28,
        &out.result_29, &out.result_30, &out.result_31, &out.result_32,
        &out.result_33, &out.result_34, &out.result_35, &out.result_36,
        &out.result_37, &out.result_38, &out.result_39,
#endif
    };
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
      unsigned waiting = 0;
      for (auto node : nodes)
        waiting |= node->value().bsp_ready.value();
      for (unsigned i = 0; i < nodes.size(); ++i) {
        unsigned missing = waiting & groups[i] & ~nodes[i]->value().bsp_ready.value();
        for (unsigned slot = 0; slot < 8; ++slot)
          if (missing & (1u << slot))
            std::cerr << "BSP slot " << slot << " waiting for mesh node " << i << '\n';
      }
    }
  }
  return 1;
} catch (const std::exception &error) {
  std::cerr << error.what() << '\n';
  return 1;
}
