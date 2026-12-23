#pragma once

#include "workload.hpp"
#ifndef WSE_CORE_ONLY
#include "calendar/calreg.hpp"
#endif
#include <array>
#include <fstream>
#include <string_view>

namespace wse {

// Chrome trace event format. One synthetic microsecond represents one cycle.
// PTO operands are serialized once by the JSON reader.
class Swimlanes {
  struct Lane {
    unsigned pid = 0, tid = 0;
    std::string_view name;
    Mask start = 0, duration = 0, address = 0, bytes = 0;
    unsigned round = 0;
  };
  enum Detail {
    Remote,
    Service,
    Queued,
    PutRead,
    GetRead,
    PutDone,
    GetDone,
    Packet,
    Details
  };
  std::ofstream file;
  std::array<std::array<Lane, Details>, nodes> detail{};
  std::array<std::array<Lane, 4>, nodes> link{};
  std::array<std::array<Lane, pes + tags>, nodes> replay_lanes{};

#ifndef WSE_CORE_ONLY
  enum CalendarDetail {
    Read,
    ReadDone,
    TX,
    RX,
    Write,
    WriteDone,
    Calendar,
    CalDetails
  };
  unsigned round = 0;
  Mask start = 0, tick_zero = 0, next_cycle = 0;
  Lane rounds, domain;
  std::array<Lane, nodes> phases{};
  std::array<std::array<Lane, CalDetails>, nodes> collective{};
#endif

  void operation(unsigned n, unsigned index, const std::string &label_text,
                 const std::string &name, Mask id, Mask first, Mask duration,
                 Mask bytes, int offset, unsigned value, unsigned group) {
    auto &lane = replay_lanes[n][index];
    if (!lane.pid)
      label(lane, n + 2, Details + 5 + index, label_text);
    file << ",\n{\"ph\":\"X\",\"cat\":\"pypto\",\"name\":\"" << name
         << "\",\"pid\":" << lane.pid << ",\"tid\":" << lane.tid
         << ",\"ts\":" << first << ",\"dur\":" << duration
         << ",\"args\":{\"core_id\":" << n
         << ",\"pe_id\":" << (index < pes ? index : (index - pes) / 2)
         << ",\"start_cycle\":" << first << ",\"cycles\":" << duration;
    if (index >= pes || name == "DMA_GET" || name == "DMA_PUT" ||
        name == "WAIT_EVENT" || name == "RELEASE_EVENT")
      file << ",\"request_id\":" << id;
    if (index >= pes) {
      file << ",\"slot\":" << (index - pes) << ",\"bytes\":" << bytes;
      if (offset >= 0)
        file << ",\"notify_offset\":" << offset
             << ",\"notify_value\":" << value;
    }
    if (name == "SIGNAL" || name == "WAIT_FLAG" || name == "External WAIT_FLAG")
      file << ",\"offset\":" << offset << ",\"value\":" << value;
    if (name.starts_with("CALENDAR_"))
      file << ",\"round_id\":" << offset;
    if (name == "BARRIER")
      file << ",\"group\":" << group;
    file << "}}";
  }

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

  void emit(Lane &lane, int source = -1, unsigned ports = 0) {
    if (!lane.duration)
      return;
    file << ",\n{\"ph\":\"X\",\"cat\":\"wse\",\"name\":\"" << lane.name
         << "\",\"pid\":" << lane.pid << ",\"tid\":" << lane.tid
         << ",\"ts\":" << lane.start << ",\"dur\":" << lane.duration
         << ",\"args\":{\"start_cycle\":" << lane.start
         << ",\"cycles\":" << lane.duration;
    if (source >= 0)
      file << ",\"source\":" << source << ",\"ports\":" << ports;
    if (lane.round)
      file << ",\"round\":" << lane.round;
    if (lane.bytes)
      file << ",\"address\":" << lane.address << ",\"bytes\":" << lane.bytes;
    file << "}}";
    lane.duration = 0;
  }

