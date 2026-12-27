// SPDX-License-Identifier: BSD-3-Clause
#include "Target/GFIRToCpp/Analysis/LoopFusion.h"

namespace acir::gfir_to_cpp {
namespace {
using gfir::LoopDirection;
using gfir::ScheduleGroup;

bool compatibleAxes(const ScheduleGroup &left, const ScheduleGroup &right) {
  if (left.axes.size() != right.axes.size())
    return false;
  for (unsigned i = 0; i < left.axes.size(); ++i) {
    auto a = left.axes[i], b = right.axes[i];
    if (a.extent != b.extent ||
        (a.direction != b.direction &&
         a.direction != LoopDirection::Independent &&
         b.direction != LoopDirection::Independent))
      return false;
  }
  return true;
}
} // namespace

void fuseAdjacentLoops(const gfir::IndexedGraph &graph,
                       gfir::IndexedSchedule &schedule,
                       std::span<const unsigned> representatives) {
  if (graph.nodes.empty() || schedule.groups.size() < 2)
    return;

  // Record all non-pointwise producers once. Looking up the output group of
  // each producer catches A -> C even after A and B have already fused.
  std::vector<std::vector<unsigned>> blocked(graph.nodes.size());
  // Non-representative fields still constrain fusion of their shared slots.
  gfir::ScheduleView view{{}, representatives};
  for (auto &edge : graph.edges)
    if (!edge.isPointwise())
      blocked[view.rep(edge.to)].push_back(view.rep(edge.from));

  std::vector<ScheduleGroup> result;
  std::vector<unsigned> owner(graph.nodes.size()); // 1-based, 0 = not visited
  bool leftEligible = false;
  for (auto &group : schedule.groups) {
    auto &mask = graph.nodes[group.body.front()].active;
    bool eligible = !group.axes.empty();
    bool intersects = false;
    for (unsigned id : group.body) {
      auto &node = graph.nodes[id];
      if (node.barrier || node.active != mask)
        eligible = false;
      for (unsigned producer : blocked[id])
        if (owner[producer] && owner[producer] == result.size())
          intersects = true;
    }
    if (leftEligible && eligible && !intersects &&
        graph.nodes[result.back().body.front()].active == mask &&
        compatibleAxes(result.back(), group)) {
      auto &left = result.back();
      for (unsigned i = 0; i < left.axes.size(); ++i)
        if (left.axes[i].direction == LoopDirection::Independent)
          left.axes[i].direction = group.axes[i].direction;
      left.body.insert(left.body.end(), group.body.begin(), group.body.end());
      for (unsigned id : group.body)
        owner[id] = result.size();
    } else {
      result.push_back(std::move(group));
      for (unsigned id : result.back().body)
        owner[id] = result.size();
    }
    leftEligible = eligible;
  }
  schedule.groups = std::move(result);
}
} // namespace acir::gfir_to_cpp
