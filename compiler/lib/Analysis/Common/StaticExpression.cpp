#include "pycircuit/Analysis/Common/StaticExpression.h"
#include "Dialect/ACIR/ACIRSourceContracts.h"
#include "Dialect/ACIR/SourceValueSemantics.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/SymbolTable.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/ScopeExit.h"

using namespace mlir;

namespace acir::analysis {
using ac::MathIntAttr;
using ac::StaticExprAttr;

StaticExprAttr asStaticExpr(Attribute value) {
  if (auto expr = dyn_cast<StaticExprAttr>(value))
    return expr;
  assert((isa<MathIntAttr, BoolAttr>(value) &&
          "expected normalized static value"));
  Builder b(value.getContext());
  auto kind = b.getStringAttr(isa<BoolAttr>(value) ? "bool" : "integer");
  auto payload = b.getDictionaryAttr(
      {b.getNamedAttr("kind", kind), b.getNamedAttr("value", value)});
  return StaticExprAttr::get(
      value.getContext(),
      b.getDictionaryAttr({b.getNamedAttr("kind", b.getStringAttr("literal")),
                           b.getNamedAttr("value", payload)}));
}

namespace {
using ac::detail::ValueEvaluation;
using ac::detail::ValueOpcode;
using ActiveStack = llvm::SmallVectorImpl<std::pair<Attribute, Operation *>>;

// Only expression nodes carry optional source evidence. Keep the entire
// reference payload, including its owner, when rebuilding the semantic tree.
StaticExprAttr
rebuild(DictionaryAttr tree,
        ArrayRef<std::pair<StringRef, Attribute>> children = {}) {
  NamedAttrList fields(tree);
  fields.erase("origin");
  fields.erase("location");
  for (auto [name, value] : children)
    fields.set(name, asStaticExpr(value));
  return StaticExprAttr::get(tree.getContext(),
                             fields.getDictionary(tree.getContext()));
}

class Normalizer {
public:
  Normalizer(const ac::HardwareBindings &bindings, Operation *site,
             ActiveStack &active, StaticWidthQuery width)
      : bindings(bindings), site(site), active(active), width(width) {}

  FailureOr<Attribute> visit(StaticExprAttr expr, bool demand) {
    // Shared subtrees need only one visit in each mode. A deferred expression
    // must never stand in for its demanded value, even in the same query.
    auto &cache = results[demand];
    if (auto value = cache.lookup(expr))
      return value;
    auto value = normalize(expr, demand);
    if (succeeded(value))
      cache.try_emplace(expr, *value);
    return value;
  }

private:
  FailureOr<Attribute> normalize(StaticExprAttr expr, bool demand) {
    auto tree = expr.getTree();
    auto kind = tree.getAs<StringAttr>("kind").getValue();
    if (kind == "literal") {
      auto value = tree.getAs<DictionaryAttr>("value").get("value");
      if (isa_and_nonnull<MathIntAttr, BoolAttr>(value))
        return value;
      if (!demand)
        return Attribute(rebuild(tree));
      return site->emitOpError()
             << "hardware static literal requires integer or bool";
    }
    if (kind == "reference" || kind == "type_width") {
      // Bindings and layout queries are the only edges that can take us
      // outside the immutable expression DAG and back into an active query.
      auto key = std::make_pair(Attribute(expr), bindings.owner);
      if (llvm::is_contained(active, key)) {
        if (!demand)
          return Attribute(rebuild(tree));
        return site->emitOpError("cyclic demanded hardware static expression");
      }
      active.push_back(key);
      auto pop = llvm::scope_exit([&] { active.pop_back(); });
      if (kind == "reference")
        return reference(expr, demand);
      if (demand) {
        auto bits = width(tree.getAs<TypeAttr>("type").getValue());
        if (failed(bits))
          return failure();
        if (auto *value = std::get_if<uint64_t>(&*bits))
          return Attribute(MathIntAttr::get(
              tree.getContext(), llvm::APSInt::getUnsigned(*value)));
        NamedAttrList fields(tree);
        fields.set("type", TypeAttr::get(std::get<Type>(*bits)));
        return Attribute(rebuild(fields.getDictionary(tree.getContext())));
      }
      return Attribute(rebuild(tree));
    }
    if (kind == "select") {
      auto condition = visit(tree.getAs<StaticExprAttr>("condition"), demand);
      if (failed(condition))
        return failure();
      if (demand && !isa<StaticExprAttr>(*condition)) {
        auto choice = dyn_cast<BoolAttr>(*condition);
        if (!choice)
          return site->emitOpError("static select requires bool condition");
        auto arm = choice.getValue() ? "yes" : "no";
        return visit(tree.getAs<StaticExprAttr>(arm), true);
      }
      // The choice is still open. Capture the current parameters on both
      // arms without executing either arm's arithmetic or layout queries.
      auto yes = visit(tree.getAs<StaticExprAttr>("yes"), false);
      auto no = visit(tree.getAs<StaticExprAttr>("no"), false);
      if (failed(yes) || failed(no))
        return failure();
      return Attribute(rebuild(tree, {{"condition", *condition}, {"yes", *yes},
                                      {"no", *no}}));
    }
    if (kind != "unary" && kind != "binary") {
      // The source grammar admits more forms than the hardware evaluator.
      // A still-open selector may make this branch entirely unreachable.
      if (!demand)
        return Attribute(rebuild(tree));
      return site->emitOpError("unresolved hardware static expression");
    }
    return operation(tree, demand);
  }

