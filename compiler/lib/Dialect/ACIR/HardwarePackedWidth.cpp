// Bridge the package's declaration and layout queries to the shared type and
// expression analysis. Both staged and closed-payload checks use this walk.
#include "pycircuit/Dialect/ACIR/HardwarePackedWidth.h"
#include "pycircuit/Analysis/Common/StaticExpression.h"
#include "Dialect/ACIR/ACIRSourceContracts.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/SymbolTable.h"

using namespace mlir;

namespace acir::ac {
namespace detail {
namespace {
Attribute substitute(Attribute attr, const HardwareBindings &bindings) {
  if (auto expr = dyn_cast_or_null<StaticExprAttr>(attr)) {
    auto tree = expr.getTree();
    auto kind = tree.getAs<StringAttr>("kind");
    if (kind && kind.getValue() == "reference") {
      auto ref = tree.getAs<DictionaryAttr>("ref");
      if (ref && bindings.owner && ref.getAs<FlatSymbolRefAttr>("owner") &&
          ref.getAs<FlatSymbolRefAttr>("owner").getValue() ==
              SymbolTable::getSymbolName(bindings.owner).getValue()) {
        auto name = ref.getAs<StringAttr>("name");
        auto found = name ? bindings.integers.find(name.getValue())
                          : bindings.integers.end();
        if (found != bindings.integers.end()) {
          if (isa<StaticExprAttr>(found->second))
            return found->second;
          Builder b(attr.getContext());
          NamedAttrList literal(tree);
          literal.set("kind", b.getStringAttr("literal"));
          literal.erase("ref");
          literal.set("value",
                      b.getDictionaryAttr(
                          {b.getNamedAttr("kind", b.getStringAttr("integer")),
                           b.getNamedAttr("value", found->second)}));
          return StaticExprAttr::get(attr.getContext(),
                                     literal.getDictionary(attr.getContext()));
        }
      }
    }
    // Provenance is immutable source evidence, not part of the static
    // computation. Literal and type-width nodes have no expression children
    // to substitute; keep their complete authored metadata by identity.
    if (!kind || kind.getValue() == "literal" ||
        kind.getValue() == "type_width" || kind.getValue() == "reference")
      return expr;
    SmallVector<StringRef, 3> children;
    if (kind.getValue() == "unary") children.push_back("operand");
    else if (kind.getValue() == "binary") children.append({"lhs", "rhs"});
    else if (kind.getValue() == "select") children.append({"condition", "yes", "no"});
    else return expr; // Existing grammar/evaluation checks reject unknown kinds.
    SmallVector<std::pair<StringRef, Attribute>, 3> changed;
    for (StringRef name : children) {
      Attribute child = tree.get(name);
      Attribute rewritten = substitute(child, bindings);
      if (rewritten != child) changed.push_back({name, rewritten});
    }
    if (changed.empty()) return expr;
    NamedAttrList rewritten(tree);
    for (auto [name, value] : changed) rewritten.set(name, value);
    return StaticExprAttr::get(attr.getContext(),
                               rewritten.getDictionary(attr.getContext()));
  }
  if (auto dict = dyn_cast_or_null<DictionaryAttr>(attr)) {
    NamedAttrList fields;
    for (NamedAttribute field : dict)
      fields.append(field.getName(), substitute(field.getValue(), bindings));
    return fields.getDictionary(attr.getContext());
  }
  if (auto array = dyn_cast_or_null<ArrayAttr>(attr)) {
    SmallVector<Attribute> values;
    for (Attribute value : array)
      values.push_back(substitute(value, bindings));
    return ArrayAttr::get(attr.getContext(), values);
  }
  return attr;
}

FailureOr<Attribute> requireValue(FailureOr<analysis::StaticResult> result,
                                  Operation *site) {
  if (failed(result))
    return failure();
  if (!result->isResolved())
    return site->emitOpError("unresolved hardware static expression");
  return result->value;
}
} // namespace

Attribute substituteHardwareAttribute(Attribute attribute,
                                      const HardwareBindings &bindings) {
  return substitute(attribute, bindings);
}
FailureOr<uint64_t> naturalHardwareStatic(Attribute attribute,
                                          Operation *site, bool positive) {
  auto integer = dyn_cast_or_null<MathIntAttr>(attribute);
  if (!integer)
    return site->emitOpError()
           << "hardware static value must be a mathematical integer";
  llvm::APSInt value(integer.getCanonicalValue());
  if (value.isNegative() || (positive && value.isZero()) ||
      value.getActiveBits() > 64)
    return site->emitOpError()
           << "hardware static value must be "
           << (positive ? "positive" : "nonnegative") << " and fit u64";
  return value.getZExtValue();
}
FailureOr<analysis::StaticResult> PackedWidthResolver::resolveStaticInScope(
    StaticExprAttr expression, const HardwareBindings &bindings,
    const analysis::BindingKey &scope, Operation *site) const {
  auto width = [&](Type type) -> FailureOr<analysis::StaticWidth> {
    auto resolved = resolveInScope(type, bindings, scope, site);
    if (failed(resolved))
      return failure();
    if (resolved->state == analysis::ResolutionState::Symbolic)
      return analysis::StaticWidth(resolved->canonicalType);
    auto size = getPackedWidth(type, bindings, site);
    if (failed(size))
      return failure();
    return analysis::StaticWidth(*size);
  };
  return statics.resolveStatic(expression, bindings, scope, site, width);
}

FailureOr<analysis::StaticResult> PackedWidthResolver::tryEvaluateStatic(
    Attribute value, const HardwareBindings &bindings, Operation *site) const {
  if (isa_and_nonnull<MathIntAttr, BoolAttr>(value))
    return analysis::StaticResult{value};
  auto expr = dyn_cast_or_null<StaticExprAttr>(value);
  if (!expr)
    return site->emitOpError("expected an integer or static expression");
  auto scope = analysis::snapshotBindings(expr.getContext(), bindings);
  return resolveStaticInScope(expr, bindings, scope, site);
}

FailureOr<Attribute> PackedWidthResolver::evaluateStatic(
    Attribute expression, const HardwareBindings &bindings, Operation *site) const {
  return requireValue(tryEvaluateStatic(expression, bindings, site), site);
}

FailureOr<bool> PackedWidthResolver::areStaticsResolved(
    Attribute value, const HardwareBindings &bindings, Operation *site) const {
  if (!value)
    return site->emitOpError("missing static attribute");
  auto scope = analysis::snapshotBindings(value.getContext(), bindings);
  // Traverse only the containers. The common evaluator owns the demand
  // rules for expressions, including select and short-circuit operators.
  auto check = [&](auto &&self, Attribute item) -> FailureOr<bool> {
    if (auto expr = dyn_cast<StaticExprAttr>(item)) {
      auto result = resolveStaticInScope(expr, bindings, scope, site);
      if (failed(result))
        return failure();
      return result->isResolved();
    }
    if (auto array = dyn_cast<ArrayAttr>(item)) {
      for (Attribute child : array) {
        auto ready = self(self, child);
        if (failed(ready) || !*ready)
          return ready;
      }
    } else if (auto dict = dyn_cast<DictionaryAttr>(item)) {
      for (auto entry : dict) {
        auto ready = self(self, entry.getValue());
        if (failed(ready) || !*ready)
          return ready;
      }
    }
    return true;
  };
  return check(check, value);
}

FailureOr<EnumDefinitionView>
resolveNominalEnum(EnumType type, Operation *site,
                   llvm::function_ref<Operation *(StringRef)> lookupDefinition) {
  auto declaration =
      dyn_cast_or_null<EnumOp>(lookupDefinition(type.getName().getValue()));
  if (!declaration)
    return site->emitOpError() << "cannot resolve nominal enum declaration '"
                               << type.getName().getValue() << "'";
  return validateEnumDeclaration(declaration, site);
}
FailureOr<analysis::ResolvedType> PackedWidthResolver::getResolvedType(
    Type type, const HardwareBindings &bindings, Operation *site) const {
  auto scope = analysis::snapshotBindings(type.getContext(), bindings);
  return resolveInScope(type, bindings, scope, site);
}

FailureOr<analysis::ResolvedType> PackedWidthResolver::resolveInScope(
    Type type, const HardwareBindings &bindings, const analysis::BindingKey &scope,
    Operation *site) const {
  auto declaration = [&](Type input) -> FailureOr<Operation *> {
    if (auto formal = dyn_cast<TypeParamType>(input)) {
      auto *owner = lookupDefinition(formal.getOwner().getValue());
      auto names = owner ? owner->getAttrOfType<ArrayAttr>("type_parameters")
                         : ArrayAttr();
      if (!names || !llvm::is_contained(names, Attribute(formal.getName())))
        return site->emitOpError("unknown hardware type parameter");
      return owner;
    }
    if (auto record = dyn_cast<StructType>(input)) {
      auto decl = lookupStruct(record);
      if (!decl)
        return site->emitOpError("unresolved nominal hardware struct");
      return decl.getOperation();
    }
    auto checked = resolveEnum(cast<EnumType>(input), site);
    if (failed(checked))
      return failure();
    return checked->declaration;
  };
  auto normalize = [&](StaticExprAttr expr) -> FailureOr<Attribute> {
    auto result = resolveStaticInScope(expr, bindings, scope, site);
    if (failed(result))
      return failure();
    return result->value;
  };
  return types.getInScope(type, scope, site, {declaration, normalize});
}

FailureOr<Type> PackedWidthResolver::resolveType(
    Type type, const HardwareBindings &bindings, Operation *site) const {
  auto resolved = getResolvedType(type, bindings, site);
  if (failed(resolved))
    return failure();
  return resolved->canonicalType;
}

FailureOr<const analysis::PackedLayout *> PackedWidthResolver::getLayout(
    Type type, const HardwareBindings &bindings, Operation *site) const {
  // One immutable binding key covers this entire recursive layout query.
  auto scope = analysis::snapshotBindings(type.getContext(), bindings);
  auto resolve = [&](Type input) {
    return resolveInScope(input, bindings, scope, site);
  };
  auto evaluate = [&](StaticExprAttr expr) {
    return requireValue(resolveStaticInScope(expr, bindings, scope, site), site);
  };
  return layouts.get(type, scope, site, resolve, evaluate);
}

FailureOr<const analysis::TableShape *> PackedWidthResolver::getShapeInfo(
    ArrayAttr shape, const HardwareBindings &bindings, Operation *site) const {
  auto scope = analysis::snapshotBindings(site->getContext(), bindings);
  return layouts.getShape(shape, scope, site, [&](StaticExprAttr expr) {
    return requireValue(resolveStaticInScope(expr, bindings, scope, site), site);
  });
}

FailureOr<const analysis::TableShape *> PackedWidthResolver::getShapeInfo(
    TableType table, const HardwareBindings &bindings, Operation *site) const {
  // A bound type parameter can expose additional dimensions. Do not demand
  // an element layout here: e.g. Table<4, Bits<W>> has a known shape.
  auto scope = analysis::snapshotBindings(table.getContext(), bindings);
  auto resolved = resolveInScope(table, bindings, scope, site);
  if (failed(resolved))
    return failure();
  auto shape = cast<TableType>(resolved->canonicalType).getShape();
  return layouts.getShape(shape, scope, site, [&](StaticExprAttr expr) {
    return requireValue(resolveStaticInScope(expr, bindings, scope, site), site);
  });
}

FailureOr<uint64_t> PackedWidthResolver::getPackedWidth(
    Type type, const HardwareBindings &bindings, Operation *site) const {
  auto layout = getLayout(type, bindings, site);
  if (failed(layout))
    return failure();
  return (*layout)->width;
}

FailureOr<uint64_t> packedHardwareWidth(const PackedWidthResolver &resolver,
                                        Type type,
                                        const HardwareBindings &bindings,
                                        Operation *site) {
  return resolver.getPackedWidth(type, bindings, site);
}
} // namespace detail
} // namespace acir::ac
