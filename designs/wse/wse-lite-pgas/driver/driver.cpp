#include "checker.hpp"
#include "replay.hpp"
#include <chrono>
#include <optional>

namespace {
using namespace wse;
using gfsim::Bits;

auto level(bool high) { return gfsim::wire<Bits<1>>::known(Bits<1>{high}); }

struct Simulation {
  pyc_dut dut;
  Inputs pins{};
  Mask cycles = 0;

  Simulation() {
    dut.system().Build();
    dut.system().Reset();
    for (auto port : requests)
      pins.*port = decltype(pins.task0)::known({});
    pins.pyc_7079635f727374 = level(true);
    edge(false);
    commit();
    pins.pyc_7079635f727374 = level(false);
  }
  void edge(bool high) {
    pins.pyc_7079635f636c6b = level(high);
    dut.drive(pins);
    check(dut.system().Step() == gfsim::SimStepResult::Running,
          "simulation step failed");
  }
  void commit() {
    edge(true);
    ++cycles;
  }
};

void run(Simulation &sim, Replay &program, Swimlanes *trace) {
  std::array<Add, nodes> adds{};
  std::array<Mask, nodes> add_start{};
  PgasMonitor transfers;
  Mask issued = 0, stalls = 0, hops = 0, gets = 0, puts = 0, added = 0,
       reads = 0, writes = 0, idle = 0;
  for (;;) {
    for (unsigned n = 0; n < nodes; ++n)
      sim.pins.*requests[n] =
          decltype(sim.pins.task0)::known(program.inputs(n));
    sim.edge(false);
    auto out = sim.dut.sample();
    bool finished = !program.pending();
    bool progress = false;
    std::array<node::NodeStatus, nodes> status{};
    for (unsigned n = 0; n < nodes; ++n) {
      auto &s = status[n];
      check((out.*statuses[n]).isFullyKnown(), "unknown Core status");
      s = (out.*statuses[n]).value();
      const auto &pg = s.pgas;
      transfers.observe(n, pg);
      if (adds[n].bytes) {
        auto elapsed = sim.cycles - add_start[n];
        check_compute(s, adds[n], unsigned(elapsed + 1));
        if (!s.computing.value()) {
          check(elapsed > 7 + (adds[n].bytes - 1) / payload,
                "early ADD completion");
          adds[n] = {};
        }
      }
      if (s.computing.value() || pg.outstanding.value() || pg.queued.value() ||
          pg.serving.value())
        finished = false;
      if (trace)
        trace->node(sim.cycles, n, s);
      const auto &f = pg.sent;
      if (f.port.value()) {
        unsigned dest = f.packet.dest.value();
        unsigned dir = dest % cols > n % cols   ? 2
                       : dest % cols < n % cols ? 4
                       : dest < n               ? 1
                       : dest > n               ? 3
                                                : 5;
        check(dest < nodes && dir == f.port.value(), "incorrect XY routing");
        if (dir != 5) {
          unsigned neighbor = dir == 2   ? n + 1
                              : dir == 4 ? n - 1
                              : dir == 1 ? n - cols
                                         : n + cols;
          if (trace)
            trace->hop(sim.cycles, n, dir, neighbor,
                       f.packet.kind.value() >= 2);
          ++hops;
        }
        progress = true;
      }
      stalls += pg.stalled.value();
      auto bytes = [](const types::Access &a) {
        return a.valid.value() ? a.size.value() : 0;
      };
      reads += bytes(pg.get_read) + bytes(pg.put_read);
      writes += bytes(pg.get_done) + bytes(pg.put_done);
      added += bytes(s.compute.write_done);
      progress |= s.compute.write_done.valid.value() ||
                  pg.get_done.valid.value() || pg.put_done.valid.value();
      const auto &row = s.dma.selected;
      if (row.kind.value() == Compute) {
        const auto &a = row.add;
        adds[n] = {unsigned(a.lhs.value()), unsigned(a.rhs.value()),
                   unsigned(a.dst.value()), unsigned(a.length.value())};
        add_start[n] = sim.cycles;
      } else if (pg.launched.value()) {
        const bool put = row.kind.value() == Put;
        transfers.issue(n, put, row.peer.value(), row.local_addr.value(),
                        row.remote_addr.value(), row.length.value(),
                        row.slot.value());
        (put ? puts : gets) += row.length.value();
      } else
        continue;
      progress = true;
      ++issued;
    }
    if (finished)
      break;
    progress |= program.advance(sim.cycles, status, trace);
    idle = progress ? 0 : idle + 1;
    if (idle >= 64)
      throw std::runtime_error(program.blocked());
    sim.commit();
  }
  check(reads == gets + puts && writes == reads, "incomplete PGAS transfer");
  program.report();
  std::cout << "mesh,issued_rows_and_adds," << issued << ",get_bytes," << gets
            << ",put_bytes," << puts << ",pgas_hops," << hops
            << ",pgas_stall_node_cycles," << stalls << ",add_bytes," << added
            << '\n';
}
} // namespace

int main(int argc, char **argv) {
  try {
    Replay replay(std::cin);
    std::optional<Swimlanes> trace;
    if (argc == 3 && std::string_view(argv[1]) == "--trace")
      trace.emplace(argv[2]);
    else
      check(argc == 1, "expected [--trace file]");
    auto start = std::chrono::steady_clock::now();
    Simulation sim;
    auto setup = sim.cycles;
    run(sim, replay, trace ? &*trace : nullptr);
    if (trace)
      trace->finish();
    double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
            .count();
    std::cout << "benchmark,wall_seconds," << seconds << ",cycles,"
              << sim.cycles << ",setup_cycles," << setup
              << ",cycles_per_second," << sim.cycles / seconds << '\n';
  } catch (const std::exception &e) {
    std::cerr << "FAIL " << e.what() << '\n';
    return 1;
  }
}
