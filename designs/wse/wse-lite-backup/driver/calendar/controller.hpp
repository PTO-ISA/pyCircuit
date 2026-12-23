#pragma once

#include "../swimlanes.hpp"
#include "statistics.hpp"
#include <deque>
#include <optional>

namespace wse::cal {
using Command = align::CalendarCommand;

template <class Wire> auto sample(const Wire &v) {
  check(v.isFullyKnown(), "unknown Calendar output");
  return v.value();
}

// CalReg is a separate input image. A change of image affects only the
// collective domain, never the PCs, in-flight PGAS requests or Sync SRAM.
class Controller {
  std::vector<Round> rounds;
  std::vector<Load> loads;
  std::deque<Command> commands;
  std::array<unsigned, 8> epochs{};
  unsigned index = 0, load = 0, tick = 0;
  Mask accepted = 0, done = 0, start = 0;
  std::array<Monitor, nodes> monitors{};
  Statistics stats{};
  std::optional<Trace> reference;
  Bits<links> previous{};
  Image local{};
  bool expect_fault = false;
  unsigned frozen = 0;

  const Image &image() const {
    const auto &r = rounds.at(index);
    return r.local_only() ? local : loads.at(load - 1).images.at(r.opcode);
  }

  void install(unsigned opcode, const Image &table) {
    Command cmd{};
    cmd.opcode = Bits<3>{opcode};
    cmd.kind = Bits<3>{1};
    for (unsigned n = 0; n < nodes; ++n) {
      unsigned slot = 0;
      cmd.node = Bits<6>{n};
      for (auto [time, window] : table.windows[n]) {
        cmd.index = Bits<6>{slot++};
        cmd.window = {Bits<32>{time}, Bits<32>{window.duration},
                      Bits<6>{window.source}, Bits<5>{window.ports}};
        commands.push_back(cmd);
      }
      // Terminate shorter tables on reload, including newly idle routers.
      if (load && slot < 64) {
        cmd.index = Bits<6>{slot};
        cmd.window = {};
        commands.push_back(cmd);
      }
    }
    cmd.kind = Bits<3>{2};
    cmd.schedule = {Bits<nodes>{table.members}, Bits<32>{table.arm},
                    Bits<32>{table.deadline}};
    commands.push_back(cmd);
  }

  void prepare() {
    if (finished())
      return;
    if (load < loads.size() && loads[load].first_round == index + 1) {
      if (load) {
        Command clear{};
        clear.kind = Bits<3>{4};
        commands.push_back(clear);
      }
      for (const auto &[opcode, table] : loads[load].images)
        install(opcode, table);
      ++load;
    }
    auto &r = rounds[index];
    Command launch{};
    launch.kind = Bits<3>{3};
    launch.opcode = Bits<3>{r.opcode};
    launch.schedule.members = Bits<nodes>{r.local_only() ? r.members : 0};
    commands.push_back(launch);
    reference.emplace(r, image());
    monitors = {};
    stats = {};
    tick = 0;
    accepted = done = 0;
  }

public:
  bool finished() const { return index == rounds.size(); }
  unsigned number() const { return index + 1; }
  const std::vector<Round> &descriptors() const { return rounds; }

  void load_program(std::vector<Round> program, std::istream &calreg,
                    bool inject_fault) {
    rounds = std::move(program);
    loads = read_calreg(calreg);
    validate_inputs(rounds, loads);
    // Exercise the hardware range check after validating the original program.
    if (inject_fault) {
      check(!rounds.empty() && rounds.front().expected[1],
            "expected Core 1 receiver");
      ++rounds.front().tasks[1].base;
      expect_fault = true;
    }
    prepare();
  }

