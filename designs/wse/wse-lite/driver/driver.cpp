#include "statistics.hpp"
#include "swimlanes.hpp"
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <optional>
#include <source_location>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

namespace {
using namespace fixture;
using gfsim::Bits;
template <class T, class = void>
struct HasClock : std::false_type {};
template <class T>
struct HasClock<T, std::void_t<
    decltype(std::declval<T&>().pyc_7079635f636c6b),
    decltype(std::declval<T&>().pyc_7079635f727374)>> : std::true_type {};
using Command = align::CalendarCommand;
template <unsigned W> auto known(unsigned value) {
  return gfsim::wire<Bits<W>>::known(Bits<W>{value});
}
template <class Inputs, bool PhysicalClock>
struct ClockOps;
template <class Inputs>
struct ClockOps<Inputs, false> {
  static void clock(Inputs &, bool) {}
  static void reset(Inputs &, bool) {}
};
template <class Inputs>
struct ClockOps<Inputs, true> {
  static void clock(Inputs &pins, bool high) {
    pins.pyc_7079635f636c6b = known<1>(high);
  }
  static void reset(Inputs &pins, bool high) {
    pins.pyc_7079635f727374 = known<1>(high);
  }
};
template <class Wire>
auto value(const Wire &w,
           std::source_location where = std::source_location::current()) {
  check(w.isFullyKnown(),
        "unknown output at driver line " + std::to_string(where.line()));
  return w.value();
}
// PYC_WORKERS selects the simulation worker count; invalid values use one.
unsigned configured_workers() {
  const char *text = std::getenv("PYC_WORKERS");
  if (!text)
    return 1;
  const std::string_view input{text};
  unsigned workers = 0;
  const auto parsed =
      std::from_chars(input.data(), input.data() + input.size(), workers);
  if (parsed.ec != std::errc{} ||
      parsed.ptr != input.data() + input.size() || workers == 0)
    return 1;
  return workers;
}
template <bool PhysicalClock>
struct Simulation {
  pyc_dut dut{configured_workers()};
  Inputs pins{};
  Mask cycles = 0;
  std::array<unsigned, 8> epochs{};
  Simulation() {
    dut.system().Build();
    dut.system().Reset();
    for (auto port : requests)
      pins.*port = decltype(pins.task0)::known({});
  }
  void reset() {
    epochs.fill(0);
    if constexpr (PhysicalClock) {
      ClockOps<Inputs, true>::reset(pins, true);
      pins.command = decltype(pins.command)::known({});
      sample();
      commit();
      ClockOps<Inputs, true>::reset(pins, false);
    } else {
      pins.command = decltype(pins.command)::known({});
      dut.system().Reset();
      ++cycles;
    }
  }
  void edge(bool high) {
    ClockOps<Inputs, PhysicalClock>::clock(pins, high);
    dut.drive(pins);
    check(dut.system().Step() == gfsim::SimStepResult::Running,
          "simulation step failed");
  }
  Outputs sample() {
    edge(false);
    return dut.sample();
  }
  void commit() {
    if constexpr (PhysicalClock)
      edge(true);
    ++cycles;
  }
  void issue(Command cmd) {
    pins.command = decltype(pins.command)::known(cmd);
    check(!value(sample().result_1).faults.value(), "command rejected");
    commit();
    pins.command = decltype(pins.command)::known({});
  }
  void install(unsigned opcode, const Image &image) {
    Command cmd{};
    cmd.opcode = Bits<3>{opcode};
    cmd.kind = Bits<2>{1};
    for (unsigned n = 0; n < nodes; ++n) {
      unsigned index = 0;
      for (auto [start, window] : image.windows[n]) {
        cmd.node = Bits<6>{n};
        cmd.index = Bits<6>{index++};
        cmd.window = {Bits<32>{start}, Bits<32>{window.duration},
                      Bits<6>{window.source}, Bits<5>{window.ports}};
        issue(cmd);
      }
    }
    cmd.kind = Bits<2>{2};
    cmd.schedule = {Bits<nodes>{image.members}, Bits<32>{image.arm},
                    Bits<32>{image.deadline}};
    issue(cmd);
  }
};

using ActiveSimulation = Simulation<HasClock<pyc_dut::Inputs>::value>;

types::TaskRequest request(const Round &r, unsigned n) {
  auto &t = r.tasks[n];
  const auto &a = r.adds[n];
  return {
      Bits<1>{1},
      Bits<3>{r.opcode},
      Bits<3>{r.operation},
      Bits<3>{r.dtype},
      Bits<2 * nodes>{static_cast<Mask>(t.route),
                      static_cast<Mask>(t.route >> 64)},
      Bits<32>{t.src},
      Bits<32>{t.dst},
      Bits<32>{t.rows},
      Bits<32>{t.bytes},
      Bits<32>{t.src_stride},
      Bits<32>{t.dst_stride},
      Bits<32>{t.base},
      Bits<32>{t.capacity},
      Bits<32>{t.local},
      Bits<32>{r.expected[n]},
      {Bits<32>{a.lhs}, Bits<32>{a.rhs}, Bits<32>{a.dst}, Bits<32>{a.bytes}}};
}

template <class Sim>
void run_round(Sim &sim, const Round &r, const Image &image,
               Swimlanes *lanes, bool fail = false) {
  Trace trace(r, image);
  std::array<Monitor, nodes> monitors{};
  Statistics stats;
  auto &epoch = sim.epochs[r.opcode];
  Command launch{};
  launch.kind = Bits<2>{3};
  launch.schedule.members = Bits<nodes>{r.compute_members};
  auto members = r.participants();
  Mask bound = image.deadline;
  for (auto &a : r.adds)
    bound = std::max(bound, (Mask{a.bytes} + payload - 1) / payload);
  launch.opcode = Bits<3>{r.opcode};
  unsigned next_epoch = epoch == 255 ? 1 : epoch + 1;
  if (lanes)
    lanes->begin(sim.cycles, r.opcode, next_epoch);
  sim.issue(launch);
  Mask accepted = 0, done = 0;
  unsigned tick = 0;
  Bits<links> previous{};
  for (Mask cycle = 0; cycle < bound + 3 * nodes + 16; ++cycle) {
    for (unsigned n = 0; n < nodes; ++n) {
      bool offer = (members & bit(n)) && !(accepted & bit(n)) && cycle >= 3 * n;
      sim.pins.*requests[n] = decltype(sim.pins.task0)::known(
          offer ? request(r, n) : types::TaskRequest{});
    }
    auto out = sim.sample();
    auto domain = value(out.result_0);
    auto net = value(out.result_1);
    if (net.faults.value()) {
      unsigned first = std::countr_zero(net.faults.value());
      auto code = value(out.*statuses[first]).problem.value();
      const char *reasons[] = {"reservation conflict",
                               "invalid descriptor",
                               "stream",
                               "wrong epoch",
                               "range",
                               "segment gap",
                               "excess bytes",
                               "overflow"};
      check(fail && net.faults.value() == bit(1) && code == 0,
            std::string(domain.tick.value() >= image.deadline ? "timeout"
                                                              : reasons[code]) +
                " node=" + std::to_string(first) +
                " tick=" + std::to_string(domain.tick.value()));
      for (unsigned hold = 0; hold < 6; ++hold) {
        check(net.sent == Bits<links>{} && !net.injected.value() &&
                  !net.delivered.value(),
              "traffic after fault");
        sim.commit();
        auto frozen = sim.sample();
        net = value(frozen.result_1);
      }
      auto receiver = value(sim.sample().*statuses[1]);
      check(receiver.fault.value() && !receiver.done.value() &&
                net.faults.value() == bit(1),
            "fault not retained");
      std::cout << "PASS receive fault (+1 cycle) and freeze\n";
      return;
    }
    auto active = domain.pyc_72656c65617365.value();
    if (active)
      check(accepted == members && domain.seen.value() == members &&
                domain.tick.value() == tick,
            "misaligned launch or tick");
    auto event = active ? trace.at(r, tick++) : Event{};
    check(net.injected.value() == event.injected && net.sent == event.sent &&
              net.readable == previous &&
              net.delivered.value() == event.delivered,
          "traffic mismatch tick=" + std::to_string(domain.tick.value()) +
              " injected=" + std::to_string(net.injected.value()) +
              " expected=" + std::to_string(event.injected));
    previous = net.sent;
    stats.network(domain, net, image);
    if (lanes)
      lanes->network(sim.cycles, domain, net);
    for (unsigned n = 0; n < nodes; ++n) {
      auto s = value(out.*statuses[n]);
      bool accept =
          s.ready.value() && value(sim.pins.*requests[n]).valid.value();
      if (accept)
        accepted |= bit(n);
      if (!tick && (members & bit(n)))
        check(s.epoch.value() == epoch && !s.rx_posted.value(),
              "premature epoch or RX");
      bool inject = net.injected.value() & bit(n);
      bool sink = r.operation && !r.tasks[n].rows;
      if (lanes)
        lanes->node(sim.cycles, n, s, accept, inject,
                    net.delivered.value() & bit(n), sink);
      stats.node(s, monitors[n], r.tasks[n], inject, sink);
      check_compute(s, r.adds[n], active ? domain.tick.value() : 0);
      monitors[n].observe(s, r.tasks[n], inject, event.landing[n], sink);
      if (s.done.value()) {
        check(s.rx_posted.value() && s.epoch.value() == next_epoch &&
                  s.rx_bytes.value() == r.expected[n],
              "premature completion");
        done |= bit(n);
      }
    }
    if (domain.retire.value()) {
      check(!fail && tick && done == members && net.empty.value(),
            "premature retirement");
      if (lanes)
        lanes->retire(sim.cycles, image);
      epoch = next_epoch;
      sim.commit();
      stats.report(r.opcode, epoch, cycle + 1);
      return;
    }
    sim.commit();
  }
  throw std::runtime_error("round timeout");
}

void check_failure() {
  Round bad{1, 0, 0, 3};
  bad.tasks[0] = {0xe, 0, 0, 1, 4, 4, 4};
  Image image{3, arm, arm + 16};
  image.windows[0][arm + 1] = {0, 1, 1};
  image.windows[1][arm + 2] = {0, 16, 1};
  bad.tasks[1].base = 1;
  bad.tasks[1].capacity = 4;
  bad.expected[1] = 4;
  ActiveSimulation sim;
  sim.reset();
  sim.install(1, image);
  run_round(sim, bad, image, nullptr, true);
}
} // namespace

