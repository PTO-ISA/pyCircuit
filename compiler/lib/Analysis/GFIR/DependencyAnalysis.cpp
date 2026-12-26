// SPDX-License-Identifier: BSD-3-Clause
#include "Analysis/GFIR/DependencyAnalysis.h"
#include "pycircuit/Analysis/GFIR/ConstructionPlan.h"
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "mlir/IR/SymbolTable.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include <map>
#include <queue>

using namespace mlir;

namespace acir::gfir {
namespace {

using Budget = ac::detail::SourceCheckBudget;
using Key = TransactionAnalysis::IndexKey;
using Point = std::pair<unsigned, unsigned>;
using Reason = QueueDependency::Reason;

// Keep a field boundary across both sides of a call, including purely
// combinational children. A child is not a single schedulable operation.
class Builder {
  StructuredProgram &program;
  Budget &budget;
  const StructuredHierarchy &hierarchy;
  const std::vector<BoundTransaction> &txs;
  const QueueAnalysis *queues;
  TableDemand demand;
  ProgramDependencies graph;
  llvm::DenseSet<Point> packed;
  llvm::DenseMap<Key, unsigned> rules, children;
  llvm::DenseMap<Point, unsigned> fields;

  StructuredDefinition &definition(unsigned owner) {
    return program.definitions[hierarchy.occurrences[owner].definition];
  }

  unsigned field(unsigned owner, unsigned wire) {
    auto [it, fresh] = fields.try_emplace({owner, wire}, graph.nodes.size());
    if (fresh)
      graph.nodes.push_back({owner, wire, {}});
    return it->second;
  }
  void input(unsigned to, unsigned owner, unsigned wire) {
    // Interning an input can grow nodes. Never retain a reference across it.
    unsigned id = field(owner, wire);
    graph.nodes[to].inputs.push_back(id);
  }
  void producer(unsigned to, unsigned rule, Reason reason) {
    graph.nodes[to].inputs.push_back(rule);
    graph.sources.push_back({rule, to, reason});
  }
  LogicalResult captureInputs(StructuredDefinition &def, Operation *callable,
                              SmallVectorImpl<unsigned> &inputs);
  LogicalResult roots();
  LogicalResult expand(unsigned id);
  LogicalResult indexConstruction(const ConstructionPlan &construction);
  LogicalResult verifyUnusedFeedback();
  LogicalResult sort();
  LogicalResult cycle(ArrayRef<unsigned> pending);

public:
  Builder(StructuredProgram &p, Budget &b, TableDemand mode)
      : program(p), budget(b), hierarchy(*p.hierarchy),
        txs(p.transactions->transactions),
        queues(p.queueAnalysis ? &*p.queueAnalysis : nullptr), demand(mode) {}

