// SPDX-License-Identifier: BSD-3-Clause
#include "Target/GFIRToCpp/Model/SchedulePlan.h"
#include "Target/GFIRToCpp/Analysis/LoopFusion.h"
#include "Target/GFIRToCpp/GFIRToCpp.h"
#include "pycircuit/Analysis/GFIR/ProgramAnalysis.h"
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "mlir/IR/SymbolTable.h"
#include "llvm/ADT/STLExtras.h"
#include <map>

using namespace mlir;
namespace acir::gfir_to_cpp {

namespace {
// A pure value whose inputs are total needs just a C++ value. Only a
// potentially absent Rule result or a checked lookup (and their users)
// needs a status. A loop-carried input can come from a later site in
// template order. Propagate to a fixed point over physical producers,
// marking each at most once, then union their shared definition slots.
void planStorage(const gfir::StructuredProgram &program, ArrayRef<unsigned> group,
                 SchedulePlan &plan) {
  auto &nodes = program.dependencies->nodes;
  auto &instances = program.hierarchy->occurrences;
  std::vector<SmallVector<unsigned, 2>> users(nodes.size());
  std::vector<bool> checked(nodes.size());
  SmallVector<unsigned> pending;
  auto mark = [&](unsigned id) {
    if (!checked[id]) {
      checked[id] = true;
      pending.push_back(id);
    }
  };
  plan.checked.resize(program.definitions.size());
  for (auto [i, def] : llvm::enumerate(program.definitions))
    plan.checked[i].resize(def.wires.size());
  for (auto [id, node] : llvm::enumerate(nodes)) {
    if (!node.field)
      continue;
    auto &def = program.definitions[instances[node.owner].definition];
    Value v = def.wires[*node.field].endpoint.value;
    auto *op = v.getDefiningOp();
    if (isa_and_nonnull<gfir::ResultOp, ac::TableReadOp, ac::TableMapOp>(op) ||
        (isa_and_nonnull<ac::TableGetOp>(op) && !cast<OpResult>(v).getResultNumber()))
      mark(group[id]);
    for (unsigned input : node.inputs)
      users[group[input]].push_back(group[id]);
  }
  while (!pending.empty()) {
    unsigned id = pending.pop_back_val();
    auto &node = nodes[id];
    unsigned defId = instances[node.owner].definition;
    auto &def = program.definitions[defId];
    Value v = def.wires[*node.field].endpoint.value;
    unsigned slot = v.getDefiningOp() ? def.valueWires.at(v).front()
                                      : plan.inputSlot[defId][*node.field];
    plan.checked[defId][slot] = true;
    for (unsigned user : users[id])
      mark(user);
  }
}
} // namespace

FailureOr<SchedulePlan> buildSchedulePlan(const gfir::StructuredProgram &program,
                                          MergePolicy policy, bool fuseLoops) {
  if (!program.transactions || !program.hierarchy || !program.dependencies) {
    gfir::RootOp root = program.root;
    return root.emitOpError("Work scheduling requires a bound dependency graph");
  }
  const auto &occurrences = program.hierarchy->occurrences;
  const auto &txs = program.transactions->transactions;
  const auto &graph = *program.dependencies;
  SchedulePlan plan;
  plan.segments.resize(program.definitions.size());
  plan.live.resize(program.definitions.size());
  plan.inputSlot.resize(program.definitions.size());
  for (auto [i, def] : llvm::enumerate(program.definitions)) {
    if (def.construction && i != program.rootIndex) {
      gfir::ModuleOp child = def.module;
      return child.emitOpError("behavioral C++ supports static construction "
                               "only in the root module");
    }
    plan.live[i].resize(def.wires.size());
    auto &slots = plan.inputSlot[i];
    for (auto [id, wire] : llvm::enumerate(def.wires)) {
      bool sameTable = wire.tableField && id &&
          def.wires[id - 1].endpoint.value == wire.endpoint.value &&
          def.wires[id - 1].low == wire.low;
      slots.push_back(sameTable ? slots.back() : unsigned(id));
    }
  }

  // Some producers (e.g. Table reads returning records) create several
  // logical fields in one operation. Union ALL their dependencies before
  // scheduling; choosing the first field encountered can read stale data.
  bool grouped = false;
  std::vector<unsigned> group, owner;
  llvm::DenseMap<std::pair<unsigned, unsigned>, unsigned> packedInputs;
  llvm::DenseMap<std::pair<unsigned, Value>, unsigned> producer;
  for (auto [id, node] : llvm::enumerate(graph.nodes)) {
    group.push_back(id);
    owner.push_back(node.owner);
    if (!node.field)
      continue;
    auto &actual = occurrences[node.owner];
    plan.live[actual.definition][*node.field] = true;
    auto &def = program.definitions[actual.definition];
    auto &wire = def.wires[*node.field];
    Value v = wire.endpoint.value;
    auto *op = v.getDefiningOp();
    if (!op && actual.parent) {
      owner[id] = *actual.parent;
      if (wire.tableField) {
        unsigned slot = plan.inputSlot[actual.definition][*node.field];
        group[id] = packedInputs.try_emplace({node.owner, slot}, id).first->second;
        grouped |= group[id] != id;
      }
    }
    if (!op || wire.call || isa<gfir::ReadOp, ac::BitsConstantOp, ac::BitsConstant4Op,
                                ac::ValueZeroOp, ac::StructCreateOp, ac::StructGetOp>(op))
      continue;
    // indexedChildField reads this projection directly from the child.
    // Merging its siblings here would create a dependency on fields that
    // may not exist until a later Rule, even though there is no shared slot.
    if (auto read = dyn_cast<ac::StaticGetOp>(op);
        read && read.getKind() == "select" && wire.dependencies.size() == 1 &&
        def.wires[wire.dependencies.front()].call)
      continue;
    group[id] = producer.try_emplace({node.owner, v}, id).first->second;
    grouped |= group[id] != id;
  }
  ArrayRef<unsigned> materialized = graph.order;
  std::vector<unsigned> reordered;
  if (grouped) {
    auto sorted = gfir::orderMaterializations(program, group, owner,
                                              &plan.indexedGraph,
                                              &plan.indexedSchedule);
    if (failed(sorted))
      return failure();
    reordered = std::move(*sorted);
    materialized = reordered;
  } else if (graph.indexedGraph) {
    plan.indexedGraph = *graph.indexedGraph;
    plan.indexedSchedule = graph.indexedSchedule;
  }

  planStorage(program, group, plan);

  // Scalar actions retain the existing batching. Indexed actions may share
  // one Work segment only within the same traversal and branch mask.
  std::vector<unsigned> batch(graph.nodes.size());
  if (graph.indexedGraph) {
    if (fuseLoops)
      fuseAdjacentLoops(plan.indexedGraph, plan.indexedSchedule);
    plan.nodeSteps.resize(graph.nodes.size());
    unsigned run = 0;
    for (auto &loop : plan.indexedSchedule.groups) {
      if (loop.axes.empty())
        continue;
      const std::vector<unsigned> *previous = nullptr;
      for (unsigned id : loop.body) {
        auto &active = plan.indexedGraph.nodes[id].active;
        if (!previous || active != *previous)
          ++run;
        batch[id] = run;
        previous = &active;
      }
    }
  }

  struct Action {
    unsigned owner, node;
    Evaluation evaluation;
  };
  std::vector<std::vector<Action>> buckets(txs.size() + 1);
  std::vector<unsigned> order;
  std::vector<unsigned> before(txs.size());
  for (unsigned id : materialized) {
    auto &node = graph.nodes[id];
    if (!node.field) {
      before[id] = order.size();
      order.push_back(id);
      continue;
    }
    auto &actual = occurrences[node.owner];
    unsigned field = *node.field;
    auto &wire = program.definitions[actual.definition].wires[field];
    auto &steps = buckets[order.size()];
    Value v = wire.endpoint.value;
    if (isa<BlockArgument>(v) && actual.parent) {
      auto &source = graph.nodes[node.inputs.front()];
      unsigned slot = plan.inputSlot[actual.definition][field];
      steps.push_back({*actual.parent, id, {*source.field, actual.declaration, slot}});
    } else if (producer.contains({node.owner, v})) {
      steps.push_back({node.owner, id, {field}});
    }
  }

  // Only consecutive Rule chains without an intervening calculation can
  // share a Work segment. Queue credit is a direct Rule -> Rule edge.
  std::vector<WorkNode> nodes;
  for (auto &tx : txs)
    nodes.push_back({tx.originOccurrence, 0, {}});
  llvm::DenseSet<std::pair<unsigned, unsigned>> direct;
  for (auto &source : graph.sources) {
    if (source.to >= txs.size() || !direct.insert({source.from, source.to}).second)
      continue;
    nodes[source.from].successors.push_back(source.to);
    ++nodes[source.to].predecessors;
  }
  auto next = partitionWork(nodes, policy);
  llvm::DenseMap<Operation *, Operation *> shared;
  for (auto [i, tx] : llvm::enumerate(txs)) {
    Operation *successor = nullptr;
    if (next[i] && batch[*next[i]] == batch[i] &&
        before[*next[i]] == before[i] + 1 && buckets[before[i] + 1].empty())
      successor = txs[*next[i]].rule;
    auto [entry, first] = shared.try_emplace(tx.rule, successor);
    if (!first && entry->second != successor)
      entry->second = nullptr;
  }

  // Intern runs by relative identity, never by physical instance path.
  // A repeated module shares both its computation and its Rule functions.
  std::vector<std::map<WorkSegment, unsigned>> entries(program.definitions.size());
  auto intern = [&](unsigned owner, WorkSegment segment) {
    auto def = occurrences[owner].definition;
    auto &table = plan.segments[def];
    auto [entry, first] = entries[def].try_emplace(segment, table.size());
    if (first)
      table.push_back(std::move(segment));
    return entry->second;
  };
  auto publish = [&](unsigned node, unsigned owner, WorkSegment segment,
                     std::vector<unsigned> ids) {
    unsigned origin = owner;
    unsigned local = intern(owner, std::move(segment));
    unsigned entry = local;
    while (auto parent = occurrences[owner].parent) {
      auto child = occurrences[owner].declaration;
      entry = intern(*parent, {{}, child, entry, {}});
      owner = *parent;
    }
    if (graph.indexedGraph)
      plan.nodeSteps[node].push_back(plan.steps.size());
    plan.steps.push_back({origin, std::move(ids), local, entry});
  };
  unsigned pos = 0;
  for (;;) {
    auto &values = buckets[pos];
    for (unsigned i = 0; i < values.size();) {
      unsigned owner = values[i].owner;
      unsigned node = values[i].node;
      WorkSegment run;
      do {
        run.compute.push_back(values[i++].evaluation);
      } while (i < values.size() && values[i].owner == owner &&
               batch[values[i].node] == batch[node]);
      publish(node, owner, std::move(run), {});
    }
    if (pos == order.size())
      break;
    unsigned first = order[pos];
    unsigned owner = nodes[first].owner;
    std::vector<unsigned> ids;
    WorkSegment segment;
    do {
      unsigned id = order[pos++];
      ids.push_back(id);
      segment.rules.push_back(txs[id].rule);
    } while (shared.lookup(segment.rules.back()));
    publish(first, owner, std::move(segment), std::move(ids));
  }
  return plan;
}

FailureOr<std::string> describeSchedule(ModuleOp package, bool staticLoopReuse) {
  if (!package->hasAttr("gfir.hierarchy"))
    return package.emitOpError(
        "Work scheduling requires GFIR linked with --preserve-hierarchy");
  auto program = gfir::analyzeProgram(package, gfir::TableDemand::WholeRows);
  if (failed(program))
    return failure();
  auto plan = buildSchedulePlan(*program, MergePolicy::LinearChain,
                                staticLoopReuse);
  if (failed(plan))
    return failure();
  auto edges = gfir::projectRuleEdges(*program);
  if (failed(edges))
    return failure();
  std::string text;
  llvm::raw_string_ostream out(text);
  const gfir::QueueAnalysis empty;
  (program->queueAnalysis ? *program->queueAnalysis : empty).print(*program, *edges, out);
  const auto &txs = program->transactions->transactions;
  std::vector<unsigned> groups(txs.size());
  const auto &hierarchy = *program->hierarchy;
  for (auto [index, loop] : llvm::enumerate(plan->indexedSchedule.groups)) {
    out << "group " << index << " axes=[";
    llvm::interleaveComma(loop.axes, out, [&](const gfir::LoopAxis &axis) {
      using D = gfir::LoopDirection;
      out << axis.extent << " "
          << (axis.direction == D::Reverse ? "reverse"
            : axis.direction == D::Forward ? "forward" : "independent");
    });
    out << "] body=[";
    llvm::interleaveComma(loop.body, out, [&](unsigned id) {
      out << plan->indexedGraph.describe(id);
    });
    out << "]\n";
  }
  out << "order";
  for (const auto &step : plan->steps)
    for (unsigned id : step.transactions)
      out << " " << hierarchy.describe("root", step.owner) << "."
          << SymbolTable::getSymbolName(txs[id].rule).getValue();
  out << "\n";
  // Print the same interleaving used by Work. Rule-only projections below
  // retain the original edge reasons for existing diagnostic consumers.
  for (auto [index, group] : llvm::enumerate(plan->steps)) {
    if (group.transactions.empty()) {
      unsigned defId = hierarchy.occurrences[group.owner].definition;
      auto &def = program->definitions[defId];
      auto &segment = plan->segments[defId][group.localSegment];
      out << "compute " << index << " " << hierarchy.describe("root", group.owner)
          << " segment=" << group.localSegment << " values=";
      llvm::interleaveComma(segment.compute, out, [&](const Evaluation &action) {
        auto &wire = def.wires[action.field];
        out << action.field << ":";
        if (action.child) {
          out << SymbolTable::getSymbolName(action.child).getValue()
              << ".input[" << action.destination << "]";
        } else if (wire.fifoQuery) {
          auto [fifo, query] = *wire.fifoQuery;
          using Query = gfir::StructuredFifoQuery;
          out << SymbolTable::getSymbolName(def.clocked->fifos[fifo].instance).getValue()
              << (query == Query::Ready ? ".ready" : query == Query::Valid ? ".valid" : ".data");
        } else {
          out << wire.endpoint.value.getDefiningOp()->getName().getStringRef();
        }
      });
      out << "\n";
      continue;
    }
    out << "work " << index << " "
        << program->hierarchy->describe("root", group.owner)
        << " segment=" << group.localSegment << " rules=";
    llvm::interleaveComma(group.transactions, out, [&](unsigned id) {
      groups[id] = index;
      out << SymbolTable::getSymbolName(txs[id].rule).getValue();
    });
    out << "\n";
  }
  std::map<std::pair<unsigned, unsigned>, unsigned> grouped;
  for (auto &edge : *edges)
    if (groups[edge.from] != groups[edge.to])
      ++grouped[{groups[edge.from], groups[edge.to]}];
  for (auto &[edge, count] : grouped)
    out << "work-edge " << edge.first << " -> " << edge.second
        << " sources=" << count << "\n";
  out << "collect requests after all Work segments\n";
  return text;
}
} // namespace acir::gfir_to_cpp
