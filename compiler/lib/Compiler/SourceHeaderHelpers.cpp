#include "SourceHeaderHelpers.h"
#include "ArtifactDigest.h"
#include "pycircuit/Dialect/ACIR/SourceHelperAnalysis.h"

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/IR/OperationSupport.h"
#include "mlir/IR/SymbolTable.h"
#include "mlir/Interfaces/SideEffectInterfaces.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringSet.h"

using namespace mlir;

namespace acir::compiler::detail {
namespace {

Type physicalType(DictionaryAttr logical, MLIRContext *context,
                  ac::detail::EmitError emitError) {
  auto kind = logical ? logical.getAs<StringAttr>("kind") : StringAttr();
  if (!kind)
    return (emitError() << "logical type requires a StringAttr kind"), Type();
  if (kind.getValue() == "bool")
    return IntegerType::get(context, 1);
  if (kind.getValue() == "integer") {
    auto storage = logical.getAs<TypeAttr>("storage");
    if (storage)
      return storage.getValue();
  } else if (kind.getValue() == "record") {
    auto symbol = logical.getAs<FlatSymbolRefAttr>("symbol");
    if (symbol)
      return ac::StructType::get(context,
                                 StringAttr::get(context, symbol.getValue()));
  }
  emitError() << "unsupported source logical type representation";
  return {};
}

} // namespace

LogicalResult verifySourcePath(DictionaryAttr sourceSpan, DictionaryAttr owner,
                               StringRef description,
                               ac::detail::EmitError emitError) {
  auto sourcePath =
      sourceSpan ? sourceSpan.getAs<StringAttr>("path") : StringAttr();
  auto ownerPath = owner ? owner.getAs<StringAttr>("path") : StringAttr();
  if (!sourcePath || !ownerPath || sourcePath != ownerPath)
    return emitError()
           << description
           << " SourceSpan.path does not match its original SourceOwner.path";
  return success();
}

LogicalResult verifyHeaderHelper(func::FuncOp helper,
                                 const SourceHeaderRegistry &registry,
                                 ac::detail::EmitError emitError) {
  auto kind = helper->getAttrOfType<StringAttr>("ac.helper_kind");
  if (kind && kind.getValue() == "value")
    return ac::verifySourceValueHelper(helper, [&](FlatSymbolRefAttr symbol) {
      return registry.lookupHelper(symbol);
    });
  if (helper.isExternal() || helper.getBody().getBlocks().size() != 1)
    return emitError() << "header helper must have one executable body block";
  auto helperKind = helper->getAttrOfType<StringAttr>("ac.helper_kind");
  auto parameters = helper->getAttrOfType<ArrayAttr>("ac.parameters");
  auto returnForm = helper->getAttrOfType<StringAttr>("ac.return_form");
  auto constraints = helper->getAttrOfType<ArrayAttr>("ac.result_constraints");
  auto checks = helper->getAttrOfType<ArrayAttr>("ac.check_templates");
  if (!helperKind || helperKind.getValue() != "record_constructor" ||
      !parameters || !returnForm || !constraints || !checks)
    return emitError() << "header helper contract metadata is incomplete";
  if (!checks.empty())
    return emitError() << "source helper check templates are not supported yet";
  if (returnForm.getValue() != "single" || constraints.size() != 1)
    return emitError()
           << "source header helper supports one declared data result";

  auto resolver = [&](FlatSymbolRefAttr symbol) {
    return registry.resolveRecord(symbol);
  };
  SmallVector<Type> expectedInputs;
  llvm::StringSet<> parameterNames;
  unsigned previousBindingRank = 0;
  bool hasPreviousBinding = false;
  bool positionalDefaultSeen = false;
  for (auto [index, raw] : llvm::enumerate(parameters)) {
    auto parameter = dyn_cast<DictionaryAttr>(raw);
    if (!parameter || parameter.size() != 6)
      return emitError() << "helper parameter[" << index
                         << "] must contain exactly six fields";
    auto name = parameter.getAs<StringAttr>("name");
    auto binding = parameter.getAs<StringAttr>("binding");
    auto constraint = parameter.getAs<DictionaryAttr>("constraint");
    auto defaultValue = parameter.getAs<DictionaryAttr>("default");
    auto origin = parameter.getAs<DictionaryAttr>("origin");
    auto location = parameter.getAs<DictionaryAttr>("location");
    auto constraintKind =
        constraint ? constraint.getAs<StringAttr>("kind") : StringAttr();
    unsigned bindingRank = !binding                                        ? 3
                           : binding.getValue() == "positional_only"       ? 0
                           : binding.getValue() == "positional_or_keyword" ? 1
                           : binding.getValue() == "keyword_only"          ? 2
                                                                           : 3;
    if (!name || !parameterNames.insert(name.getValue()).second ||
        bindingRank == 3 ||
        (hasPreviousBinding && bindingRank < previousBindingRank) ||
        !constraint || constraint.size() != 2 || !constraintKind ||
        constraintKind.getValue() != "logical")
      return emitError() << "helper parameter[" << index
                         << "] name, binding order, or constraint is invalid";
    previousBindingRank = bindingRank;
    hasPreviousBinding = true;
    auto type = constraint.getAs<DictionaryAttr>("type");
    if (!type ||
        failed(ac::detail::verifyDefaultMatchesType(
            defaultValue, type, ac::detail::ExpectedTypeKind::Logical, resolver,
            emitError)) ||
        failed(ac::detail::verifyOccurrence(origin, emitError)) ||
        failed(ac::detail::verifySourceSpan(location, emitError)) ||
        failed(verifySourcePath(
            location, helper->getAttrOfType<DictionaryAttr>("ac.source_owner"),
            "helper parameter", emitError)))
      return emitError() << "helper parameter[" << index
                         << "] type, default, or source metadata is invalid";
    auto defaultPresent = defaultValue.getAs<BoolAttr>("present");
    if (!defaultPresent || (bindingRank < 2 && !defaultPresent.getValue() &&
                            positionalDefaultSeen))
      return emitError() << "helper positional defaults must form a suffix";
    if (bindingRank < 2 && defaultPresent.getValue())
      positionalDefaultSeen = true;
    auto helperName =
        helper->getAttrOfType<StringAttr>(SymbolTable::getSymbolAttrName());
    if (failed(ac::detail::verifyOriginDefinition(
            origin,
            helperName ? FlatSymbolRefAttr::get(helper.getContext(),
                                                helperName.getValue())
                       : FlatSymbolRefAttr(),
            "helper parameter", emitError)))
      return failure();
    Type input = physicalType(type, helper.getContext(), emitError);
    if (!input)
      return failure();
    expectedInputs.push_back(input);
  }

  auto resultConstraint = dyn_cast<DictionaryAttr>(constraints[0]);
  auto resultKind = resultConstraint
                        ? resultConstraint.getAs<StringAttr>("kind")
                        : StringAttr();
  auto resultType = resultConstraint
                        ? resultConstraint.getAs<DictionaryAttr>("type")
                        : DictionaryAttr();
  if (!resultConstraint || resultConstraint.size() != 2 || !resultKind ||
      resultKind.getValue() != "logical" || !resultType ||
      failed(ac::detail::verifyTypeResolved(
          resultType, ac::detail::ExpectedTypeKind::Logical, resolver,
          emitError)))
    return emitError() << "header helper result constraint is invalid";
  Type result = physicalType(resultType, helper.getContext(), emitError);
  if (!result)
    return failure();

  expectedInputs.push_back(IntegerType::get(helper.getContext(), 1));
  FunctionType functionType = helper.getFunctionType();
  if (functionType.getNumInputs() != expectedInputs.size() ||
      !llvm::equal(functionType.getInputs(), expectedInputs) ||
      functionType.getNumResults() != 2 ||
      functionType.getResult(0) != result ||
      !functionType.getResult(1).isInteger(1))
    return emitError() << "helper physical signature does not match "
                          "parameters, evaluation_path, result, and valid";

  if (helperKind.getValue() == "record_constructor") {
    auto record = helper->getAttrOfType<FlatSymbolRefAttr>("ac.record");
    auto resultRecord = resultType.getAs<FlatSymbolRefAttr>("symbol");
    if (!record || !resultRecord || record != resultRecord)
      return emitError() << "record constructor nominal result mismatch";
  }

  Block &entry = helper.getBody().front();
  for (Operation &operation : entry) {
    if (operation.getNumRegions() != 0)
      return emitError()
             << "nested regions are not supported in source helper bodies: "
             << operation.getName();
    if (isa<func::ReturnOp, arith::ConstantOp, ac::StructCreateOp,
            ac::StructGetOp, ac::MathConstantOp, ac::MathFromBitsOp,
            ac::MathBinaryOp, ac::MathToBitsOp>(operation))
      continue;
    if (auto call = dyn_cast<func::CallOp>(operation)) {
      auto target = registry.lookupHelper(call.getCalleeAttr());
      if (!target || target.isExternal() ||
          target.getFunctionType() != call.getCalleeType() ||
          call.getNumOperands() == 0 ||
          !call.getOperand(call.getNumOperands() - 1).getType().isInteger(1) ||
          call.getNumResults() != 2 ||
          !call.getResult(1).getType().isInteger(1))
        return emitError()
               << "helper calls an unresolved or incompatible helper";
      continue;
    }
    if (operation.getDialect() &&
        operation.getDialect()->getNamespace() == "arith" &&
        isMemoryEffectFree(&operation))
      continue;
    return emitError() << "unsupported operation in source helper body: "
                       << operation.getName();
  }
  auto returned = dyn_cast<func::ReturnOp>(helper.getBody().front().back());
  if (!returned || returned.getNumOperands() != 2 ||
      returned.getOperand(0).getType() != result ||
      !returned.getOperand(1).getType().isInteger(1))
    return emitError() << "helper must return one declared value and valid";
  if (helperKind.getValue() == "record_constructor" &&
      !isa<ac::StructType>(result))
    return emitError() << "record constructor result must be a nominal record";
  if (helperKind.getValue() == "record_constructor") {
    auto created = returned.getOperand(0).getDefiningOp<ac::StructCreateOp>();
    if (!created || created.getResult().getType() != result)
      return emitError()
             << "record constructor must return its constructed record";
  }
  return success();
}

Attribute normalizedAttribute(Attribute attribute, StringRef key = {}) {
  if (key == "location" || key == "loc") {
    auto span = dyn_cast<DictionaryAttr>(attribute);
    auto path = span ? span.getAs<StringAttr>("path") : StringAttr();
    if (!span || !path)
      return attribute;
    SmallVector<NamedAttribute> fields{
        NamedAttribute(StringAttr::get(attribute.getContext(), "path"), path)};
    return DictionaryAttr::get(attribute.getContext(), fields);
  }
  if (auto dictionary = dyn_cast<DictionaryAttr>(attribute)) {
    SmallVector<NamedAttribute> fields;
    for (NamedAttribute field : dictionary) {
      StringRef name = field.getName().getValue();
      Attribute value = normalizedAttribute(field.getValue(), name);
      if (name == "ac.declaration_role")
        value = StringAttr::get(attribute.getContext(), "definition");
      fields.push_back(
          NamedAttribute(field.getName(), value ? value : field.getValue()));
    }
    return DictionaryAttr::get(attribute.getContext(), fields);
  }
  if (auto array = dyn_cast<ArrayAttr>(attribute)) {
    SmallVector<Attribute> values;
    for (Attribute value : array)
      values.push_back(normalizedAttribute(value));
    return ArrayAttr::get(attribute.getContext(), values);
  }
  return attribute;
}

std::string moduleContractDigest(Operation *declaration) {
  NamedAttrList attrs(declaration->getAttrs());
  attrs.erase("ac.origin");
  std::string serialized;
  llvm::raw_string_ostream stream(serialized);
  normalizedAttribute(attrs.getDictionary(declaration->getContext())).print(stream);
  return artifactSha256(stream.str());
}

bool sameDeclaration(Operation *definition, Operation *snapshot) {
  if (definition->getName() != snapshot->getName())
    return false;
  auto leftFunction = dyn_cast<func::FuncOp>(definition);
  auto rightFunction = dyn_cast<func::FuncOp>(snapshot);
  // A consumer publishes an imported helper as a private external declaration.
  // It has no body and its private visibility is not part of the published
  // contract; everything else must equal the owning definition.
  bool externalHelper = leftFunction && rightFunction &&
                        !leftFunction.isExternal() && rightFunction.isExternal();
  // Op properties surface both through getPropertiesAsAttribute() and as
  // entries of getAttrs(), so the visibility exemption applies to both.
  auto withoutVisibility = [&](Attribute attributes) -> Attribute {
    auto dictionary = dyn_cast<DictionaryAttr>(attributes);
    if (!externalHelper || !dictionary)
      return attributes;
    SmallVector<NamedAttribute> fields;
    for (NamedAttribute field : dictionary)
      if (field.getName() != "sym_visibility")
        fields.push_back(field);
    return DictionaryAttr::get(dictionary.getContext(), fields);
  };
  if (normalizedAttribute(withoutVisibility(definition->getPropertiesAsAttribute())) !=
      normalizedAttribute(withoutVisibility(snapshot->getPropertiesAsAttribute())))
    return false;
  auto normalizedAttrs = [&](Operation *operation) {
    // The dictionary wrapper normalizes the top-level declaration role the
    // same way as every nested role.
    return normalizedAttribute(withoutVisibility(
        DictionaryAttr::get(operation->getContext(), operation->getAttrs())));
  };
  if (normalizedAttrs(definition) != normalizedAttrs(snapshot))
    return false;
  // An external helper snapshot deliberately has no body. Its signature and
  // source contract were validated by the owning unit; region equality applies
  // only to two concrete definitions.
  if (externalHelper)
    return true;
  if (definition->getNumRegions() != snapshot->getNumRegions())
    return false;
  for (auto [leftRegion, rightRegion] :
       llvm::zip(definition->getRegions(), snapshot->getRegions()))
    if (!OperationEquivalence::isRegionEquivalentTo(
            &leftRegion, &rightRegion, OperationEquivalence::IgnoreLocations))
      return false;
  return true;
}

} // namespace acir::compiler::detail
