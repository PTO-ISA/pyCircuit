#include "pycircuit_system.hpp"
#include <stdexcept>

template <unsigned W> auto known(unsigned value) {
  return gfsim::wire<gfsim::Bits<W>>::known(gfsim::Bits<W>{value});
}

int main() {
  pyc_dut dut;
  dut.system().Build();
  dut.system().Reset();
  pyc_dut::Inputs in{};
  auto sample = [&](bool high) {
    in.pyc_7079635f636c6b = known<1>(high);
    dut.drive(in);
    if (dut.system().Step() != gfsim::SimStepResult::Running)
      throw std::runtime_error("FIFO sample failed");
    return dut.sample();
  };
  in.pyc_7079635f727374 = known<1>(0);
  in.offer = known<1>(1);
  in.take = known<1>(0);
  in.index = known<2>(0);
  in.group = known<1>(0);
  constexpr unsigned tag = 0xc0;
  constexpr unsigned data = 0x712eb4a8;
  auto packet = in.packet.value();
  packet.tag = gfsim::Bits<8>{tag};
  packet.data = gfsim::Bits<32>{data};
  in.packet = decltype(in.packet)::known(packet);
  const auto empty = sample(false).valid;
  if (!empty.isFullyKnown() || empty.value().toBool())
    throw std::runtime_error("empty FIFO unexpectedly offered a packet");
  sample(true);
  in.offer = known<1>(0);
  in.packet = decltype(in.packet)::unknown();
  for (unsigned i = 0; i < 8; ++i) {
    unsigned lane = i % 4;
    in.index = known<2>(lane);
    in.group = known<1>(i / 4);
    auto out = sample(false);
    if (!out.valid.isFullyKnown() || !out.valid.value().toBool())
      throw std::runtime_error("FIFO lost its committed packet");
    if (!out.raw.isFullyKnown() || out.raw.value().tag.word(0) != tag ||
        out.raw.value().data.word(0) != data)
      throw std::runtime_error("raw FIFO payload lost a record field");
    if (!out.nested.isFullyKnown() ||
        out.nested.value().word(0) != (tag ^ lane) + (data ^ lane))
      throw std::runtime_error("nested projection selected the wrong row fields");
  }
}