  void drive(Inputs &pins) const {
    const Command cmd = commands.empty() ? Command{} : commands.front();
    pins.command = decltype(pins.command)::known(cmd);
    for (unsigned n = 0; n < nodes; ++n) {
      types::TaskRequest req{};
      if (!finished() && (rounds[index].members & bit(n))) {
        const auto &r = rounds[index];
        const auto &t = r.tasks[n];
        req = {Bits<1>{1},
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
               Bits<32>{r.total[n]},
               Bits<1>{bool(r.fences & bit(n))}};
      }
      pins.*requests[n] = decltype(pins.collective0)::known(req);
    }
  }

  bool observe(const Outputs &out, const Inputs &pins, Mask cycle,
               Swimlanes *lanes) {
    auto net = sample(out.result_41);
    auto domain = sample(out.result_40);
    if (net.faults.value()) {
      unsigned first = std::countr_zero(net.faults.value());
      auto receiver = sample(out.*statuses.at(first));
      check(expect_fault && net.faults.value() == bit(1) &&
                (frozen ? receiver.fault.value() && !receiver.done.value() &&
                              !receiver.rx_bytes.value()
                        : receiver.problem.value() == 4) &&
                net.sent == Bits<links>{} && !net.injected.value() &&
                !net.delivered.value(),
            "Calendar fault at core " + std::to_string(first) + " tick " +
                std::to_string(domain.tick.value()) + " code " +
                std::to_string(receiver.problem.value()));
      ++frozen;
      return true;
    }
    if (finished())
      return false;
    auto &r = rounds[index];
    auto &epoch = epochs[r.opcode];
    unsigned tag = epoch == 255 ? 1 : epoch + 1;
    if (!commands.empty()) {
      if (commands.front().kind.value() == 3) {
        start = cycle + 1;
        if (lanes)
          lanes->begin(cycle);
      }
      commands.pop_front();
      return true;
    }
    bool active = domain.pyc_72656c65617365.value();
    if (active)
      check(accepted == r.members && domain.seen.value() == accepted &&
                domain.tick.value() == tick,
            "misaligned launch");
    auto event = active ? reference->at(r, tick++) : Event{};
    check(net.injected.value() == event.injected && net.sent == event.sent &&
              net.readable == previous &&
              net.delivered.value() == event.delivered,
          "Calendar traffic mismatch at tick " +
              std::to_string(domain.tick.value()));
    previous = net.sent;
    stats.network(domain, net, image());
    if (lanes)
      lanes->network(cycle, domain);
    for (unsigned n = 0; n < nodes; ++n) {
      auto s = sample(out.*statuses[n]);
      auto head = sample(pins.*wse::requests[n]).pe0.ctrl;
      bool accept = s.ready.value() && head.kind.value() == 5 &&
                    head.offset.value() == number();
      if (accept)
        accepted |= bit(n);
      if (!tick && (r.members & bit(n)))
        check(s.epoch.value() == epoch && !s.rx_posted.value(),
              "premature epoch");
      bool inject = net.injected.value() & bit(n);
      bool sink = r.operation && !r.tasks[n].rows;
      if (lanes)
        lanes->calendar_node(cycle, n, s, accept, inject,
                             net.delivered.value() & bit(n), sink);
      stats.node(s, monitors[n], r.tasks[n], inject, sink);
      monitors[n].observe(s, r.tasks[n], inject, event.landing[n], sink);
      if (s.done.value()) {
        check(s.rx_posted.value() && s.epoch.value() == tag &&
                  s.rx_bytes.value() == r.expected[n],
              "premature completion");
        done |= bit(n);
      }
    }
    if (domain.retire.value()) {
      check(!expect_fault && tick && done == r.members && net.empty.value(),
            "premature retirement");
      if (lanes)
        lanes->retire(cycle, image());
      epoch = tag;
      stats.report(r.opcode, epoch, cycle + 1 - start);
      ++index;
      prepare();
      return true;
    }
    // Once the window has closed, an unfinished PE fence must not hide
    // an unresolved instruction dependency from the progress monitor.
    return active && tick <= image().deadline;
  }
  bool frozen_ok() const { return frozen == 7; }
};
} // namespace wse::cal
