#include "pycircuit/Analysis/Common/StaticExpression.h"
#include "Dialect/ACIR/ACIRSourceContracts.h"
#include "Dialect/ACIR/SourceValueSemantics.h"
#include "pycircuit/Dialect/ACIR/ACIRTypes.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/SymbolTable.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"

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

} // namespace

class StaticExpressionAnalysis::Normalizer {
public:
  Normalizer(StaticExpressionAnalysis &analysis,
             const ac::HardwareBindings &bindings, const BindingKey &scope,
             Operation *site, StaticWidthQuery width)
      : analysis(analysis), bindings(bindings), scope(scope), site(site),
        width(width) {}

  FailureOr<Attribute> visit(StaticExprAttr expr, bool demand,
                             bool checkGrammar = false) {
    // Deferred arms only capture bindings. Never publish one as a demanded
    // result or force evaluation of an inactive branch.
    if (!demand) {
      auto [it, inserted] = deferred.try_emplace(expr);
      if (!inserted)
        return it->second ? it->second : Attribute(rebuild(expr.getTree()));
      auto value = normalize(expr, false);
      if (succeeded(value))
        deferred.find(expr)->second = *value;
      return value;
    }
    Key key{expr, scope};
    auto [it, inserted] = analysis.results.try_emplace(key);
    if (!inserted) {
      if (!it->second)
        return site->emitOpError("cyclic demanded hardware static expression");
      return it->second;
    }
    // An expression can re-enter this cache through a type or layout query.
    // Never retain a map iterator across recursion or cache a diagnostic.
    if (checkGrammar && failed(StaticExprAttr::verify(
            [&] { return site->emitOpError(); }, expr.getTree()))) {
      analysis.results.erase(key);
      return failure();
    }
    auto value = normalize(expr, true);
    if (failed(value))
      analysis.results.erase(key);
    else
      analysis.results.find(key)->second = *value;
    return value;
  }

private:
  // A deferred type_width can outlive the current instantiation. Substitute
  // the known integer and type arguments without requesting a layout or
  // evaluating arithmetic in the still-unselected branch.
  FailureOr<StaticExprAttr> captureExtent(StaticExprAttr expr) {
    auto captured = visit(expr, false);
    if (failed(captured))
      return failure();
    if (!isa<MathIntAttr>(*captured) ||
        expr.getTree().getAs<StringAttr>("kind").getValue() == "literal")
      return asStaticExpr(*captured);
    // Type constructors check literal extents immediately. Keep a substituted
    // integer in expression form until demanded (e.g. W=0 in a skipped arm).
    Builder b(expr.getContext());
    return StaticExprAttr::get(expr.getContext(), b.getDictionaryAttr({
        b.getNamedAttr("kind", b.getStringAttr("unary")),
        b.getNamedAttr("operator", b.getStringAttr("to_int")),
        b.getNamedAttr("operand", asStaticExpr(*captured))}));
  }

  FailureOr<Type> captureType(Type type) {
    if (auto formal = dyn_cast<ac::TypeParamType>(type)) {
      if (!bindings.owner || bindings.owner->getAttr(
              SymbolTable::getSymbolAttrName()) != formal.getOwner().getAttr())
        return type;
      Type actual = bindings.types.lookup(formal.getName().getValue());
      if (!actual)
        return type;
      auto key = TypeAttr::get(formal);
      auto [it, inserted] = deferred.try_emplace(key);
      if (!inserted)
        return it->second ? cast<TypeAttr>(it->second).getValue() : type;
      auto captured = captureType(actual);
      if (failed(captured))
        return failure();
      deferred.find(key)->second = TypeAttr::get(*captured);
      return *captured;
    }
    if (auto bits = dyn_cast<ac::BitsType>(type)) {
      if (bits.getLiteralWidth())
        return type;
      auto spec = captureExtent(bits.getWidth());
      if (failed(spec))
        return failure();
      return Type(ac::BitsType::get(type.getContext(), *spec));
    }
    if (auto table = dyn_cast<ac::TableType>(type)) {
      SmallVector<Attribute> dims;
      for (Attribute axis : table.getShape()) {
        auto extent = captureExtent(cast<StaticExprAttr>(axis));
        if (failed(extent))
          return failure();
        dims.push_back(*extent);
      }
      auto element = captureType(table.getElementType());
      if (failed(element))
        return failure();
      auto *ctx = type.getContext();
      return Type(ac::TableType::get(ctx, ArrayAttr::get(ctx, dims), *element));
    }
    return type;
  }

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
    if (kind == "reference")
      return reference(expr, demand);
    if (kind == "type_width") {
      Type type = tree.getAs<TypeAttr>("type").getValue();
      if (demand) {
        auto bits = width(type);
        if (failed(bits))
          return failure();
        if (auto *value = std::get_if<uint64_t>(&*bits))
          return Attribute(MathIntAttr::get(
              tree.getContext(), llvm::APSInt::getUnsigned(*value)));
        type = std::get<Type>(*bits);
      } else {
        auto captured = captureType(type);
        if (failed(captured))
          return failure();
        type = *captured;
      }
      NamedAttrList fields(tree);
      fields.set("type", TypeAttr::get(type));
      return Attribute(rebuild(fields.getDictionary(tree.getContext())));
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
      return visit(expr, demand, /*checkGrammar=*/true);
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

  StaticExpressionAnalysis &analysis;
  const ac::HardwareBindings &bindings;
  const BindingKey &scope;
  Operation *site;
  StaticWidthQuery width;
  llvm::DenseMap<Attribute, Attribute> deferred;
};

FailureOr<StaticResult> StaticExpressionAnalysis::resolveStatic(
    StaticExprAttr expr, const ac::HardwareBindings &bindings,
    const BindingKey &scope, Operation *site, StaticWidthQuery width) {
  if (!expr)
    return site->emitOpError("expected a hardware static expression");
  auto value = Normalizer(*this, bindings, scope, site, width)
                   .visit(expr, true, /*checkGrammar=*/true);
  if (failed(value))
    return failure();
  return StaticResult{*value};
}

} // namespace acir::analysis
