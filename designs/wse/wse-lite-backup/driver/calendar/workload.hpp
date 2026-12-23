#pragma once

#include "ports.hpp"
#include <algorithm>
#include <cstdint>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace wse::cal {

using Route = __uint128_t;

constexpr Mask present = bit(nodes) - 1;

struct Task {
  Route route = 0;
  unsigned src = 0, dst = 0, rows = 0, bytes = 0, src_stride = 0,
           dst_stride = 0;
  unsigned base = 0, capacity = UINT32_MAX, local = 0;
  bool passes(unsigned n) const { return (route >> (2 * n)) & 2; }
  bool lands(unsigned n) const { return (route >> (2 * n)) & 1; }
  unsigned flits_per_row() const {
    return bytes ? 1 + (bytes - 1) / payload : 0;
  }
  unsigned count() const { return rows * flits_per_row(); }
  unsigned total() const { return rows * bytes; }
  Mask end(unsigned addr, unsigned stride) const {
    return rows ? addr + Mask{rows - 1} * stride + bytes : addr;
  }
};
struct Round {
  unsigned opcode = 0, operation = 0, dtype = 0;
  Mask members = 0, fences = 0;
  std::array<Task, nodes> tasks{};
  std::array<unsigned, nodes> expected{}, total{};
  bool local_only() const { return opcode == 7; }

  // Every member explicitly posts its own descriptor in its PE stream.
  void post(unsigned node, std::istream &row) {
    unsigned code, op, type;
    Mask mask, low, high;
    bool fence;
    auto &t = tasks[node];
    check(bool(row >> code >> op >> type >> mask >> low >> high >> t.src >>
               t.dst >> t.rows >> t.bytes >> t.src_stride >> t.dst_stride >>
               t.base >> t.capacity >> t.local >> fence),
          "incomplete Calendar descriptor");
    bool reduce = code >= 2 && code <= 4;
    check(code && code <= 7 && type <= 7 &&
              (reduce ? op && op <= 4 && type == 1 : op == 0),
          "illegal opcode or reduction");
    if (!opcode) {
      opcode = code;
      operation = op;
      dtype = type;
      members = mask;
    }
    check(opcode == code && operation == op && dtype == type &&
              members == mask && mask <= present && (mask & bit(node)),
          "inconsistent Calendar membership or operation");
    if (fence)
      fences |= bit(node);
    t.route = (Route{high} << 64) | low;
    check(!(t.route >> (2 * nodes)) && Mask{t.base} + t.capacity <= bit(32),
          "invalid route width or receive range");
    if (t.rows)
      check(!local_only() && t.bytes && t.src_stride >= t.bytes &&
                t.dst_stride >= t.bytes &&
                t.end(t.src, t.src_stride) <= bit(32) &&
                t.end(t.dst, t.dst_stride) <= bit(32) &&
                Mask{t.rows} * t.bytes <= UINT32_MAX,
            "invalid tile geometry or address overflow");
  }
};

// Compare row intervals without allocating storage proportional to the address
// space.
inline bool overlap(const Task &a, const Task &b) {
  Mask x = a.dst, y = b.dst;
  auto end_a = a.end(a.dst, a.dst_stride), end_b = b.end(b.dst, b.dst_stride);
  while (x < end_a && y < end_b) {
    if (x + a.bytes <= y)
      x += ((y - x - a.bytes) / a.dst_stride + 1) * a.dst_stride;
    else if (y + b.bytes <= x)
      y += ((x - y - b.bytes) / b.dst_stride + 1) * b.dst_stride;
    else
      return true;
  }
  return false;
}

// Neighbor order is the architectural ingress encoding, not a routing policy.
inline unsigned port(unsigned at, unsigned peer) {
  if (at >= cols && peer == at - cols)
    return 2;
  if (at % cols + 1 < cols && peer == at + 1)
    return 4;
  if (at + cols < nodes && peer == at + cols)
    return 8;
  if (at % cols && peer + 1 == at)
    return 16;
  return 0;
}

// Walk the induced P tree. L only requests a local copy.
template <class Visit>
void traverse(const Round &r, unsigned source, Visit visit) {
  auto &task = r.tasks[source];
  if (!task.count())
    return;
  check(task.passes(source), "missing source P bit");
  Mask seen = 0;
  auto walk = [&](auto &&self, unsigned node, unsigned parent,
                  unsigned depth) -> void {
    check(!(seen & bit(node)), "cycle in induced tree");
    seen |= bit(node);
    visit(node, parent, depth);
    for (unsigned peer = 0; peer < nodes; ++peer)
      if (peer != parent && port(node, peer) && task.passes(peer))
        self(self, peer, node, depth + 1);
  };
  walk(walk, source, source, 0);
  for (unsigned n = 0; n < nodes; ++n) {
    check(task.passes(n) == bool(seen & bit(n)), "disconnected route");
    check(!task.lands(n) || (task.passes(n) && (r.members & bit(n))),
          "invalid landing");
  }
}

inline Task source_rows(const Task &tx) {
  Task read = tx;
  read.dst = tx.src;
  read.dst_stride = tx.src_stride;
  return read;
}

inline void validate_destinations(Round &r) {
  for (unsigned n = 0; n < nodes; ++n) {
    const auto &rx = r.tasks[n];
    Mask expected = 0;
    std::vector<const Task *> writes;
    for (unsigned s = 0; s < nodes; ++s) {
      const auto &t = r.tasks[s];
      if (!t.rows || !t.lands(n))
        continue;
      check(t.dst >= rx.base &&
                t.end(t.dst, t.dst_stride) <= Mask{rx.base} + rx.capacity,
            "write outside receiver range");
      // A reduction consumes one remote and one local operand per result.
      // TX and reduction would otherwise compete for the one read port.
      check(!r.operation || !rx.rows,
            "reduction sink cannot send in this round");
      for (auto p : writes)
        check(!overlap(*p, t), "overlapping destinations in one round");
      writes.push_back(&t);
      if (s != n) {
        check(!overlap(source_rows(rx), t),
              "RX overwrites a concurrent TX source");
        expected += t.total();
      }
    }
    if (r.operation && rx.local != rx.base) {
      for (auto t : writes) {
        // Map actual strided rows, not the receiver's entire address space.
        check(Mask{rx.local} + t->end(t->dst, t->dst_stride) - rx.base <=
                  bit(32),
              "local reduction operand overflows");
        Task operand = *t;
        operand.dst = rx.local + (t->dst - rx.base);
        for (auto output : writes)
          check(!overlap(operand, *output),
                "reduction result overlaps a different local input");
      }
    }
    check(expected <= UINT32_MAX, "receive byte count overflows");
    r.expected[n] = expected;
    if (rx.lands(n))
      expected += rx.total();
    check(expected <= UINT32_MAX, "total byte count overflows");
    r.total[n] = expected;
  }
}

} // namespace wse::cal