  LogicalResult run() {
    budget.setPhase("binding same-cycle dependencies");
    if (failed(roots()))
      return failure();
    // Iterative demand walk. Do not expand unused outputs, unrelated ports
    // or whole instance preparations. Committed state stops the walk.
    for (unsigned i = txs.size(); i < graph.nodes.size(); ++i)
      if (failed(expand(i)))
        return failure();
    if (failed(sort()) || failed(verifyUnusedFeedback()))
      return failure();
    program.dependencies = std::move(graph);
    return success();
  }
};

// A Rule or Method can capture a record but observe only one member. Follow
// direct StructGet chains through nested regions. Any other use (including
// passing a value to a Method) consumes that entire subtree conservatively.
// These facts are relative to a definition and shared by all its instances.
LogicalResult Builder::captureInputs(StructuredDefinition &def, Operation *callable,
                                     SmallVectorImpl<unsigned> &inputs) {
  struct Projection {
    Value value;
    unsigned depth;
    SmallVector<unsigned, 2> leaves;
  };
  SmallVector<Projection, 4> pending;
  auto args = callable->getRegion(0).front().getArguments();
  if (auto method = dyn_cast<MethodOp>(callable))
    args = method.getCaptureArguments();
  for (auto [arg, captured] : llvm::zip_equal(args, callable->getOperands())) {
    auto &ids = def.valueWires.at(captured);
    if (failed(budget.debit(ids.size(), callable)))
      return failure();
    pending.push_back({arg, 0, {ids.begin(), ids.end()}});
  }
  while (!pending.empty()) {
    auto item = pending.pop_back_val();
    bool whole = false;
    for (Operation *user : item.value.getUsers()) {
      auto get = dyn_cast<ac::StructGetOp>(user);
      if (!get) {
        whole = true;
        continue;
      }
      if (failed(budget.debit(1 + item.leaves.size(), get)))
        return failure();
      Projection selected{get.getResult(), item.depth + 1, {}};
      for (unsigned id : item.leaves) {
        auto &path = def.wires[id].endpoint.path;
        if (item.depth < path.size() && path[item.depth] == get.getFieldAttr())
          selected.leaves.push_back(id);
      }
      if (selected.leaves.empty())
        return get.emitOpError("missing captured field");
      pending.push_back(std::move(selected));
    }
    if (whole)
      llvm::append_range(inputs, item.leaves);
    if (item.depth) {
      if (!whole)
        item.leaves.clear();
      graph.projections.try_emplace(item.value, std::move(item.leaves));
    }
  }
  llvm::sort(inputs);
  inputs.erase(std::unique(inputs.begin(), inputs.end()), inputs.end());
  return success();
}

LogicalResult Builder::roots() {
  llvm::DenseMap<Operation *, SmallVector<unsigned, 4>> captures;
  for (auto [id, tx] : llvm::enumerate(txs)) {
    rules.try_emplace({tx.originOccurrence, tx.rule}, id);
    graph.nodes.push_back({tx.originOccurrence, std::nullopt, {}});
  }
  for (auto [index, occurrence] : llvm::enumerate(hierarchy.occurrences)) {
    unsigned owner = index;
    auto &def = definition(owner);
    if (failed(budget.debit(1 + occurrence.children.size(), def.module)))
      return failure();
    for (unsigned child : occurrence.children) {
      auto instance = hierarchy.occurrences[child].declaration;
      children.try_emplace({owner, instance}, child);
    }
    // External observations and raw handshakes are roots even without a Rule.
    if (!occurrence.parent)
      for (auto &output : def.outputs)
        field(owner, output.wire);
    if (!def.clocked)
      continue;
    for (auto &rule : def.clocked->rules) {
      auto id = rules.at({owner, rule.operation});
      // Call effects include nested Methods and identify their actual
      // receivers. All captured fields feed the outer Rule's Work.
      llvm::SmallDenseSet<Point, 4> seen;
      auto bind = [&](unsigned receiver, Operation *callable) -> LogicalResult {
        if (!callable->getNumOperands())
          return success();
        auto [it, fresh] = captures.try_emplace(callable);
        if (fresh && failed(captureInputs(definition(receiver), callable, it->second)))
          return failure();
        if (failed(budget.debit(it->second.size(), callable)))
          return failure();
        for (unsigned wire : it->second)
          if (seen.insert({receiver, wire}).second)
            input(id, receiver, wire);
        return success();
      };
      if (failed(bind(owner, rule.operation)))
        return failure();
      for (const auto &effect : txs[id].effects)
        if (effect.kind == BoundEffect::Call &&
            failed(bind(effect.ownerOccurrence, effect.target)))
          return failure();
    }
    for (auto &fifo : def.clocked->fifos)
      for (CallOp raw : {fifo.rawInput, fifo.rawOutput})
        if (raw)
          for (Value value : raw.getInputs())
            for (unsigned wire : def.valueWires.at(value))
              field(owner, wire);
  }
  if (queues)
    for (auto [index, access] : llvm::enumerate(queues->accesses)) {
      unsigned to = access.transaction;
      for (unsigned pop : access.admission.externalPops)
        producer(to, queues->accesses[pop].transaction, {Reason::PopCredit, pop, unsigned(index)});
      // A raw handshake has no fire bit. Its take value must be ready at
      // the actual queue owner before a caller can rely on the credit.
      if (access.admission.rawPop) {
        auto &queue = queues->queues[access.queue];
        unsigned owner = queue.resource.ownerOccurrence;
        auto &def = definition(owner);
        auto raw = def.clocked->fifos[queue.fifo].rawOutput;
        input(to, owner, def.valueWires.at(raw.getInputs().front()).front());
      }
    }
  return success();
}

LogicalResult Builder::expand(unsigned id) {
  unsigned owner = graph.nodes[id].owner;
  unsigned index = *graph.nodes[id].field;
  auto &occurrence = hierarchy.occurrences[owner];
  auto &def = definition(owner);
  auto &wire = def.wires[index];
  if (failed(budget.debit(1 + wire.dependencies.size(), def.module)))
    return failure();

  if (demand == TableDemand::WholeRows && wire.tableField) {
    // The selected packed Table is one physical operand. Retain each path
    // as an individual fact; the consumer can group its producer once.
    if (packed.insert({owner, index}).second) {
      auto &leaves = def.valueWires.at(wire.endpoint.value);
      unsigned start = index;
      while (start > leaves.front() && def.wires[start - 1].low == wire.low)
        --start;
      for (unsigned other = start;
           other <= leaves.back() && def.wires[other].low == wire.low; ++other) {
        if (failed(budget.debit(1, def.module)))
          return failure();
        packed.insert({owner, other});
        field(owner, other);
      }
    }
  }
  if (auto arg = dyn_cast<BlockArgument>(wire.endpoint.value)) {
    if (!occurrence.parent)
      return success();
    auto call = program.instanceCalls.lookup(occurrence.declaration);
    if (!call || arg.getArgNumber() >= call.getInputs().size())
      return def.module.emitOpError("unbound graph input in ")
             << hierarchy.describe("root", owner);
    unsigned parent = *occurrence.parent;
    auto &outer = definition(parent);
    auto actual = call.getInputs()[arg.getArgNumber()];
    auto &leaves = outer.valueWires.at(actual);
    unsigned ordinal = index - def.valueWires.at(arg).front();
    if (ordinal >= leaves.size() ||
        outer.wires[leaves[ordinal]].endpoint.path != wire.endpoint.path)
      return call.emitOpError("unresolved graph input field");
    input(id, parent, leaves[ordinal]);
    return success();
  }
  if (wire.call) {
    auto child = children.find({owner, wire.call->receiver});
    if (child == children.end())
      return def.module.emitOpError("unbound child output");
    auto &output = definition(child->second).outputs[wire.call->output];
    input(id, child->second, output.wire);
    return success();
  }
  if (wire.ruleResult) {
    // Even an old-state snapshot needs its producer's final availability.
    auto rule = def.clocked->rules[wire.ruleResult->first].operation;
    producer(id, rules.at({owner, rule}), {Reason::RuleResult, {}, {}});
    return success();
  }
  if (wire.fifoQuery && wire.fifoQuery->second == StructuredFifoQuery::Ready) {
    auto &fifo = def.clocked->fifos[wire.fifoQuery->first];
    if (fifo.downstreamPop) {
      auto &q = queues->queues[queues->queueIds.at({owner, fifo.instance})];
      if (failed(budget.debit(q.pops.size(), fifo.instance)))
        return failure();
      for (unsigned pop : q.pops)
        producer(id, queues->accesses[pop].transaction, {Reason::ReadySignal, pop, {}});
    }
  }
  for (unsigned dep : wire.dependencies) {
    if (dep >= def.wires.size())
      return def.module.emitOpError("unexpected non-field graph dependency");
    input(id, owner, dep);
  }
  return success();
}

// Order either the semantic graph or a consumer's grouping of it. Give
// independent Rules a stable priority. Drain ready fields from the same
// owner together so a wide port doesn't require one call per bit/field.
static bool linearize(const ProgramDependencies &graph, ArrayRef<unsigned> group,
                      ArrayRef<unsigned> owner, std::vector<unsigned> &order,
                      std::vector<unsigned> &pending) {
  auto rep = [&](unsigned id) { return group.empty() ? id : group[id]; };
  pending.resize(graph.nodes.size());
  std::vector<SmallVector<unsigned, 2>> users(graph.nodes.size());
  std::priority_queue<unsigned, std::vector<unsigned>, std::greater<unsigned>> rules;
  std::map<unsigned, SmallVector<unsigned, 4>> ready;
  auto enqueue = [&](unsigned id) {
    if (!graph.nodes[id].field)
      rules.push(id);
    else
      ready[owner.empty() ? graph.nodes[id].owner : owner[id]].push_back(id);
  };
  for (auto [id, node] : llvm::enumerate(graph.nodes))
    for (unsigned input : node.inputs) {
      ++pending[rep(id)];
      users[rep(input)].push_back(rep(id));
    }
  unsigned count = 0;
  for (unsigned id = 0; id < graph.nodes.size(); ++id)
    if (rep(id) == id) {
      ++count;
      if (!pending[id])
        enqueue(id);
    }
  unsigned current = 0;
  while (!ready.empty() || !rules.empty()) {
    unsigned id;
    if (!ready.empty()) {
      auto it = ready.find(current);
      if (it == ready.end())
        it = ready.begin();
      current = it->first;
      id = it->second.pop_back_val();
      if (it->second.empty())
        ready.erase(it);
    } else {
      id = rules.top();
      rules.pop();
    }
    order.push_back(id);
    for (unsigned user : users[id])
      if (!--pending[user])
        enqueue(user);
  }
  return order.size() == count;
}

// A pure cycle must contain a forward reference in its outermost
// definition. Check those cones once per definition: all Rule and Queue
// dependencies have already been rooted in the actual instance graph.
// Keep verifier-only fields out of both Work and indexed loop schedules.
LogicalResult Builder::verifyUnusedFeedback() {
  const unsigned live = graph.nodes.size();
  const auto sources = graph.sources.size();
  llvm::BitVector seen(program.definitions.size());
  for (auto [owner, instance] : llvm::enumerate(hierarchy.occurrences)) {
    if (seen.test(instance.definition))
      continue;
    seen.set(instance.definition);
    auto &def = definition(owner);
    for (auto [id, wire] : llvm::enumerate(def.wires)) {
      if (wire.call) {
        auto call = wire.endpoint.value.getDefiningOp<CallOp>();
        if (id != def.valueWires.at(call.getOutputs().front()).front())
          continue;
        for (Value v : call.getInputs()) {
          auto &actual = def.valueWires.at(v);
          if (actual.front() >= id)
            for (unsigned leaf : actual)
              field(owner, leaf);
        }
      } else if (llvm::any_of(wire.dependencies, [id](unsigned dep) { return dep >= id; }))
        field(owner, id);
    }
  }
  if (graph.nodes.size() == live)
    return success();

  ProgramDependencies unused;
  for (unsigned id = live; id < graph.nodes.size(); ++id) {
    auto owner = graph.nodes[id].owner;
    auto index = *graph.nodes[id].field;
    auto v = definition(owner).wires[index].endpoint.value;
    auto get = v.getDefiningOp<ac::StaticGetOp>();
    // Shifted edges have a coordinate domain, not a scalar direction.
    if ((!get || get.getKind() != "select") && failed(expand(id)))
      return failure();
    auto &node = unused.nodes.emplace_back(owner, index);
    for (unsigned dep : graph.nodes[id].inputs)
      if (dep >= live)
        node.inputs.push_back(dep - live);
  }
  graph.nodes.resize(live);
  graph.sources.resize(sources);
  std::vector<unsigned> pending;
  if (!linearize(unused, {}, {}, unused.order, pending))
    return program.root.emitOpError("unused combinational dependency cycle");
  return success();
}

static LogicalResult scheduleSites(RootOp root, const IndexedGraph &indexed,
                                   IndexedSchedule &schedule,
                                   std::vector<unsigned> &order) {
  std::string error;
  if (!scheduleIndexed(indexed, schedule, error))
    return root.emitOpError() << error;
  for (auto &group : schedule.groups)
    llvm::append_range(order, group.body);
  return success();
}

// Ownership is breadth-first. The entire subtree of a constructed instance
// runs once for each selected coordinate of that declaration. Root graph
// operations instead have their own domains, including the Queue queries.
LogicalResult Builder::indexConstruction(const ConstructionPlan &construction) {
  std::vector<const ConstructionDomain *> inherited(hierarchy.occurrences.size());
  for (auto [owner, instance] : llvm::enumerate(hierarchy.occurrences)) {
    if (!instance.parent)
      continue;
    auto parent = *instance.parent;
    inherited[owner] = hierarchy.occurrences[parent].parent
        ? inherited[parent] : construction.domain(instance.declaration);
  }
  // A scalar Method actual is not a broadcast value. Treating it as one
  // would count N physical writers as a single transaction. References
  // inside one constructed subtree inherit the same lane. Across different
  // construction sites even equal extents cannot establish that binding.
  for (auto [owner, instance] : llvm::enumerate(hierarchy.occurrences))
    for (unsigned target : instance.references)
      if (inherited[owner] != inherited[target]) {
        InstanceOp declaration = instance.declaration;
        return declaration.emitOpError(
            "module reference crosses construction domains without a lane binding");
      }
  for (auto &[caller, receiver] : hierarchy.receivers)
    if (inherited[caller.first] != inherited[receiver])
      return caller.second->emitOpError(
          "Method call crosses construction domains without a lane binding");
  auto &indexed = graph.indexedGraph.emplace();
  indexed.nodes.reserve(graph.nodes.size());
  for (auto [id, node] : llvm::enumerate(graph.nodes)) {
    auto *site = inherited[node.owner];
    std::string name = hierarchy.describe("root", node.owner);
    if (node.field) {
      auto &def = definition(node.owner);
      auto *op = def.wires[*node.field].endpoint.value.getDefiningOp();
      if (!hierarchy.occurrences[node.owner].parent)
        site = construction.domain(op);
      name += ".field[" + std::to_string(*node.field) + "]";
    } else {
      name += "." + SymbolTable::getSymbolName(txs[id].rule).str();
    }
    if (site) {
      if (failed(budget.debit(site->active.size(), definition(node.owner).module)))
        return failure();
      indexed.addNode(site->extents, std::move(name), site->active);
    } else {
      indexed.addNode({}, std::move(name));
    }
  }

  // Preserve every original field dependency. Only a select changes the
  // coordinate: dense lane numbers in the binding are relative to the
  // selected producer and to the consumer, not to a shared storage array.
  for (auto [id, node] : llvm::enumerate(graph.nodes)) {
    auto &def = definition(node.owner);
    ac::StaticGetOp get;
    if (node.field)
      get = def.wires[*node.field].endpoint.value.getDefiningOp<ac::StaticGetOp>();
    if (!get || get.getKind() != "select") {
      for (unsigned input : node.inputs)
        indexed.addEdge(input, id);
      continue;
    }
    auto &target = indexed.nodes[id].active;
    if (get.getSources().size() != (target.empty() ? 1 : target.size()))
      return get.emitOpError("coordinate count differs from the consumer domain");
    unsigned ordinal = *node.field - def.valueWires.at(get.getResult()).front();
    for (auto [lane, source] : llvm::enumerate(get.getSources())) {
      auto &leaves = def.valueWires.at(get.getDrivers()[source]);
      if (ordinal >= leaves.size())
        return get.emitOpError("missing selected driver field");
      auto it = fields.find({node.owner, leaves[ordinal]});
      if (it == fields.end())
        return get.emitOpError("missing selected driver dependency");
      auto &origin = indexed.nodes[it->second].active;
      unsigned index = get.getIndices()[lane];
      if (index >= (origin.empty() ? 1 : origin.size()))
        return get.emitOpError("driver lane outside construction domain at lane ")
               << lane << ": " << index;
      indexed.addMapping(it->second, id, origin.empty() ? 0 : origin[index],
                         target.empty() ? 0 : target[lane]);
    }
  }
  return scheduleSites(program.root, indexed, graph.indexedSchedule, graph.order);
}

LogicalResult Builder::sort() {
  auto &root = program.definitions[program.rootIndex];
  if (root.construction)
    return indexConstruction(*root.construction);
  std::vector<unsigned> pending;
  std::vector<unsigned> owner;
  for (auto &node : graph.nodes) {
    auto parent = hierarchy.occurrences[node.owner].parent;
    bool binding = parent && node.field &&
        isa<BlockArgument>(definition(node.owner).wires[*node.field].endpoint.value);
    owner.push_back(binding ? *parent : node.owner);
  }
  return linearize(graph, {}, owner, graph.order, pending) ? success() : cycle(pending);
}

LogicalResult Builder::cycle(ArrayRef<unsigned> pending) {
  auto first = llvm::find_if(pending, [](unsigned n) { return n != 0; });
  unsigned at = first - pending.begin();
  llvm::DenseSet<unsigned> seen;
  SmallVector<unsigned> path;
  while (seen.insert(at).second) {
    path.push_back(at);
    at = *llvm::find_if(graph.nodes[at].inputs, [&](unsigned p) { return pending[p]; });
  }
  unsigned start = at;
  auto describe = [&](unsigned id) {
    auto &node = graph.nodes[id];
    auto text = hierarchy.describe("root", node.owner);
    if (!node.field)
      return text + "." + SymbolTable::getSymbolName(txs[id].rule).str();
    return text + ".field[" + std::to_string(*node.field) + "]";
  };
  llvm::DenseMap<Point, const Reason *> reasons;
  for (auto &source : graph.sources)
    reasons.try_emplace({source.from, source.to}, &source.reason);
  auto error = program.root.emitOpError(queues ? "Queue dependency cycle: "
                                              : "Rule result dependency cycle: ");
  error << describe(at);
  for (unsigned to : llvm::reverse(path)) {
    if (auto *cause = reasons.lookup({at, to}); cause && cause->pop) {
      auto &pop = queues->accesses[*cause->pop];
      auto &q = queues->queues[pop.queue];
      error << " --[" << hierarchy.describe("root", q.resource.ownerOccurrence)
            << "." << SymbolTable::getSymbolName(q.resource.declaration).str()
            << " downstream_pop pop -> " << (cause->push ? "push" : "ready") << "]";
      auto &tx = txs[pop.transaction];
      for (auto step = tx.effects[pop.step].caller; step; step = tx.effects[*step].caller)
        error << " via " << SymbolTable::getSymbolName(tx.effects[*step].target).str();
    }
    error << " -> " << describe(to);
    at = to;
    if (at == start)
      break;
  }
  return failure();
}
} // namespace

LogicalResult analyzeDependencies(StructuredProgram &program, Budget &budget,
                                  TableDemand demand) {
  return Builder(program, budget, demand).run();
}

FailureOr<std::vector<unsigned>>
orderMaterializations(const StructuredProgram &program, ArrayRef<unsigned> group,
                      ArrayRef<unsigned> owner, IndexedGraph *indexedGraph,
                      IndexedSchedule *indexedSchedule) {
  const auto &graph = *program.dependencies;
  RootOp root = program.root;
  if (group.size() != graph.nodes.size() || owner.size() != graph.nodes.size())
    return root.emitOpError("incomplete field materialization plan");
  for (auto [i, rep] : llvm::enumerate(group))
    if (rep >= group.size() || group[rep] != rep ||
        (i != rep && (!graph.nodes[i].field || !graph.nodes[rep].field ||
                      graph.nodes[i].owner != graph.nodes[rep].owner)))
      return root.emitOpError("invalid field materialization group");
  std::vector<unsigned> order, pending;
  if (graph.indexedGraph) {
    // Keep the representative's original ID. Non-representative fields
    // have no domain of their own, but contribute ALL their indexed edges.
    IndexedGraph physical;
    const auto &logical = *graph.indexedGraph;
    physical.nodes.reserve(group.size());
    for (auto [id, rep] : llvm::enumerate(group)) {
      const auto &node = logical.nodes[id];
      if (id == rep) {
        physical.nodes.push_back(node);
      } else {
        if (node.extents != logical.nodes[rep].extents ||
            node.active != logical.nodes[rep].active)
          return root.emitOpError("cannot materialize fields from different domains");
        physical.addNode({0});
      }
    }
    for (auto &edge : logical.edges) {
      unsigned from = group[edge.from], to = group[edge.to];
      if (edge.coordinates.empty())
        physical.addEdge(from, to, edge.offset);
      else
        for (auto [p, c] : edge.coordinates)
          physical.addMapping(from, to, p, c);
    }
    IndexedSchedule schedule;
    if (failed(scheduleSites(root, physical, schedule, order)))
      return failure();
    if (indexedGraph)
      *indexedGraph = std::move(physical);
    if (indexedSchedule)
      *indexedSchedule = std::move(schedule);
    return order;
  }
  if (!linearize(graph, group, owner, order, pending))
    return root.emitOpError("materializing fields together would introduce a same-cycle dependency cycle");
  return order;
}

// The legacy schedule report exposes a transitive Rule-only projection.
// Construct it only on request: one shared reduction does not need an
// all-producers x all-consumers edge set during normal compilation.
llvm::BitVector fieldsRequiringStatus(const StructuredProgram &program,
                                      ArrayRef<unsigned> group) {
  auto &nodes = program.dependencies->nodes;
  auto &instances = program.hierarchy->occurrences;
  auto rep = [&](unsigned id) { return group.empty() ? id : group[id]; };
  std::vector<SmallVector<unsigned, 2>> users(nodes.size());
  llvm::BitVector checked(nodes.size());
  SmallVector<unsigned> pending;
  auto mark = [&](unsigned id) {
    if (!checked.test(id)) {
      checked.set(id);
      pending.push_back(id);
    }
  };
  for (auto [id, node] : llvm::enumerate(nodes)) {
    if (!node.field)
      continue;
    auto &def = program.definitions[instances[node.owner].definition];
    Value v = def.wires[*node.field].endpoint.value;
    auto *op = v.getDefiningOp();
    if (isa_and_nonnull<ResultOp, ac::TableReadOp, ac::TableMapOp>(op) ||
        (isa_and_nonnull<ac::TableGetOp>(op) && !cast<OpResult>(v).getResultNumber()))
      mark(rep(id));
    for (unsigned input : node.inputs)
      users[rep(input)].push_back(rep(id));
  }
  // A loop-carried input may come from a later site in template order.
  // Propagate until stable, visiting each representative at most once.
  while (!pending.empty())
    for (unsigned user : users[pending.pop_back_val()])
      mark(user);
  return checked;
}

FailureOr<std::vector<QueueDependency>>
projectRuleEdges(const StructuredProgram &program) {
  auto &graph = *program.dependencies;
  Budget budget{{}};
  budget.setPhase("projecting Rule dependencies for diagnostics");
  auto &txs = program.transactions->transactions;
  std::vector<SmallVector<unsigned, 2>> users(graph.nodes.size());
  for (auto [id, node] : llvm::enumerate(graph.nodes))
    for (unsigned input : node.inputs)
      if (input >= txs.size())
        users[input].push_back(id);
  std::vector<QueueDependency> edges;
  llvm::DenseMap<Point, unsigned> ids;
  llvm::DenseSet<Point> visited;
  for (auto &source : graph.sources) {
    SmallVector<unsigned> stack{source.to};
    // Deduplicate all fields of a result, keeping each pop reason distinct.
    unsigned key = source.reason.pop ? txs.size() + *source.reason.pop : source.from;
    while (!stack.empty()) {
      unsigned id = stack.pop_back_val();
      if (id < txs.size()) {
        if (source.reason.kind != Reason::PopCredit && !visited.insert({key, id}).second)
          continue;
        auto [it, fresh] = ids.try_emplace({source.from, id}, edges.size());
        if (fresh)
          edges.push_back({source.from, id, {}});
        edges[it->second].reasons.push_back(source.reason);
      } else if (visited.insert({key, id}).second) {
        if (failed(budget.debit(1 + users[id].size(), txs[source.from].rule)))
          return failure();
        llvm::append_range(stack, users[id]);
      }
    }
  }
  return edges;
}
} // namespace acir::gfir
