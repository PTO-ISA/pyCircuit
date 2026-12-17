#pragma once

#include "calreg.hpp"
#include <array>
#include <fstream>
#include <string_view>

namespace fixture {

// Chrome trace event format. One synthetic microsecond represents one cycle.
// Labels are fixed and all workload fields in the JSON are numeric.
class Swimlanes {
  struct Lane {
    unsigned pid = 0, tid = 0;
    std::string_view name;
    Mask start = 0, duration = 0, address = 0, bytes = 0;
  };
  enum Detail {
    Read,
    ReadDone,
    TX,
    RX,
    Write,
    WriteDone,
    Calendar,
    Left,
    Right,
    AddIssue,
    AddWrite,
    AddDone,
    Details
  };
  std::ofstream file;
  unsigned round = 0, opcode = 0, epoch = 0;
  Mask start = 0, tick_zero = 0, next_cycle = 0;
  Lane rounds, domain;
  std::array<Lane, nodes> phases;
  std::array<std::array<Lane, Details>, nodes> detail;
  std::array<Lane, links> link;

  void metadata(unsigned pid, unsigned tid, const std::string &label) {
    file << "{\"ph\":\"M\",\"name\":\"" << (tid ? "thread" : "process")
         << "_name\",\"pid\":" << pid << ",\"tid\":" << tid
         << ",\"args\":{\"name\":\"" << label << "\"}}";
  }
  void label(Lane &lane, unsigned pid, unsigned slot, const std::string &name) {
    lane.pid = pid;
    lane.tid = pid * 1000 + slot;
    file << ",\n";
    metadata(pid, lane.tid, name);
  }

  void emit(Lane &lane, const Window *window = nullptr) {
    if (!lane.duration)
      return;
    file << ",\n{\"ph\":\"X\",\"cat\":\"wse\",\"name\":\"" << lane.name
         << "\",\"pid\":" << lane.pid << ",\"tid\":" << lane.tid
         << ",\"ts\":" << lane.start << ",\"dur\":" << lane.duration
         << ",\"args\":{\"round\":" << round << ",\"opcode\":" << opcode
         << ",\"epoch\":" << epoch << ",\"start_cycle\":" << lane.start
         << ",\"cycles\":" << lane.duration;
    if (lane.bytes)
      file << ",\"address\":" << lane.address << ",\"bytes\":" << lane.bytes;
    if (window)
      file << ",\"source\":" << window->source
           << ",\"ports\":" << window->ports;
    file << "}}";
    lane.duration = 0;
  }

  void interval(Lane &lane, Mask cycle, Mask duration, std::string_view name,
                const Window *window = nullptr) {
    lane.start = cycle;
    lane.name = name;
    lane.duration = duration;
    emit(lane, window);
  }

  // Keep just one open interval per lane, even for multi-MiB transfers.
  void record(Lane &lane, Mask cycle, std::string_view name,
              unsigned address = 0, unsigned bytes = 0) {
    if (lane.duration &&
        (lane.start + lane.duration != cycle || lane.name != name ||
         (bytes && lane.address + lane.bytes != address)))
      emit(lane);
    if (!lane.duration) {
      lane.name = name;
      lane.start = cycle;
      lane.address = address;
      lane.bytes = 0;
    }
    ++lane.duration;
    lane.bytes += bytes;
  }

public:
  explicit Swimlanes(const char *path) {
    file.open(path);
    check(file.good(), std::string("cannot open trace output: ") + path);
    file.exceptions(std::ios::badbit | std::ios::failbit);
    file << "{\"traceEvents\":[";
    metadata(1, 0, "WSE-Lite overview");
    label(rounds, 1, 1, "Rounds");
    label(domain, 1, 2, "Domain");
    constexpr const char *labels[] = {"Read request",
                                      "Read done",
                                      "TX",
                                      "RX",
                                      "Write request",
                                      "Write done",
                                      "Calendar (planned)",
                                      "ADD read A",
                                      "ADD read B",
                                      "ADD issue",
                                      "ADD write",
                                      "ADD done"};
    unsigned edge = 0;
    for (unsigned n = 0; n < nodes; ++n) {
      std::string name = "Node " + std::to_string(n);
      label(phases[n], 1, 3 + n, name);
      file << ",\n";
      metadata(n + 2, 0,
               name + " (" + std::to_string(n / cols) + "," +
                   std::to_string(n % cols) + ")");
      for (unsigned i = 0; i < Details; ++i)
        label(detail[n][i], n + 2, 1 + i, labels[i]);
      // The mesh bit vector is ordered by (source, destination).
      for (unsigned dst = 0; dst < nodes; ++dst)
        if (port(n, dst))
          label(link.at(edge++), n + 2, Details + 1 + dst,
                "Link " + std::to_string(n) + " -> " + std::to_string(dst));
    }
    check(edge == links, "unexpected number of mesh links");
  }

