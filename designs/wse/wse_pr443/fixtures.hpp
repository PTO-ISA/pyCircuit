#pragma once
#include <array>
#include <cstdlib>
#include <map>
#include <stdexcept>

namespace fixture {
constexpr unsigned nodes = 9;
struct Task {
  unsigned route = 0;
  unsigned offset = 0;
  unsigned count = 0;
  std::array<unsigned, 4> payload{};
};
using Tasks = std::array<Task, nodes>;
using Memory = std::array<std::map<unsigned, unsigned>, nodes>;

// Independent interpretation of the specified induced P-tree format: each
// two-bit pair has P in bit 1 (participation) and L in bit 0 (local delivery).
inline void validate_route(unsigned source, unsigned route) {
  unsigned vertices = 0, edges = 0, members = 0;
  std::array<unsigned, nodes> adjacency{};
  for (unsigned n = 0; n < nodes; ++n) {
    const unsigned pair = (route >> (2 * n)) & 3;
    if (pair == 1)
      throw std::runtime_error("fixture L without P");
    if (!pair)
      continue;
    ++vertices;
    members |= 1u << n;
    for (unsigned p = 0; p < n; ++p) {
      if (!(members & (1u << p)))
        continue;
      if (std::abs(int(n / 3) - int(p / 3)) +
              std::abs(int(n % 3) - int(p % 3)) !=
          1)
        continue;
      adjacency[n] |= 1u << p;
      adjacency[p] |= 1u << n;
      ++edges;
    }
  }
  unsigned seen = 1u << source;
  for (unsigned step = 0; step < nodes; ++step)
    for (unsigned n = 0; n < nodes; ++n)
      if (seen & (1u << n))
        seen |= adjacency[n];
  if (seen != members || edges + 1 != vertices)
    throw std::runtime_error("fixture route is not an induced tree");
}

inline Memory expected(const Tasks &tasks) {
  Memory memory{};
  for (unsigned source = 0; source < nodes; ++source) {
    const Task &task = tasks[source];
    if (!task.count)
      continue;
    validate_route(source, task.route);
    if (task.count > task.payload.size())
      throw std::runtime_error("fixture payload capacity exceeded");
    for (unsigned target = 0; target < nodes; ++target) {
      if (!((task.route >> (2 * target)) & 1))
        continue;
      for (unsigned word = 0; word < task.count; ++word)
        if (!memory[target]
                 .emplace(task.offset + word, task.payload[word])
                 .second)
          throw std::runtime_error("fixture has overlapping receive writes");
    }
  }
  return memory;
}
} // namespace fixture
