// SPDX-License-Identifier: BSD-3-Clause
#include "Analysis/GFIR/TransactionAnalysis.h"
#include "llvm/Support/MathExtras.h"

using namespace mlir;

namespace acir::gfir {
namespace {
using Budget = ac::detail::SourceCheckBudget;

// The root is a graph region, not a list of assignments in evaluation order.
// Propagate domain identity forward from child calls. Constants are timeless.
// A pure child is still an explicit domain boundary: wrapping an output cannot
// turn it into a legal input to a different clock.
LogicalResult checkConnections(StructuredProgram &program, ClockSchedule &plan,
                               Budget &budget) {
  auto &top = program.definitions[program.rootIndex];
  SmallVector<Operation *> work;
  for (Operation &op : top.module.getBody().front()) {
    if (isa<ClockSourceOp, AsyncRegOp, AsyncFifoOp, RegisterOp,
            ExplicitMemoryOp, StaticForOp, ac::StaticGetOp>(op))
      return op.emitOpError(
          "scheduled System requires direct child instances and CDC channels");
    if (auto call = dyn_cast<CallOp>(op)) {
      auto instance = program.graphReceivers.lookup(call);
      auto domain = plan.domains.find(instance);
      if (domain == plan.domains.end())
        return call.emitOpError("expected a clock-bound System child");
      plan.computations.try_emplace(call, domain->second);
      work.push_back(call);
    }
  }
  while (!work.empty()) {
    auto *op = work.pop_back_val();
    unsigned domain = plan.computations.at(op);
    for (auto *user : op->getUsers()) {
      if (failed(budget.debit(1, user)))
        return failure();
      auto [found, fresh] = plan.computations.try_emplace(user, domain);
      if (fresh)
        work.push_back(user);
      else if (found->second != domain)
        return user->emitOpError(
            "ordinary data cannot cross clock domains; use AsyncFIFO");
    }
  }
  for (auto &[child, refs] : program.referenceActuals) {
    auto source = plan.domains.find(child);
    if (source == plan.domains.end())
      continue; // Descendants inherit the binding of their owning child.
    for (auto &ref : refs)
      if (!ref.local || plan.domains.lookup(ref.local) != source->second)
        return child->emitOpError(
            "a Module reference cannot cross clock domains");
  }
  return success();
}

LogicalResult bindChannels(StructuredProgram &program, ClockSchedule &plan,
                           Budget &budget) {
  auto root = program.root;
  auto table = root->getAttrOfType<DictionaryAttr>("ac.async_fifos");
  llvm::DenseMap<StringAttr, unsigned> ids;
  if (root->hasAttr("ac.async_fifos") && !table)
    return root.emitOpError("expected an AsyncFIFO declaration dictionary");
  if (table) {
    for (auto entry : table) {
      auto row = dyn_cast<DictionaryAttr>(entry.getValue());
      auto depth = row ? row.getAs<IntegerAttr>("depth") : IntegerAttr();
      auto type = row ? row.getAs<TypeAttr>("element") : TypeAttr();
      if (!type || !depth || row.size() != 2 ||
          !depth.getType().isSignlessInteger(64) || depth.getInt() < 2 ||
          !llvm::isPowerOf2_64(depth.getInt()))
        return root.emitOpError(
            "AsyncFIFO requires a payload and power-of-two depth >= 2");
      ids.try_emplace(entry.getName(), plan.channels.size());
      plan.channels.push_back(
          {type.getValue(), uint64_t(depth.getInt()), {}, {}, {}, {}});
    }
  }
  // Queue analysis has already proved single-port ownership and identified
  // the actual operations, including those nested in same-domain Methods.
  const auto &occurrences = program.hierarchy->occurrences;
  llvm::DenseMap<Operation *, unsigned> bound;
  ArrayRef<BoundQueue> queues;
  if (program.queueAnalysis)
    queues = program.queueAnalysis->queues;
  for (const auto &queue : queues) {
    auto endpoint = cast<InstanceOp>(queue.resource.declaration);
    if (!endpoint->hasAttr("ac.async_endpoint"))
      continue;
    if (failed(budget.debit(1, endpoint)))
      return failure();
    const auto &owner = occurrences[queue.resource.ownerOccurrence];
    auto child = owner.declaration;
    if (owner.parent != 0 || !child)
      return endpoint.emitOpError(
          "AsyncFIFO endpoint requires a direct System child");
    auto bindings = child->getAttrOfType<DictionaryAttr>("ac.async_bindings");
    auto actual = bindings
                      ? bindings.getAs<FlatSymbolRefAttr>(endpoint.getSymName())
                      : FlatSymbolRefAttr();
    if (!actual || !ids.contains(actual.getAttr()))
      return child.emitOpError("missing System AsyncFIFO for endpoint ")
             << endpoint.getSymName();
    auto &channel = plan.channels[ids.at(actual.getAttr())];
    const auto &fifo =
        program.definitions[owner.definition].clocked->fifos[queue.fifo];
    if (!ac::areEquivalentHardwareTypes(channel.element, fifo.element) ||
        fifo.downstreamPop || fifo.depth != 1 || fifo.latency != 1 ||
        !queue.graphCalls.empty())
      return endpoint.emitOpError(
          "invalid transaction-only AsyncFIFO endpoint");
    bool writes = !queue.pushes.empty();
    bool reads = !queue.pops.empty() || !queue.peeks.empty();
    if (writes == reads)
      return endpoint.emitOpError(
          "AsyncFIFO endpoint must either push or read");
    auto &instance = writes ? channel.writer : channel.reader;
    if (instance)
      return child.emitOpError(
          "multiple endpoints for one AsyncFIFO direction");
    instance = child;
    (writes ? channel.push : channel.pop) = endpoint;
    ++bound[child];
  }
  for (auto &[child, domain] : plan.domains)
    if (auto bindings =
            child->getAttrOfType<DictionaryAttr>("ac.async_bindings"))
      if (bound.lookup(child) != bindings.size())
        return child->emitOpError("unused AsyncFIFO binding");
  for (auto &channel : plan.channels)
    if (!channel.writer || !channel.reader ||
        plan.domains.at(channel.writer) == plan.domains.at(channel.reader))
      return root.emitOpError("AsyncFIFO needs one writer and one reader in "
                              "distinct clock domains");
  return success();
}
} // namespace

LogicalResult analyzeClocks(StructuredProgram &program, Budget &budget) {
  auto root = program.root;
  if (!root->hasAttr("ac.clock_rates"))
    return success();
  budget.setPhase("System clock bindings");
  auto rates = root->getAttrOfType<DictionaryAttr>("ac.clock_rates");
  auto domains = root->getAttrOfType<ArrayAttr>("domains");
  auto &top = program.definitions[program.rootIndex];
  auto &body = top.module.getBody().front();
  if (!rates || !domains || rates.empty() || rates.size() != domains.size() ||
      body.getNumArguments() != rates.size() + 1 || top.construction ||
      llvm::any_of(body.getArguments(), [](Value v) { return !v.use_empty(); }))
    return root.emitOpError(
        "clock schedule requires one control per domain and a shared reset");
  auto &plan = program.clocks.emplace();
  llvm::DenseMap<StringAttr, unsigned> indices;
  for (auto [i, raw] : llvm::enumerate(domains)) {
    // Named input domains and their scalar control pins are verified first.
    auto domain = cast<DictionaryAttr>(raw);
    auto name = domain.getAs<StringAttr>("name");
    auto pin = [&](StringRef key) {
      return domain.getAs<DictionaryAttr>(key)
          .getAs<IntegerAttr>("input")
          .getInt();
    };
    auto hz = rates.getAs<IntegerAttr>(name.getValue());
    if (!hz || !hz.getType().isSignlessInteger(64) || hz.getInt() <= 0 ||
        pin("clock") != int64_t(i) || pin("reset") != int64_t(rates.size()))
      return root.emitOpError("each named clock requires a positive integer "
                              "rate and distinct input");
    indices.try_emplace(name, i);
    plan.rates.push_back(hz.getInt());
  }
  for (auto instance : body.getOps<InstanceOp>()) {
    auto binding = instance->getAttrOfType<DictionaryAttr>("domains");
    auto name = binding ? binding.getAs<StringAttr>("default") : StringAttr();
    if (!name || !indices.contains(name))
      return instance.emitOpError("missing System clock binding");
    plan.domains.try_emplace(instance, indices.at(name));
  }
  if (failed(checkConnections(program, plan, budget)))
    return failure();
  return bindChannels(program, plan, budget);
}
} // namespace acir::gfir
