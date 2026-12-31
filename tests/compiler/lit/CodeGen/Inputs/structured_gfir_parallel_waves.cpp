#include "pycircuit_system.hpp"

#include <cstdio>
#include <cstdlib>

int main(int argc, char **argv) {
  if (argc != 2)
    return 2;
  const unsigned workers = static_cast<unsigned>(std::atoi(argv[1]));
  if (workers == 0)
    return 2;
  pyc_dut dut{workers};
  dut.system().Build();
  dut.system().Reset();
  pyc_dut::Inputs inputs{};
  inputs.en = gfsim::wire<gfsim::Bits<8>>::known(gfsim::Bits<8>{1});
  unsigned expected[5] = {1, 1, 1, 1, 1};
  for (unsigned cycle = 0; cycle < 8; ++cycle) {
    dut.drive(inputs);
    if (dut.system().Step() != gfsim::SimStepResult::Running)
      return 3;
    const auto output = dut.sample();
    const unsigned values[5] = {static_cast<unsigned>(output.result_0.value().value()),
                                static_cast<unsigned>(output.result_1.value().value()),
                                static_cast<unsigned>(output.result_2.value().value()),
                                static_cast<unsigned>(output.result_3.value().value()),
                                static_cast<unsigned>(output.result_4.value().value())};
    for (unsigned lane = 0; lane < 5; ++lane)
      if (values[lane] != expected[lane])
        return 4;
    std::printf("%u %u %u %u %u\n", values[0], values[1], values[2], values[3],
                values[4]);
    // Each counter adds its predecessor's output plus one.
    for (unsigned lane = 4; lane > 0; --lane)
      expected[lane] = (expected[lane] + expected[lane - 1] + 1) % 256;
    expected[0] = (expected[0] + 1) % 256;
  }
  return 0;
}
