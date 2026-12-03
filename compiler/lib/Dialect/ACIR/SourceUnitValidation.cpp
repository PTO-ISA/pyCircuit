#include "pycircuit/Dialect/ACIR/SourceUnitValidation.h"
#include "pycircuit/Analysis/LogicalStateValidation.h"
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

FailureOr<DictionaryAttr> verifyEnvelope(mlir::ModuleOp unit,
                                         StringRef expectedKind,
                                         detail::EmitError emitError) {
  if (!unit)
    return emitError() << "source unit is required";
  if (unit->hasAttr("ac.transactional"))
    return emitError()
           << "transactional resource packages cannot enter legacy source units";
  auto owner = unit->getAttrOfType<DictionaryAttr>("ac.source_owner");
  auto kind = unit->getAttrOfType<StringAttr>("ac.unit_kind");
  auto stage = unit->getAttrOfType<StringAttr>("ac.stage");
  auto interfaces = unit->getAttrOfType<ArrayAttr>("ac.interfaces");
  if (failed(detail::verifySourceOwner(owner, emitError)) || !kind ||
      kind.getValue() != expectedKind || !stage ||
      stage.getValue() != "source" || !interfaces || interfaces.empty())
    return emitError() << "source " << expectedKind
                       << " unit envelope is incomplete";
  if (!unit->getAttrOfType<ArrayAttr>("ac.exports"))
    return emitError() << "source unit requires ArrayAttr ac.exports";
  if (!unit->getAttrOfType<ArrayAttr>("ac.import_bindings"))
    return emitError() << "source unit requires ArrayAttr ac.import_bindings";
  llvm::DenseSet<Attribute> unique;
  DictionaryAttr previous;
  for (auto [index, raw] : llvm::enumerate(interfaces)) {
    auto dependency = dyn_cast<DictionaryAttr>(raw);
    if (!dependency || failed(detail::verifySourceOwner(dependency, emitError)))
      return emitError() << "ac.interfaces[" << index
                         << "] is not a valid SourceOwner";
    if (!unique.insert(dependency).second)
      return emitError() << "ac.interfaces contains a duplicate SourceOwner";
    if (index == 0) {
      if (dependency != owner)
        return emitError()
               << "ac.interfaces must begin with the source unit owner";
      continue;
    }
    if (dependency == owner || (previous && !ownerLess(previous, dependency)))
      return emitError()
             << "ac.interfaces dependencies must be structurally ordered";
    previous = dependency;
  }
  return owner;
}

