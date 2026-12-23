#include "checker.hpp"
#include "replay.hpp"
#ifdef WSE_CORE_ONLY
#include "peer.hpp"
#else
#include "calendar/controller.hpp"
#endif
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
  SyncSram sync;

  unsigned first;
#ifdef WSE_CORE_ONLY
  Peer peer;
#else
  cal::Controller calendar;
#endif

  explicit Simulation(unsigned first_core) : first(first_core) {
#ifdef WSE_CORE_ONLY
    pins.own = decltype(pins.own)::known(Bits<6>{first});
    pins.net = decltype(pins.net)::known({});
#else
    calendar.drive(pins);
#endif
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
    sync.commit();
    ++cycles;
  }
};

void run(Simulation &sim, Replay &program, Swimlanes *trace) {
#ifndef WSE_CORE_ONLY
  PgasMonitor transfers;
#endif
  Mask issued = 0, stalls = 0, hops = 0, gets = 0, puts = 0, reads = 0,
       writes = 0, idle = 0;
  std::array<core::CoreStatus, nodes> status{};
  for (;;) {
    for (unsigned i = 0; i < requests.size(); ++i)
      sim.pins.*requests[i] = decltype(sim.pins.task0)::known(
          program.inputs(sim.first + i, status[sim.first + i], sim.sync));
#ifdef WSE_CORE_ONLY
    sim.pins.net = decltype(sim.pins.net)::known(sim.peer.next());
#else
    if (!sim.calendar.descriptors().empty())
      sim.calendar.drive(sim.pins);
#endif
    sim.edge(false);
    auto out = sim.dut.sample();
#ifdef WSE_CORE_ONLY
    check(out.result_0.isFullyKnown(), "unknown Core injection");
    sim.peer.accept(out.result_0.value());
#endif
    bool finished = true;
    bool progress = false;
#ifndef WSE_CORE_ONLY
    auto round = sim.calendar.number();
    progress = sim.calendar.observe(out, sim.pins, sim.cycles, trace);
    if (sim.calendar.frozen_ok()) {
      std::cout << "PASS receive range fault and freeze\n";
      return;
    }
    finished = sim.calendar.finished();
    auto sent = out.result_41.value().sent;
    unsigned edge = 0;
#endif
    for (unsigned i = 0; i < statuses.size(); ++i) {
      unsigned n = sim.first + i;
      auto &s = status[n];
      check((out.*statuses[i]).isFullyKnown(), "unknown Core status");
      s = (out.*statuses[i]).value();
      const auto &pg = s.pgas;
      progress |= program.observe(n, s, sim.cycles, trace);
      finished &= bool(s.done.value());
      for (auto port : engines) {
        const auto &store = (s.*port).store;
        if (store.valid.value())
          sim.sync.write(store.offset.value(), store.value.value());
      }
      for (auto port : completions) {
        const auto &store = s.dma.*port;
        if (store.notify.value())
          sim.sync.write(store.offset.value(), store.value.value());
      }
#ifndef WSE_CORE_ONLY
      transfers.observe(n, pg);
#else
      progress |= out.result_0.value().req_valid.value();
#endif
      if (trace)
        trace->node(sim.cycles, n, s);
      if (pg.sent.port.value()) {
        check(pg.sent.port.value() == 5 && pg.sent.packet.dest.value() == n,
              "invalid ejection");
        progress = true;
      }
#ifndef WSE_CORE_ONLY
      unsigned req = pg.requests.value(), rsp = pg.responses.value();
      check(!(req & rsp), "two PGAS packets on one link");
      // Match the hardware bit vector's sorted (source,destination) order.
      for (unsigned dir : {1u, 4u, 2u, 3u}) {
        if ((dir == 1 && n < cols) || (dir == 4 && n % cols == 0) ||
            (dir == 2 && n % cols == cols - 1) ||
            (dir == 3 && n >= nodes - cols))
          continue;
        bool reserved = sent.word(edge / 64) & bit(edge % 64);
        ++edge;
        unsigned port = bit(dir - 1);
        if (!reserved && !((req | rsp) & port))
          continue;
        check(!reserved || !((req | rsp) & port),
              "PGAS collided with Calendar");
        unsigned neighbor = dir == 1   ? n - cols
                            : dir == 4 ? n - 1
                            : dir == 2 ? n + 1
                                       : n + cols;
        if (trace)
          trace->hop(sim.cycles, n, dir, neighbor,
                     reserved       ? "Forward"
                     : (rsp & port) ? "PGAS response"
                                    : "PGAS request",
                     reserved ? round : 0);
        if (!reserved) {
          transfers.hop(n, dir, bool(rsp & port));
          ++hops;
        }
        progress = true;
      }
#endif
      stalls += pg.stalled.value();
      auto bytes = [](const types::Access &a) {
        return a.valid.value() ? a.size.value() : 0;
      };
      reads += bytes(pg.get_read) + bytes(pg.put_read);
      writes += bytes(pg.get_done) + bytes(pg.put_done);
      progress |= pg.get_done.valid.value() || pg.put_done.valid.value();
      if (!pg.launched.value())
        continue;
      const auto &row = s.dma.selected;
      const bool put = row.kind.value() == Put;
#ifndef WSE_CORE_ONLY
      transfers.issue(n, put, row.peer.value(), row.local_addr.value(),
                      row.remote_addr.value(), row.length.value(),
                      row.slot.value());
#endif
      (put ? puts : gets) += row.length.value();
      progress = true;
      ++issued;
    }
    if (finished)
      break;
    idle = progress ? 0 : idle + 1;
    if (idle >= 64)
      throw std::runtime_error(program.blocked(status));
    sim.commit();
  }
#ifdef WSE_CORE_ONLY
  check(reads == puts && writes == gets, "incomplete local DMA");
  std::cout << "core,id," << sim.first << ",remote_responses,synthetic\n";
#else
  transfers.verify_paths();
  check(reads == gets + puts && writes == reads, "incomplete PGAS transfer");
#endif
  program.report();
  std::cout << "mesh,issued_dma_rows," << issued << ",get_bytes," << gets
            << ",put_bytes," << puts << ",pgas_hops," << hops
            << ",pgas_stall_node_cycles," << stalls << '\n';
}
} // namespace

int main(int argc, char **argv) {
  try {
    unsigned first = 0;
#ifdef WSE_CORE_ONLY
    check(argc >= 3 && std::string_view(argv[1]) == "--core-id",
          "expected --core-id N");
    first = std::stoul(argv[2]);
    check(first < nodes, "invalid Core");
    argv += 2;
    argc -= 2;
#endif
    Replay replay(std::cin, first);
    Simulation sim(first);
#ifndef WSE_CORE_ONLY
    bool fault = argc == 2 && std::string_view(argv[1]) == "--check-fault";
    if (fault)
      --argc;
    sim.calendar.load_program(replay.calendar_rounds(), std::cin, fault);
#endif
    std::optional<Swimlanes> trace;
    if (argc == 3 && std::string_view(argv[1]) == "--trace")
      trace.emplace(argv[2], first);
    else
      check(argc == 1, "expected [--trace file]");
    auto start = std::chrono::steady_clock::now();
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
