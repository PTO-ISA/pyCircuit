#include "PackageVerification.h"
#include "ACIRSourceContracts.h"
#include "EntryBoundary.h"
#include "pycircuit/Dialect/ACIR/HardwareDomains.h"
#include "pycircuit/Dialect/ACIR/HardwareCDC.h"
#include "HardwareSourceChecks.h"
#include "HardwareValueAvailability.h"
#include "pycircuit/Dialect/ACIR/SourceOnlyOp.h"
#include "pycircuit/Dialect/ACIR/SourceUnitValidation.h"
#include "pycircuit/Interfaces/LogicalStateInterfaces.h"
#include "llvm/ADT/StringSwitch.h"

using namespace mlir;
namespace acir::ac {
const detail::PackageStagePolicy &detail::PackageStagePolicy::hardware() {
  static const PackageStagePolicy policy = {
      .requireExternalContract = false,
      .requireImplementedImports = true,
      .rejectUnloweredTransactions = true,
      .combinationalExternalAdmission = false,
  };
  return policy;
}
LogicalResult detail::verifyHardwarePackageStage(
    const HardwareAnalysis &analysis) {
  auto package = analysis.getPackage();
  if (package->hasAttr("ac.transactional"))
    return package.emitOpError()
           << "transactional resource packages cannot enter legacy routed or final hardware analysis";
  auto rawStage = package->getAttr("ac.stage");
  auto stage = dyn_cast_or_null<StringAttr>(rawStage);
  auto marker = dyn_cast_or_null<IntegerAttr>(package->getAttr("ac.routed_contract"));
  bool boundary = llvm::any_of(package.getOps<SystemOp>(), [](SystemOp system) {
    return system->hasAttr("ac.entry_boundary");
  });
  if (package->hasAttr("ac.unit_kind") || package->hasAttr("ac.source.unit_kind") ||
      package->hasAttr("ac.source.stage") ||
      (rawStage && (!stage || stage.getValue() != "final"))) {
    return package.emitOpError()
           << "executable hardware verification requires final HWIR";
  }
  // Final packages with an entry boundary or a retained routed-contract
  // marker must pass marker validation on load.
  if ((boundary || package->hasAttr("ac.routed_contract")) &&
      (!marker || !marker.getType().isSignlessInteger(64) ||
       (marker.getInt() != 7 && marker.getValue() != (boundary ? 5 : 4))))
    return package.emitOpError()
           << "unsupported or missing ac.routed_contract; regenerate the routed artifact";
  bool domainProfile = marker && marker.getInt() == 7;
  auto closed = package.walk([&](Operation *operation) {
    if (operation->hasTrait<SourceOnlyOpTrait>()) {
      operation->emitOpError("ACIR source operation cannot appear in final HWIR");
      return WalkResult::interrupt();
    }
    StringRef name = operation->getName().getStringRef();
    if (llvm::StringSwitch<bool>(name)
            .Cases({"ac.transaction", "ac.method", "ac.method.call", "ac.branch",
                    "ac.state", "ac.state.read", "ac.state.write",
                    "ac.formal.write", "ac.queue", "ac.queue.pop", "ac.queue.peek",
                    "ac.queue.push", "ac.source.index", "ac.source.predicate"},
                   true)
            .Default(false)) {
      operation->emitOpError("retired Source ACIR operation cannot enter final hardware");
      return WalkResult::interrupt();
    }
    auto module = dyn_cast<ModuleOp>(operation);
    bool structuredDomains = module && !marker && stage &&
                             stage.getValue() == "final" &&
                             !module.getBody().empty() &&
                             module->hasAttr("ac.domain_clock_inputs");
    if (operation->hasAttr("ac.port_domains")) {
      if (!module || (!domainProfile && !structuredDomains)) {
        operation->emitOpError("ac.port_domains requires a contract-7 Module "
                               "or a final Structured Module with named clocks");
        return WalkResult::interrupt();
      }
    }
    if (!domainProfile && !structuredDomains && isa<ModuleOp, ModuleImportOp>(operation)) {
      auto kind = operation->getAttrOfType<StringAttr>("ac.root_kind");
      auto samples =
          operation->getAttrOfType<DictionaryAttr>("ac.system_samples");
      if (kind && kind.getValue() == "system" &&
          (operation->hasAttr("ac.domain_clock_inputs") ||
           (samples && samples.get("inputs")))) {
        operation->emitOpError("multi-control System requires a final Module with named clocks");
        return WalkResult::interrupt();
      }
    }
    // HWIR rejects every routed logical-state interface unconditionally,
    // including retained dead regions; source state forms stay rejected by
    // their own declaration contract.
    if (operation != package.getOperation() &&
        isa<acir::LogicalStateOpInterface,
            acir::LogicalStateUpdateOpInterface>(operation)) {
      operation->emitOpError()
          << "logical state cannot cross into executable final hardware";
      return WalkResult::interrupt();
    }
    // Native CDC declarations describe logical resources. Even an unused
    // declaration cannot leak into the executable primitive catalog.
    bool logicalCDC = isCDCPrimitive(operation) ||
                      isCDCInstance(dyn_cast<InstanceOp>(operation));
    if (logicalCDC) {
      operation->emitOpError()
          << "logical CDC requires the current routed resource profile";
      return WalkResult::interrupt();
    }
    // A reference denotes a source allocation, never a runtime payload or an
    // inert annotation on a closed hardware graph. Routing must consume both
    // bindings and callable contracts before either standalone boundary.
    for (StringRef name : {"ac.reference_parameters", "ac.reference_bindings",
                           "ac.reference", "ac.callable_after", "ac.after"}) {
      if (operation->hasAttr(name)) {
        operation->emitOpError()
            << "unresolved source reference or callable order cannot cross "
               "the routed/final boundary: "
            << name;
        return WalkResult::interrupt();
      }
    }
    if (operation->hasAttr("ac.anchor_provenance") &&
        operation != package.getOperation()) {
      operation->emitOpError()
          << "ac.anchor_provenance belongs only to the top-level final package";
      return WalkResult::interrupt();
    }
    if (operation != package.getOperation() && operation->hasAttr("ac.routed_contract")) {
      operation->emitOpError() << "ac.routed_contract belongs only to the top-level package";
      return WalkResult::interrupt();
    }
    return WalkResult::advance();
  });
  return failure(closed.wasInterrupted());
}
LogicalResult detail::verifyHardwarePackageEnvelope(
    const HardwareAnalysis &analysis, const PackageStagePolicy &policy,
    const std::function<LogicalResult(uint64_t, Operation *)> &debit) {
  auto package = analysis.getPackage();
  if (!package)
    return failure();
  if (failed(verifyEntryBoundary(analysis, debit)) ||
      failed(verifyHardwareDomains(package)))
    return failure();
  auto registrations = package.walk([&](Operation *operation) {
    if (!operation->hasAttr("ac.registration_path") &&
        !operation->hasAttr("ac.lexical_registration") &&
        !operation->hasAttr("ac.registration_owner"))
      return WalkResult::advance();
    auto rule = dyn_cast<RuleOp>(operation);
    if (!rule) {
      operation->emitOpError()
          << "routed registration metadata requires a sampled Rule";
      return WalkResult::interrupt();
    }
    return failed(verifyRoutedRegistration(analysis, rule, debit))
               ? WalkResult::interrupt()
               : WalkResult::advance();
  });
  if (registrations.wasInterrupted())
    return failure();
  if (failed(verifyTransactionReturns(analysis, debit)))
    return failure();
  auto layouts = package.walk([&](Operation *operation) {
    if (!operation->hasAttr("ac.internal_ports") &&
        !operation->hasAttr("ac.input_validity") &&
        !operation->hasAttr("ac.output_validity") &&
        !operation->hasAttr("ac.routed_output_validity"))
      return WalkResult::advance();
    if (!isa<ModuleOp>(operation)) {
      operation->emitOpError()
          << "ac.internal_ports is permitted only on a real module "
             "in a routed or final package";
      return WalkResult::interrupt();
    }
    return failed(getModulePortLayout(operation)) ? WalkResult::interrupt()
                                                  : WalkResult::advance();
  });
  if (layouts.wasInterrupted())
    return failure();
  if (policy.rejectUnloweredTransactions &&
      failed(verifyNoUnloweredTransactions(package)))
    return failure();
  if (failed(collectFinalSourceUnits(package,
                                     [&] { return package.emitOpError(); })))
    return failure();
  for (Operation &op : package.getBody()->getOperations())
    if (!isa<ModuleOp, ModuleImportOp, StructOp, EnumOp, SystemOp>(op))
      return op.emitOpError()
             << "operation outside closed executable hardware package";
  for (auto record : analysis.getStructs())
    if (failed(analysis.getPackedWidth(
            StructType::get(record.getContext(), record.getSymNameAttr()), {},
            record)))
      return failure();
  for (auto enumeration : package.getOps<EnumOp>())
    if (failed(analysis.resolveEnum(EnumType::get(enumeration.getContext(),
                                                  enumeration.getSymNameAttr()),
                                    enumeration)))
      return failure();
  for (auto imported : package.getOps<ModuleImportOp>()) {
    if (failed(analysis.verifyImport(imported)))
      return failure();
    if (analysis.getPrimitiveKind(imported).empty()) {
      if (!imported->hasAttr("ac.external_contract") &&
          policy.requireExternalContract)
        return imported.emitOpError()
               << "routed ordinary module import requires ac.external_contract";
      if (policy.requireImplementedImports)
        return imported.emitOpError()
               << "executable hardware package has unresolved ordinary module import; implementation is required for execution completeness";
    }
  }
  return verifyHardwareValueAvailability(analysis, debit);
}
} // namespace acir::ac