  FailureOr<Attribute> reference(StaticExprAttr expr, bool demand) {
    auto tree = expr.getTree();
    auto ref = tree.getAs<DictionaryAttr>("ref");
    auto owner = ref.getAs<FlatSymbolRefAttr>("owner");
    if (!owner)
      return site->emitOpError("unresolved hardware static expression");
    auto symbol = SymbolTable::getSymbolAttrName();
    if (!bindings.owner || bindings.owner->getAttr(symbol) != owner.getAttr())
      return Attribute(rebuild(tree));
    auto name = ref.getAs<StringAttr>("name");
    // Frontend scopes can supply bindings before a declaration exists. Once
    // the formal list is available, a binding cannot introduce a new formal.
    if (bindings.owner->hasAttr("parameters") &&
        failed(ac::detail::verifyHardwareAttributeScope(expr, bindings.owner)))
      return failure();
    auto value = bindings.integers.lookup(name.getValue());
    if (!value)
      return Attribute(rebuild(tree));
    if (auto expr = dyn_cast<StaticExprAttr>(value))
      return visit(expr, demand);
    if (!isa<MathIntAttr>(value))
      return site->emitOpError("integer formal requires mathematical integer");
    return value;
  }

  FailureOr<Attribute> operation(DictionaryAttr tree, bool demand) {
    auto opcode = ac::detail::parseValueOpcode(
        tree.getAs<StringAttr>("operator").getValue());
    if (!opcode)
      return site->emitOpError("unknown static operator");
    auto info = ac::detail::getValueOpcodeInfo(*opcode);
    auto first = info.arity == 1 ? "operand" : "lhs";
    auto lhs = visit(tree.getAs<StaticExprAttr>(first), demand);
    if (failed(lhs))
      return failure();
    auto error = [&] { return site->emitOpError(); };
    if (info.arity == 1) {
      if (demand && !isa<StaticExprAttr>(*lhs))
        return ac::detail::evaluateValue(*opcode, {*lhs}, error);
      return Attribute(rebuild(tree, {{"operand", *lhs}}));
    }
    bool needRight = demand;
    if (demand && info.evaluation != ValueEvaluation::Strict) {
      if (auto boolean = dyn_cast<BoolAttr>(*lhs)) {
        if (boolean.getValue() ==
            (info.evaluation == ValueEvaluation::OrShortCircuit))
          return *lhs;
      } else if (isa<StaticExprAttr>(*lhs)) {
        needRight = false;
      } else {
        return site->emitOpError("static boolean operator requires bool");
      }
    }
    auto rhs = visit(tree.getAs<StaticExprAttr>("rhs"), needRight);
    if (failed(rhs))
      return failure();
    if (demand && !isa<StaticExprAttr>(*lhs) && !isa<StaticExprAttr>(*rhs))
      return ac::detail::evaluateValue(*opcode, {*lhs, *rhs}, error);

    // Never erase a potentially failing operand (e.g. 0 * (1 // W)).
    // Restrict identities to plain integer formal references.
    const bool add = *opcode == ValueOpcode::Add;
    if (demand && (add || *opcode == ValueOpcode::Mul)) {
      if (isa<MathIntAttr>(*lhs))
        std::swap(*lhs, *rhs);
      auto formal = dyn_cast<StaticExprAttr>(*lhs);
      auto integer = dyn_cast<MathIntAttr>(*rhs);
      if (integer && formal && formal.getTree().get("ref") &&
          integer.getCanonicalValue() == (add ? "0" : "1"))
        return *lhs;
    }
    return Attribute(rebuild(tree, {{"lhs", *lhs}, {"rhs", *rhs}}));
  }

  const ac::HardwareBindings &bindings;
  Operation *site;
  ActiveStack &active;
  StaticWidthQuery width;
  llvm::SmallDenseMap<Attribute, Attribute, 4> results[2];
};
} // namespace

FailureOr<Attribute> normalizeStaticExpr(StaticExprAttr expr,
                                         const ac::HardwareBindings &bindings,
                                         Operation *site, ActiveStack &active,
                                         StaticWidthQuery width) {
  if (!expr || failed(StaticExprAttr::verify(
                   [&] { return site->emitOpError(); }, expr.getTree())))
    return failure();
  return Normalizer(bindings, site, active, width).visit(expr, true);
}

} // namespace acir::analysis
