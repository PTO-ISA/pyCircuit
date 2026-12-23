#include "Analysis/GFIR/TransactionAnalysis.h"
#include "mlir/IR/SymbolTable.h"
#include "llvm/ADT/STLExtras.h"
#include <algorithm>

using namespace mlir;

namespace acir::gfir {
namespace {

using Kind = StructuredFifoAccess;
using Budget = ac::detail::SourceCheckBudget;
using Path = analysis::Conditions::Id;

std::string name(const StructuredHierarchy &hierarchy, unsigned owner, Operation *op) {
  return hierarchy.describe("root", owner) + "." + SymbolTable::getSymbolName(op).str();
}

std::string name(const StructuredHierarchy &hierarchy, const BoundTransaction &tx) {
  return name(hierarchy, tx.originOccurrence, tx.rule);
}

std::string name(const StructuredHierarchy &hierarchy, const BoundQueue &q) {
  return name(hierarchy, q.resource.ownerOccurrence, q.resource.declaration);
}

const char *action(Kind kind) {
  return kind == Kind::In ? "push" : kind == Kind::Out ? "pop" : "peek";
}

class QueueSession {
public:
  QueueSession(StructuredProgram &p, Budget &b)
      : program(p), budget(b), hierarchy(*p.hierarchy), analysis(*p.transactions),
        transactions(analysis.transactions) {}

