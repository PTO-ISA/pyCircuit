// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit/Analysis/Common/TypeResolution.h"
#include "pycircuit/Analysis/Common/StaticExpression.h"
#include "pycircuit/Dialect/ACIR/ACIRTypes.h"
#include "mlir/IR/Operation.h"
#include "llvm/ADT/APSInt.h"
#include <type_traits>

using namespace mlir;
namespace acir::analysis {
namespace {

template <typename T>
DictionaryAttr snapshot(MLIRContext *ctx, const llvm::StringMap<T> &values) {
  if (values.empty())
    return {};
  NamedAttrList attrs;
  for (const auto &entry : values) {
    Attribute value;
    if constexpr (std::is_same_v<T, Type>)
      value = TypeAttr::get(entry.getValue());
    else
      value = entry.getValue();
    attrs.append(StringAttr::get(ctx, entry.getKey()), value);
  }
  return attrs.getDictionary(ctx);
}

FailureOr<ResolvedType> resolveOne(
    Type input, const BindingKey &scope, Operation *site,
    TypeResolution::Queries queries,
    llvm::function_ref<FailureOr<ResolvedType>(Type)> resolve) {
  using enum ResolutionState;
  auto *ctx = input.getContext();
  auto error = [&] { return site->emitOpError(); };
  if (auto formal = dyn_cast<ac::TypeParamType>(input)) {
    auto owner = queries.declaration(input);
    if (failed(owner))
      return failure();
    auto [bindingOwner, integers, types] = scope;
    auto binding = types ? types.getAs<TypeAttr>(formal.getName()) : TypeAttr();
    if (*owner != bindingOwner || !binding)
      return ResolvedType{input, Symbolic};
    auto actual = binding.getValue();
    if (!isa<ac::BitsType, ac::StructType, ac::EnumType, ac::TableType,
             ac::TypeParamType>(actual))
      return error() << "hardware type parameter requires a finite hardware binding";
    // A type actual may itself contain bound sizes or further type formals.
    return resolve(actual);
  }
  if (auto bits = dyn_cast<ac::BitsType>(input)) {
    Attribute spec = bits.getWidthSpec();
    if (auto expr = dyn_cast<ac::StaticExprAttr>(spec)) {
      auto value = queries.normalize(expr);
      if (failed(value))
        return failure();
      spec = *value;
    }
    if (auto integer = dyn_cast<ac::MathIntAttr>(spec)) {
      llvm::APSInt width(integer.getCanonicalValue());
      if (width.isNegative() || width.isZero() || width.getActiveBits() > 64)
        return error() << "hardware static value must be positive and fit u64";
    } else if (!isa<ac::StaticExprAttr>(spec)) {
      return error() << "hardware static value must be a mathematical integer";
    }
    return ResolvedType{ac::BitsType::get(ctx, spec),
                        isa<ac::MathIntAttr>(spec) ? Resolved : Symbolic};
  }
  if (auto table = dyn_cast<ac::TableType>(input)) {
    SmallVector<Attribute> dimensions;
    bool symbolic = false;
    for (Attribute raw : table.getShape()) {
      auto expr = dyn_cast<ac::StaticExprAttr>(raw);
      if (!expr)
        return error() << "table extent requires StaticExpr";
      auto extent = queries.normalize(expr);
      if (failed(extent))
        return failure();
      if (!isa<ac::MathIntAttr, ac::StaticExprAttr>(*extent))
        return error() << "table extent requires integer";
      symbolic |= isa<ac::StaticExprAttr>(*extent);
      dimensions.push_back(asStaticExpr(*extent));
    }
    auto element = resolve(table.getElementType());
    if (failed(element))
      return failure();
    // The Table builder appends nested dimensions, including those revealed
    // by a type actual. Recheck the combined shape for extent/product limits.
    auto type = ac::TableType::getChecked(error, ctx,
                                          ArrayAttr::get(ctx, dimensions),
                                          element->canonicalType);
    if (!type)
      return failure();
    return ResolvedType{type, symbolic ? Symbolic : element->state};
  }
  if (isa<ac::StructType, ac::EnumType>(input)) {
    auto decl = queries.declaration(input);
    if (failed(decl))
      return failure();
    return ResolvedType{input, Resolved, *decl};
  }
  return error() << "expected bits, packed struct, enum or declared type parameter";
}

} // namespace

BindingKey snapshotBindings(MLIRContext *ctx,
                            const ac::HardwareBindings &bindings) {
  return {bindings.owner, snapshot(ctx, bindings.integers),
          snapshot(ctx, bindings.types)};
}

FailureOr<ResolvedType> TypeResolution::getInScope(
    Type input, const BindingKey &scope, Operation *site, Queries queries) {
  auto resolve = [&](auto &&self, Type type) -> FailureOr<ResolvedType> {
    Key key{type, scope};
    auto [it, inserted] = results.try_emplace(key, std::nullopt);
    if (!inserted) {
      if (it->second)
        return *it->second;
      if (isa<ac::TypeParamType>(type))
        return site->emitOpError("cyclic type parameter binding");
      return site->emitOpError("cyclic demanded hardware static expression");
    }
    auto value = resolveOne(type, scope, site, queries,
                            [&](Type child) { return self(self, child); });
    // Recursion can rehash the table. Never keep an iterator into a child.
    if (failed(value)) {
      results.erase(key);
      return failure();
    }
    results.find(key)->second = *value;
    return value;
  };
  return resolve(resolve, input);
}

} // namespace acir::analysis
