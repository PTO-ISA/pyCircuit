// SPDX-License-Identifier: BSD-3-Clause
#include "Analysis/GFIR/TransactionAnalysis.h"
#include "mlir/IR/SymbolTable.h"
#include "llvm/ADT/STLExtras.h"

using namespace mlir;

namespace acir::gfir {
namespace {

using Kind = StructuredMemoryAccess;
using Budget = ac::detail::SourceCheckBudget;

// Request and write are independent physical ports. Two requests to the
// same port contend even in one Rule or through two aliases of a Method.
// A result reads the old response and never drives a port.
LogicalResult checkPort(StructuredProgram &program, MemoryAnalysis &analysis,
                        const BoundMemory &memory, ArrayRef<unsigned> drivers,
                        unsigned &capacity, Budget &budget) {
  auto &bound = *program.transactions;
  auto name = [&](unsigned owner, Operation *op) {
    return program.hierarchy->describe("root", owner) + "." +
           SymbolTable::getSymbolName(op).str();
  };
  auto rule = [&](const MemoryAccess &a) {
    auto &tx = bound.transactions[a.transaction];
    return name(tx.originOccurrence, tx.rule);
  };
  auto trace = [&](InFlightDiagnostic &error, const MemoryAccess &a) {
    auto &steps = bound.transactions[a.transaction].effects;
    auto &effect = steps[a.step];
    error.attachNote(effect.site->getLoc())
        << "in " << rule(a) << " step=" << a.step << " port=" << a.port;
    for (auto id = effect.caller; id; id = steps[*id].caller) {
      auto &call = steps[*id];
      error.attachNote(call.site->getLoc())
          << "through " << name(call.ownerOccurrence, call.target);
    }
  };
  auto conflict = [&](const MemoryAccess &a) {
    auto *site = bound.transactions[a.transaction].effects[a.step].site;
    auto error = site->emitOpError("Memory physical port conflict on ");
    error << name(memory.resource.ownerOccurrence, memory.resource.declaration)
          << (a.kind == Kind::Write ? ".write" : ".request");
    return error;
  };
  SmallVector<PhysicalDriver, 2> sites;
  for (unsigned id : drivers) {
    auto &a = analysis.accesses[id];
    if (a.mayRepeat) {
      auto error = conflict(a);
      error << " (loop may issue more than one request)";
      trace(error, a);
      return failure();
    }
    sites.push_back({a.transaction, a.step, a.condition});
  }
  auto report = [&](DriverConflict pair) {
    auto &a = analysis.accesses[drivers[pair.second]];
    auto &b = analysis.accesses[drivers[pair.first]];
    auto error = conflict(a);
    error << " by " << rule(b) << " and " << rule(a)
          << " (cannot prove mutually exclusive accesses)";
    pair.describe(error);
    trace(error, b);
    trace(error, a);
    return failure();
  };
  return checkDrivers(*program.hierarchy, bound, budget, sites, capacity,
                      analysis.comparisons, report);
}

} // namespace

LogicalResult analyzeMemories(StructuredProgram &program, Budget &budget) {
  auto &occurrences = program.hierarchy->occurrences;
  auto &bound = *program.transactions;
  MemoryAnalysis result;
  llvm::DenseMap<TransactionAnalysis::IndexKey, unsigned> ids;
  budget.setPhase("binding Memory accesses");
  for (auto [owner, occurrence] : llvm::enumerate(occurrences)) {
    auto &def = program.definitions[occurrence.definition];
    if (!def.clocked)
      continue;
    for (auto [index, memory] : llvm::enumerate(def.clocked->memories)) {
      if (!memory.isTransactionalSync())
        continue;
      if (failed(budget.debit(1, memory.instance)))
        return failure();
      ResourceKey key{unsigned(owner), memory.instance};
      ids.try_emplace({key.ownerOccurrence, key.declaration}, result.memories.size());
      result.memories.push_back({key, unsigned(index), {}, {}, {}});
    }
  }
  if (result.memories.empty())
    return success();

  // The same operation can be reached multiple times, on different paths
  // or from different outer Rules. Keep the identity of each invocation.
  for (auto [index, step, condition] : bound.resourceAccesses) {
    auto &item = bound.transactions[index].effects[step];
    if (item.kind != BoundEffect::Memory)
      continue;
    auto &plan = *program.definitions[occurrences[item.ownerOccurrence].definition].clocked;
    auto &use = plan.transactionMemoryCalls.at(item.site);
    if (!plan.memories[use.memory].isTransactionalSync())
      continue;
    auto key = ids.find({item.ownerOccurrence, item.target});
    if (key == ids.end())
      return item.site->emitOpError("missing actual Memory binding");
    auto &memory = result.memories[key->second];
    auto &list = use.access == Kind::Request ? memory.requests
                 : use.access == Kind::Write ? memory.writes : memory.results;
    list.push_back(result.accesses.size());
    result.accesses.push_back({key->second, index, step, use.access, use.port,
                               condition, item.mayRepeat});
  }

  budget.setPhase("proving Memory port exclusion");
  for (auto &memory : result.memories)
    if (failed(checkPort(program, result, memory, memory.requests, memory.requestCapacity,
                         budget)) ||
        failed(checkPort(program, result, memory, memory.writes, memory.writeCapacity,
                         budget)))
      return failure();
  program.memoryAnalysis = std::move(result);
  return success();
}

} // namespace acir::gfir