  // Keep just one open interval per lane, even for multi-MiB transfers.
  void record(Lane &lane, Mask cycle, std::string_view name,
              unsigned address = 0, unsigned bytes = 0, unsigned seq = 0) {
    if (lane.duration &&
        (lane.start + lane.duration != cycle || lane.name != name ||
         lane.round != seq || (bytes && lane.address + lane.bytes != address)))
      emit(lane);
    if (!lane.duration) {
      lane.round = seq;
      lane.name = name;
      lane.start = cycle;
      lane.address = address;
      lane.bytes = 0;
    }
    ++lane.duration;
    lane.bytes += bytes;
  }

public:
  Swimlanes(const char *path, unsigned first_core) {
    file.open(path);
    check(file.good(), std::string("cannot open trace output: ") + path);
    file.exceptions(std::ios::badbit | std::ios::failbit);
    file << "{\"traceEvents\":[";
    constexpr std::array labels = {
        "PGAS initiator",   "PGAS responder", "PGAS stall",     "PUT read",
        "GET service read", "PUT write done", "GET write done", "PGAS switch"};
    static_assert(labels.size() == Details);
    for (unsigned n = first_core; n < first_core + requests.size(); ++n) {
      if (n != first_core)
        file << ",\n";
      metadata(n + 2, 0,
               "Core " + std::to_string(n) + " (" + std::to_string(n / cols) +
                   "," + std::to_string(n % cols) + ")");
      for (unsigned i = 0; i < Details; ++i)
        label(detail[n][i], n + 2, i + 1, labels[i]);
    }
  }

  void node(Mask cycle, unsigned n, const core::CoreStatus &s) {
    auto &lanes = detail[n];
    auto memory = [&](Detail i, const char *name, const types::Access &access) {
      if (access.valid.value())
        record(lanes[i], cycle, name, access.addr.value(), access.size.value());
    };
    const auto &p = s.pgas;
    if (p.outstanding.value())
      record(lanes[Remote], cycle, "Outstanding");
    if (p.serving.value())
      record(lanes[Service], cycle, "Serving");
    if (p.stalled.value())
      record(lanes[Queued], cycle, "Blocked");
    if (p.sent.port.value()) {
      constexpr std::array packets = {"GET request", "PUT data", "GET response",
                                      "PUT ACK"};
      record(lanes[Packet], cycle, packets.at(p.sent.packet.kind.value()));
    }
    memory(PutRead, "PUT read", p.put_read);
    memory(GetRead, "GET service read", p.get_read);
    memory(PutDone, "PUT write done", p.put_done);
    memory(GetDone, "GET write done", p.get_done);
  }

  void pe(unsigned n, unsigned pe, const std::string &name, Mask id, Mask start,
          Mask end, unsigned offset, unsigned value, unsigned group) {
    operation(n, pe, "PE " + std::to_string(pe), name, id, start,
              end - start + 1, 0, offset, value, group);
  }
  void pto(unsigned n, unsigned pe, std::string_view name, const char *unit,
           const pe::Token &done, Mask cycle, const std::string &record) {
    auto &lane = replay_lanes[n][pe];
    if (!lane.pid)
      label(lane, n + 2, Details + 5 + pe, "PE " + std::to_string(pe));
    file << ",\n{\"ph\":\"X\",\"cat\":\"pto\",\"name\":\"" << name
         << "\",\"pid\":" << lane.pid << ",\"tid\":" << lane.tid
         << ",\"ts\":" << cycle - 1 << ",\"dur\":1,\"args\":{\"core_id\":" << n
         << ",\"pe_id\":" << pe << ",\"seq\":" << done.ticket.value() - 1
         << ",\"shared_access\":" << done.shared.value() << ",\"unit\":\""
         << unit << "\",\"start_cycle\":" << cycle - 1
         << ",\"complete_cycle\":" << cycle << ",\"instruction\":" << record
         << "}}";
  }
  void dma(unsigned n, unsigned tag, const std::string &name, Mask id,
           Mask start, Mask end, Mask bytes, int notify, unsigned value) {
    operation(n, pes + tag, "DMA slot " + std::to_string(tag), name, id, start,
              end - start, bytes, notify, value, 0);
  }

