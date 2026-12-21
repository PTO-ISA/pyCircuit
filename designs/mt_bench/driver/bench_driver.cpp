#include "pycircuit_system.hpp"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

// Host driver for the mt_bench design.
//
// One "cycle" is the pyCircuit host contract: drive clock low, Step, drive
// clock high, Step, sample the root result. A cycle is the benchmark step:
// the parent presents its seed pins, every leaf Work runs, the parent consumes
// the results and the top hash chain advances.

template <unsigned W> auto known(std::uint64_t value) {
  return gfsim::wire<gfsim::Bits<W>>::known(gfsim::Bits<W>{value});
}
static auto bit(bool value) { return known<1>(value ? 1u : 0u); }

// Both backends size their executor from PYC_WORKERS.
static unsigned workers() {
  const char *value = std::getenv("PYC_WORKERS");
  const unsigned long parsed = value ? std::strtoul(value, nullptr, 10) : 1;
  return parsed > 0 ? static_cast<unsigned>(parsed) : 1;
}

int main(int argc, char **argv) {
  const unsigned cycles = argc > 1 ? unsigned(std::strtoul(argv[1], nullptr, 10)) : 64;
  const std::string outPath = argc > 2 ? argv[2] : "/tmp/mt_bench/result.bin";
  pyc_dut dut(workers());
  pyc_dut::Inputs in{};
  in.pyc_7079635f636c6b = bit(0);
  in.pyc_7079635f727374 = bit(1);
  in.seed = known<32>(0x12345678u);
  dut.drive(in);
  dut.system().Build();
  dut.system().Reset();
  for (unsigned c = 0; c < 2; ++c) {
    in.pyc_7079635f636c6b = bit(0);
    dut.drive(in);
    dut.system().Step();
    in.pyc_7079635f636c6b = bit(1);
    dut.drive(in);
    dut.system().Step();
  }
  in.pyc_7079635f727374 = bit(0);

  std::vector<std::uint32_t> results;
  results.reserve(cycles);
  const auto started = std::chrono::steady_clock::now();
  for (unsigned c = 0; c < cycles; ++c) {
    in.seed = known<32>(0x9e3779b9u * (c + 1) + 0x12345678u);
    in.pyc_7079635f636c6b = bit(0);
    dut.drive(in);
    dut.system().Step();
    in.pyc_7079635f636c6b = bit(1);
    dut.drive(in);
    dut.system().Step();
    results.push_back(std::uint32_t(dut.sample().result.packed().value().value()));
  }
  const auto finished = std::chrono::steady_clock::now();
  const double seconds = std::chrono::duration<double>(finished - started).count();
  std::ofstream out(outPath, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char *>(results.data()),
            std::streamsize(results.size() * 4));
  out.close();
  std::printf("{\"cycles\":%u,\"seconds\":%.9f,\"per_cycle_us\":%.6f,"
              "\"workers\":%zu,\"last\":%u}\n",
              cycles, seconds, seconds * 1e6 / cycles,
              workers(),
              results.empty() ? 0u : results.back());
  return 0;
}
