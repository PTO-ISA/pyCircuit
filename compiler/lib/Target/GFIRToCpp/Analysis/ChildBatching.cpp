// SPDX-License-Identifier: BSD-3-Clause
#include "Target/GFIRToCpp/Analysis/ChildBatching.h"

#include "pycircuit/Dialect/GFIR/StructuredProgram.h"
#include "llvm/ADT/STLExtras.h"
#include <algorithm>
#include <map>
#include <set>

using namespace mlir;
namespace acir::gfir_to_cpp {
namespace {
unsigned rootOf(const gfir::StructuredProgram &program) {
  unsigned root = 0;
  while (auto parent = program.hierarchy->occurrences[root].parent)
    root = *parent;
  return root;
}

// The child of `ancestor` whose subtree holds `occurrence`, or `ancestor`.
unsigned childToward(const gfir::StructuredProgram &program,
                     unsigned occurrence, unsigned ancestor) {
  const auto &occurrences = program.hierarchy->occurrences;
  while (occurrence != ancestor && *occurrences[occurrence].parent != ancestor)
    occurrence = *occurrences[occurrence].parent;
  return occurrence;
}
} // namespace

std::vector<unsigned> batchByChild(
    const gfir::StructuredProgram &program, ArrayRef<unsigned> order,
    ArrayRef<unsigned> group, ArrayRef<unsigned> owner,
    const llvm::DenseMap<std::pair<unsigned, Value>, unsigned> &producer) {
  const auto &graph = *program.dependencies;
  const auto &occurrences = program.hierarchy->occurrences;
  const unsigned root = rootOf(program);
  std::vector<unsigned> position(graph.nodes.size()),
      pending(graph.nodes.size());
  for (auto [i, id] : llvm::enumerate(order))
    position[id] = i;
  std::vector<std::vector<unsigned>> users(graph.nodes.size());
  for (auto [id, node] : llvm::enumerate(graph.nodes))
    for (unsigned input : node.inputs)
      if (group[input] != group[id]) {
        ++pending[group[id]];
        users[group[input]].push_back(group[id]);
      }
  std::vector<unsigned> replicas(program.definitions.size());
  for (const auto &occurrence : occurrences)
    if (occurrence.parent == root)
      ++replicas[occurrence.definition];

  // Fields without generated code never interrupt a run.
  auto silent = [&](unsigned id) {
    const auto &node = graph.nodes[id];
    if (!node.field)
      return false;
    const auto &actual = occurrences[node.owner];
    const auto &wires = program.definitions[actual.definition].wires;
    Value value = wires[*node.field].endpoint.value;
    return !(isa<BlockArgument>(value) && actual.parent) &&
           !producer.contains({node.owner, value});
  };
  // Ready nodes by (rank, root child), each queue in the input order.
  enum Rank { Parent, Single, Replica };
  using Queue = std::set<std::pair<unsigned, unsigned>>; // position, node
  std::map<std::pair<Rank, unsigned>, Queue> ready;
  Queue inlined;
  auto push = [&](unsigned id) {
    if (silent(id)) {
      inlined.insert({position[id], id});
      return;
    }
    unsigned child = childToward(program, owner[id], root);
    Rank rank = child == root ? Parent
                : replicas[occurrences[child].definition] >= kMinParallelTasks
                    ? Replica
                    : Single;
    ready[{rank, child}].insert({position[id], id});
  };
  for (unsigned id : order)
    if (!pending[id])
      push(id);

  std::vector<unsigned> result;
  std::pair<Rank, unsigned> current{Parent, root};
  unsigned last = root;
  while (!inlined.empty() || !ready.empty()) {
    unsigned id;
    if (!inlined.empty()) {
      id = inlined.begin()->second;
      inlined.erase(inlined.begin());
    } else {
      // Once replicas start, drain them. Otherwise run parent work as soon as
      // it is ready, then stay with the current child.
      bool replicating =
          current.first == Replica && ready.rbegin()->first.first == Replica;
      auto next = ready.begin();
      if (replicating || next->first.first != Parent) {
        next = ready.find(current);
        if (next == ready.end())
          next = replicating ? std::prev(ready.end()) : ready.begin();
        current = next->first;
      } else if (current.first == Replica) {
        current = {Parent, root}; // Finish parent work before replicas resume.
      }
      // Prefer the previous owner, then fields before Rules.
      auto rank = [&](const std::pair<unsigned, unsigned> &entry) {
        return std::make_pair(owner[entry.second] != last,
                              !graph.nodes[entry.second].field);
      };
      Queue &queue = next->second;
      auto best = std::min_element(
          queue.begin(), queue.end(),
          [&](const auto &a, const auto &b) { return rank(a) < rank(b); });
      id = best->second;
      last = owner[id];
      queue.erase(best);
      if (queue.empty())
        ready.erase(next);
    }
    result.push_back(id);
    for (unsigned user : users[id])
      if (!--pending[user])
        push(user);
  }
  if (result.size() != order.size())
    result.clear();
  return result;
}

std::vector<SchedulePlan::Step>
mergeChildSteps(const gfir::StructuredProgram &program,
                std::vector<std::pair<unsigned, WorkSegment>> steps,
                llvm::function_ref<unsigned(unsigned, WorkSegment)> intern) {
  const auto &occurrences = program.hierarchy->occurrences;
  auto build = [&](const auto &self, unsigned scope, size_t begin,
                   size_t end) -> std::vector<WorkSegment> {
    std::vector<WorkSegment> parts;
    for (size_t i = begin; i < end;) {
      if (steps[i].first == scope) {
        parts.push_back(std::move(steps[i++].second));
        continue;
      }
      unsigned child = childToward(program, steps[i].first, scope);
      size_t next = i + 1;
      while (next < end && steps[next].first != scope &&
             childToward(program, steps[next].first, scope) == child)
        ++next;
      std::vector<WorkSegment> inner = self(self, child, i, next);
      WorkSegment body;
      if (inner.size() == 1)
        body = std::move(inner.front());
      else
        body.items = std::move(inner);
      unsigned index = intern(child, std::move(body));
      parts.push_back({{}, occurrences[child].declaration, index, {}, {}});
      i = next;
    }
    return parts;
  };
  const unsigned root = rootOf(program);
  std::vector<SchedulePlan::Step> result;
  for (WorkSegment &part : build(build, root, 0, steps.size())) {
    unsigned index = intern(root, std::move(part));
    result.push_back({root, {}, index, index});
  }
  return result;
}
} // namespace acir::gfir_to_cpp
