// SPDX-License-Identifier: BSD-3-Clause
#include "LowerConstruction.h"
#include "Dialect/ACIR/SourceCheckBudget.h"
#include "pycircuit/Analysis/Common/StaticExpression.h"
#include "pycircuit/Analysis/GFIR/ConstructionPlan.h"
#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "pycircuit/Dialect/GFIR/StructuredProgram.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/SymbolTable.h"
#include "mlir/IR/Verifier.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/StringSet.h"

using namespace mlir;

namespace acir::detail {
namespace {
using Budget = ac::detail::SourceCheckBudget;

bool hasConstruction(gfir::ModuleOp module) {
  return llvm::any_of(module.getBody().front(), [](Operation &op) {
    return isa<gfir::StaticForOp, ac::StaticGetOp>(op);
  });
}

// Work only on a private clone. Dense indices address storage within a
// construction site. They are unrelated to either scheduling direction or
// the number of inactive coordinates that precede a physical instance.
class PhysicalGraph {
public:
  PhysicalGraph(gfir::ModuleOp module, const gfir::ConstructionPlan &plan,
                Budget &budget)
      : body(module.getBody().front()), plan(plan), budget(budget) {}

  LogicalResult run();

private:
  using Lanes = SmallVector<Operation *, 1>;
  Block &body;
  const gfir::ConstructionPlan &plan;
  Budget &budget;
  llvm::StringSet<> reserved;
  DenseMap<StringAttr, SmallVector<StringAttr, 1>> names;
  DenseMap<Operation *, Lanes> copies;
  SmallVector<std::pair<Operation *, unsigned>> physical;
  SmallVector<Operation *> obsolete;

