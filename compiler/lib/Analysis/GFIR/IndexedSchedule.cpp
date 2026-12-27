// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit/Analysis/GFIR/IndexedSchedule.h"
#include <algorithm>
#include <functional>
#include <iterator>
#include <queue>

namespace acir::gfir {

namespace {
using Edge = IndexedGraph::Edge;
using Ids = std::vector<unsigned>;
using Adjacency = std::vector<std::vector<IndexedGraph::Neighbor>>;

// Keep ready assignments to the same instance together. A single ID heap
// interleaves each upstream field with its newly ready downstream copy.
class ReadyQueue {
  std::span<const ScheduleSite> traits;
  std::priority_queue<unsigned, Ids, std::greater<>> rules;
  std::map<unsigned, Ids> fields;
  unsigned current = 0;

public:
  explicit ReadyQueue(std::span<const ScheduleSite> traits) : traits(traits) {}

  bool empty() const { return fields.empty() && rules.empty(); }

  void push(unsigned id) {
    if (traits.empty() || traits[id].kind == ScheduleSite::Rule)
      rules.push(id);
    else
      fields[traits[id].executionOwner].push_back(id);
  }

  unsigned pop() {
    if (fields.empty()) {
      auto id = rules.top();
      rules.pop();
      return id;
    }
    auto it = fields.find(current);
    if (it == fields.end())
      it = fields.begin();
    current = it->first;
    unsigned id = it->second.back();
    it->second.pop_back();
    if (it->second.empty())
      fields.erase(it);
    return id;
  }
};

// Stable order for ordinary sites and for same-coordinate dependencies within
// a recurrence. On return only unsorted nodes have nonzero pending counts.
Ids kahn(const Ids &nodes, const Adjacency &out, const Adjacency &in,
         Ids &pending, std::span<const ScheduleSite> traits = {}) {
  ReadyQueue ready(traits);
  for (unsigned id : nodes) {
    pending[id] = in[id].size();
    if (!pending[id])
      ready.push(id);
  }
  Ids sorted;
  sorted.reserve(nodes.size());
  while (!ready.empty()) {
    unsigned id = ready.pop();
    sorted.push_back(id);
    for (auto user : out[id])
      if (!--pending[user.node])
        ready.push(user.node);
  }
  return sorted;
}

// Iterative Kosaraju on just the residual graph. Transposed traversal in
// reverse finish order emits the condensation DAG in producer-first order,
// including acyclic consumers blocked behind a recurrence.
std::vector<Ids> components(const Ids &pending, const Adjacency &out,
                            const Adjacency &in) {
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
      unsigned user = out[id][next++].node;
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
      for (auto edge : in[component[i]]) {
        unsigned producer = edge.node;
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
                          const Adjacency &in, const Ids &pending,
                          ScheduleDiagnostic &diagnostic) {
  auto next = [&](unsigned id) {
    return *std::find_if(in[id].begin(), in[id].end(), [&](auto input) {
      return pending[input.node] != 0;
    });
  };
  auto id = *std::find_if(nodes.begin(), nodes.end(),
                          [&](unsigned n) { return pending[n] != 0; });
  // Scan each predecessor list at most once while walking into the cycle.
  // A blocked high-fan-in Rule can otherwise cost O(nodes * inputs).
  std::vector<bool> seen(in.size());
  auto &cycle = diagnostic.cycle;
  while (!seen[id]) {
    seen[id] = true;
    cycle.push_back(id);
    id = next(id).node;
  }
  cycle.erase(cycle.begin(), std::find(cycle.begin(), cycle.end(), id));
  cycle.push_back(id);
  std::reverse(cycle.begin(), cycle.end());
  diagnostic.kind = ScheduleDiagnostic::Cycle;
  if (graph.nodes.empty())
    return "same-cycle dependency cycle";

  // Intersect all masks and same-coordinate mappings. A mask's first lane
  // need not participate in an otherwise concrete cycle.
  std::optional<Ids> candidates;
  auto restrictTo = [&](const Ids &allowed) {
    if (!candidates) {
      candidates = allowed;
      return;
    }
    Ids intersection;
    std::set_intersection(candidates->begin(), candidates->end(),
                          allowed.begin(), allowed.end(),
                          std::back_inserter(intersection));
    candidates = std::move(intersection);
  };
  std::string path = graph.describe(id);
  for (unsigned i = 1; i < cycle.size(); ++i) {
    unsigned to = cycle[i];
    auto &pairs = graph.edges[next(to).edge].coordinates;
    auto &mask = graph.nodes[to].active;
    if (!mask.empty())
      restrictTo(mask);
    if (!pairs.empty()) {
      Ids same;
      for (auto [p, c] : pairs)
        if (p == c)
          same.push_back(p);
      std::sort(same.begin(), same.end());
      restrictTo(same);
    }
    path += " -> " + graph.describe(to);
  }
  if (candidates && candidates->empty()) {
    diagnostic.kind = ScheduleDiagnostic::Conditional;
    diagnostic.cycle.clear();
    return "unsupported conditional dependency order: " + path;
  }
  if (graph.nodes[id].extents.empty())
    return "same-cycle dependency cycle: " + path;
  diagnostic.coordinate = candidates ? candidates->front() : 0;
  return "same-cycle dependency cycle at coordinate " +
         std::to_string(*diagnostic.coordinate) + ": " + path;
}

bool analyze(const IndexedGraph &graph, IndexedSchedule &schedule,
             std::string &error, ScheduleView view, ScheduleDiagnostic &diagnostic) {
  IndexedGraph::Dependencies deps;
  if (!graph.index(deps, error, view)) {
    diagnostic.kind = ScheduleDiagnostic::InvalidGraph;
    return false;
  }
  auto &[live, in, out] = deps;
  const auto n = in.size();
  Ids pending(n);
  auto sorted = kahn(live, out, in, pending, view.sites);
  // A contiguous scalar region executes once. Do not allocate a group per
  // field, nor move a scalar across a loop or an observable barrier.
  if (graph.nodes.empty()) {
    if (sorted.size() != live.size()) {
      error = diagnoseCycle(graph, live, in, pending, diagnostic);
      return false;
    }
    if (!sorted.empty())
      schedule.groups.push_back({{}, std::move(sorted)});
    return true;
  }
  auto append = [&](unsigned id) {
    auto &groups = schedule.groups;
    auto &site = graph.nodes[id];
    if (site.extents.empty() && !site.barrier && !groups.empty() &&
        groups.back().axes.empty() && !graph.nodes[groups.back().body.back()].barrier)
      groups.back().body.push_back(id);
    else
      groups.push_back(singleton(graph, id));
  };
  for (unsigned id : sorted)
    append(id);
  if (sorted.size() == live.size())
    return true;

  schedule.usedSCC = true;
  Adjacency localOut(n), localIn(n);
  std::vector<bool> member(n);
  for (auto &component : components(pending, out, in)) {
    // Acyclic scalar users blocked behind a recurrence can still batch.
    if (component.size() == 1 && graph.nodes[component.front()].extents.empty() &&
        std::none_of(out[component.front()].begin(), out[component.front()].end(),
                     [&](auto user) { return user.node == component.front(); })) {
      append(component.front());
      continue;
    }
    auto group = singleton(graph, component.front());
    auto &extents = graph.nodes[component.front()].extents;
    for (unsigned id : component)
      member[id] = true;
    for (unsigned id : component) {
      for (auto [to, e] : out[id]) {
        if (!member[to])
          continue;
        auto &edge = graph.edges[e];
        if (graph.nodes[id].extents != extents ||
            graph.nodes[to].extents != extents || graph.nodes[id].barrier) {
          diagnostic.kind = ScheduleDiagnostic::CrossDomain;
          error = "unsupported recurrence across domains or barriers: " +
                  graph.describe(edge);
          return false;
        }
        bool same = false;
        if (!constrain(edge, group, same)) {
          diagnostic.kind = ScheduleDiagnostic::MixedDirections;
          error = "unsupported mixed offset directions: " + graph.describe(edge);
          return false;
        }
        if (same) {
          localOut[id].push_back({to, e});
          localIn[to].push_back({id, e});
        }
      }
    }
    group.body = kahn(component, localOut, localIn, pending);
    if (group.body.size() != component.size()) {
      error = diagnoseCycle(graph, component, localIn, pending, diagnostic);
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
                     std::string &error, ScheduleView view,
                     ScheduleDiagnostic *diagnostic) {
  schedule = {};
  error.clear();
  IndexedSchedule result;
  ScheduleDiagnostic detail;
  bool ok = analyze(graph, result, error, view, detail);
  if (diagnostic)
    *diagnostic = std::move(detail);
  if (ok)
    schedule = std::move(result);
  return ok;
}

} // namespace acir::gfir
