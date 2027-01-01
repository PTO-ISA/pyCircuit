// SPDX-License-Identifier: BSD-3-Clause
#include "Target/GFIRToCpp/Model/TypedPlan.h"
#include "pycircuit/Analysis/Common/FieldAnalysis.h"
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "llvm/ADT/STLExtras.h"
#include <numeric>

using namespace mlir;
namespace acir::gfir_to_cpp {
namespace {
// Struct creation/projection only renames a leaf. Do not look through a
// materialized calculation, a child output, or a transaction boundary.
LogicalResult resolveSources(const gfir::StructuredDefinition &def,
                             const std::vector<bool> &live,
                             std::vector<unsigned> &sources) {
  sources.resize(def.wires.size());
  std::iota(sources.begin(), sources.end(), 0u);
  SmallVector<unsigned> chain;
  for (unsigned i = 0; i < sources.size(); ++i) {
    if (!live[i])
      continue;
    chain.clear();
    unsigned at = i;
    while (sources[at] == at) {
      const auto &wire = def.wires[at];
      auto *op = wire.endpoint.value.getDefiningOp();
      if (!isa_and_nonnull<ac::StructCreateOp, ac::StructGetOp>(op))
        break;
      if (wire.dependencies.size() != 1 || chain.size() >= sources.size())
        return op->emitOpError("expected a unique source for each Struct field");
      chain.push_back(at);
      at = wire.dependencies.front();
    }
    for (unsigned alias : chain)
      sources[alias] = sources[at];
  }
  return success();
}

struct TransferPlanner {
  const TypedPlan &plan;
  const ac::HardwareAnalysis &hardware;
  const Module &module;
  const gfir::StructuredDefinition &def;
  ArrayRef<unsigned> sources;

  // Match a whole stored value against one destination subtree. The graph
  // may schedule leaves in either direction. Never skip an intervening action.
  FailureOr<unsigned> match(ArrayRef<Evaluation> run, Evaluation &copy) const {
    if (!copy.child)
      return 1u;
    unsigned origin = sources[copy.field];
    const auto &wire = def.wires[origin];
    auto value = wire.endpoint.value;
    if (!plan.wholeStructs.contains(value))
      return 1u;
    const auto &ids = def.valueWires.at(value);
    unsigned count = ids.size();
    if (count < 2 || run.size() < count ||
        (origin != ids.front() && origin != ids.back()))
      return 1u;

    auto name = cast<gfir::InstanceOp>(copy.child).getSymName();
    const auto &child = module.instances[module.instanceByName.at(name)];
    const auto &dest = plan.program.definitions[child.definition];
    const auto &input = dest.wires[copy.destination].endpoint;
    unsigned depth = wire.endpoint.path.size();
    if (!plan.wholeStructs.contains(input.value) || input.path.size() < depth || !depth)
      return 1u;
    auto prefix = ArrayRef<StringAttr>(input.path).drop_back(depth);
    for (unsigned i = 0; i < count; ++i) {
      const auto &action = run[i];
      unsigned id = ids[origin == ids.front() ? i : count - i - 1];
      if (action.child != copy.child || sources[action.field] != id)
        return 1u;
      const auto &target = dest.wires[action.destination].endpoint;
      ArrayRef<StringAttr> path(target.path);
      if (target.value != input.value || path.size() < prefix.size() ||
          path.take_front(prefix.size()) != prefix ||
          path.drop_front(prefix.size()) != ArrayRef<StringAttr>(def.wires[id].endpoint.path))
        return 1u;
    }

    // Matching names and widths alone would accept unrelated nominal types.
    Type type = input.value.getType();
    if (!prefix.empty()) {
      auto tree = hardware.getFieldTree(type, {}, copy.child);
      if (failed(tree))
        return failure();
      auto subtree = (*tree)->lookup(prefix, copy.child);
      if (failed(subtree))
        return failure();
      type = subtree->type;
    }
    if (type != value.getType())
      return 1u;
    copy.field = origin;
    copy.aggregateDepth = depth;
    return count;
  }

  LogicalResult coalesce(std::vector<Evaluation> &compute) const {
    ArrayRef<Evaluation> rest(compute);
    unsigned out = 0;
    while (!rest.empty()) {
      auto copy = rest.front();
      auto count = match(rest, copy);
      if (failed(count))
        return failure();
      compute[out++] = copy;
      rest = rest.drop_front(*count);
    }
    compute.resize(out);
    return success();
  }
};
} // namespace

LogicalResult planAggregateTransfers(CppModel &model,
                                     const ac::HardwareAnalysis &hardware) {
  auto &plan = *model.hierarchy;
  // Storage belongs to a shared definition. A single checked occurrence
  // needs independently readable fields. Packed Table slots keep their ABI.
  for (auto [i, def] : llvm::enumerate(plan.program.definitions)) {
    for (auto &[value, ids] : def.valueWires) {
      if (!isa<ac::StructType>(value.getType()) || ids.empty() ||
          (!isa<BlockArgument>(value) && !def.wires[ids.front()].fifoQuery))
        continue;
      if (llvm::all_of(ids, [&](unsigned id) {
            const auto &wire = def.wires[id];
            return plan.schedule.live[i][id] && !plan.schedule.checked[i][id] &&
                   !wire.tableField && !isa<ac::TableType>(wire.type);
          }))
        plan.wholeStructs.insert(value);
    }
  }
  for (auto [i, def] : llvm::enumerate(plan.program.definitions)) {
    auto &sources = plan.bindings[i].fieldSources;
    if (failed(resolveSources(def, plan.schedule.live[i], sources)))
      return failure();
    TransferPlanner planner{plan, hardware, model.modules[i], def, sources};
    auto coalesce = [&](const auto &self, WorkSegment &segment) -> LogicalResult {
      for (WorkSegment &item : segment.items)
        if (failed(self(self, item)))
          return failure();
      return planner.coalesce(segment.compute);
    };
    for (WorkSegment &segment : plan.schedule.segments[i])
      if (failed(coalesce(coalesce, segment)))
        return failure();
  }
  return success();
}
} // namespace acir::gfir_to_cpp