  void begin(Mask cycle, unsigned op, unsigned tag) {
    ++round;
    opcode = op;
    epoch = tag;
    if (cycle > next_cycle)
      interval(rounds, next_cycle, cycle - next_cycle, "Reset and install");
    interval(rounds, cycle, 1, "Launch");
    start = cycle + 1;
  }

  void network(Mask cycle, const align::DomainStatus &state,
               const mesh::NetworkStatus &net) {
    constexpr std::array names = {"Barrier", "Prepare", "Run", "Retire",
                                  "Fault"};
    record(domain, cycle, names.at(state.phase.value()));
    if (state.phase.value() == 1 && state.tick.value() == 0)
      tick_zero = cycle;
    for (unsigned i = 0; i < links; ++i)
      if (net.sent.word(i / 64) & bit(i % 64))
        record(link[i], cycle, "Forward");
  }

  void node(Mask cycle, unsigned n, const node::NodeStatus &s, bool accepted,
            bool injected, bool delivered, bool sink) {
    constexpr std::array names = {"Accept", "Report", "Wait", "Post RX",
                                  "Run",    "Drain",  "Done", "Fault"};
    if (accepted || s.phase.value())
      record(phases[n], cycle,
             s.comm_done.value() && !s.done.value()
                 ? "Wait ADD"
                 : names.at(s.phase.value()));
    auto &lanes = detail[n];
    auto memory = [&](Detail i, const char *name, const types::Access &access) {
      if (access.valid.value())
        record(lanes[i], cycle, name, access.addr.value(), access.size.value());
    };
    memory(Read, "Read request", s.read_req);
    memory(ReadDone, sink ? "Reduce input" : "Read done", s.read_done);
    memory(Write, "Write request", s.write_req);
    memory(WriteDone, "Write done", s.write_done);
    memory(Left, "ADD read A", s.compute.lhs);
    memory(Right, "ADD read B", s.compute.rhs);
    memory(AddIssue, "ADD issue", s.compute.issue);
    memory(AddWrite, "ADD write", s.compute.write_req);
    memory(AddDone, "ADD done", s.compute.write_done);
    if (injected)
      record(lanes[TX], cycle, "Inject");
    if (delivered)
      record(lanes[RX], cycle, "Deliver");
  }

  void retire(Mask cycle, const Image &image) {
    next_cycle = cycle + 1;
    interval(rounds, start, next_cycle - start, "Round");
    emit(domain);
    for (unsigned n = 0; n < nodes; ++n) {
      emit(phases[n]);
      for (auto &lane : detail[n])
        emit(lane);
      // The retire sample follows the last active Calendar tick.
      for (auto &[tick, window] : image.windows[n]) {
        Mask at = tick_zero + tick;
        if (at >= cycle)
          break;
        interval(detail[n][Calendar], at,
                 std::min<Mask>(window.duration, cycle - at), "Reserved",
                 &window);
      }
    }
    for (auto &lane : link)
      emit(lane);
  }

  void finish() {
    file << "]}\n";
    file.close();
  }
};
} // namespace fixture
