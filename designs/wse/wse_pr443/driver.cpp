#include "fixtures.hpp"
#include "pycircuit_system.hpp"
#include <chrono>
#include <fstream>
#include <iostream>
#include <source_location>
#include <sstream>
#include <string>
#include <type_traits>
#include <vector>

namespace {
using Inputs = pyc_dut::Inputs;
using Outputs = pyc_dut::Outputs;
using RequestWire = decltype(Inputs::task0);
using Request = RequestWire::value_type;
using NodeWire = decltype(Outputs::result_2);
using Node = NodeWire::value_type;
constexpr std::array<RequestWire Inputs::*, 9> requests = {
    &Inputs::task0, &Inputs::task1, &Inputs::task2,
    &Inputs::task3, &Inputs::task4, &Inputs::task5,
    &Inputs::task6, &Inputs::task7, &Inputs::task8};
constexpr std::array<NodeWire Outputs::*, 9> statuses = {
    &Outputs::result_2, &Outputs::result_3, &Outputs::result_4,
    &Outputs::result_5, &Outputs::result_6, &Outputs::result_7,
    &Outputs::result_8, &Outputs::result_9, &Outputs::result_10};
void require(bool condition, const std::string &message) {
  if (!condition)
    throw std::runtime_error(message);
}
template <unsigned W> auto known(unsigned value) {
  return gfsim::wire<gfsim::Bits<W>>::known(gfsim::Bits<W>{value});
}
template <class Wire>
auto value(const Wire &wire,
           std::source_location location = std::source_location::current()) {
  if (!wire.isFullyKnown()) {
    std::string bits;
    for (unsigned bit = 0;
         bit < gfsim::hardware_traits<typename Wire::value_type>::width; ++bit)
      if (!wire.packed().knownMask().bit(bit))
        bits += " " + std::to_string(bit);
    throw std::runtime_error("unknown output at driver.cpp:" +
                             std::to_string(location.line()) + " bits:" + bits);
  }
  return wire.value();
}
template <unsigned W> unsigned number(const gfsim::Bits<W> &bits) {
  return bits.value();
}
struct Simulation {
  pyc_dut dut;
  Inputs pins{};
  unsigned cycles = 0;
  Simulation() {
    dut.system().Build();
    dut.system().Reset();
    for (auto port : requests)
      pins.*port = RequestWire::known(Request{});
    pins.read_index = known<5>(0);
    pins.pyc_7079635f727374 = known<1>(1);
    edge(false);
    edge(true);
    pins.pyc_7079635f727374 = known<1>(0);
  }
  void edge(bool high) {
    pins.pyc_7079635f636c6b = known<1>(high);
    dut.drive(pins);
    require(dut.system().Step() == gfsim::SimStepResult::Running,
            "generated simulation step failed");
  }
  Outputs sample() {
    edge(false);
    return dut.sample();
  }
  void commit() {
    edge(true);
    ++cycles;
  }
};
unsigned route(std::initializer_list<unsigned> participants,
               std::initializer_list<unsigned> deliveries) {
  unsigned result = 0;
  for (auto n : participants)
    result |= 2u << (2 * n);
  for (auto n : deliveries)
    result |= 1u << (2 * n);
  return result;
}
fixture::Tasks tasks(unsigned round) {
  fixture::Tasks result{};
  result[0].route = route(
      {0, 1, 2, 4}, round == 1 ? std::initializer_list<unsigned>{0, 2, 4}
                               : std::initializer_list<unsigned>{0, 1, 4});
  result[7].route = route(
      {7, 6, 8, 3, 5}, round == 1 ? std::initializer_list<unsigned>{3, 5, 7, 8}
                                  : std::initializer_list<unsigned>{3, 6});
  result[0].count = round == 1 ? 3 : 2;
  result[7].count = round == 1 ? 2 : 4;
  result[0].offset = round == 1 ? 2 : 14;
  result[7].offset = round == 1 ? 8 : 23;
  for (unsigned source : {0u, 7u})
    for (unsigned word = 0; word < 4; ++word)
      result[source].payload[word] =
          (round << 24) | (source << 16) | (0x310u + 17u * word);
  if (round == 3) {
    result[0].count = 0;
    result[7].count = 0;
  }
  return result;
}
Request request(const fixture::Task &task, unsigned expected_bytes,
                bool offered, bool bad_range) {
  Request result{};
  result.valid = gfsim::Bits<1>{offered};
  result.opcode = gfsim::Bits<3>{1};
  result.route = gfsim::Bits<18>{task.route};
  result.tx_count = gfsim::Bits<3>{task.count};
  result.dst_base = gfsim::Bits<5>{task.offset};
  result.word_bytes = gfsim::Bits<3>{4};
  result.rx_base = gfsim::Bits<5>{bad_range ? 20u : 0u};
  result.rx_capacity = gfsim::Bits<6>{bad_range ? 12u : 32u};
  result.expected_bytes = gfsim::Bits<8>{expected_bytes};
  for (unsigned i = 0; i < 4; ++i)
    result.data.elements[i] = gfsim::Bits<32>{task.payload[i]};
  return result;
}
struct Events {
  unsigned injected = 0, sent = 0, delivered = 0;
};
unsigned edge_bit(unsigned source, unsigned target) {
  unsigned bit = 0;
  for (unsigned from = 0; from < 9; ++from)
    for (unsigned to = 0; to < 9; ++to)
      if (std::abs(int(from / 3) - int(to / 3)) +
              std::abs(int(from % 3) - int(to % 3)) ==
          1) {
        if (from == source && to == target)
          return 1u << bit;
        ++bit;
      }
  throw std::runtime_error("calendar fixture uses nonadjacent edge");
}
Events calendar(const fixture::Tasks &input, unsigned tick) {
  Events result;
  for (unsigned source : {0u, 7u}) {
    for (unsigned ordinal = 0; ordinal < input[source].count; ++ordinal) {
      auto visit = [&](unsigned node, unsigned due,
                       std::initializer_list<unsigned> children) {
        if (tick != due + ordinal)
          return;
        if (node == source)
          result.injected |= 1u << source;
        if ((input[source].route >> (2 * node)) & 1)
          result.delivered |= 1u << node;
        for (auto target : children)
          result.sent |= edge_bit(node, target);
      };
      if (source == 0) {
        visit(0, 10, {1});
        visit(1, 14, {2, 4});
        visit(2, 16, {});
        visit(4, 17, {});
      } else {
        visit(7, 24, {6, 8});
        visit(6, 26, {3});
        visit(8, 26, {5});
        visit(3, 28, {});
        visit(5, 28, {});
      }
    }
  }
  return result;
}
using Memories = fixture::Memory;
void run_round(Simulation &sim, unsigned round, const fixture::Tasks &input,
               Memories &persistent, bool fail = false) {
  const auto expected = fixture::expected(input);
  unsigned accepted = 0, completed = 0;
  bool saw_release = false, saw_transfer = false, saw_fault = false;
  unsigned release_cycle = 0, previous_tick = 0;
  std::array<unsigned, 9> injections{};
  std::array<unsigned, 9> expected_bytes{};
  for (unsigned n = 0; n < 9; ++n) {
    expected_bytes[n] = 4 * expected[n].size();
    if ((input[n].route >> (2 * n)) & 1)
      expected_bytes[n] -= 4 * input[n].count;
  }
  for (unsigned cycle = 0; cycle < 220; ++cycle) {
    for (unsigned n = 0; n < 9; ++n) {
      const bool offer = !(accepted & (1u << n)) && cycle >= 3 * n;
      sim.pins.*requests[n] = RequestWire::known(
          request(input[n], expected_bytes[n], offer, fail && n == 2));
    }
    const auto out = sim.sample();
    const auto domain = value(out.result_0);
    if (!out.result_1.isFullyKnown())
      std::cerr << "round," << round << ",task_cycle," << cycle
                << ",domain_tick," << number(domain.tick) << "\n";
    const auto network = value(out.result_1);
    const bool transfer = number(network.sent) || number(network.injected) ||
                          number(network.delivered);
    if (number(domain.pyc_72656c65617365)) {
      require(number(domain.seen) == 511, "release before all member reports");
      if (!saw_release) {
        require(accepted == 511,
                "release before all retained task acceptances");
        require(number(domain.tick) == 0,
                "alignment origin did not begin at tick0");
        release_cycle = cycle;
      } else if (number(domain.phase) == 1 || number(domain.phase) == 2)
        require(number(domain.tick) == previous_tick + 1,
                "domain timer did not advance from common origin");
      saw_release = true;
      previous_tick = number(domain.tick);
    }
    if (transfer) {
      require(accepted == 511, "transfer before all staggered tasks accepted");
      require(saw_release && number(domain.tick) >= 8 &&
                  cycle >= release_cycle + 8,
              "transfer before alignment plus arm lead");
      saw_transfer = true;
    }
    if (!fail) {
      const auto events =
          saw_release ? calendar(input, cycle - release_cycle) : Events{};
      require(number(network.injected) == events.injected,
              "injection does not match installed calendar");
      require(number(network.sent) == events.sent,
              "link transfers do not match installed calendar");
      require(number(network.delivered) == events.delivered,
              "local writes do not match installed calendar landing masks");
    }
    for (unsigned n = 0; n < 9; ++n) {
      const Node status = value(out.*statuses[n]);
      const bool offer = number(value(sim.pins.*requests[n]).valid);
      if (offer && number(status.ready))
        accepted |= 1u << n;
      if (!saw_release) {
        require(number(status.epoch) == round - 1,
                "local epoch advanced before alignment");
        require(!number(status.rx_posted), "RX posted before alignment");
      }
      if (number(status.fault))
        saw_fault = true;
      if (number(status.done)) {
        require(!number(status.fault), "faulting node asserted done");
        require(number(status.rx_posted), "done without retained RX context");
        require(number(status.epoch) == round,
                "stale or incorrect local epoch");
        require(injections[n] == input[n].count,
                "done before independent injection count reached task length");
        require(number(status.tx_sent) == input[n].count,
                "done before actual sender drain");
        require(number(status.rx_bytes) == expected_bytes[n],
                "done before exact expected receive bytes");
        if (!(completed & (1u << n))) {
          auto wanted_memory = persistent[n];
          for (auto [offset, word] : expected[n])
            wanted_memory[offset] = word;
          // Reevaluate combinational readback at the same low clock: no rising
          // edge is allowed between FIRSTdone and its payload oracle.
          for (unsigned offset = 0; offset < 32; ++offset) {
            sim.pins.read_index = known<5>(offset);
            const auto observed = sim.sample();
            const auto found = wanted_memory.find(offset);
            const unsigned wanted =
                found == wanted_memory.end() ? 0 : found->second;
            require(number(value(observed.*statuses[n]).read_data) == wanted,
                    "first-done RX mismatch node=" + std::to_string(n) +
                        " offset=" + std::to_string(offset));
          }
        }
        completed |= 1u << n;
      }
    }
    saw_fault |= number(domain.fault) || number(network.faults);
    for (unsigned n = 0; n < 9; ++n)
      if (number(network.injected) & (1u << n))
        ++injections[n];
    sim.commit();
    if (saw_fault) {
      require(fail, "unexpected hardware fault");
      require(!(completed & (1u << 2)), "bad receiver completed successfully");
      require(number(network.faults) & (1u << 2), "wrong receiver faulted");
      require(!transfer, "network transferred on fault discovery");
      // Fault must remain visible and must not later turn into success.
      for (unsigned hold = 0; hold < 6; ++hold) {
        for (auto port : requests)
          sim.pins.*port = RequestWire::known(Request{});
        const auto frozen = sim.sample();
        const auto node = value(frozen.*statuses[2]);
        require(!number(node.done), "failed receiver later asserted done");
        require(number(node.fault), "receiver fault was not retained");
        const auto held_network = value(frozen.result_1);
        require(!number(held_network.sent) && !number(held_network.injected) &&
                    !number(held_network.delivered),
                "network transferred after terminal fault");
        sim.commit();
      }
      std::cout << "failure,receive-range,observed,cycle," << cycle << '\n';
      return;
    }
    if (completed == 511 && number(network.empty)) {
      require(!fail, "invalid receive range completed");
      require(saw_release &&
                  ((input[0].count + input[7].count == 0) || saw_transfer),
              "round completed without expected traffic/alignment");
      for (unsigned n = 0; n < 9; ++n)
        for (auto [offset, word] : expected[n])
          persistent[n][offset] = word;
      // Inspect every physical RX word, including untouched locations and old
      // round data. Expected values come solely from tasks and route L bits.
      for (unsigned offset = 0; offset < 32; ++offset) {
        for (auto port : requests)
          sim.pins.*port = RequestWire::known(Request{});
        sim.pins.read_index = known<5>(offset);
        const auto memory = sim.sample();
        for (unsigned n = 0; n < 9; ++n) {
          const auto found = persistent[n].find(offset);
          const unsigned wanted =
              found == persistent[n].end() ? 0 : found->second;
          require(number(value(memory.*statuses[n]).read_data) == wanted,
                  "RX payload mismatch node=" + std::to_string(n) +
                      " offset=" + std::to_string(offset));
        }
        sim.commit();
      }
      std::cout << "round," << round << ",completed,9,task_cycles," << cycle + 1
                << ",source0_words," << input[0].count << ",source7_words,"
                << input[7].count << '\n';
      return;
    }
  }
  throw std::runtime_error("task round timed out");
}
std::vector<fixture::Tasks> read_tasks(const char *path) {
  std::ifstream file(path);
  require(bool(file), "cannot open task file");
  std::vector<fixture::Tasks> rounds;
  std::vector<unsigned> populated;
  std::string line;
  while (std::getline(file, line)) {
    if (const auto hash = line.find('#'); hash != std::string::npos)
      line.erase(hash);
    std::istringstream fields(line);
    std::vector<std::string> tokens;
    for (std::string token; fields >> token;)
      tokens.push_back(token);
    if (tokens.empty())
      continue;
    require(tokens.size() == 9, "task row requires9 columns");
    std::array<unsigned, 9> columns{};
    for (unsigned i = 0; i < columns.size(); ++i) {
      std::size_t consumed = 0;
      const auto parsed = std::stoull(tokens[i], &consumed, 0);
      require(consumed == tokens[i].size() && parsed <= 0xffffffffULL,
              "invalid task number");
      columns[i] = parsed;
    }
    const unsigned round = columns[0], node = columns[1];
    require(round > 0 && round <= 256 && node < 9, "invalid task round/node");
    if (rounds.size() < round) {
      rounds.resize(round);
      populated.resize(round);
    }
    require(!(populated[round - 1] & (1u << node)), "duplicate task row");
    populated[round - 1] |= 1u << node;
    auto &task = rounds[round - 1][node];
    task.route = columns[2];
    task.count = columns[3];
    task.offset = columns[4];
    require(task.route < (1u << 18) && task.count <= 4 && task.offset < 32 &&
                task.offset + task.count <= 32 &&
                (!task.count || node == 0 || node == 7),
            "task exceeds installed hardware capacities");
    for (unsigned word = 0; word < 4; ++word)
      task.payload[word] = columns[5 + word];
  }
  require(!rounds.empty(), "empty task file");
  for (unsigned mask : populated)
    require(mask != 0, "task round missing");
  return rounds;
}
} // namespace
int main(int argc, char **argv) {
  try {
    const auto started = std::chrono::steady_clock::now();
    std::vector<fixture::Tasks> rounds;
    if (argc == 3 && std::string(argv[1]) == "--tasks")
      rounds = read_tasks(argv[2]);
    else {
      require(argc == 1, "usage: wse-task [--tasks tasks.tsv]");
      rounds = {tasks(1), tasks(2), tasks(3)};
    }
    Simulation sim;
    Memories memory{};
    for (unsigned round = 0; round < rounds.size(); ++round)
      run_round(sim, round + 1, rounds[round], memory);
    Simulation failed;
    Memories failed_memory{};
    run_round(failed, 1, tasks(1), failed_memory, true);
    const auto seconds = std::chrono::duration<double>(
                             std::chrono::steady_clock::now() - started)
                             .count();
    const auto cycles = sim.cycles + failed.cycles;
    std::cout << "benchmark,wall_seconds," << seconds << ",cycles," << cycles
              << ",cycles_per_second," << cycles / seconds << '\n';
    std::cout << "PASS staggered tasks; multicast payloads; fresh epochs; RX "
                 "range fault\n";
  } catch (const std::exception &error) {
    std::cerr << "FAIL " << error.what() << '\n';
    return 1;
  }
}
