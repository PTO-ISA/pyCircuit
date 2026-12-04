#include "ACIRSourceContracts.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/SymbolTable.h"
#include "pycircuit/Dialect/ACIR/SourceIdentifier.h"
#include "pycircuit/Dialect/ACIR/SourceMethodAnalysis.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/StringSet.h"

using namespace mlir;
namespace acir::ac {
namespace {
FailureOr<Operation *> resolveReferenceReceiver(
    Operation *module, DictionaryAttr receiver, SourceModuleLookup lookup,
    Operation *site, uint64_t &work, bool formalsVerified) {
  auto charge = [&]() { return ++work <= 1024 * 1024; };
  auto path = receiver ? receiver.getAs<ArrayAttr>("instance_path") : ArrayAttr();
  auto reference = receiver ? receiver.getAs<StringAttr>("reference") : StringAttr();
  if (!receiver || !path || receiver.size() != (reference ? 2u : 1u) || path.size() > 128)
    return site->emitOpError() << "invalid Module reference receiver";
  if ((!reference && path.size() != 1) || (reference && !path.empty()))
    return site->emitOpError() << "Module reference binding requires a direct child or a declared reference interface; descendant access is private";
  Operation *target = module;
  if (reference) {
    if (!formalsVerified && failed(verifySourceReferenceParameters(module))) return failure();
    FlatSymbolRefAttr callee;
    if (auto refs = module->getAttrOfType<ArrayAttr>("ac.reference_parameters"))
      for (Attribute raw : refs) {
        if (!charge()) return site->emitOpError() << "Module reference receiver work budget exceeded";
        auto row = cast<DictionaryAttr>(raw);
        if (row.getAs<StringAttr>("name") == reference) callee = row.getAs<FlatSymbolRefAttr>("callee");
      }
    if (!callee || !(target = lookup(callee)) || !isa<ModuleOp, ModuleImportOp>(target))
      return site->emitOpError() << "Module reference must name a declared formal and available Module provider";
  } else if (path.empty())
    return site->emitOpError() << "Module reference actual must identify an existing allocation";
  for (Attribute endpoint : path) {
    FlatSymbolRefAttr callee;
    auto consider = [&](DictionaryAttr occurrence, FlatSymbolRefAttr candidate) -> LogicalResult {
      if (!charge()) return site->emitOpError() << "Module reference receiver work budget exceeded";
      if (endpoint != occurrence) return success();
      if (callee) return site->emitOpError() << "ambiguous Module reference allocation";
      callee = candidate; return success();
    };
    if (auto body = dyn_cast<ModuleOp>(target)) {
      if (!body.getBody().hasOneBlock()) return site->emitOpError() << "Module reference provider requires one body block";
      for (auto instance : body.getBody().front().getOps<InstanceOp>())
        if (failed(consider(instance.getOccurrence(), instance.getCalleeAttr()))) return failure();
    } else if (auto summary = target->getAttrOfType<DictionaryAttr>("transaction_summary")) {
      auto owners = summary.getAs<ArrayAttr>("owners");
      if (!owners) return site->emitOpError() << "Module reference provider requires instance owners";
      for (Attribute raw : owners) {
        auto row = dyn_cast<DictionaryAttr>(raw);
        auto kind = row ? row.getAs<StringAttr>("kind") : StringAttr();
        if (!kind) return site->emitOpError() << "Module reference provider has an invalid owner row";
        if (kind.getValue() == "instance" &&
            failed(consider(row.getAs<DictionaryAttr>("occurrence"), row.getAs<FlatSymbolRefAttr>("callee")))) return failure();
      }
    }
    auto occurrence = dyn_cast<DictionaryAttr>(endpoint);
    if (!occurrence || failed(detail::verifyOccurrence(occurrence, [&] { return site->emitOpError(); })) ||
        failed(detail::verifyOriginDefinition(occurrence, FlatSymbolRefAttr::get(SymbolTable::getSymbolName(target)),
                                             "Module reference allocation", [&] { return site->emitOpError(); })) ||
        !callee || !(target = lookup(callee)) || !isa<ModuleOp, ModuleImportOp>(target))
      return site->emitOpError() << "Module reference path must identify an existing allocation and provider";
  }
  return target;
}
} // namespace
FailureOr<Operation *> resolveSourceReferenceReceiver(
    Operation *module, DictionaryAttr receiver, SourceModuleLookup lookup, Operation *site) {
  uint64_t work = 0;
  return resolveReferenceReceiver(module, receiver, lookup, site, work, false);
}
LogicalResult verifySourceReferenceBindings(Operation *module, Operation *callee,
    Attribute raw, SourceModuleLookup lookup, Operation *site) {
  if (!callee) return site->emitOpError() << "Module reference binding requires an available callee provider";
  if (failed(verifySourceReferenceParameters(callee))) return failure();
  auto refs = callee->getAttrOfType<ArrayAttr>("ac.reference_parameters");
  auto bindings = dyn_cast_or_null<ArrayAttr>(raw);
  if (!refs) {
    if (raw) return site->emitOpError() << "unexpected Module reference bindings";
    return success();
  }
  if (!bindings || bindings.size() != refs.size())
    return site->emitOpError() << "Module reference bindings must bind every declared formal exactly once";
  if (failed(verifySourceReferenceParameters(module))) return failure();
  uint64_t work = 0;
  for (auto [formal, actual] : llvm::zip(refs, bindings)) {
    auto ref = cast<DictionaryAttr>(formal);
    auto row = dyn_cast<DictionaryAttr>(actual);
    if (!row || row.size() != 2 || row.getAs<StringAttr>("name") != ref.getAs<StringAttr>("name"))
      return site->emitOpError() << "Module reference bindings must follow unique formal declaration order";
    auto target = resolveReferenceReceiver(module, row.getAs<DictionaryAttr>("receiver"), lookup, site, work, true);
    if (failed(target)) return failure();
    if (SymbolTable::getSymbolName(*target).getValue() != ref.getAs<FlatSymbolRefAttr>("callee").getValue())
      return site->emitOpError() << "Module reference binding has the wrong nominal Module provider";
  }
  return success();
}

LogicalResult
verifySourceMethodFormalProposals(const SourceMethodView &method,
                                  Operation *site) {
  Attribute raw = method.row.get("ac.formal_proposals");
  if (!raw)
    return success();
  auto proposals = dyn_cast<ArrayAttr>(raw);
  auto signature = method.getFunctionType();
  auto parameters = method.row.getAs<ArrayAttr>("ac.parameters");
  auto results = method.row.getAs<ArrayAttr>("ac.result_constraints");
  if (!proposals || !parameters || !results ||
      parameters.size() != signature.getNumInputs() ||
      results.size() != signature.getNumResults() ||
      proposals.size() > signature.getNumResults() / 2)
    return site->emitOpError()
           << "method formal proposals require input indices and trailing "
              "[data, intent] result pairs";
  unsigned publicCount = signature.getNumResults() - 2 * proposals.size();
  HardwareAnalysis hardware(method.module->getParentOfType<mlir::ModuleOp>());
  HardwareBindings bindings;
  bindings.owner = method.module;
  int64_t previous = -1;
  for (auto [ordinal, entry] : llvm::enumerate(proposals)) {
    auto index = dyn_cast<IntegerAttr>(entry);
    if (!index || !index.getType().isSignlessInteger(64) ||
        index.getInt() <= previous || index.getInt() < 0 ||
        static_cast<uint64_t>(index.getInt()) >= signature.getNumInputs())
      return site->emitOpError()
             << "method formal proposal indices must be sorted unique "
                "nonnegative i64 input indices";
    previous = index.getInt();
    unsigned dataIndex = publicCount + 2 * ordinal;
    unsigned intentIndex = dataIndex + 1;
    auto parameter = dyn_cast<DictionaryAttr>(parameters[previous]);
    auto input = parameter
                     ? parameter.getAs<DictionaryAttr>("constraint")
                     : DictionaryAttr();
    auto data = dyn_cast<DictionaryAttr>(results[dataIndex]);
    auto intent = dyn_cast<DictionaryAttr>(results[intentIndex]);
    if (!input || !data || !intent ||
        !areEquivalentHardwareTypes(signature.getInput(previous),
                                    signature.getResult(dataIndex)))
      return site->emitOpError()
             << "method formal proposal data must match its input contract";
    // Static expression origins may differ; source kind and logical domain
    // remain exact rather than being inferred from physical bit width.
    NamedAttrList inputFields(input), dataFields(data);
    inputFields.erase("type");
    dataFields.erase("type");
    if (inputFields.getDictionary(site->getContext()) !=
        dataFields.getDictionary(site->getContext()))
      return site->emitOpError()
             << "method formal proposal data must match its input source "
                "kind and logical domain";
    auto intentKind = intent.getAs<StringAttr>("source_kind");
    auto intentType = dyn_cast<BitsType>(signature.getResult(intentIndex));
    if (!intentKind || intentKind.getValue() != "fixed_bits" || !intentType)
      return site->emitOpError()
             << "method formal proposal intent requires fixed one-bit Bits";
    auto width = hardware.getPackedWidth(intentType, bindings, site);
    if (failed(width))
      return failure();
    if (*width != 1)
      return site->emitOpError()
             << "method formal proposal intent requires fixed one-bit Bits";
  }
  return success();
}
LogicalResult verifySourceFormalOwnerBindings(
    Attribute raw, unsigned argumentCount,
    std::optional<ArrayAttr> calleeProposals, FunctionType callerSignature,
    ArrayAttr callerProposals,
    llvm::function_ref<bool(StringRef)> hasCallerState, Operation *site) {
  if (!raw)
    return success();
  auto rows = dyn_cast<ArrayAttr>(raw);
  if (!rows)
    return site->emitOpError() << "formal owner bindings require an array";
  int64_t previous = -1;
  llvm::StringSet<> stateTargets;
  llvm::DenseSet<int64_t> formalTargets;
  for (Attribute entry : rows) {
    auto row = dyn_cast<DictionaryAttr>(entry);
    auto index = row ? row.getAs<IntegerAttr>("formal") : IntegerAttr();
    if (!row || row.size() != 2 || !index ||
        !index.getType().isSignlessInteger(64) || index.getInt() < 0 ||
        index.getInt() <= previous ||
        static_cast<uint64_t>(index.getInt()) >= argumentCount)
      return site->emitOpError()
             << "formal owner bindings require sorted unique i64 input indices";
    previous = index.getInt();
    if (calleeProposals &&
        (!*calleeProposals || !llvm::is_contained(*calleeProposals, index)))
      return site->emitOpError()
             << "owner binding must identify a callee writable formal";
    if (auto state = row.getAs<StringAttr>("state")) {
      if (!stateTargets.insert(state.getValue()).second)
        return site->emitOpError() << "writable owner bindings overlap the same caller state";
      if (failed(detail::verifyPythonAstIdentifier(
              state.getValue(), true, [&] { return site->emitOpError(); })) ||
          !hasCallerState || !hasCallerState(state.getValue()))
        return site->emitOpError()
               << "formal owner binding requires a caller lexical state";
    } else if (auto formal = row.getAs<IntegerAttr>("caller_formal")) {
      if (!formal.getType().isSignlessInteger(64) || formal.getInt() < 0 ||
          !callerSignature || static_cast<uint64_t>(formal.getInt()) >=
                                  callerSignature.getNumInputs() ||
          !callerProposals || !llvm::is_contained(callerProposals, formal))
        return site->emitOpError()
               << "forwarded owner binding requires a caller writable formal";
      if (!formalTargets.insert(formal.getInt()).second)
        return site->emitOpError() << "writable owner bindings overlap the same caller formal";
    } else
      return site->emitOpError()
             << "formal owner binding requires state or caller_formal";
  }
  return success();
}

} // namespace acir::ac
