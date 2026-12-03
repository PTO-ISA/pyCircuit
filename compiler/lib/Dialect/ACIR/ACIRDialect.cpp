#include "pycircuit/Dialect/ACIR/TransactionalContracts.h"
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "mlir/IR/BuiltinOps.h"
#include "EntryBoundary.h"
#include "SourceProvenance.h"
#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "pycircuit/Dialect/ACIR/RegisterContracts.h"

#include "pycircuit/Dialect/ACIR/ACIRDialect.cpp.inc"

using namespace mlir;

namespace acir::ac {
namespace {
InFlightDiagnostic rejectRetiredRoutedPackage(Operation *operation) {
  return operation->emitOpError()
         << "retired Routed GFIR cannot be loaded; recompile the source "
            "to SAC and link to Structured GFIR or final HWIR";
}
} // namespace

LogicalResult ACIRDialect::verifyOperationAttribute(Operation *operation,
                                                    NamedAttribute attribute) {
  StringRef name = attribute.getName().getValue();
  if (name == "ac.register_contract")
    return success(succeeded(getRegisterContract(operation)));
  if (name == "ac.control_site") {
    auto package = operation->getParentOfType<mlir::ModuleOp>();
    auto site = package ? detail::lookupAuthoredSite(
                              package->getAttrOfType<ArrayAttr>(detail::sourceSitesAttr),
                              dyn_cast<DenseI32ArrayAttr>(attribute.getValue()), "ac.control")
                        : detail::AuthoredSiteReference();
    if ((!isa<BitsCompareOp, BitsUnaryOp, BitsBinaryOp, BitsSelectOp>(operation) &&
         operation->getName().getStringRef() != "gfir.guard") ||
        !site.location || !site.anchor)
      return operation->emitOpError("ac.control_site requires an authored Rule control");
  }
  if (name == "ac.transactional") {
    auto package = dyn_cast<mlir::ModuleOp>(operation);
    if (!package) return operation->emitOpError("ac.transactional belongs only to a package");
    return verifyTransactionalPackage(package);
  }
  if (name == "ac.stage") {
    auto stage = dyn_cast<StringAttr>(attribute.getValue());
    if (stage && stage.getValue() == "routed")
      return rejectRetiredRoutedPackage(operation);
    if (stage && (stage.getValue() == "unlinked" || stage.getValue() == "linked") &&
        !operation->hasAttr("ac.transactional"))
      return operation->emitOpError("unlinked/linked stage requires transactional version 2");
  }
  if (name == "ac.entry_boundary")
    return detail::verifyEntryBoundaryAttribute(operation, attribute.getValue());
  if (name == "ac.anchor_provenance") {
    auto package = dyn_cast<mlir::ModuleOp>(operation);
    auto stage = package ? package->getAttrOfType<StringAttr>("ac.stage")
                         : StringAttr();
    auto record = dyn_cast<DictionaryAttr>(attribute.getValue());
    auto isDigest = [](Attribute value) {
      auto text = dyn_cast_or_null<StringAttr>(value);
      if (!text || text.getValue().size() != 64)
        return false;
      for (char byte : text.getValue())
        if (!((byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f')))
          return false;
      return true;
    };
    if (!package || package->hasAttr("ac.unit_kind") || !stage ||
        stage.getValue() != "final" || !record || record.size() != 2 ||
        !isDigest(record.get("content_identity")) ||
        !isDigest(record.get("configuration_identity")))
      return operation->emitOpError()
             << "ac.anchor_provenance requires exactly content_identity and "
                "configuration_identity lowercase SHA256 strings on the final "
                "package";
    // Like the routed marker, root placement is checked after parser wrappers
    // have been removed. These identities are provenance, never proof authority.
    return success();
  }
  if (name == "ac.routed_contract") {
    auto package = dyn_cast<mlir::ModuleOp>(operation);
    auto stage = package ? package->getAttrOfType<StringAttr>("ac.stage")
                         : StringAttr();
    auto version = dyn_cast<IntegerAttr>(attribute.getValue());
    if (stage && stage.getValue() == "routed")
      return rejectRetiredRoutedPackage(operation);
    // Assembly parsing verifies while the parsed package still has a temporary
    // container. Root placement belongs to the independent package verifier's
    // closed walk, which rejects markers on every retained non-root operation.
    if (!package ||
        package->hasAttr("ac.unit_kind") || !stage ||
        stage.getValue() != "final" ||
        !version || !version.getType().isSignlessInteger(64) ||
        (version.getValue() != 4 && version.getValue() != 5 && version.getValue() != 7))
      return operation->emitOpError()
             << "ac.routed_contract requires version 4, 5 or 7 : i64 on the top-level "
                "final HWIR package; regenerate unsupported artifacts";
    // Pair presence is a structural schema rule, including during ordinary
    // native verification. Do not bind entries or recurse into package
    // verification from this callback; bounded semantic admission remains at
    // the independent package owner.
    unsigned selections = 0, boundaries = 0;
    for (Region &region : package->getRegions())
      for (Block &block : region)
        for (Operation &child : block)
          if (isa<SystemOp>(child)) {
            ++selections;
            boundaries += child.hasAttr("ac.entry_boundary");
          }
    if ((version.getInt() == 5 && (selections != 1 || boundaries != 1)) ||
        (version.getInt() == 4 && boundaries) ||
        (version.getInt() == 7 && boundaries && (selections != 1 || boundaries != 1)))
      return operation->emitOpError()
             << "ac.routed_contract 5 requires ac.entry_boundary on the sole "
                "System; contract 4 forbids ac.entry_boundary";
    return success();
  }
  if (name == "ac.external_contract") {
    auto imported = dyn_cast<ModuleImportOp>(operation);
    if (!imported || imported->hasAttr("primitive_kind") ||
        imported.getSymName().starts_with("pycircuit.__builtins__."))
      return operation->emitOpError()
             << "ac.external_contract belongs only to an ordinary module import";
    return success();
  }
  if (name == "ac.source_memory") {
    if (!isa<InstanceOp>(operation) ||
        !isa_and_nonnull<ModuleOp>(operation->getParentOp()) ||
        !isa<UnitAttr>(attribute.getValue()))
      return operation->emitOpError()
             << "ac.source_memory is a source Memory allocation unit marker";
    return success();
  }
  if (name == "ac.system_samples") {
    auto role = operation->getAttrOfType<StringAttr>("ac.root_kind");
    if (!isa<ModuleOp, ModuleImportOp>(operation) || !role ||
        role.getValue() != "system" ||
        !isa_and_nonnull<mlir::ModuleOp>(operation->getParentOp()))
      return operation->emitOpError()
             << "ac.system_samples belongs only to a System declaration";
    return success();
  }
  if (name == "ac.execution_policy") {
    auto package = dyn_cast_or_null<mlir::ModuleOp>(operation->getParentOp());
    auto stage =
        package ? package->getAttrOfType<StringAttr>("ac.stage") : StringAttr();
    if (!isa<SystemOp>(operation) || !package ||
        (stage && stage.getValue() != "final") ||
        package->hasAttr("ac.unit_kind"))
      return operation->emitOpError()
             << "ac.execution_policy is permitted only on the root ac.system "
                "in an executable package";
    return success();
  }
  if (name == "ac.managed_sampling") {
    auto package = dyn_cast_or_null<mlir::ModuleOp>(operation->getParentOp());
    auto stage =
        package ? package->getAttrOfType<StringAttr>("ac.stage") : StringAttr();
    if (!isa<SystemOp>(operation) || !isa<UnitAttr>(attribute.getValue()) ||
        !stage || stage.getValue() != "final" || package->hasAttr("ac.unit_kind"))
      return operation->emitOpError()
             << "ac.managed_sampling is a final HWIR root marker";
    return success();
  }
  if (name == "ac.registration_entry") {
    auto package = operation->getParentOfType<mlir::ModuleOp>();
    auto stage = package ? package->getAttrOfType<StringAttr>("ac.stage")
                         : StringAttr();
    if (!isa<SourceTransactionOp>(operation) ||
        !isa<UnitAttr>(attribute.getValue()) ||
        (stage && stage.getValue() == "final"))
      return operation->emitOpError()
             << "ac.registration_entry is a source transaction unit marker";
    return success();
  }
  bool arrayLayout = name == "ac.input_validity" ||
                     name == "ac.output_validity" ||
                     name == "ac.routed_output_validity";
  if (name != "ac.sampled_admission" && name != "ac.transaction_wiring" &&
      name != "ac.queue_wiring" && name != "ac.internal_ports" && !arrayLayout)
    return success();
  auto package = operation->getParentOfType<mlir::ModuleOp>();
  auto stage =
      package ? package->getAttrOfType<StringAttr>("ac.stage") : StringAttr();
  bool placement = name == "ac.sampled_admission" ? isa<RuleOp>(operation)
                                                  : isa<ModuleOp>(operation);
  if (!placement || !stage ||
      stage.getValue() != "final" || package->hasAttr("ac.unit_kind"))
    return operation->emitOpError()
           << name << " is permitted only on its owning "
           << (name == "ac.sampled_admission" ? "rule" : "module")
           << " in a final HWIR package";
  if (arrayLayout ? !isa<ArrayAttr>(attribute.getValue())
                  : !isa<DictionaryAttr>(attribute.getValue()))
    return operation->emitOpError()
           << name << (arrayLayout ? " must be an array" : " must be a dictionary");
  return success();
}

} // namespace acir::ac
