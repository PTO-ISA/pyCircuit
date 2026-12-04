#include "SourceUnit.h"
#include "SourceHeaderHelpers.h"
#include "StructuredSource.h"
#include "Dialect/ACIR/SourceProvenance.h"
#include "pycircuit/Dialect/SAC/SACOps.h"

#include "PythonImportRecords.h"
#include "SourceRuleWrites.h"
#include "SourceMemoryBindings.h"
#include "pycircuit/Transforms/Passes.h"

#include "mlir/Pass/Pass.h"
#include "mlir/Pass/PassInstrumentation.h"
#include "mlir/Pass/PassManager.h"
#include "mlir/IR/AttrTypeSubElements.h"
#include "mlir/IR/SymbolTable.h"
#include "mlir/IR/Verifier.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringSet.h"

using namespace mlir;

namespace acir::compiler {
namespace {

struct SourceImportCapture {
  unsigned count = 0;
  std::optional<std::string> text;
};

class SourceImportInstrumentation final : public PassInstrumentation {
public:
  SourceImportInstrumentation(Pass *simplify, Operation *body,
                              SourceImportCapture &capture)
      : simplify(simplify), body(body), capture(capture) {}

  void runBeforePass(Pass *pass, Operation *operation) override {
    if (pass != simplify || operation != body)
      return;
    if (++capture.count != 1)
      return;
    capture.text.emplace();
    llvm::raw_string_ostream stream(*capture.text);
    operation->print(stream, OpPrintingFlags().enableDebugInfo());
    stream << '\n';
  }

private:
  Pass *simplify;
  Operation *body;
  SourceImportCapture &capture;
};

LogicalResult verifyStructuredHelper(func::FuncOp helper, ModuleOp unit) {
  auto kind = helper->getAttrOfType<StringAttr>("ac.helper_kind");
  auto owner = helper->getAttrOfType<DictionaryAttr>("ac.source_owner");
  auto origin = helper->getAttrOfType<DictionaryAttr>("ac.origin");
  auto role = helper->getAttrOfType<StringAttr>("ac.declaration_role");
  auto parameters = helper->getAttrOfType<ArrayAttr>("ac.parameters");
  auto constraints = helper->getAttrOfType<ArrayAttr>("ac.result_constraints");
  auto captures = helper->getAttrOfType<ArrayAttr>("ac.capture_types");
  auto form = helper->getAttrOfType<StringAttr>("ac.return_form");
  auto lexical = helper->getAttrOfType<FlatSymbolRefAttr>("ac.lexical_owner");
  if (!kind || kind.getValue() != "value" || !parameters || !constraints ||
      !captures || !form ||
      failed(ac::detail::verifyDeclarationMetadata(helper, owner, origin, role)))
    return helper.emitOpError() << "structured value helper has invalid source "
                                   "contract metadata";
  FunctionType signature = helper.getFunctionType();
  if (signature.getNumInputs() != parameters.size() + captures.size() ||
      signature.getNumResults() != constraints.size() || constraints.size() > 1 ||
      form.getValue() != (constraints.empty() ? "none" : "single"))
    return helper.emitOpError() << "structured value helper signature and "
                                   "contract cardinality differ";
  if (helper.isExternal()) {
    if (!role || role.getValue() != "import_snapshot" ||
        helper->hasAttr("ac.lexical_owner") || !captures.empty())
      return helper.emitOpError()
             << "external helper must be an import snapshot";
    return success();
  }
  if (!role || role.getValue() != "definition" ||
      owner != unit->getAttrOfType<DictionaryAttr>("ac.source_owner"))
    return helper.emitOpError() << "helper definition has a different owner";
  if (helper->hasAttr("ac.lexical_owner")) {
    auto module = lexical ? dyn_cast_or_null<sac::ModuleOp>(
        SymbolTable::lookupSymbolIn(unit, lexical)) : sac::ModuleOp();
    StringRef name = helper.getSymName();
    if (!module || module.getSourceOwner() != owner ||
        !name.consume_front(lexical.getValue()) || !name.consume_front(".") ||
        name.empty() || name.contains('.') || !helper.isPrivate())
      return helper.emitOpError("invalid SAC lexical helper owner");
    for (auto [ordinal, raw] : llvm::enumerate(captures)) {
      auto type = dyn_cast<TypeAttr>(raw);
      if (!type || type.getValue() != signature.getInput(parameters.size() + ordinal) ||
          isa<ac::ModuleRefType, ac::StateType, ac::QueueType, ac::PrimitiveType>(type.getValue()))
        return helper.emitOpError("SAC lexical helper requires typed data captures");
    }
  } else if (!captures.empty()) {
    return helper.emitOpError("public SAC helper must be capture-free");
  }
  if (!helper.getBody().hasOneBlock() || helper.getBody().front().empty())
    return helper.emitOpError() << "helper definition requires one body block";

  for (auto [index, raw] : llvm::enumerate(parameters)) {
    auto parameter = dyn_cast<DictionaryAttr>(raw);
    auto name = parameter ? parameter.getAs<StringAttr>("name") : StringAttr();
    auto symbol = FlatSymbolRefAttr::get(helper.getContext(), helper.getSymName());
    if (!name || failed(ac::detail::verifyRequiredSourceParameter(
                         raw, name, owner, symbol, helper, "SAC value helper")))
      return failure();
  }

  LogicalResult status = success();
  helper.walk([&](Operation *operation) {
    if (operation == helper.getOperation())
      return WalkResult::advance();
    if (auto call = dyn_cast<func::CallOp>(operation)) {
      auto target = dyn_cast_or_null<func::FuncOp>(
          SymbolTable::lookupSymbolIn(unit, call.getCalleeAttr()));
      if (!target || target.getFunctionType() != call.getCalleeType()) {
        status = call.emitOpError() << "structured helper call has no exact "
                                       "visible function signature";
        return WalkResult::interrupt();
      }
      return WalkResult::advance();
    }
    if (isa<func::ReturnOp>(operation)) {
      if (operation->getParentRegion() != &helper.getBody() ||
          operation != &helper.getBody().front().back())
        status = operation->emitOpError() << "helper return must be final";
      return failed(status) ? WalkResult::interrupt() : WalkResult::advance();
    }
    if (isa<ac::YieldOp, sac::YieldOp>(operation)) {
      if (operation->getParentRegion() == &helper.getBody() ||
          operation != &operation->getBlock()->back())
        status = operation->emitOpError() << "helper nested yield is invalid";
      return failed(status) ? WalkResult::interrupt() : WalkResult::advance();
    }
    StringRef name = operation->getName().getStringRef();
    if (isa<sac::LoopOp, sac::StepOp, sac::OrdinalOp>(operation) ||
        name == "sac.if" || name == "sac.struct.set" || name == "sac.table.set" ||
        ac::detail::isCombinationalHardwareOperation(operation))
      return WalkResult::advance();
    status = operation->emitOpError()
             << "operation is not pure structured helper vocabulary";
    return WalkResult::interrupt();
  });
  return status;
}

LogicalResult verifyStructuredSourceUnit(ModuleOp unit, bool interface,
                                         ac::detail::EmitError emitError) {
  auto kind = unit->getAttrOfType<StringAttr>("sac.unit_kind");
  auto stage = unit->getAttrOfType<StringAttr>("sac.stage");
  StringRef expected = interface ? "interface" : "implementation";
  if (!kind || kind.getValue() != expected || !stage ||
      stage.getValue() != "source" ||
      !unit->getAttrOfType<ArrayAttr>("sac.exports") ||
      !unit->getAttrOfType<ArrayAttr>("sac.imports") ||
      !unit->getAttrOfType<ArrayAttr>("sac.import_bindings"))
    return emitError() << "SAC unit requires a source stage, " << expected
                       << " kind, exports, imports and import bindings";

  bool hasLexicalHelpers = false;
  for (Operation &operation : unit.getBody()->getOperations()) {
    StringRef name = operation.getName().getStringRef();
    bool allowed = isa<ac::StructOp, ac::EnumOp, ac::TypeAliasOp,
                       ac::ConstantOp, func::FuncOp>(operation);
    allowed |= interface ? name == "sac.module.import" : name == "sac.module";
    if (!interface && ac::detail::isExplicitStorageImport(
                          dyn_cast<ac::ModuleImportOp>(operation)))
      allowed = true;
    if (!allowed)
      return operation.emitError() << "operation is outside the SAC " << expected
                                   << " unit's closed top-level set";
    if (auto helper = dyn_cast<func::FuncOp>(operation)) {
      if (failed(verifyStructuredHelper(helper, unit)))
        return failure();
      hasLexicalHelpers |= helper->hasAttr("ac.lexical_owner");
    }
  }

  static constexpr StringRef forbidden[] = {
      "ac.state",          "ac.state.read",   "ac.state.write",
      "ac.method",         "ac.method.call",  "ac.transaction",
      "ac.branch",         "ac.formal.write", "ac.expect",
      "ac.observe",        "ac.instance",     "ac.collection",
      "ac.rule",           "ac.system"};
  LogicalResult result = success();
  std::optional<SymbolTable> symbols;
  if (hasLexicalHelpers)
    symbols.emplace(unit);
  unit->walk([&](Operation *operation) {
    StringRef name = operation->getName().getStringRef();
    if (llvm::is_contained(forbidden, name) ||
        name.starts_with("ac.value.") || name.starts_with("ac.math.") ||
        name.starts_with("ac.source.")) {
      operation->emitError() << "legacy source/routed operation is forbidden in "
                                "a SAC unit";
      result = failure();
    }
    if (!symbols)
      return;
    auto call = dyn_cast<func::CallOp>(operation);
    auto target = call ? dyn_cast_or_null<func::FuncOp>(symbols->lookup(call.getCallee()))
                       : func::FuncOp();
    auto lexical = target ? target->getAttrOfType<FlatSymbolRefAttr>("ac.lexical_owner")
                          : FlatSymbolRefAttr();
    if (!lexical)
      return;
    auto module = call->getParentOfType<sac::ModuleOp>();
    auto function = call->getParentOfType<func::FuncOp>();
    if ((module && lexical.getValue() == module.getSymName()) ||
        (function && lexical == function->getAttr("ac.lexical_owner")))
      return;
    call.emitOpError("SAC lexical helper is private to its Module");
    result = failure();
  });
  return result;
}

// The occurrence of a published module is its export site.
DictionaryAttr exportOccurrence(StringAttr symbol, ArrayAttr exports,
                                OpBuilder &builder) {
  auto target = FlatSymbolRefAttr::get(builder.getContext(), symbol.getValue());
  auto path = builder.getArrayAttr({});
  if (exports)
    for (Attribute raw : exports) {
      auto entry = dyn_cast<DictionaryAttr>(raw);
      auto site = entry ? entry.getAs<DictionaryAttr>("site") : DictionaryAttr();
      if (entry && entry.getAs<FlatSymbolRefAttr>("target") == target &&
          site.getAs<ArrayAttr>("ast_path"))
        path = site.getAs<ArrayAttr>("ast_path");
    }
  return builder.getDictionaryAttr(
      {builder.getNamedAttr("expansion", builder.getArrayAttr({})),
       builder.getNamedAttr("site",
                            builder.getDictionaryAttr({
                                builder.getNamedAttr("ast_path", path),
                                builder.getNamedAttr("definition", target),
                            }))});
}

} // namespace

void stripStructuredProvenance(ModuleOp module) {
  Attribute sites = module->removeAttr(ac::detail::sourceSitesAttr);
  AttrTypeReplacer replacer;
  llvm::DenseSet<DictionaryAttr> sampleSchedules;
  SmallVector<ac::BitsExtractOp> zeroOffsetSlices;
  replacer.addReplacement([](ac::BitsType bits) -> std::optional<Type> {
    // Old structured units may still have sourced widths in their signatures.
    if (!isa<ac::MathIntAttr>(bits.getWidthSpec()))
      if (auto literal = bits.getLiteralWidth())
        return ac::BitsType::get(bits.getContext(), literal);
    return std::nullopt;
  });
  replacer.addReplacement([&](DictionaryAttr dictionary)
                             -> std::optional<Attribute> {
    // The authored System schedule is revalidated on GFIR readback and
    // forwarded to HWIR, where diagnostics still use its source location.
    if (sampleSchedules.contains(dictionary))
      return std::nullopt;
    SmallVector<NamedAttribute> fields;
    for (NamedAttribute field : dictionary) {
      // Custom dictionaries may have similarly named scalar data.
      StringRef name = field.getName().getValue();
      auto value = dyn_cast<DictionaryAttr>(field.getValue());
      if (value &&
          ((name == "location" && value.getAs<StringAttr>("path") &&
            value.getAs<IntegerAttr>("line")) ||
           (name == "origin" && value.getAs<DictionaryAttr>("site") &&
            value.getAs<ArrayAttr>("expansion"))))
        continue;
      fields.push_back(field);
    }
    if (fields.size() == dictionary.size())
      return std::nullopt;
    return DictionaryAttr::get(dictionary.getContext(), fields);
  });
  module->walk([&](Operation *operation) {
    // Final verification uses the authored occurrence to identify restricted
    // four-state observers and prove their results only reach diagnostics.
    if (!operation->hasAttr("ac.verification_observer"))
      operation->removeAttr("ac.origin");
    for (StringRef name : {"system_samples", "ac.system_samples"})
      if (auto samples = operation->getAttrOfType<DictionaryAttr>(name))
        sampleSchedules.insert(samples);
    if (auto constant = dyn_cast<ac::BitsConstantOp>(operation))
      if (auto expression = dyn_cast<ac::StaticExprAttr>(constant.getValue()))
        if (auto integer = ac::directBitsConstantInteger(expression))
          constant->setAttr("value", integer);
    if (auto extract = dyn_cast<ac::BitsExtractOp>(operation);
        extract && operation->getDiscardableAttrs().empty())
      if (auto offset = ac::directBitsConstantInteger(extract.getLow());
          offset && offset.getCanonicalValue() == "0")
        zeroOffsetSlices.push_back(extract);
    StringRef name = operation->getName().getStringRef();
    if (name == "sac.effect" || name == "gfir.effect")
      operation->removeAttr("location");
  });
  replacer.recursivelyReplaceElementsIn(module, /*replaceAttrs=*/true,
                                       /*replaceLocs=*/false,
                                       /*replaceTypes=*/true);
  // Source binding can use an extract to give a value its destination type.
  // Once the types have the same compact form, extracting its full width is
  // an identity for value, known and high-impedance bits alike.
  for (auto extract : zeroOffsetSlices) {
    if (extract.getInput().getType() != extract.getResult().getType())
      continue;
    extract.getResult().replaceAllUsesWith(extract.getInput());
    extract.erase();
  }
  if (sites)
    module->setAttr(ac::detail::sourceSitesAttr, sites);
}

FailureOr<OwningOpRef<ModuleOp>>
extractStructuredSourceInterface(ModuleOp body) {
  auto exports = body->getAttrOfType<ArrayAttr>("sac.exports");
  if (exports) {
    StringSet<> names;
    for (Attribute raw : exports) {
      auto entry = dyn_cast<DictionaryAttr>(raw);
      auto name = entry ? entry.getAs<StringAttr>("name") : StringAttr();
      auto target =
          entry ? entry.getAs<FlatSymbolRefAttr>("target") : FlatSymbolRefAttr();
      auto import = entry ? entry.getAs<IntegerAttr>("import_binding") : IntegerAttr();
      if (!name || (!target && !import) || !names.insert(name.getValue()).second)
        return body.emitOpError(
            "sac.exports requires unique names and a target or import binding");
    }
  }
  OwningOpRef<ModuleOp> interface(cast<ModuleOp>(body->clone()));
  (*interface)->removeAttr(ac::detail::sourceSitesAttr);
  (*interface)->setAttr("sac.unit_kind",
                        StringAttr::get(body.getContext(), "interface"));
  interface->getBody()->getOperations().clear();
  OpBuilder builder(body.getContext());
  builder.setInsertionPointToEnd(interface->getBody());
  auto owner = body->getAttrOfType<DictionaryAttr>("ac.source_owner");
  for (Operation &operation : body.getBody()->getOperations()) {
    StringRef name = operation.getName().getStringRef();
    if (isa<func::FuncOp>(operation) && operation.hasAttr("ac.lexical_owner"))
      continue;
    if (isa<ac::StructOp, ac::EnumOp, ac::TypeAliasOp, ac::ConstantOp,
            func::FuncOp>(operation)) {
      // Public pure helpers carry their already verified definitions in the
      // interface.  Consumers can therefore type-check a real func.call while
      // the linker retains only the provider's definition in the closed package.
      builder.insert(operation.clone());
      continue;
    }
    if (name != "sac.module")
      continue;
    bool clocked = false;
    operation.walk([&](Operation *nested) {
      StringRef nestedName = nested->getName().getStringRef();
      clocked |= nestedName == "sac.state" || nestedName == "sac.queue" ||
                 nestedName == "sac.memory" || nestedName == "sac.rule" ||
                 nestedName == "sac.method";
    });
    SmallVector<Attribute> methods;
    Region &region = operation.getRegion(0);
    if (!region.empty())
      for (Operation &nested : region.front()) {
        if (nested.getName().getStringRef() != "sac.method" ||
            SymbolTable::getSymbolVisibility(&nested) ==
                SymbolTable::Visibility::Private)
          continue;
        auto methodType = nested.getAttrOfType<TypeAttr>("function_type");
        auto methodName = nested.getAttrOfType<StringAttr>("sym_name");
        auto signature = methodType
                             ? dyn_cast<FunctionType>(methodType.getValue())
                             : FunctionType();
        if (!methodName || !signature)
          return nested.emitOpError(
              "sac.method requires a name and a function type");
        auto argumentNames = nested.getAttrOfType<ArrayAttr>("argument_names");
        if (!argumentNames) {
          if (signature.getNumInputs() != 0)
            return nested.emitOpError(
                "explicit method arguments require argument_names for SAC "
                "interface extraction");
          argumentNames = builder.getArrayAttr({});
        }
        if (argumentNames.size() != signature.getNumInputs())
          return nested.emitOpError(
              "method argument_names do not match its signature");
        NamedAttrList method(
            {builder.getNamedAttr("name", methodName),
             builder.getNamedAttr("type", methodType),
             builder.getNamedAttr("argument_names", argumentNames),
             builder.getNamedAttr(
                 "guard", builder.getBoolAttr(nested.getNumRegions() > 1 &&
                                              !nested.getRegion(1).empty()))});
        if (auto kinds = nested.getAttrOfType<DictionaryAttr>("result_kinds"))
          method.set("result_kinds", kinds);
        methods.push_back(method.getDictionary(builder.getContext()));
      }
    OperationState state(operation.getLoc(), "sac.module.import");
    state.addAttributes(
        {builder.getNamedAttr("sym_name",
                              operation.getAttrOfType<StringAttr>("sym_name")),
         builder.getNamedAttr(
             "function_type", operation.getAttrOfType<TypeAttr>("function_type")),
         builder.getNamedAttr(
             "input_names", operation.getAttrOfType<ArrayAttr>("input_names")),
         builder.getNamedAttr(
             "output_names", operation.getAttrOfType<ArrayAttr>("output_names")),
         builder.getNamedAttr("kind",
                              builder.getStringAttr(clocked ? "clocked" : "pure")),
         builder.getNamedAttr("methods", builder.getArrayAttr(methods)),
         // The import is the published declaration of this unit's module. It
         // carries the same owner, role and occurrence as every exported
         // declaration, so a consumer registry admits it without the body.
         builder.getNamedAttr("ac.source_owner", owner),
         builder.getNamedAttr("ac.declaration_role",
                              builder.getStringAttr("definition"))});
    if (auto role = operation.getAttrOfType<StringAttr>("root_kind");
        role && role.getValue() == "system")
      state.addAttribute("root_kind", role);
    if (auto parameters = operation.getAttrOfType<ArrayAttr>("parameters");
        parameters && !parameters.empty())
      state.addAttribute("parameters", parameters);
    for (StringRef contract : {"argument_kinds", "result_kinds"})
      if (auto kinds = operation.getAttrOfType<DictionaryAttr>(contract);
          kinds && !kinds.empty())
        state.addAttribute(contract, kinds);
    if (!body->hasAttr("sac.compact"))
      state.addAttribute(
          "ac.origin",
          exportOccurrence(operation.getAttrOfType<StringAttr>("sym_name"),
                           exports, builder));
    builder.create(state);
  }
  return std::move(interface);
}

FailureOr<SourceUnitArtifacts>
compilePythonSourceUnit(ModuleOp transport, DictionaryAttr sourceOwner,
                        const SourceHeaderRegistry &headers,
                        ac::detail::EmitError emitError,
                        bool retainSourceImport) {
  if (failed(ac::detail::verifySourceOwner(sourceOwner, emitError)))
    return failure();
  OwningOpRef<ModuleOp> body(cast<ModuleOp>(transport->clone()));
  // Capture state outlives both the run and the manager's instrumentation.
  SourceImportCapture capture;
  PassManager lowering(transport.getContext());
  lowering.addPass(detail::createAnalyzeRuleWritesPass());
  lowering.addPass(detail::createInferSourceBindingsPass(sourceOwner, headers));
  lowering.addPass(detail::createLowerPythonSourcePass(sourceOwner, headers));
  lowering.addPass(acir::createNormalizeSourceControlFlowPass());
  lowering.addPass(acir::createAnalyzeSourceMethodSummariesPass());
  if (failed(lowering.run(*body)))
    return failure();
  bool transactions = false;
  body->walk([&](Operation *operation) {
    if (isa<ac::SourceStateOp, ac::SourceStateReadOp, ac::SourceStateWriteOp,
            ac::SourceMethodOp, ac::SourceMethodCallOp,
            ac::SourceTransactionOp>(operation))
      transactions = true;
    if (auto imported = dyn_cast<ac::ModuleImportOp>(operation))
      transactions |= imported.getSemanticKind() == "transactions";
  });
  if (transactions && retainSourceImport)
    return emitError()
           << "source-import diagnostic requires lowered hardware; "
              "source transaction effects are retained until link";
  if (!transactions) {
    PassManager hardware(transport.getContext());
    auto simplify = acir::createSimplifyRecordWiresPass();
    if (retainSourceImport)
      hardware.addInstrumentation(std::make_unique<SourceImportInstrumentation>(
          simplify.get(), body->getOperation(), capture));
    hardware.addPass(std::move(simplify));
    if (failed(hardware.run(*body)))
      return failure();
  }
  if (retainSourceImport && (capture.count != 1 || !capture.text))
    return emitError() << "source-import diagnostic boundary was not captured "
                          "exactly once";
  OwningOpRef<ModuleOp> interface(cast<ModuleOp>(body->clone()));
  PassManager pipeline(transport.getContext());
  pipeline.addPass(acir::createExtractSourceInterfacePass());
  if (failed(pipeline.run(*interface)) ||
      failed(headers.verifyBodySnapshots(*body, *interface, emitError)))
    return failure();
  return SourceUnitArtifacts{std::move(body), std::move(interface),
                             std::move(capture.text)};
}

FailureOr<SourceUnitArtifacts> compileStructuredPythonSourceUnit(
    ModuleOp transport, DictionaryAttr sourceOwner,
    const SourceHeaderRegistry &headers, ac::detail::EmitError emitError) {
  if (failed(ac::detail::verifySourceOwner(sourceOwner, emitError)))
    return failure();
  OwningOpRef<ModuleOp> body(cast<ModuleOp>(transport->clone()));
  // SourceMemoryBindingsAnalysis reads this marker when it constructs the same
  // Importer used by the legacy pipeline.  It is consumed by LowerPythonSource
  // and never appears in either published SAC artifact.
  (*body)->setAttr("sac.request", UnitAttr::get(transport.getContext()));
  PassManager lowering(transport.getContext());
  lowering.addPass(detail::createAnalyzeRuleWritesPass());
  lowering.addPass(detail::createInferSourceBindingsPass(sourceOwner, headers));
  lowering.addPass(detail::createLowerPythonSourcePass(sourceOwner, headers));
  if (failed(lowering.run(*body)))
    return failure();
  // The binding pass snapshots the trusted memory Modules beside the source to
  // resolve their signatures. Implicit allocations carry their geometry in
  // sac.memory. Only allocations with authored physical pins need a snapshot.
  llvm::StringSet<> explicitMemories;
  // Preserve the source contracts read while resolving imported Module
  // defaults and Method arguments. One receipt serves every use in this unit.
  NamedAttrList moduleContracts;
  auto recordModule = [&](FlatSymbolRefAttr callee) {
    if (moduleContracts.get(callee.getValue()))
      return;
    Operation *declaration = headers.lookupDeclaration(callee);
    if (isa_and_nonnull<sac::ModuleImportOp>(declaration) &&
        declaration->getAttrOfType<DictionaryAttr>("ac.source_owner") != sourceOwner)
      moduleContracts.set(callee.getValue(),
                          StringAttr::get(body->getContext(),
                                          detail::moduleContractDigest(declaration)));
  };
  body->walk([&](Operation *operation) {
    if (auto memory = dyn_cast<sac::ExplicitMemoryOp>(operation)) {
      explicitMemories.insert(memory.getCallee());
    } else if (auto instance = dyn_cast<sac::InstanceOp>(operation)) {
      recordModule(instance.getCalleeAttr());
    } else if (auto call = dyn_cast<sac::CallOp>(operation)) {
      if (Value receiver = call.getReceiver())
        if (auto reference = dyn_cast<ac::ModuleRefType>(receiver.getType()))
          recordModule(reference.getModule());
    }
  });
  if (!moduleContracts.empty())
    (*body)->setAttr(detail::moduleContractsAttr,
                     moduleContracts.getDictionary(body->getContext()));
  for (StringRef kind : {"sync_mem", "sync_mem_dp", "byte_mem"}) {
    auto builtin = headers.lookupBuiltin(kind);
    if (!builtin.symbol || explicitMemories.contains(builtin.symbol.getValue()))
      continue;
    Operation *snapshot = SymbolTable::lookupSymbolIn(*body, builtin.symbol);
    if (!snapshot)
      continue;
    if (auto role = snapshot->getAttrOfType<StringAttr>("ac.declaration_role");
        role && role.getValue() == "import_snapshot")
      snapshot->erase();
  }
  stripStructuredProvenance(*body);
  if (failed(verify(*body)) ||
      failed(verifyStructuredSourceUnit(*body, /*interface=*/false, emitError)))
    return failure();
  auto interface = extractStructuredSourceInterface(*body);
  if (failed(interface))
    return failure();
  if (failed(verify(interface->get())) ||
      failed(verifyStructuredSourceUnit(interface->get(), /*interface=*/true,
                                        emitError)))
    return failure();
  return SourceUnitArtifacts{std::move(body), std::move(*interface),
                             std::nullopt};
}

} // namespace acir::compiler
