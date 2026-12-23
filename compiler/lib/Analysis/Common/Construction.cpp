// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit/Analysis/Common/Construction.h"
#include "StaticScalar.h"
#include "pycircuit/Dialect/ACIR/ACIRTypes.h"
#include "mlir/IR/Diagnostics.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/ScopeExit.h"

using namespace mlir;

namespace acir::analysis {

ConstructionQueries::ConstructionQueries(Block &package) {
  for (auto &op : package)
    declarations.add(op);
}

// One request and all nested type/width queries share the same snapshot.
// Declaration grammar is verified by the owning dialect. Do not depend on
// its operation classes or a staged hardware analysis here.
struct ConstructionQueries::Scope {
  ConstructionQueries &owner;
  const ac::HardwareBindings &bindings;
  Operation *site;
  BindingKey key = snapshotBindings(site->getContext(), bindings);

  FailureOr<Operation *> declaration(Type type) {
    if (auto formal = dyn_cast<ac::TypeParamType>(type)) {
      auto *op = owner.declarations.lookup(formal.getOwner().getValue());
      auto names = op ? op->getAttrOfType<ArrayAttr>("type_parameters")
                      : ArrayAttr();
      if (names && llvm::is_contained(names, Attribute(formal.getName())))
        return op;
      return site->emitOpError("unknown construction type parameter");
    }
    auto record = dyn_cast<ac::StructType>(type);
    auto name = record ? record.getName() : cast<ac::EnumType>(type).getName();
    auto *op = owner.declarations.lookup(name.getValue());
    if (!op || op->getName().getStringRef() != (record ? "ac.struct" : "ac.enum"))
      return site->emitOpError("unknown construction type ") << name;
    if (!record) {
      auto width = op->getAttrOfType<ac::MathIntAttr>("width");
      if (!width)
        return site->emitOpError("missing enum width");
      auto count = ConstructionContext::integer(site->getLoc(), width);
      if (failed(count))
        return failure();
      if (!*count)
        return site->emitOpError("enum width must be positive");
    }
    return op;
  }

  FailureOr<StaticResult> resolve(ac::StaticExprAttr expr) {
    return owner.statics.resolveStatic(
        expr, bindings, key, site, [&](Type type) -> FailureOr<StaticWidth> {
          auto resolved = resolve(type);
          if (failed(resolved))
            return failure();
          if (resolved->state == ResolutionState::Symbolic)
            return StaticWidth(resolved->canonicalType);
          auto packed = layout(type);
          if (failed(packed))
            return failure();
          return StaticWidth((*packed)->width);
        });
  }

  FailureOr<Attribute> normalize(ac::StaticExprAttr expr) {
    auto result = resolve(expr);
    if (failed(result))
      return failure();
    return result->value;
  }

  FailureOr<ResolvedType> resolve(Type type) {
    return owner.types.getInScope(
        type, key, site, {[&](Type t) { return declaration(t); },
                          [&](ac::StaticExprAttr e) { return normalize(e); }});
  }

