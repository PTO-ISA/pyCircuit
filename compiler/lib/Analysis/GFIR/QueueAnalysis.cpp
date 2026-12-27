#include "Analysis/GFIR/TransactionAnalysis.h"
#include "mlir/IR/SymbolTable.h"
#include "llvm/ADT/STLExtras.h"
#include <algorithm>

using namespace mlir;

namespace acir::gfir {
namespace {

using Kind = StructuredFifoAccess;
using Budget = ac::detail::SourceCheckBudget;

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
  LogicalResult checkPort(const BoundQueue &q, ArrayRef<unsigned> drivers, CallOp raw,
                          unsigned &capacity);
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
  for (unsigned owner = 0; owner < hierarchy.occurrences.size(); ++owner) {
    auto &def = definition(owner);
    if (!def.clocked || def.clocked->fifos.empty())
      continue;
    auto &plan = *def.clocked;
    if (failed(budget.debit(plan.fifos.size(), def.module)))
      return failure();
    for (auto [ordinal, fifo] : llvm::enumerate(plan.fifos)) {
      ResourceKey key{owner, fifo.instance};
      result.queueIds.try_emplace({owner, key.declaration}, result.queues.size());
      result.queues.push_back({key, unsigned(ordinal), fifo.downstreamPop, {}, {}, {}});
    }
  }
  if (result.queues.empty())
    return success();
  for (auto [index, step, condition] : analysis.resourceAccesses) {
    auto &item = transactions[index].effects[step];
    if (item.kind != BoundEffect::Queue)
      continue;
    auto key = result.queueIds.find({item.ownerOccurrence, item.target});
    if (key == result.queueIds.end())
      return item.site->emitOpError("missing actual Queue binding");
    auto &q = result.queues[key->second];
    Kind kind = definition(item.ownerOccurrence).clocked->fifoCalls.lookup(item.site).access;
    auto &list = kind == Kind::In ? q.pushes : kind == Kind::Out ? q.pops : q.peeks;
    list.push_back(result.accesses.size());
    result.accesses.push_back({key->second, index, step, kind, condition, item.mayRepeat,
                               {QueueAdmission::HeadValid, {}, {}, false}});
  }
  return success();
}

LogicalResult QueueSession::checkPort(const BoundQueue &q, ArrayRef<unsigned> drivers,
                                     CallOp raw, unsigned &capacity) {
  SmallVector<PhysicalDriver, 2> sites;
  for (unsigned id : drivers) {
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
    sites.push_back({a.transaction, a.step, a.condition});
  }
  auto conflict = [&](DriverConflict pair) {
    auto &a = result.accesses[drivers[pair.second]];
    auto &b = result.accesses[drivers[pair.first]];
    auto problem = effect(a).site->emitOpError("Queue physical port conflict on ");
    problem << name(hierarchy, q) << "." << action(a.kind) << " by "
            << name(hierarchy, transactions[b.transaction]) << " and "
            << name(hierarchy, transactions[a.transaction])
            << (!a.condition && !b.condition
                    ? " (two unconditional requests)"
                    : " (cannot prove mutually exclusive Queue requests)");
    pair.describe(problem);
    trace(problem, b);
    trace(problem, a);
    return failure();
  };
  return checkDrivers(hierarchy, analysis, budget, sites, capacity, result.comparisons,
                      conflict);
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
      auto &reader = effect(pop);
      auto &writer = effect(push);
      // Lanes of one Rule are distinct transactions. An aligned lane can
      // use only its own earlier pop, a neighbour needs final fire.
      bool local = pop.transaction == push.transaction;
      bool external = !local;
      if (!reader.lanes.empty() || !writer.lanes.empty()) {
        auto count = [&](const QueueAccess &a) {
          return hierarchy.lanes(transactions[a.transaction].originOccurrence);
        };
        if (failed(budget.debit(uint64_t(count(pop)) + count(push), writer.site)))
          return failure();
        llvm::DenseMap<unsigned, unsigned> readers;
        for (unsigned i = 0; i < count(pop); ++i) {
          auto [found, unique] = readers.try_emplace(reader.lane(i), i);
          if (!unique)
            found->second = count(pop); // More than one possible reader.
        }
        local = external = false;
        for (unsigned i = 0; i < count(push); ++i) {
          auto found = readers.find(writer.lane(i));
          if (found == readers.end())
            continue;
          local |= pop.transaction == push.transaction && reader.lane(i) == writer.lane(i);
          external |= pop.transaction != push.transaction || found->second != i;
        }
      }
      if (local && pop.step < push.step)
        check.priorPops.push_back(other);
      if (external)
        check.externalPops.push_back(other);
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
    unsigned popDrivers;
    if (failed(checkPort(q, q.pushes, fifo.rawInput, q.pushCapacity)) ||
        failed(checkPort(q, q.pops, fifo.rawOutput, popDrivers)))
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
  // Only the report needs these names. Scan each definition once in source
  // order, sharing the per-FIFO lists across all its occurrences.
  llvm::DenseMap<Operation *, SmallVector<StringRef, 0>> graphCalls;
  for (const auto &def : program.definitions) {
    if (!def.clocked || def.clocked->fifos.empty())
      continue;
    ModuleOp module = def.module;
    const auto &plan = *def.clocked;
    for (CallOp call : module.getBody().front().getOps<CallOp>())
      if (auto it = plan.fifoCalls.find(call); it != plan.fifoCalls.end())
        graphCalls[plan.fifos[it->second.fifo].instance].push_back(
            call.getInterfaceAttr().getValue());
  }
  for (auto [id, q] : llvm::enumerate(queues)) {
    auto &owner = hierarchy.occurrences[q.resource.ownerOccurrence];
    const auto &fifo = program.definitions[owner.definition].clocked->fifos[q.fifo];
    out << "queue " << id << " " << name(hierarchy, q)
        << " depth=" << fifo.depth << " latency=" << fifo.latency
        << " policy=" << (q.downstreamPop ? "downstream_pop" : "local_occupancy")
        << " pushes=" << q.pushes.size() << " pops=" << q.pops.size()
        << " peeks=" << q.peeks.size() << "\n";
    for (StringRef interfaceName : graphCalls[q.resource.declaration])
      out << "  graph " << interfaceName << "\n";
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