int main(int argc, char **argv) {
  try {
    if (argc == 2 && std::string(argv[1]) == "--check-fault") {
      check_failure();
      return 0;
    }
    std::filesystem::path tasks, calendar;
    const char *output = nullptr;
    for (int i = 1; i < argc; i += 2) {
      std::string_view option = argv[i];
      if (i + 1 < argc && option == "--case" && tasks.empty())
        tasks = std::filesystem::path(argv[i + 1]) / "workload.tsv";
      else if (i + 1 < argc && option == "--tasks" && tasks.empty())
        tasks = argv[i + 1];
      else if (i + 1 < argc && option == "--calreg" && calendar.empty())
        calendar = argv[i + 1];
      else if (i + 1 < argc && option == "--trace" && !output)
        output = argv[i + 1];
      else
        throw std::runtime_error(
            "usage: wse-task [--case dir | --tasks file] [--calreg file] "
            "[--trace file.json] | --check-fault");
    }
    if (tasks.empty())
      tasks = "workloads/ffn_allgather/workload.tsv";
    if (calendar.empty())
      calendar = tasks.parent_path() / "calreg.tsv";
    auto rounds = read_tasks(tasks.c_str());
    auto loads = read_calreg(calendar.c_str());
    validate_inputs(rounds, loads);
    std::optional<Swimlanes> lanes;
    if (output) {
      check(!std::filesystem::exists(output) ||
                (!std::filesystem::equivalent(tasks, output) &&
                 !std::filesystem::equivalent(calendar, output)),
            "trace would overwrite input");
      lanes.emplace(output);
    }
    auto start = std::chrono::steady_clock::now();
    ActiveSimulation sim;
    Mask setup_cycles = 0;
    unsigned load = 0;
    const Image local{};
    if (loads.empty()) {
      sim.reset();
      setup_cycles = sim.cycles;
    }
    for (unsigned i = 0; i < rounds.size(); ++i) {
      if (load < loads.size() && i + 1 == loads[load].first_round) {
        // The domain locks CalReg until reset. Reload only after retirement.
        auto before = sim.cycles;
        sim.reset();
        for (const auto &[opcode, image] : loads[load].images)
          sim.install(opcode, image);
        setup_cycles += sim.cycles - before;
        ++load;
      }
      auto &round = rounds[i];
      const Image &image =
          round.members ? loads[load - 1].images.at(round.opcode) : local;
      run_round(sim, round, image, lanes ? &*lanes : nullptr);
    }
    if (lanes)
      lanes->finish();
    double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
            .count();
    std::cout << "benchmark,wall_seconds," << seconds << ",cycles,"
              << sim.cycles << ",setup_cycles," << setup_cycles
              << ",cycles_per_second," << sim.cycles / seconds << '\n';
    std::cout << "PASS " << rows << "x" << cols << " Calendar, "
              << rounds.size() << " rounds, CalReg loads=" << loads.size()
              << '\n';
  } catch (const std::exception &e) {
    std::cerr << "FAIL " << e.what() << '\n';
    return 1;
  }
}
