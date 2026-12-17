#pragma once

#include "calreg.hpp"

namespace fixture {
using gfsim::Bits;

struct Transfer {
  unsigned address = 0, size = 0;
  bool remote = false;
  void verify(const types::Access &actual, const char *message) const {
    check(actual.valid.value() == (size != 0) &&
              (!size ||
               (actual.addr.value() == address && actual.size.value() == size)),
          message);
  }
};

// Closed-form reference for the DUT's incremental address generators.
inline Transfer transfer(const Task &task, unsigned i, bool write,
                         bool remote = false) {
  check(i < task.count(), "too many accesses");
  auto row = i / task.flits_per_row(),
       offset = i % task.flits_per_row() * payload;
  auto base = write ? task.dst + row * task.dst_stride
                    : task.src + row * task.src_stride;
  return {base + offset, std::min(payload, task.bytes - offset), remote};
}

struct Event {
  Mask injected = 0, delivered = 0;
  Bits<links> sent{};
  std::array<Transfer, nodes> landing{};
};

inline unsigned edge_index(unsigned source, unsigned target) {
  unsigned index = 0;
  for (unsigned a = 0; a < nodes; ++a)
    for (unsigned b = 0; b < nodes; ++b)
      if (port(a, b)) {
        if (a == source && b == target)
          return index;
        ++index;
      }
  throw std::runtime_error("non-adjacent hop");
}

// Each hop takes one cycle. Keep one interval per visit, never a per-tick
// trace.
struct Trace {
  struct Visit {
    unsigned start, source, node, edge;
  };
  std::vector<Visit> visits;
  Trace(const Round &r, const Image &image) {
    for (unsigned s = 0; s < nodes; ++s) {
      if (!r.tasks[s].rows)
        continue;
      auto start = launch_tick(image, s);
      traverse(r, s, [&](unsigned n, unsigned parent, unsigned depth) {
        visits.push_back({start + depth * latency, s, n,
                          n == s ? links : edge_index(parent, n)});
      });
    }
  }
  Event at(const Round &r, unsigned tick) const {
    Event event;
    for (auto [start, s, n, edge] : visits) {
      const Task &t = r.tasks[s];
      if (n != s && tick + latency >= start &&
          tick + latency - start < t.count())
        event.sent.setWord(edge / 64,
                           event.sent.word(edge / 64) | bit(edge % 64));
      if (tick < start || tick - start >= t.count())
        continue;
      if (n == s)
        event.injected |= bit(n);
      if (t.lands(n)) {
        event.delivered |= bit(n);
        event.landing[n] = transfer(t, tick - start, true, s != n);
      }
    }
    return event;
  }
};

// First reads follow release and descriptor initialization. Derive every
// expected access from the launch tick, including the final partial vector.
inline void check_compute(const node::NodeStatus &s, const Add &a,
                          unsigned tick) {
  auto access = [&](unsigned base, unsigned first) -> Transfer {
    if (tick < first || Mask{tick - first} * payload >= a.bytes)
      return {};
    unsigned offset = (tick - first) * payload;
    return {base + offset, std::min(payload, a.bytes - offset)};
  };
  const auto &c = s.compute;
  access(a.lhs, 2).verify(c.lhs, "ADD left operand");
  access(a.rhs, 2).verify(c.rhs, "ADD right operand");
  access(a.dst, 3).verify(c.issue, "ADD input timing");
  access(a.dst, 7).verify(c.write_req, "ADD result");
  access(a.dst, 8).verify(c.write_done, "ADD completion");
  if (tick && s.done.value() && a.bytes)
    check(tick > 8 + (a.bytes - 1) / payload, "done before ADD drained");
}

struct Monitor {
  Transfer reading, queued, writing;
  // Preserve the original destination for the read cycle and four compute
  // cycles. Only the read request uses the translated local address.
  std::array<Transfer, 1 + 4> pipeline{};
  unsigned reads = 0, injections = 0, committed = 0, tx_depth = 0;
  void observe(const node::NodeStatus &status, const Task &task, bool inject,
               Transfer landing, bool sink) {
    reading.verify(status.read_done, "read response timing or address");
    const auto write = sink ? pipeline.front() : queued;
    write.verify(status.write_req, "write request timing or destination");
    writing.verify(status.write_done, "write response timing or address");
    if (status.rx_posted.value())
      check(status.rx_bytes.value() == committed &&
                status.tx_sent.value() == injections,
            "incorrect commit or injection counter");
    if (writing.remote)
      committed += writing.size;
    writing = write;
    if (inject) {
      check(tx_depth && injections < task.count(), "injection before read");
      ++injections;
      --tx_depth;
    }
    if (sink) {
      std::shift_left(pipeline.begin(), pipeline.end(), 1);
      pipeline.back() = queued;
      reading = queued;
      if (reading.size)
        reading.address = task.local + (queued.address - task.base);
    } else {
      tx_depth += reading.size != 0;
      reading = status.read_req.valid.value() ? transfer(task, reads++, false)
                                              : Transfer{};
      check(tx_depth + (reading.size != 0) <= fifo_depth,
            "unreserved read response");
    }
    reading.verify(status.read_req, "read timing, address or tail");
    queued = landing;
    if (status.done.value())
      check(!reading.size && !queued.size && !writing.size && !tx_depth &&
                std::none_of(pipeline.begin(), pipeline.end(),
                             [](Transfer t) { return t.size != 0; }) &&
                !status.write_done.valid.value() && reads == task.count() &&
                injections == reads,
            "done with traffic outstanding");
  }
};
} // namespace fixture