  LogicalResult allocate(Operation *op, unsigned lanes);
  FailureOr<Value> resolve(Value driver, unsigned lane);
  LogicalResult connect(Operation *op, unsigned lane);
};

LogicalResult PhysicalGraph::allocate(Operation *op, unsigned lanes) {
  auto get = dyn_cast<ac::StaticGetOp>(op);
  if (get) {
    auto size = get.getKind() == "literal" ? get.getValues().size()
                                           : get.getIndices().size();
    if (size != lanes)
      return op->emitOpError("selector length does not match its construction domain");
    // A selection is just an alias. Resolve it after all producers exist.
    if (get.getKind() == "select")
      return success();
  }
  OpBuilder builder(op);
  auto &instances = copies[op];
  instances.reserve(lanes);
  for (unsigned i = 0; i != lanes; ++i) {
    Operation *target;
    if (get) {
      bool literal = get.getKind() == "literal";
      OperationState state(op->getLoc(), literal
          ? ac::BitsConstantOp::getOperationName()
          : ac::BitsExtractOp::getOperationName());
      state.addTypes(op->getResultTypes());
      if (literal) {
        state.addAttribute("value", get.getValues()[i]);
      } else {
        auto low = ac::MathIntAttr::get(
            op->getContext(), llvm::APSInt::getUnsigned(get.getIndices()[i]));
        state.addAttribute("low", analysis::asStaticExpr(low));
        state.addOperands(get.getDrivers());
      }
      target = builder.create(state);
    } else {
      target = builder.clone(*op);
    }
    if (auto instance = dyn_cast<gfir::InstanceOp>(op)) {
      auto original = instance.getSymNameAttr();
      auto name = original;
      if (i) {
        std::string suffix = (original.getValue() + "__lane_" + Twine(i)).str();
        while (!reserved.insert(suffix).second)
          suffix += "_";
        name = builder.getStringAttr(suffix);
        target->setAttr(SymbolTable::getSymbolAttrName(), name);
      }
      names[original].push_back(name);
    }
    instances.push_back(target);
    physical.emplace_back(target, i);
  }
  return success();
}

FailureOr<Value> PhysicalGraph::resolve(Value driver, unsigned lane) {
  // Follow only array aliases. A graph edge through a module, Queue or a
  // field calculation stops here, even if its producer is textually later.
  llvm::SmallDenseSet<std::pair<Value, unsigned>, 4> seen;
  bool selected = false;
  while (auto result = dyn_cast<OpResult>(driver)) {
    auto *source = result.getOwner();
    if (!selected && !plan.domain(source))
      lane = 0; // Broadcast one scalar to every consumer.
    if (lane >= plan.lanes(source))
      return source->emitOpError("construction source lane is out of range");
    auto get = dyn_cast<ac::StaticGetOp>(source);
    if (get && get.getKind() == "select") {
      if (!seen.insert({driver, lane}).second)
        return source->emitOpError("cyclic construction array aliases");
      if (failed(budget.debit(1, source)))
        return failure();
      driver = get.getDrivers()[get.getSources()[lane]];
      lane = get.getIndices()[lane];
      selected = true;
      continue;
    }
    auto it = copies.find(source);
    if (it != copies.end())
      return it->second[lane]->getResult(result.getResultNumber());
    return driver;
  }
  if (selected && lane != 0)
    return emitError(driver.getLoc(), "scalar module input has no construction lanes");
  return driver;
}

LogicalResult PhysicalGraph::connect(Operation *op, unsigned lane) {
  if (auto call = dyn_cast<gfir::CallOp>(op)) {
    if (auto receiver = call.getReceiverAttr()) {
      auto it = names.find(receiver.getRootReference());
      if (it != names.end()) {
        if (lane >= it->second.size() || !receiver.getNestedReferences().empty())
          return call.emitOpError("unsupported indexed receiver path");
        call->setAttr("receiver", FlatSymbolRefAttr::get(it->second[lane]));
      }
    }
  }
  for (auto &operand : op->getOpOperands()) {
    auto value = resolve(operand.get(), lane);
    if (failed(value))
      return failure();
    operand.set(*value);
  }
  return success();
}

LogicalResult PhysicalGraph::run() {
  for (Operation &op : body) {
    for (StringRef key : {SymbolTable::getSymbolAttrName(), StringRef("instance_name")})
      if (auto name = op.getAttrOfType<StringAttr>(key))
        reserved.insert(name.getValue());
  }

  // Allocate all results before wiring any operands. Graph regions allow
  // forward references, including reverse chains and two-way Queue links.
  uint64_t remaining = ac::detail::maxExpansionOccurrences;
  for (Operation &op : body) {
    if (isa<gfir::StaticForOp>(op)) {
      obsolete.push_back(&op);
      continue;
    }
    if (!plan.domain(&op) && !isa<ac::StaticGetOp>(op)) {
      physical.emplace_back(&op, 0);
      continue;
    }
    auto size = plan.lanes(&op);
    if (isa<gfir::InstanceOp>(op)) {
      if (size > remaining)
        return op.emitOpError("static construction exceeds hardware instance budget");
      remaining -= size;
    }
    uint64_t units = 1ull + op.getNumOperands() + op.getNumResults();
    if (failed(budget.debit(Budget::multiply(units, size), &op)) ||
        failed(allocate(&op, size)))
      return failure();
    obsolete.push_back(&op);
  }
  for (auto [op, lane] : physical)
    if (failed(connect(op, lane)))
      return failure();
  for (Operation *op : obsolete)
    op->dropAllReferences();
  for (Operation *op : obsolete) {
    if (!op->use_empty())
      return op->emitOpError("construction result escaped the module graph");
    op->erase();
  }
  return success();
}
} // namespace

FailureOr<OwningOpRef<mlir::ModuleOp>>
materializeConstruction(mlir::ModuleOp package, Budget *linkBudget) {
  if (llvm::none_of(package.getOps<gfir::ModuleOp>(), hasConstruction))
    return OwningOpRef<mlir::ModuleOp>();
  if (failed(verify(package)))
    return failure();
  OwningOpRef<mlir::ModuleOp> physical = cast<mlir::ModuleOp>(package->clone());
  Budget local(ac::HardwareSourceCheckLimits{});
  for (auto module : physical->getOps<gfir::ModuleOp>()) {
    if (!hasConstruction(module))
      continue;
    auto plan = gfir::bindConstruction(module);
    if (failed(plan) ||
        failed(PhysicalGraph(module, *plan, linkBudget ? *linkBudget : local).run()))
      return failure();
  }
  gfir::clearTableAnnotations(*physical);
  if (failed(verify(*physical)))
    return failure();
  return std::move(physical);
}
} // namespace acir::detail
