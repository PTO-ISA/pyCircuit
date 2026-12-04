#include "pycircuit/Dialect/ACIR/SourceUnitValidation.h"
#include "pycircuit/Dialect/ACIR/SourceHelperAnalysis.h"
#include "ACIRSourceContracts.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/SymbolTable.h"
#include "mlir/IR/Verifier.h"
#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "pycircuit/Dialect/ACIR/HardwareAnalysis.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"

#include <string>
#include <tuple>

using namespace mlir;

namespace acir::ac {
namespace {
std::string moduleName(DictionaryAttr owner) {
  StringRef package = owner.getAs<StringAttr>("package").getValue();
  StringRef path = owner.getAs<StringAttr>("path").getValue();
  SmallVector<StringRef> parts;
  path.drop_back(3).split(parts, '/');
  if (!parts.empty() && parts.back() == "__init__")
    parts.pop_back();
  std::string result = package.str();
  for (StringRef part : parts) {
    if (!result.empty())
      result.push_back('.');
    result.append(part);
  }
  return result;
}

bool ownerLess(DictionaryAttr left, DictionaryAttr right) {
  return detail::compareClosedSourceStructure(left, right) < 0;
}

// A SAC interface publishes its module as `sac.module.import`. It is
// classified by registered name: this layer carries no SAC operation classes.
bool structuredModuleImport(Operation *operation) {
  return operation->getName().getStringRef() == "sac.module.import";
}

bool retainedDeclaration(Operation *operation) {
  return isa<TypeAliasOp, ConstantOp, StructOp, EnumOp, func::FuncOp>(operation) ||
         structuredModuleImport(operation);
}

FailureOr<SourceUnitStructure>
readStructuredInterface(mlir::ModuleOp unit, detail::EmitError emitError) {
  auto stage = unit->getAttrOfType<StringAttr>("sac.stage");
  auto kind = unit->getAttrOfType<StringAttr>("sac.unit_kind");
  auto imports = unit->getAttrOfType<ArrayAttr>("sac.imports");
  SourceUnitStructure result;
  result.owner = unit->getAttrOfType<DictionaryAttr>("ac.source_owner");
  result.exports = unit->getAttrOfType<ArrayAttr>("sac.exports");
  result.importBindings = unit->getAttrOfType<ArrayAttr>("sac.import_bindings");
  if (!stage || stage.getValue() != "source" || !kind ||
      kind.getValue() != "interface" || !imports || !result.exports ||
      !result.importBindings)
    return emitError() << "SAC interface envelope is incomplete";
  if (failed(detail::verifySourceOwner(result.owner, emitError)))
    return failure();

  // The registry indexes the complete closure with the publishing owner first.
  llvm::DenseSet<Attribute> seen{result.owner};
  SmallVector<DictionaryAttr> dependencies;
  for (Attribute raw : imports) {
    auto dependency = dyn_cast<DictionaryAttr>(raw);
    if (!dependency || failed(detail::verifySourceOwner(dependency, emitError)))
      return emitError() << "sac.imports must contain source owners";
    if (seen.insert(dependency).second)
      dependencies.push_back(dependency);
  }
  llvm::sort(dependencies, ownerLess);
  SmallVector<Attribute> closure{result.owner};
  llvm::append_range(closure, dependencies);
  result.interfaces = ArrayAttr::get(unit.getContext(), closure);
  return result;
}

LogicalResult verifyDeclaration(Operation *operation, DictionaryAttr owner,
                                ArrayAttr interfaces,
                                detail::EmitError emitError) {
  auto declarationOwner = detail::declarationSourceOwner(operation);
  auto origin = operation->getAttrOfType<DictionaryAttr>("ac.origin");
  auto role = operation->getAttrOfType<StringAttr>("ac.declaration_role");
  auto name =
      operation->getAttrOfType<StringAttr>(SymbolTable::getSymbolAttrName());
  bool checkOrigin = !detail::hasCompactStructuredSource(operation) ||
                     operation->hasAttr("ac.origin");
  if (!isa<SymbolOpInterface>(operation) || !name || name.getValue().empty() ||
      failed(detail::verifySourceOwner(declarationOwner, emitError)) ||
      (checkOrigin &&
       (failed(detail::verifyOccurrence(origin, emitError)) ||
        failed(detail::verifyOriginDefinition(
            origin,
            FlatSymbolRefAttr::get(operation->getContext(), name.getValue()),
            "source declaration", emitError)))) ||
      !role)
    return emitError() << "source declaration envelope is malformed";
  if (role.getValue() == "definition") {
    if (declarationOwner != owner)
      return emitError() << "source definition has a foreign SourceOwner";
    if (!retainedDeclaration(operation))
      return emitError() << "unsupported source definition category";
    // A value helper definition must carry the body its purity is verified
    // against. Only an import snapshot may be an external declaration.
    auto helperKind = operation->getAttrOfType<StringAttr>("ac.helper_kind");
    if (auto function = dyn_cast<func::FuncOp>(operation);
        function && function.isExternal() && helperKind &&
        helperKind.getValue() == "value")
      return emitError() << "external value helper must be an import snapshot";
  } else if (role.getValue() == "import_snapshot") {
    if (!retainedDeclaration(operation))
      return emitError() << "unsupported retained import snapshot category";
    if (declarationOwner == owner)
      return emitError() << "source import snapshot has its owning SourceOwner";
    if (!llvm::is_contained(interfaces, declarationOwner))
      return emitError()
             << "source snapshot owner is absent from ac.interfaces";
  } else {
    return emitError() << "source declaration role is invalid";
  }
  if (!detail::hasQualifiedDeclarationIdentityForOwner(operation,
                                                       declarationOwner))
    return emitError()
           << "source declaration symbol does not match its SourceOwner";
  return success();
}

FailureOr<SourceUnitStructure> verifyInterface(mlir::ModuleOp unit,
                                               detail::EmitError emitError) {
  if (!unit)
    return emitError() << "SAC interface is required";
  auto interface = readStructuredInterface(unit, emitError);
  if (failed(interface))
    return failure();
  SourceUnitStructure result = std::move(*interface);
  auto forged = unit.walk([&](Operation *operation) {
    if (isa<ModuleImportOp>(operation)) {
      operation->emitOpError(
          "legacy ac.module.import is forbidden in a SAC interface; "
          "recompile the owning source");
      return WalkResult::interrupt();
    }
    if (auto name = SymbolTable::getSymbolName(operation);
        name && name.getValue() == "pycircuit.__link_entry__") {
      operation->emitOpError("reserved compiler entry boundary symbol is forbidden in source units");
      return WalkResult::interrupt();
    }
    for (StringRef name :
         {"ac.transactional", "ac.reference_parameters", "ac.reference_bindings",
          "ac.reference", "receiver_kind", "ancestor_depth", "ac.callable_after",
          "ac.after", "ac.internal_ports", "ac.input_validity", "ac.output_validity",
          "ac.routed_output_validity", "ac.sampled_admission",
          "ac.execution_policy", "ac.transaction_wiring", "ac.queue_wiring",
          "ac.routed_contract", "ac.registration_path", "ac.lexical_registration",
          "ac.registration_owner", "ac.transaction_returns", "ac.entry_boundary"}) {
      if (!operation->hasAttr(name))
        continue;
      operation->emitOpError()
          << name << " is forbidden in SAC interfaces";
      return WalkResult::interrupt();
    }
    return WalkResult::advance();
  });
  if (forged.wasInterrupted())
    return failure();
  if (failed(mlir::verify(unit)))
    return failure();
  // Check definite value facts in the interface's shared type and helper
  // declarations. Width obligations needing actuals remain with HWIR.
  HardwareAnalysis analysis(unit);
  HardwareBindings bindings;
  auto semanticWalk = unit.walk([&](Operation *operation) {
    bool enumFamily = isa<EnumCreateOp, EnumToBitsOp, EnumFromBitsOp>(operation);
    bool collectionFamily = isa<CollectionOp, TableCreateOp, TableSplatOp,
        TableMapOp, TableViewOp, TableIndexOp, TableReadOp, TableGetOp,
        TableMatchOp, TableChooseOp, TableFoldOp, ValueMergeOp>(operation);
    bool structFamily =
        isa<StructOp, StructCreateOp, StructGetOp>(operation);
    bool bitsWidthFamily = isa<BitsUnaryOp, BitsBinaryOp, BitsCompareOp,
                               BitsSelectOp>(operation);
    LogicalResult result = success();
    if (enumFamily)
      result = analysis.verifyEnumValueOperation(operation, bindings);
    else if (collectionFamily)
      result = analysis.verifyCollectionOperation(operation, bindings);
    else if (structFamily)
      result = analysis.verifyStructOperation(operation, bindings);
    else if (bitsWidthFamily)
      result = analysis.verifyBitsSymbolicWidths(operation);
    if (failed(result))
      return WalkResult::interrupt();
    return WalkResult::advance();
  });
  if (semanticWalk.wasInterrupted())
    return failure();
  llvm::StringMap<DictionaryAttr> shortExports;
  SmallVector<Attribute> exports(result.exports.begin(), result.exports.end());
  bool expanded = false;
  Builder builder(unit.getContext());
  for (Attribute &raw : exports) {
    auto entry = dyn_cast<DictionaryAttr>(raw);
    if (!entry || !entry.get("import_binding"))
      continue;
    auto name = entry.getAs<StringAttr>("name");
    auto ordinal = entry.getAs<IntegerAttr>("import_binding");
    bool module = bool(entry.getAs<UnitAttr>("module"));
    if (!name || !ordinal || !ordinal.getType().isInteger(64) ||
        ordinal.getInt() < 0 ||
        static_cast<uint64_t>(ordinal.getInt()) >= result.importBindings.size() ||
        entry.size() != (module ? 3 : 2))
      return emitError() << "external SAC export requires an explicit nominal "
                            "import, constant import, pure helper import or Module import binding";
    auto binding = dyn_cast<DictionaryAttr>(result.importBindings[ordinal.getInt()]);
    auto target = binding ? binding.getAs<FlatSymbolRefAttr>("target")
                          : FlatSymbolRefAttr();
    auto site = binding ? binding.getAs<DictionaryAttr>("site") : DictionaryAttr();
    if (!target || !site)
      return emitError() << "external SAC export requires an explicit nominal "
                            "import, constant import, pure helper import or Module import with a target and source site";
    raw = builder.getDictionaryAttr({builder.getNamedAttr("name", name),
                                     builder.getNamedAttr("target", target),
                                     builder.getNamedAttr("site", site)});
    if (module)
      shortExports.try_emplace(name.getValue(), binding);
    expanded = true;
  }
  if (expanded)
    result.exports = builder.getArrayAttr(exports);
  if (failed(detail::verifyNamespaceRecordShapes(
          unit, result.interfaces, result.exports, result.importBindings,
          emitError)))
    return failure();
  for (Operation &operation : unit.getBody()->getOperations()) {
    if (failed(verifyDeclaration(&operation, result.owner, result.interfaces,
                                 emitError)))
      return failure();
    auto name =
        operation.getAttrOfType<StringAttr>(SymbolTable::getSymbolAttrName());
    if (!result.declarations.try_emplace(name.getValue(), &operation).second)
      return emitError() << "duplicate source declaration symbol @"
                         << name.getValue();
  }
  SmallVector<func::FuncOp> valueHelpers;
  for (Operation &operation : unit.getBody()->getOperations())
    if (auto helper = dyn_cast<func::FuncOp>(operation)) {
      auto helperKind = helper->getAttrOfType<StringAttr>("ac.helper_kind");
      if (helperKind && helperKind.getValue() == "value")
        valueHelpers.push_back(helper);
    }
  if (failed(verifySourceValueHelperClosure(
          valueHelpers, [&](FlatSymbolRefAttr symbol) {
            return dyn_cast_or_null<func::FuncOp>(
                result.declarations.lookup(symbol.getValue()));
          })))
    return failure();
  // A Module re-export has no local signature snapshot. Other short exports
  // must still retain their own verified local declaration copy.
  llvm::DenseSet<Attribute> deferredBindings;
  for (const auto &entry : shortExports) {
    auto binding = entry.getValue();
    auto target = binding.getAs<FlatSymbolRefAttr>("target");
    if (result.declarations.contains(target.getValue()))
      return emitError() << "SAC Module re-export cannot retain a local snapshot: "
                         << target;
    result.moduleReexports.try_emplace(entry.getKey(), binding);
    deferredBindings.insert(binding);
  }
  ArrayAttr retainedExports = result.exports;
  ArrayAttr retainedBindings = result.importBindings;
  if (!deferredBindings.empty()) {
    SmallVector<Attribute> localExports;
    for (Attribute raw : result.exports) {
      auto name = cast<DictionaryAttr>(raw).getAs<StringAttr>("name").getValue();
      if (!result.moduleReexports.contains(name))
        localExports.push_back(raw);
    }
    SmallVector<Attribute> localBindings;
    for (Attribute raw : result.importBindings)
      if (!deferredBindings.contains(raw))
        localBindings.push_back(raw);
    retainedExports = ArrayAttr::get(unit.getContext(), localExports);
    retainedBindings = ArrayAttr::get(unit.getContext(), localBindings);
  }
  if (failed(detail::verifyRetainedNamespaceTargets(
          result.owner, retainedExports, retainedBindings, result.declarations,
          emitError)))
    return failure();
  llvm::DenseSet<std::pair<Attribute, Attribute>> importedSites;
  for (Attribute raw : result.importBindings) {
    auto binding = cast<DictionaryAttr>(raw);
    importedSites.insert({binding.get("target"), binding.get("site")});
  }
  for (Attribute raw : retainedExports) {
    auto binding = cast<DictionaryAttr>(raw);
    auto target = binding.getAs<FlatSymbolRefAttr>("target");
    Operation *declaration = result.declarations.lookup(target.getValue());
    if (detail::declarationSourceOwner(declaration) != result.owner &&
        (!isa<StructOp, EnumOp, ConstantOp, func::FuncOp>(declaration) ||
         !importedSites.contains({target, binding.get("site")})))
      return emitError() << "external SAC export requires an explicit nominal "
                            "import, constant import or pure helper import at the same source site: "
                         << target;
  }
  return result;
}
} // namespace

namespace detail {
bool hasQualifiedDeclarationIdentityForOwner(Operation *operation,
                                             DictionaryAttr owner) {
  auto name =
      operation->getAttrOfType<StringAttr>(SymbolTable::getSymbolAttrName());
  if (!owner || !name || name.getValue().empty())
    return false;
  std::string module = moduleName(owner);
  StringRef symbol = name.getValue();
  if (!module.empty() && !symbol.starts_with((Twine(module) + ".").str()))
    return false;
  StringRef local =
      module.empty() ? symbol : symbol.drop_front(module.size() + 1);
  if (isa<TypeAliasOp, ConstantOp, StructOp, EnumOp, ModuleOp, ModuleImportOp>(
          operation) ||
      structuredModuleImport(operation))
    return !local.empty() && !local.contains('.');
  if (auto helper = dyn_cast<func::FuncOp>(operation)) {
    auto lexical = helper->getAttrOfType<FlatSymbolRefAttr>("ac.lexical_owner");
    if (lexical) {
      StringRef parent, leaf;
      std::tie(parent, leaf) = symbol.rsplit('.');
      if (!module.empty() &&
          !parent.starts_with((Twine(module) + ".").str()))
        return false;
      StringRef localParent =
          module.empty() ? parent : parent.drop_front(module.size() + 1);
      return parent == lexical.getValue() && !leaf.empty() &&
             !leaf.contains('.') && !localParent.empty() &&
             !localParent.contains('.');
    }
    if (!local.contains('.'))
      return !local.empty();
    StringRef parent, leaf;
    std::tie(parent, leaf) = local.rsplit('.');
    auto kind = helper->getAttrOfType<StringAttr>("ac.helper_kind");
    return kind && kind.getValue() == "record_constructor" &&
           !parent.empty() && !parent.contains('.') && leaf == "__init__";
  }
  return false;
}

} // namespace detail

FailureOr<SourceUnitStructure>
verifyStructuredSourceInterfaceStructure(mlir::ModuleOp unit,
                                         detail::EmitError emitError) {
  return verifyInterface(unit, emitError);
}
} // namespace acir::ac