bool retainedDeclaration(Operation *operation) {
  return isa<TypeAliasOp, ConstantOp, StructOp, EnumOp, ModuleImportOp,
             func::FuncOp>(operation) ||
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
                                ArrayAttr interfaces, bool body,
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
    if (body ? !isa<ModuleOp, StructOp, EnumOp, ConstantOp, func::FuncOp>(operation)
             : !retainedDeclaration(operation))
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
    auto imported = dyn_cast<ModuleImportOp>(operation);
    bool builtinSnapshot = imported && imported.getPrimitiveKindAttr();
    if (!builtinSnapshot && !llvm::is_contained(interfaces, declarationOwner))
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

FailureOr<SourceUnitStructure> verifyStructure(mlir::ModuleOp unit, bool body,
                                               detail::EmitError emitError,
                                               bool structured = false) {
  if (!unit)
    return emitError() << "source unit is required";
  auto forged = unit.walk([&](Operation *operation) {
    if (auto name = SymbolTable::getSymbolName(operation);
        name && name.getValue() == "pycircuit.__link_entry__") {
      operation->emitOpError("reserved compiler entry boundary symbol is forbidden in source units");
      return WalkResult::interrupt();
    }
    for (auto [name, allowed] : {
        std::pair<StringRef, bool>{"ac.reference_parameters", isa<ModuleOp, ModuleImportOp>(operation)},
        {"ac.reference_bindings", isa<InstanceOp>(operation)},
        {"ac.reference", isa<SourceMethodCallOp>(operation)},
        {"receiver_kind", isa<SourceMethodCallOp>(operation)},
        {"ancestor_depth", isa<SourceMethodCallOp>(operation)},
        {"ac.callable_after", false},
        {"ac.after", false}}) {
      if (operation->hasAttr(name) && !allowed) {
        operation->emitOpError() << name << " is invalid on this source operation";
        return WalkResult::interrupt();
      }
    }
    for (StringRef name :
         {"ac.transactional", "ac.internal_ports", "ac.input_validity", "ac.output_validity",
          "ac.routed_output_validity", "ac.sampled_admission",
          "ac.execution_policy", "ac.transaction_wiring", "ac.queue_wiring",
          "ac.routed_contract", "ac.registration_path", "ac.lexical_registration",
          "ac.registration_owner", "ac.transaction_returns", "ac.entry_boundary"}) {
      if (!operation->hasAttr(name))
        continue;
      operation->emitOpError()
          << name << " is forbidden in source bodies and interfaces";
      return WalkResult::interrupt();
    }
    return WalkResult::advance();
  });
  if (forged.wasInterrupted())
    return failure();
  if (failed(mlir::verify(unit)))
    return failure();
  // Source-tier semantic entry (B2 step-2 design r9 §4): after native
  // structure verification, re-run the enum/collection value checks in
  // their symbolic-tolerant mode (requireResolved=false — exactly what the
  // native verifiers passed). Definite facts are checked here; obligations
  // that need actual integer bindings are DEFERRED to the binding tiers
  // (routing preparation / routed package verification). This keeps every
  // rejection for source packages while the native verifiers' reroute (§5)
  // moves their analysis-dependent calls out of the operations archive.
  // Skip bodies with any retained transaction surface (state, Methods,
  // transactions or rule bodies): their semantic checks run during the
  // routing preparation instead; the walk here covers only plain modules.
  // The semantic walk is per operation (r8 review fix): a unit retaining a
  // transaction surface no longer skips the checks of its other operations.
  // Definite facts are checked everywhere — including inside method and
  // rule regions — while the surface's own resolution-dependent obligations
  // stay deferred to the routing preparation, and state declarations run
  // their source binding checks (clock/reset widths, payload constraint,
  // initializer closure) exactly as the pre-split native verifier did.
  HardwareAnalysis analysis(unit);
  HardwareBindings bindings;
  auto semanticWalk = unit.walk([&](Operation *operation) {
    // Transaction-surface operations keep their DEFINITE facts at the
    // source stage (r8 review follow-up): the tolerant dual-mode entry
    // checks placement-lexical agreements such as the read result against
    // the selected state payload without requiring actual bindings; the
    // resolution-dependent obligations stay deferred to the routing
    // preparation (requireResolved=false).
    bool surfaceControl =
        isa<SourceStateReadOp, SourceStateWriteOp, SourceFormalWriteOp,
            SourceMethodOp, SourceMethodCallOp, SourceBranchOp,
            SourceTransactionOp>(operation);
    // The family entries expect the enclosing module's scope: pre-split
    // each native wrapper bound the parent module as the owner (r8 review
    // fix follow-up — an empty owner scope rejects legal symbolic reads).
    HardwareBindings local = bindings;
    local.owner = operation->getParentOfType<ModuleOp>();
    bool enumFamily = isa<EnumCreateOp, EnumToBitsOp, EnumFromBitsOp>(operation);
    bool collectionFamily = isa<CollectionOp, TableCreateOp, TableSplatOp,
        TableMapOp, TableViewOp, TableIndexOp, TableReadOp, TableGetOp,
        TableMatchOp, TableChooseOp, TableFoldOp, ValueMergeOp>(operation);
    bool structFamily =
        isa<StructOp, StructCreateOp, StructGetOp>(operation);
    bool bitsWidthFamily = isa<BitsUnaryOp, BitsBinaryOp, BitsCompareOp,
                               BitsSelectOp>(operation);
    LogicalResult result = success();
    if (surfaceControl)
      result = analysis.verifyTransactionSurfaceOperation(operation, local);
    else if (enumFamily)
      result = analysis.verifyEnumValueOperation(operation, local);
    else if (collectionFamily)
      result = analysis.verifyCollectionOperation(operation, local);
    else if (structFamily)
      result = analysis.verifyStructOperation(operation, local);
    else if (bitsWidthFamily)
      result = analysis.verifyBitsSymbolicWidths(operation);
    else if (auto state = dyn_cast<SourceStateOp>(operation))
      result = verifyLogicalStateSourceBinding(state);
    else if (isa<ModuleOp, ModuleImportOp, InstanceOp, SourceExpectOp>(
                 operation))
      result = analysis.verifyModuleDeclaration(operation, bindings);
    else if (auto pred = dyn_cast<SourcePredicateOp>(operation)) {
      auto width = analysis.getPackedWidth(pred.getInput().getType(),
                                           local, pred);
      if (failed(width) || *width != 1)
        result = pred.emitOpError()
                 << "source SCF predicate requires width-one Bits";
    }
    if (failed(result))
      return WalkResult::interrupt();
    return WalkResult::advance();
  });
  if (semanticWalk.wasInterrupted())
    return failure();
  auto kind = unit->getAttrOfType<StringAttr>("ac.unit_kind");
  if (body && (!kind || (kind.getValue() != "implementation" &&
                         kind.getValue() != "declarations")))
    return emitError()
           << "source body unit_kind must be implementation or declarations";
  bool implementation = body && kind.getValue() == "implementation";
  SourceUnitStructure result;
  llvm::StringMap<DictionaryAttr> shortExports;
  if (structured) {
    auto interface = readStructuredInterface(unit, emitError);
    if (failed(interface))
      return failure();
    result = std::move(*interface);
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
                              "import, constant import or Module import binding";
      auto binding = dyn_cast<DictionaryAttr>(result.importBindings[ordinal.getInt()]);
      auto target = binding ? binding.getAs<FlatSymbolRefAttr>("target")
                            : FlatSymbolRefAttr();
      auto site = binding ? binding.getAs<DictionaryAttr>("site") : DictionaryAttr();
      if (!target || !site)
        return emitError() << "external SAC export requires an explicit nominal "
                              "import, constant import or Module import with a target and source site";
      raw = builder.getDictionaryAttr({builder.getNamedAttr("name", name),
                                       builder.getNamedAttr("target", target),
                                       builder.getNamedAttr("site", site)});
      if (module)
        shortExports.try_emplace(name.getValue(), binding);
      expanded = true;
    }
    if (expanded)
      result.exports = builder.getArrayAttr(exports);
  } else {
    auto owner =
        verifyEnvelope(unit, body ? kind.getValue() : "interface", emitError);
    if (failed(owner))
      return failure();
    result.owner = *owner;
    result.interfaces = unit->getAttrOfType<ArrayAttr>("ac.interfaces");
    result.exports = unit->getAttrOfType<ArrayAttr>("ac.exports");
    result.importBindings =
        unit->getAttrOfType<ArrayAttr>("ac.import_bindings");
  }
  if (failed(detail::verifyNamespaceRecordShapes(
          unit, result.interfaces, result.exports, result.importBindings,
          emitError)))
    return failure();
  unsigned modules = 0;
  for (Operation &operation : unit.getBody()->getOperations()) {
    if (failed(verifyDeclaration(&operation, result.owner, result.interfaces,
                                 body, emitError)))
      return failure();
    if (isa<ModuleOp>(operation))
      ++modules;
    auto name =
        operation.getAttrOfType<StringAttr>(SymbolTable::getSymbolAttrName());
    if (!result.declarations.try_emplace(name.getValue(), &operation).second)
      return emitError() << "duplicate source declaration symbol @"
                         << name.getValue();
  }
  if (implementation && modules == 0)
    return emitError() << "implementation body must own at least one module";
  if (body && !implementation && modules != 0)
    return emitError() << "declarations body cannot own ac.module";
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
  if (structured) {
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
          (!isa<StructOp, EnumOp, ConstantOp>(declaration) ||
           !importedSites.contains({target, binding.get("site")})))
        return emitError() << "external SAC export requires an explicit nominal "
                              "import or constant import at the same source site: "
                           << target;
    }
  }
  return std::move(result);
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
verifySourceBodyStructure(mlir::ModuleOp unit, detail::EmitError emitError) {
  return verifyStructure(unit, true, emitError);
}
FailureOr<SourceUnitStructure>
verifySourceInterfaceStructure(mlir::ModuleOp unit,
                               detail::EmitError emitError) {
  return verifyStructure(unit, false, emitError);
}

FailureOr<SourceUnitStructure>
verifyStructuredSourceInterfaceStructure(mlir::ModuleOp unit,
                                         detail::EmitError emitError) {
  return verifyStructure(unit, false, emitError, /*structured=*/true);
}
} // namespace acir::ac
