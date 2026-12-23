// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit/Analysis/GFIR/IndexedSchedule.h"
#include <algorithm>
#include <functional>
#include <queue>

namespace acir::gfir {

namespace {
using Edge = IndexedGraph::Edge;
using Ids = std::vector<unsigned>;
using Adjacency = std::vector<Ids>;

// Stable order for ordinary sites and for same-coordinate dependencies within
// a recurrence. On return only unsorted nodes have nonzero pending counts.
Ids kahn(const IndexedGraph &graph, const Ids &nodes, const Adjacency &out,
         const Adjacency &in, Ids &pending) {
  std::priority_queue<unsigned, Ids, std::greater<>> ready;
  for (unsigned id : nodes) {
    pending[id] = in[id].size();
    if (!pending[id])
      ready.push(id);
  }
  Ids sorted;
  while (!ready.empty()) {
    unsigned id = ready.top();
    ready.pop();
    sorted.push_back(id);
    for (unsigned edge : out[id]) {
      unsigned user = graph.edges[edge].to;
      if (!--pending[user])
        ready.push(user);
    }
  }
  return sorted;
}

// Iterative Kosaraju on just the residual graph. Transposed traversal in
// reverse finish order emits the condensation DAG in producer-first order,
// including acyclic consumers blocked behind a recurrence.
std::vector<Ids> components(const IndexedGraph &graph, const Ids &pending,
                            const Adjacency &out, const Adjacency &in) {
  std::vector<bool> seen(pending.size());
  Ids finished;
  std::vector<std::pair<unsigned, unsigned>> stack;
  for (unsigned root = 0; root < pending.size(); ++root) {
    if (!pending[root] || seen[root])
      continue;
    seen[root] = true;
    stack.emplace_back(root, 0);
    while (!stack.empty()) {
      auto &[id, next] = stack.back();
      if (next == out[id].size()) {
        finished.push_back(id);
        stack.pop_back();
        continue;
      }
      unsigned user = graph.edges[out[id][next++]].to;
      if (pending[user] && !seen[user]) {
        seen[user] = true;
        stack.emplace_back(user, 0);
      }
    }
  }
  std::vector<Ids> result;
  for (auto it = finished.rbegin(); it != finished.rend(); ++it) {
    if (!seen[*it])
      continue;
    seen[*it] = false;
    auto &component = result.emplace_back();
    component.push_back(*it);
    for (unsigned i = 0; i < component.size(); ++i) {
      for (unsigned edge : in[component[i]]) {
        unsigned producer = graph.edges[edge].from;
        if (seen[producer]) {
          seen[producer] = false;
          component.push_back(producer);
        }
      }
    }
  }
  return result;
}

ScheduleGroup singleton(const IndexedGraph &graph, unsigned id) {
  ScheduleGroup group;
  for (unsigned extent : graph.nodes[id].extents)
    group.axes.push_back({extent});
  group.body.push_back(id);
  return group;
}

// Lexicographic execution depends on the first axis on which the two
// coordinates differ. An outer loop carry does not constrain inner axes.
bool constrain(const Edge &edge, ScheduleGroup &group, bool &same) {
  auto order = [&](unsigned axis, int64_t delta) {
    if (!delta) {
      same = true;
      return true;
    }
    auto wanted = delta > 0 ? LoopDirection::Reverse : LoopDirection::Forward;
    auto &direction = group.axes[axis].direction;
    if (direction != LoopDirection::Independent && direction != wanted)
      return false;
    direction = wanted;
    return true;
  };
  if (edge.coordinates.empty()) {
    for (unsigned i = 0; i < edge.offset.size(); ++i)
      if (edge.offset[i])
        return order(i, edge.offset[i]);
    same = true;
    return true;
  }
  for (auto [p, c] : edge.coordinates) {
    unsigned axis = 0;
    int64_t delta = 0;
    for (unsigned i = group.axes.size(); i-- > 0;) {
      unsigned extent = group.axes[i].extent;
      if (p % extent != c % extent) {
        axis = i;
        delta = int64_t(p % extent) - int64_t(c % extent);
      }
      p /= extent;
      c /= extent;
    }
    if (!order(axis, delta))
      return false;
  }
  return true;
}

// A cycle in the template is a combinational cycle only if all edges of a
// closed path are live together. Produce a concrete witness when possible.
std::string diagnoseCycle(const IndexedGraph &graph, const Ids &nodes,
                          const Adjacency &in, const Ids &pending) {
  auto next = [&](unsigned id) {
    return *std::find_if(in[id].begin(), in[id].end(), [&](unsigned edge) {
      return pending[graph.edges[edge].from] != 0;
    });
  };
  auto id = *std::find_if(nodes.begin(), nodes.end(),
                          [&](unsigned n) { return pending[n] != 0; });
  for (unsigned i = 0; i < nodes.size(); ++i)
    id = graph.edges[next(id)].from;
  const unsigned start = id;
  Ids cycle;
  unsigned witness = 0;
  do {
    cycle.push_back(next(id));
    auto &edge = graph.edges[cycle.back()];
    if (!graph.nodes[id].active.empty())
      witness = graph.nodes[id].active.front();
    for (auto [p, c] : edge.coordinates)
      if (p == c) {
        witness = p;
        break;
      }
    id = edge.from;
  } while (id != start);
  std::string path = graph.describe(start);
  bool valid = true;
  for (auto it = cycle.rbegin(); it != cycle.rend(); ++it) {
    auto &edge = graph.edges[*it];
    auto &pairs = edge.coordinates;
    auto &mask = graph.nodes[edge.to].active;
    bool present = mask.empty() ||
                   std::binary_search(mask.begin(), mask.end(), witness);
    bool connected = pairs.empty() ||
                     std::find(pairs.begin(), pairs.end(),
                               std::pair{witness, witness}) != pairs.end();
    valid &= present && connected;
    path += " -> " + graph.describe(edge.to);
  }
  if (!valid)
    return "unsupported conditional dependency order: " + path;
  return "same-cycle dependency cycle at coordinate " +
         std::to_string(witness) + ": " + path;
}

bool analyze(const IndexedGraph &graph, IndexedSchedule &schedule,
             std::string &error) {
  const auto n = graph.nodes.size();
  IndexedGraph::Dependencies deps;
  if (!graph.index(deps, error))
    return false;
  auto &[live, in, out] = deps;
  Ids pending(n);
  auto sorted = kahn(graph, live, out, in, pending);
  for (unsigned id : sorted)
    schedule.groups.push_back(singleton(graph, id));
  if (sorted.size() == live.size())
    return true;

  schedule.usedSCC = true;
  Adjacency localOut(n), localIn(n);
  std::vector<bool> member(n);
  for (auto &component : components(graph, pending, out, in)) {
    auto group = singleton(graph, component.front());
    auto &extents = graph.nodes[component.front()].extents;
    for (unsigned id : component)
      member[id] = true;
    for (unsigned id : component) {
      for (unsigned e : out[id]) {
        auto &edge = graph.edges[e];
        if (!member[edge.to])
          continue;
        if (graph.nodes[id].extents != extents ||
            graph.nodes[edge.to].extents != extents ||
            graph.nodes[id].barrier) {
          error = "unsupported recurrence across domains or barriers: " +
                  graph.describe(edge);
          return false;
        }
        bool same = false;
        if (!constrain(edge, group, same)) {
          error = "unsupported mixed offset directions: " + graph.describe(edge);
          return false;
        }
        if (same) {
          localOut[id].push_back(e);
          localIn[edge.to].push_back(e);
        }
      }
    }
    group.body = kahn(graph, component, localOut, localIn, pending);
    if (group.body.size() != component.size()) {
      error = diagnoseCycle(graph, component, localIn, pending);
      return false;
    }
    schedule.groups.push_back(std::move(group));
    for (unsigned id : component)
      member[id] = false;
  }
  return true;
}
} // namespace

bool scheduleIndexed(const IndexedGraph &graph, IndexedSchedule &schedule,
                     std::string &error) {
  schedule = {};
  error.clear();
  IndexedSchedule result;
  if (!analyze(graph, result, error))
    return false;
  schedule = std::move(result);
  return true;
}

} // namespace acir::gfir