  LogicalResult run();

private:
  StructuredProgram &program;
  Budget &budget;
  const StructuredHierarchy &hierarchy;
  TransactionAnalysis &analysis;
  const std::vector<BoundTransaction> &transactions;
  QueueAnalysis result;
  StructuredDefinition &definition(unsigned owner) {
    return program.definitions[hierarchy.occurrences[owner].definition];
  }
  StructuredFifo &declaration(const BoundQueue &queue) {
    return definition(queue.resource.ownerOccurrence).clocked->fifos[queue.fifo];
  }
  const BoundEffect &effect(const QueueAccess &a) {
    return transactions[a.transaction].effects[a.step];
  }
  void trace(InFlightDiagnostic &problem, const QueueAccess &a);
  LogicalResult collect();
  LogicalResult checkPort(const BoundQueue &q, ArrayRef<unsigned> drivers, CallOp raw);
  LogicalResult admit(const BoundQueue &q);
};

void QueueSession::trace(InFlightDiagnostic &problem, const QueueAccess &a) {
  auto &tx = transactions[a.transaction];
  problem << " [" << name(hierarchy, tx) << " step=" << a.step;
  problem.attachNote(effect(a).site->getLoc())
      << action(a.kind) << " in " << name(hierarchy, tx) << " step=" << a.step;
  for (auto id = effect(a).caller; id; id = tx.effects[*id].caller) {
    auto &call = tx.effects[*id];
    problem << " via " << name(hierarchy, call.ownerOccurrence, call.target);
    problem.attachNote(call.site->getLoc())
        << "through " << name(hierarchy, call.ownerOccurrence, call.target);
  }
  problem << "]";
}

// One definition can occur many times. Bind resources by owner, preserve
// declaration order, and retain each invocation of a shared Method separately.
LogicalResult QueueSession::collect() {
  budget.setPhase("binding Queue accesses");
  using GraphCall = std::pair<unsigned, Operation *>;
  llvm::DenseMap<unsigned, SmallVector<GraphCall>> graph;
  for (auto [id, occurrence] : llvm::enumerate(hierarchy.occurrences)) {
    unsigned owner = id;
    auto &def = definition(owner);
    if (!def.clocked || def.clocked->fifos.empty())
      continue;
    auto &plan = *def.clocked;
    auto [it, fresh] = graph.try_emplace(occurrence.definition);
    if (fresh)
      for (Operation &op : def.module.getBody().front())
        if (auto found = plan.fifoCalls.find(&op); found != plan.fifoCalls.end())
          it->second.emplace_back(found->second.fifo, &op);
    if (failed(budget.debit(plan.fifos.size() + it->second.size(), def.module)))
      return failure();
    unsigned first = result.queues.size();
    for (auto [ordinal, fifo] : llvm::enumerate(plan.fifos)) {
      ResourceKey key{owner, fifo.instance};
      result.queueIds.try_emplace({owner, key.declaration}, result.queues.size());
      result.queues.push_back({key, unsigned(ordinal), fifo.downstreamPop, {}, {}, {}, {}});
    }
    for (auto [fifo, call] : it->second)
      result.queues[first + fifo].graphCalls.push_back(call);
  }
  if (result.queues.empty())
    return success();
  auto &conditions = analysis.conditions;
  for (auto [index, tx] : llvm::enumerate(transactions)) {
    // A guard in an arm can only constrain accesses whose path implies
    // that arm. A common interned prefix proves this cheaply, including
    // guards reached after the access through a nested Method.
    llvm::DenseMap<Path, SmallVector<analysis::Literal, 1>> guards;
    for (auto &item : tx.effects)
      if (item.kind == BoundEffect::Guard && item.path && !item.mayRepeat)
        guards[item.path].push_back(*item.predicate);
    for (auto [step, item] : llvm::enumerate(tx.effects)) {
      if (item.kind != BoundEffect::Queue)
        continue;
      auto key = result.queueIds.find({item.ownerOccurrence, item.target});
      if (key == result.queueIds.end())
        return item.site->emitOpError("missing actual Queue binding");
      auto &q = result.queues[key->second];
      Kind kind = definition(item.ownerOccurrence).clocked->fifoCalls.lookup(item.site).access;
      if (failed(budget.debit(1 + conditions.term(item.path).length, item.site)))
        return failure();
      Path effective = tx.required;
      for (Path id = item.path; id; id = conditions.term(id).parent) {
        effective = conditions.require(effective, conditions.term(id).literal);
        if (auto found = guards.find(id); found != guards.end()) {
          if (failed(budget.debit(found->second.size(), item.site)))
            return failure();
          for (auto literal : found->second)
            effective = conditions.require(effective, literal);
        }
      }
      auto &list = kind == Kind::In ? q.pushes : kind == Kind::Out ? q.pops : q.peeks;
      list.push_back(result.accesses.size());
      result.accesses.push_back({key->second, unsigned(index), unsigned(step), kind,
                                 effective, item.mayRepeat,
                                 {QueueAdmission::HeadValid, {}, {}, false}});
    }
  }
  return success();
}

LogicalResult QueueSession::checkPort(const BoundQueue &q, ArrayRef<unsigned> drivers,
                                     CallOp raw) {
  auto &conditions = analysis.conditions;
  for (auto [index, id] : llvm::enumerate(drivers)) {
    auto &a = result.accesses[id];
    auto *site = effect(a).site;
    if (raw || a.mayRepeat) {
      auto problem = site->emitOpError("Queue physical port conflict on ");
      problem << name(hierarchy, q) << "." << action(a.kind);
      if (raw) {
        problem << " (raw and transactional drivers)";
        problem.attachNote(raw.getLoc()) << "raw driver here";
      } else {
        problem << " (loop may issue more than one request)";
      }
      trace(problem, a);
      return failure();
    }
    // Unlike successive writes, two same-direction transfers inside one
    // Rule also contend. Do not count resource availability as exclusion.
    for (unsigned previous : drivers.take_front(index)) {
      auto &b = result.accesses[previous];
      if (failed(budget.debit(1 + conditions.term(a.condition).length +
                              conditions.term(b.condition).length, site)))
        return failure();
      ++result.comparisons;
      if (conditions.disjoint(a.condition, b.condition))
        continue;
      auto problem = site->emitOpError("Queue physical port conflict on ");
      problem << name(hierarchy, q) << "." << action(a.kind) << " by "
              << name(hierarchy, transactions[b.transaction]) << " and "
              << name(hierarchy, transactions[a.transaction])
              << (!a.condition && !b.condition
                      ? " (two unconditional requests)"
                      : " (cannot prove mutually exclusive Queue requests)");
      trace(problem, b);
      trace(problem, a);
      return failure();
    }
  }
  return success();
}

LogicalResult QueueSession::admit(const BoundQueue &q) {
  auto &fifo = declaration(q);
  for (unsigned id : q.pushes) {
    auto &push = result.accesses[id];
    auto &check = push.admission;
    if (!q.downstreamPop) {
      check.check = QueueAdmission::LocalSpace;
      continue;
    }
    check.check = QueueAdmission::SpaceOrPop;
    check.rawPop = bool(fifo.rawOutput);
    if (failed(budget.debit(q.pops.size(), effect(push).site)))
      return failure();
    for (unsigned other : q.pops) {
      auto &pop = result.accesses[other];
      if (pop.transaction == push.transaction) {
        if (pop.step < push.step)
          check.priorPops.push_back(other);
      } else {
        check.externalPops.push_back(other);
      }
    }
  }
  return success();
}

LogicalResult QueueSession::run() {
  if (failed(collect()))
    return failure();
  if (result.queues.empty())
    return success();
  budget.setPhase("proving Queue port exclusion");
  for (auto &q : result.queues) {
    auto &fifo = declaration(q);
    if (failed(checkPort(q, q.pushes, fifo.rawInput)) ||
        failed(checkPort(q, q.pops, fifo.rawOutput)))
      return failure();
  }
  budget.setPhase("checking Queue admission");
  for (auto &q : result.queues)
    if (failed(admit(q)))
      return failure();
  program.queueAnalysis = std::move(result);
  return success();
}

} // namespace

LogicalResult analyzeQueues(StructuredProgram &program, Budget &budget) {
  return QueueSession(program, budget).run();
}

void QueueAnalysis::print(const StructuredProgram &program, ArrayRef<QueueDependency> edges,
                          llvm::raw_ostream &out) const {
  using Reason = QueueDependency::Reason;
  const auto &hierarchy = *program.hierarchy;
  auto &tx = program.transactions->transactions;
  for (auto [id, q] : llvm::enumerate(queues)) {
    auto &owner = hierarchy.occurrences[q.resource.ownerOccurrence];
    auto &fifo = program.definitions[owner.definition].clocked->fifos[q.fifo];
    out << "queue " << id << " " << name(hierarchy, q)
        << " depth=" << fifo.depth << " latency=" << fifo.latency
        << " policy=" << (q.downstreamPop ? "downstream_pop" : "local_occupancy")
        << " pushes=" << q.pushes.size() << " pops=" << q.pops.size()
        << " peeks=" << q.peeks.size() << "\n";
    for (auto *call : q.graphCalls)
      out << "  graph " << cast<CallOp>(call).getInterfaceAttr().getValue() << "\n";
  }
  for (auto [id, a] : llvm::enumerate(accesses)) {
    auto &check = a.admission;
    auto &item = tx[a.transaction].effects[a.step];
    out << "access " << id << " " << name(hierarchy, tx[a.transaction])
        << " step=" << a.step << " frame=" << item.frame << " "
        << name(hierarchy, queues[a.queue]) << "." << action(a.kind)
        << " path=" << item.path << " condition=" << a.condition
        << " repeat=" << a.mayRepeat << " check=";
    if (check.check == QueueAdmission::HeadValid)
      out << "head_valid";
    else {
      out << "space";
      if (check.rawPop)
        out << "|raw_pop";
      for (unsigned pop : check.priorPops)
        out << "|prior_pop(" << pop << ")";
      for (unsigned pop : check.externalPops)
        out << "|accepted_pop(" << pop << ")";
    }
    out << "\n";
  }
  for (auto &dep : edges) {
    out << "edge " << name(hierarchy, tx[dep.from]) << " -> " << name(hierarchy, tx[dep.to]);
    for (auto &reason : dep.reasons) {
      if (reason.pop)
        out << " downstream_pop " << name(hierarchy, queues[accesses[*reason.pop].queue])
            << " pop=" << *reason.pop;
      if (reason.push)
        out << " push=" << *reason.push;
      if (reason.kind == Reason::ReadySignal)
        out << " ready";
      if (reason.kind == Reason::RuleResult)
        out << " result";
    }
    out << "\n";
  }
}

} // namespace acir::gfir