  void hop(Mask cycle, unsigned n, unsigned dir, unsigned neighbor,
           std::string_view name, unsigned seq = 0) {
    auto &lane = link[n][dir - 1];
    if (!lane.pid)
      label(lane, n + 2, Details + dir,
            "Link " + std::to_string(n) + " -> " + std::to_string(neighbor));
    record(lane, cycle, name, 0, 0, seq);
  }

#ifndef WSE_CORE_ONLY
  void interval(Lane &lane, Mask cycle, Mask duration, std::string_view name,
                const cal::Window *window = nullptr) {
    lane.start = cycle;
    lane.name = name;
    lane.duration = duration;
    lane.round = round;
    emit(lane, window ? int(window->source) : -1, window ? window->ports : 0);
  }
  void begin(Mask cycle) {
    if (!round) {
      file << ",\n";
      metadata(1, 0, "WSE-Lite Calendar");
      label(rounds, 1, 1, "Rounds");
      label(domain, 1, 2, "Domain");
      constexpr std::array labels = {
          "Read request", "Read done",         "TX", "RX", "Write request",
          "Write done",   "Calendar (planned)"};
      for (unsigned n = 0; n < nodes; ++n) {
        label(phases[n], 1, 3 + n, "Core " + std::to_string(n));
        for (unsigned i = 0; i < CalDetails; ++i)
          label(collective[n][i], n + 2, 100 + i, labels[i]);
      }
    }
    ++round;
    if (cycle > next_cycle)
      interval(rounds, next_cycle, cycle - next_cycle, "CalReg install");
    interval(rounds, cycle, 1, "Launch");
    start = cycle + 1;
  }

  void network(Mask cycle, const align::DomainStatus &state) {
    constexpr std::array names = {"Barrier", "Prepare", "Run", "Retire",
                                  "Fault"};
    record(domain, cycle, names.at(state.phase.value()), 0, 0, round);
    if (state.phase.value() == 1 && state.tick.value() == 0)
      tick_zero = cycle;
  }

  void calendar_node(Mask cycle, unsigned n, const node::NodeStatus &s,
                     bool accepted, bool injected, bool delivered, bool sink) {
    constexpr std::array names = {"Accept", "Report", "Wait", "Post RX",
                                  "Run",    "Drain",  "Done", "Fault"};
    if (accepted || s.phase.value())
      record(phases[n], cycle,
             s.comm_done.value() && !s.done.value() ? "Wait ADD"
                                                    : names.at(s.phase.value()),
             0, 0, round);
    auto &lanes = collective[n];
    auto memory = [&](CalendarDetail i, const char *name,
                      const types::Access &access) {
      if (access.valid.value())
        record(lanes[i], cycle, name, access.addr.value(), access.size.value(),
               round);
    };
    memory(Read, "Read request", s.read_req);
    memory(ReadDone, sink ? "Reduce input" : "Read done", s.read_done);
    memory(Write, "Write request", s.write_req);
    memory(WriteDone, "Write done", s.write_done);
    if (injected)
      record(lanes[TX], cycle, "Inject", 0, 0, round);
    if (delivered)
      record(lanes[RX], cycle, "Deliver", 0, 0, round);
  }

  void retire(Mask cycle, const cal::Image &image) {
    next_cycle = cycle + 1;
    interval(rounds, start, next_cycle - start, "Round");
    emit(domain);
    for (unsigned n = 0; n < nodes; ++n) {
      emit(phases[n]);
      for (auto &lane : collective[n])
        emit(lane);
      // The retire sample follows the last active Calendar tick.
      for (auto &[tick, window] : image.windows[n]) {
        Mask at = tick_zero + tick;
        if (at >= cycle)
          break;
        interval(collective[n][Calendar], at,
                 std::min<Mask>(window.duration, cycle - at), "Reserved",
                 &window);
      }
    }
  }

#endif
  void finish() {
    for (auto &node : detail)
      for (auto &lane : node)
        emit(lane);
    for (auto &ports : link)
      for (auto &lane : ports)
        emit(lane);
    file << "]}\n";
    file.close();
  }
};
} // namespace wse
