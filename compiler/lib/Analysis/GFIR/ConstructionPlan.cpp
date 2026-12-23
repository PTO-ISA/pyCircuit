// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit/Analysis/GFIR/ConstructionPlan.h"
#include "pycircuit/Analysis/Common/Construction.h"
#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/ScopeExit.h"
#include <limits>

using namespace mlir;

namespace acir::gfir {
namespace {

bool selection(Operation *op) {
  auto get = dyn_cast_or_null<ac::StaticGetOp>(op);
  return get && get.getKind() == "select";
}

size_t mappingSize(ac::StaticGetOp get) {
  return get.getKind() == "literal" ? get.getValues().size()
                                    : get.getIndices().size();
}

// Instance, template and endpoint identities are all scoped to one parent.
// Do not clone definitions or infer a site from a run of similar operations.
class Binder {
public:
  explicit Binder(ModuleOp module) : body(module.getBody().front()) {}
  FailureOr<ConstructionPlan> run();

private:
  Block &body;
  ConstructionPlan plan;
  analysis::ConstructionContext work;
  std::vector<unsigned> axes;
  SmallVector<Operation *> pending;
  DenseMap<StringAttr, InstanceOp> instances;
  DenseMap<StringAttr, SmallVector<Operation *, 3>> calls;
  LogicalResult assign(Operation *op, const ConstructionDomain &domain);
  LogicalResult region(Operation *control, uint64_t count, unsigned depth);
  LogicalResult capture(StaticBindOp bind, uint64_t count);
  LogicalResult propagate();
  LogicalResult check(ac::StaticGetOp get, analysis::ConstructionQueries &queries);
};

LogicalResult Binder::assign(Operation *op, const ConstructionDomain &domain) {
  if (auto existing = plan.domain(op)) {
    if (*existing != domain)
      return op->emitOpError("incompatible static construction domains");
    return success();
  }
  if (failed(work.charge(op->getLoc(), domain.active.size())))
    return failure();
  plan.domains.try_emplace(op, domain);
  pending.push_back(op);
  return success();
}

LogicalResult Binder::capture(StaticBindOp bind, uint64_t count) {
  ConstructionDomain domain{axes, {}};
  for (int32_t position : bind.getActive()) {
    if (position < 0 || uint64_t(position) >= count ||
        (!domain.active.empty() && unsigned(position) <= domain.active.back()))
      return bind.emitOpError("active coordinates must be ordered, unique and in range");
    domain.active.push_back(position);
  }
  if (!bind.getTemplates().empty() && domain.active.empty())
    return bind.emitOpError("inactive construction cannot own hardware");
  for (Value value : bind.getTemplates()) {
    auto *op = value.getDefiningOp();
    if (!op || op->getBlock() != &body ||
        (!isa<CallOp>(op) && (!isMemoryEffectFree(op) || op->getNumRegions())))
      return bind.emitOpError("expected a module graph hardware template");
    if (failed(assign(op, domain)))
      return failure();
  }
  return success();
}

LogicalResult Binder::region(Operation *control, uint64_t count, unsigned depth) {
  if (depth > 128)
    return control->emitOpError("construction regions nested too deeply");
  auto loop = dyn_cast<StaticForOp>(control);
  SmallVector<Attribute> expected;
  if (loop) {
    auto extent = loop.getCountAttr().getInt();
    constexpr uint64_t limit = std::numeric_limits<int32_t>::max();
    if (extent < 0 || uint64_t(extent) > limit ||
        (extent && count > limit / uint64_t(extent)))
      return loop.emitOpError("construction range exceeds coordinate capacity");
    count *= extent;
    axes.push_back(extent);
    DenseSet<Attribute> names;
    names.insert(loop.getIndexAttr());
    for (Attribute item : loop.getIterArgs()) {
      auto pair = dyn_cast<ArrayAttr>(item);
      if (!pair || pair.size() != 2 || !isa<StringAttr>(pair[0]) ||
          !isa<ac::MathIntAttr>(pair[1]) || !names.insert(pair[0]).second)
        return loop.emitOpError("expected distinct integer iteration arguments");
      expected.push_back(pair[0]);
    }
  }
  auto pop = llvm::scope_exit([&] {
    if (loop)
      axes.pop_back();
  });
  for (Region &region : control->getRegions()) {
    if (!region.hasOneBlock() || region.front().empty() ||
        !isa<StaticYieldOp>(region.front().back()))
      return control->emitOpError("construction region must end in a static yield");
    auto yield = cast<StaticYieldOp>(region.front().back());
    if (yield.getNames().getValue() != ArrayRef<Attribute>(expected))
      return yield.emitOpError("static yield does not match the iteration arguments");
    for (Operation &op : region.front()) {
      if (&op == yield.getOperation())
        break;
      if (auto bind = dyn_cast<StaticBindOp>(op)) {
        if (failed(capture(bind, count)))
          return failure();
      } else if (isa<StaticForOp, StaticIfOp>(op)) {
        if (failed(this->region(&op, count, depth + 1)))
          return failure();
      } else {
        return op.emitOpError("unexpected operation in construction region");
      }
    }
  }
  return success();
}

LogicalResult Binder::propagate() {
  // One Queue declaration may have three graph calls. In particular, the
  // captured status alone must also index both request paths.
  for (unsigned i = 0; i < pending.size(); ++i) {
    auto call = dyn_cast<CallOp>(pending[i]);
    if (!call)
      continue;
    auto receiver = call.getReceiverAttr();
    if (!receiver || !receiver.getNestedReferences().empty())
      return call.emitOpError("construction requires a direct instance");
    auto name = receiver.getRootReference();
    auto instance = instances.lookup(name);
    if (!instance)
      return call.emitOpError("missing construction instance");
    auto domain = *plan.domain(call);
    if (failed(assign(instance, domain)))
      return failure();
    for (Operation *peer : calls[name]) {
      auto method = cast<CallOp>(peer).getInterfaceAttr();
      if (method && method.getValue() != "raw_in" &&
          method.getValue() != "raw_out" && method.getValue() != "raw_status")
        return peer->emitOpError("indexed Method calls are not supported");
      if (failed(assign(peer, domain)))
        return failure();
    }
  }

  // Mark only computations downstream of a lane-varying value. A scalar
  // constant, external call or global bitmap built from scalar selectors
  // stays shared even when a hundred template lanes consume it.
  DenseSet<Operation *> varying;
  SmallVector<Operation *> queue;
  auto mark = [&](Operation *op) {
    if (varying.insert(op).second)
      queue.push_back(op);
  };
  for (Operation *op : pending)
    mark(op);
  for (auto get : body.getOps<ac::StaticGetOp>())
    if (mappingSize(get) > 1)
      mark(get);
  while (!queue.empty()) {
    auto *op = queue.pop_back_val();
    for (Operation *user : op->getUsers())
      if (user->getBlock() == &body && user->getNumResults() &&
          !user->getNumRegions() && !isa<CallOp>(user) && !selection(user) &&
          isMemoryEffectFree(user))
        mark(user);
  }

  // Walk back from explicit roots. A select indexes a *different* producer
  // domain, whose capture is authoritative even for forward references.
  for (unsigned i = 0; i < pending.size(); ++i) {
    auto *op = pending[i];
    if (selection(op))
      continue;
    for (auto operand : op->getOperands()) {
      auto *source = operand.getDefiningOp();
      if (!source || !varying.contains(source))
        continue;
      // Inserting into domains can rehash it. Never hold a borrowed domain
      // across another insertion.
      auto domain = *plan.domain(op);
      if (failed(assign(source, domain)))
        return failure();
    }
  }
  return success();
}

LogicalResult Binder::check(ac::StaticGetOp get,
                            analysis::ConstructionQueries &queries) {
  if (mappingSize(get) != plan.lanes(get))
    return get.emitOpError("mapping length differs from the construction domain");
  if (get.getKind() == "select") {
    const auto *target = plan.domain(get);
    bool identity = target && get.getDrivers().size() == 1;
    const ConstructionDomain *origin = nullptr;
    for (auto [lane, source] : llvm::enumerate(get.getSources())) {
      auto *op = get.getDrivers()[source].getDefiningOp();
      auto index = unsigned(get.getIndices()[lane]);
      if (index >= plan.lanes(op))
        return get.emitOpError("source index out of range at construction lane ")
               << lane;
      origin = plan.domain(op);
      identity = identity && origin &&
                 origin->active[index] == target->active[lane];
    }
    // Explicit reshapes (e.g. a 2-D mesh indexed by a flat router) keep
    // their map. Direct index transfer requires equal bounds on every axis.
    if (identity && origin && origin->extents.size() == target->extents.size() &&
        origin->extents != target->extents)
      return get.emitOpError("same-index connection requires equal loop ranges");
    return success();
  }
  auto result = queries.layout(get.getResult().getType(), {}, get);
  if (failed(result))
    return failure();
  auto width = (*result)->width;
  if (get.getKind() == "literal") {
    for (auto attr : get.getValues()) {
      llvm::APSInt value(cast<ac::MathIntAttr>(attr).getCanonicalValue());
      if (value.isNegative() || value.getActiveBits() > width)
        return get.emitOpError("construction literal does not fit result width");
    }
    return success();
  }
  auto input = queries.layout(get.getDrivers().front().getType(), {}, get);
  if (failed(input))
    return failure();
  if (width > (*input)->width ||
      llvm::any_of(get.getIndices(), [&](int32_t low) {
        return uint64_t(low) > (*input)->width - width;
      }))
    return get.emitOpError("construction extract exceeds input width");
  return success();
}

FailureOr<ConstructionPlan> Binder::run() {
  for (Operation &op : body) {
    if (auto instance = dyn_cast<InstanceOp>(op)) {
      instances.try_emplace(instance.getSymNameAttr(), instance);
    } else if (auto call = dyn_cast<CallOp>(op)) {
      if (auto ref = call.getReceiverAttr())
        calls[ref.getRootReference()].push_back(&op);
    } else if (isa<StaticForOp>(op)) {
      if (failed(region(&op, 1, 0)))
        return failure();
    } else if (isa<StaticYieldOp, StaticBindOp, StaticIfOp>(op)) {
      return op.emitOpError("expected a containing construction loop");
    }
  }
  if (failed(propagate()))
    return failure();
  analysis::ConstructionQueries queries(*body.getParentOp()->getBlock());
  for (Operation &op : body) {
    if (auto get = dyn_cast<ac::StaticGetOp>(op))
      if (failed(check(get, queries)))
        return failure();
    if (selection(&op))
      continue;
    for (Value value : op.getOperands()) {
      auto *source = plan.domain(value.getDefiningOp());
      if (source && !plan.domain(&op))
        return op.emitOpError("indexed value requires a selected construction lane");
    }
  }
  return std::move(plan);
}

} // namespace

FailureOr<ConstructionPlan> bindConstruction(ModuleOp module) {
  return Binder(module).run();
}
} // namespace acir::gfir
