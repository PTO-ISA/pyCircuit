#pragma once

#include "ports.hpp"
#include <algorithm>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace fixture {
using Mask = std::uint64_t;
using Route = __uint128_t;
constexpr Mask bit(unsigned n) { return Mask{1} << n; }
constexpr Mask present = bit(nodes) - 1;

inline void check(bool ok, const std::string &message) {
  if (!ok)
    throw std::runtime_error(message);
}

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
  unsigned opcode, operation, dtype;
  Mask members;
  std::array<Task, nodes> tasks{};
  std::array<unsigned, nodes> expected{};
};

inline Route route_number(std::string text) {
  if (!text.starts_with("0x"))
    return std::stoull(text);
  Route value = 0;
  check(text.size() <= 22, "route wider than 80 bits");
  for (auto c : text.substr(2))
    value = value * 16 + std::stoul(std::string(1, c), nullptr, 16);
  return value;
}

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

inline Mask number(const std::string &text, Mask max = UINT32_MAX) {
  std::size_t end;
  auto u = std::stoull(text, &end, 0);
  check(end == text.size() && u <= max, "invalid numeric field: " + text);
  return u;
}

inline std::vector<Round> read_tasks(const char *path) {
  std::ifstream file(path);
  check(bool(file), "cannot open task file");
  std::vector<Round> rounds;
  Mask populated = 0;
  std::string line;
  while (std::getline(file, line)) {
    std::istringstream fields(line.substr(0, line.find('#')));
    std::vector<std::string> tokens;
    for (std::string token; fields >> token;)
      tokens.push_back(token);
    if (tokens.empty())
      continue;
    check(tokens.size() == 15 || tokens.size() == 16,
          "expected 15 fields and optional local_addr");
    auto field = [&](unsigned i, Mask max = UINT32_MAX) {
      return number(tokens[i], max);
    };
    unsigned round = field(0), node = field(1);
    check(round && node < nodes &&
              (round == rounds.size() || round == rounds.size() + 1),
          "invalid round or node");
    unsigned opcode = field(2, 6), op = field(3, 4), dtype = field(4, 7);
    Mask members = field(5, present);
    bool reduce = opcode >= 2 && opcode <= 4;
    check(opcode && (reduce ? op && dtype == 1 : op == 0),
          "illegal opcode or reduction");
    if (round > rounds.size()) {
      rounds.push_back({opcode, op, dtype, members});
      populated = 0;
    }
    Round &r = rounds.back();
    check(r.opcode == opcode && r.operation == op && r.dtype == dtype &&
              r.members == members && (members & bit(node)) &&
              !(populated & bit(node)),
          "inconsistent round or duplicate source");
    populated |= bit(node);
    auto &t = r.tasks[node];
    t.route = route_number(tokens[6]);
    t.src = field(7);
    t.dst = field(8);
    t.rows = field(9);
    t.bytes = field(10);
    t.src_stride = field(11);
    t.dst_stride = field(12);
    t.base = field(13);
    t.capacity = field(14);
    // Existing descriptors default to in-place reduction, including implicit
    // sinks whose base and local addresses both default to zero.
    t.local = tokens.size() == 16 ? field(15) : t.base;
    check(!(t.route >> (2 * nodes)) && Mask{t.base} + t.capacity <= bit(32),
          "invalid route width or receive range");
    if (t.rows)
      check(t.bytes && t.src_stride >= t.bytes && t.dst_stride >= t.bytes &&
                t.end(t.src, t.src_stride) <= bit(32) &&
                t.end(t.dst, t.dst_stride) <= bit(32) &&
                Mask{t.rows} * t.bytes <= UINT32_MAX,
            "invalid tile geometry or address overflow");
  }
  check(!rounds.empty(), "empty task file");
  return rounds;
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
      check(!r.operation || !rx.rows, "reduction sink cannot send in this round");
      for (auto p : writes)
        check(!overlap(*p, t), "overlapping destinations in one round");
      writes.push_back(&t);
      if (s != n)
        expected += t.total();
    }
    if (r.operation && rx.local != rx.base) {
      for (auto t : writes) {
        // Map actual strided rows, not the receiver's entire address space.
        check(Mask{rx.local} + t->end(t->dst, t->dst_stride) - rx.base <= bit(32),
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
  }
}

} // namespace fixture
