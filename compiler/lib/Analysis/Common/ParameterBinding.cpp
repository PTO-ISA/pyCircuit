#include "pycircuit/Analysis/Common/ParameterBinding.h"
#include "llvm/ADT/STLExtras.h"

using namespace mlir;
namespace acir::analysis {
namespace {
ArrayRef<Attribute> entries(ArrayAttr values) {
  return values ? values.getValue() : ArrayRef<Attribute>();
}
} // namespace

ParameterList ParameterList::declarations(DictionaryAttr attrs) {
  return {attrs.getAs<ArrayAttr>("parameters"),
          attrs.getAs<ArrayAttr>("type_parameters")};
}

FailureOr<ac::HardwareBindings> bindParameters(
    Operation *owner, ParameterList formals, ParameterArguments actuals,
    const ac::HardwareBindings *parent,
    llvm::function_ref<InFlightDiagnostic()> error,
    llvm::function_ref<FailureOr<Attribute>(IntegerArgument)> resolveInteger,
    llvm::function_ref<FailureOr<Type>(Type)> resolveType,
    ParameterDiagnostics diagnostics) {
  const auto *positions = std::get_if<ParameterList>(&actuals);
  const auto named =
      positions ? DictionaryAttr() : std::get<DictionaryAttr>(actuals);
  const auto integers = entries(positions ? positions->integers : ArrayAttr());
  const auto types = entries(positions ? positions->types : ArrayAttr());
  if (positions && (integers.size() > entries(formals.integers).size() ||
                    types.size() != entries(formals.types).size()))
    return error() << diagnostics.arity;

  ac::HardwareBindings result;
  result.owner = owner;
  for (auto [index, raw] : llvm::enumerate(entries(formals.types))) {
    auto name = dyn_cast<StringAttr>(raw);
    if (!name)
      return error() << diagnostics.invalidType;
    Attribute value = positions ? types[index] : Attribute();
    if (named)
      value = named.get(name);
    if (!value)
      return error() << "missing required instance type argument";
    auto actual = dyn_cast<TypeAttr>(value);
    if (!actual)
      return error() << diagnostics.invalidType;
    Type type = actual.getValue();
    if (resolveType) {
      auto resolved = resolveType(type);
      if (failed(resolved))
        return failure();
      type = *resolved;
    }
    if (!result.types.try_emplace(name.getValue(), type).second)
      return error() << "duplicate type parameter " << name;
  }
  for (auto [index, raw] : llvm::enumerate(entries(formals.integers))) {
    auto parameter = dyn_cast<DictionaryAttr>(raw);
    auto name = parameter ? parameter.getAs<StringAttr>("name") : StringAttr();
    if (!name || result.integers.contains(name.getValue()))
      return error() << "invalid or duplicate integer parameter";
    Attribute value = index < integers.size() ? integers[index] : Attribute();
    if (named)
      value = named.get(name);
    const bool fromDefault = !value;
    if (fromDefault)
      value = parameter.getAs<ac::StaticExprAttr>("default");
    if (!value)
      return error() << diagnostics.missingInteger << " " << name;
    const auto &scope = !fromDefault && parent ? *parent : result;
    auto bound = resolveInteger({name, value, scope, fromDefault});
    if (failed(bound))
      return failure();
    result.integers.try_emplace(name.getValue(), *bound);
  }
  if (named)
    for (NamedAttribute item : named) {
      StringRef name = item.getName().getValue();
      if (!result.integers.contains(name) && !result.types.contains(name))
        return error() << diagnostics.unknownName << " " << item.getName();
    }
  return result;
}

ParameterList orderedParameters(MLIRContext *context, ParameterList formals,
                                const ac::HardwareBindings &bindings) {
  SmallVector<Attribute> integers, types;
  for (Attribute raw : entries(formals.integers)) {
    auto name = cast<DictionaryAttr>(raw).getAs<StringAttr>("name");
    integers.push_back(bindings.integers.at(name.getValue()));
  }
  for (Attribute raw : entries(formals.types))
    types.push_back(TypeAttr::get(
        bindings.types.at(cast<StringAttr>(raw).getValue())));
  return {ArrayAttr::get(context, integers), ArrayAttr::get(context, types)};
}
} // namespace acir::analysis