  FailureOr<const PackedLayout *> layout(Type type) {
    return owner.layouts.get(
        type, key, site, [&](Type t) { return resolve(t); },
        [&](ac::StaticExprAttr e) { return normalize(e); });
  }
};

FailureOr<StaticResult> ConstructionQueries::resolveStatic(
    ac::StaticExprAttr expr, const ac::HardwareBindings &bindings,
    Operation *site) {
  return Scope{*this, bindings, site}.resolve(expr);
}

FailureOr<ResolvedType> ConstructionQueries::resolveType(
    Type type, const ac::HardwareBindings &bindings, Operation *site) {
  return Scope{*this, bindings, site}.resolve(type);
}

FailureOr<const PackedLayout *> ConstructionQueries::layout(
    Type type, const ac::HardwareBindings &bindings, Operation *site) {
  return Scope{*this, bindings, site}.layout(type);
}

FailureOr<const FieldTree *> ConstructionQueries::fields(
    Type type, const ac::HardwareBindings &bindings, Operation *site) {
  Scope scope{*this, bindings, site};
  return fieldTrees.get(type, scope.key, site,
                        [&](Type t) { return scope.resolve(t); }, {});
}

ac::MathIntAttr ConstructionContext::literal(MLIRContext *context,
                                             uint64_t value) {
  return ac::MathIntAttr::get(context, llvm::APSInt::getUnsigned(value));
}

FailureOr<uint64_t> ConstructionContext::integer(Location loc, Attribute value) {
  auto number = dyn_cast_or_null<ac::MathIntAttr>(value);
  if (!number)
    return emitError(loc, "static construction requires a closed Integer");
  llvm::APSInt result(number.getCanonicalValue());
  if (result.isNegative() || result.getActiveBits() > 64)
    return emitError(loc, "static construction requires a nonnegative Integer "
                          "that fits u64");
  return result.getZExtValue();
}

FailureOr<Attribute> ConstructionContext::unary(Location loc, StringRef opcode,
                                                Attribute operand) {
  auto op = ac::detail::parseValueOpcode(opcode);
  if (!op || ac::detail::getValueOpcodeInfo(*op).arity != 1)
    return emitError(loc, "unknown unary construction operation ") << opcode;
  return ac::detail::evaluateValue(*op, {operand}, [&] { return emitError(loc); });
}

FailureOr<Attribute> ConstructionContext::binary(Location loc, StringRef opcode,
                                                 Attribute lhs, Attribute rhs) {
  return binary(loc, opcode, lhs, [&]() -> FailureOr<Attribute> { return rhs; });
}

FailureOr<Attribute> ConstructionContext::binary(Location loc, StringRef opcode,
                                                 Attribute lhs, Demand rhs) {
  using ac::detail::ValueEvaluation;
  auto op = ac::detail::parseValueOpcode(opcode);
  if (!op || ac::detail::getValueOpcodeInfo(*op).arity != 2)
    return emitError(loc, "unknown binary construction operation ") << opcode;
  auto kind = ac::detail::getValueOpcodeInfo(*op).evaluation;
  if (kind != ValueEvaluation::Strict) {
    auto condition = dyn_cast_or_null<BoolAttr>(lhs);
    if (!condition)
      return emitError(loc, "static boolean operator requires bool");
    if (shortCircuits(kind, condition.getValue()))
      return lhs;
  }
  auto next = rhs();
  if (failed(next))
    return failure();
  return ac::detail::evaluateValue(*op, {lhs, *next},
                                   [&] { return emitError(loc); });
}

LogicalResult ConstructionContext::charge(Location loc, uint64_t units) {
  if (units > remaining)
    return emitError(loc, "static construction exceeds work budget");
  remaining -= units;
  return success();
}

LogicalResult ConstructionContext::bind(Value value, Attribute scalar) {
  if (!isa_and_nonnull<ac::MathIntAttr, BoolAttr>(scalar))
    return emitError(value.getLoc(), "expected a concrete construction scalar");
  if (!frames.back().try_emplace(value, scalar).second)
    return emitError(value.getLoc(), "duplicate construction value");
  return success();
}

Attribute ConstructionContext::lookup(Value value) const {
  for (auto &frame : llvm::reverse(frames))
    if (auto it = frame.find(value); it != frame.end())
      return it->second;
  return {};
}

namespace {
// Protect recursive graph walks independently of the total iteration budget.
constexpr unsigned maxNesting = 256;
} // namespace

FailureOr<Attribute> ConstructionContext::evaluate(Value value, Demand compute) {
  for (auto &frame : llvm::reverse(frames)) {
    auto it = frame.find(value);
    if (it == frame.end())
      continue;
    if (!it->second)
      return emitError(value.getLoc(), "cyclic static construction expression");
    return it->second;
  }
  if (evaluating + frames.size() > maxNesting)
    return emitError(value.getLoc(), "static construction nested too deeply");
  if (failed(charge(value.getLoc())))
    return failure();
  ++evaluating;
  frames.back().try_emplace(value, Attribute());
  auto result = compute();
  --evaluating;
  // A nested loop or branch can reallocate frames and any of its maps.
  frames.back().erase(value);
  if (failed(result) || failed(bind(value, *result)))
    return failure();
  return *result;
}

LogicalResult ConstructionContext::forRange(Location loc, uint64_t count,
                                            SmallVectorImpl<Attribute> &carry,
                                            Body body) {
  if (evaluating + frames.size() > maxNesting)
    return emitError(loc, "static construction nested too deeply");
  if (failed(charge(loc, count)))
    return failure();
  auto integers = [](ArrayRef<Attribute> values) {
    return llvm::all_of(values, [](Attribute value) {
      return isa_and_nonnull<ac::MathIntAttr>(value);
    });
  };
  if (!integers(carry))
    return emitError(loc, "static loop iter_args must be integers");
  SmallVector<Attribute> current(carry.begin(), carry.end()), next;
  for (uint64_t i = 0; i < count; ++i) {
    indices.push_back(i);
    frames.emplace_back();
    auto cleanup = llvm::scope_exit([&] {
      frames.pop_back();
      indices.pop_back();
    });
    next.clear();
    if (failed(body(i, current, next)))
      return failure();
    if (current.size() != next.size() || !integers(next))
      return emitError(loc, "static yield must match the loop iter_args");
    current.swap(next);
  }
  carry.assign(current.begin(), current.end());
  return success();
}

LogicalResult ConstructionContext::forRange(
    Location loc, uint64_t count, llvm::function_ref<LogicalResult(uint64_t)> body) {
  SmallVector<Attribute> empty;
  return forRange(loc, count, empty,
                  [&](uint64_t i, ArrayRef<Attribute>,
                      SmallVectorImpl<Attribute> &) { return body(i); });
}

LogicalResult ConstructionContext::branch(
    Location loc, Attribute condition, llvm::function_ref<LogicalResult(bool)> body) {
  auto value = dyn_cast_or_null<BoolAttr>(condition);
  if (!value)
    return emitError(loc, "static branch requires a concrete bool");
  if (evaluating + frames.size() > maxNesting)
    return emitError(loc, "static construction nested too deeply");
  if (failed(charge(loc)))
    return failure();
  frames.emplace_back();
  auto cleanup = llvm::scope_exit([&] { frames.pop_back(); });
  return body(value.getValue());
}

LogicalResult ConstructionArray::read(Location loc, uint64_t index) {
  if (index >= count)
    return emitError(loc, "ac.array index out of range: ") << index;
  auto &slot = slots[index];
  if (!slot.firstRead)
    slot.firstRead = loc;
  return success();
}

LogicalResult ConstructionArray::bind(Location loc, uint64_t index,
                                       Type driverType, uint64_t driver) {
  if (index >= count)
    return emitError(loc, "ac.array index out of range: ") << index;
  if (type != driverType)
    return emitError(loc, "ac.array driver type mismatch at index ") << index;
  auto &slot = slots[index];
  if (slot.driver)
    return emitError(loc, "duplicate ac.array binding at index ") << index;
  slot.driver = driver;
  return success();
}

LogicalResult ConstructionArray::finish() const {
  for (const auto &[index, slot] : slots)
    if (slot.firstRead && !slot.driver)
      return emitError(*slot.firstRead, "undriven ac.array index ") << index;
  return success();
}

std::optional<uint64_t> ConstructionArray::lookup(uint64_t index) const {
  auto it = slots.find(index);
  return it == slots.end() ? std::nullopt : it->second.driver;
}

} // namespace acir::analysis
