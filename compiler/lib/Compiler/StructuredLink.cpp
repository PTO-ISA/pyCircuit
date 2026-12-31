#include "StructuredLink.h"

#include "Dialect/ACIR/ACIRSourceContracts.h"
#include "Dialect/ACIR/SourceCheckBudget.h"
#include "Dialect/ACIR/SourceProvenance.h"
#include "SourceHeaderHelpers.h"
#include "StructuredExecutionProjection.h"
#include "StructuredHelperInlining.h"
#include "StructuredNativeResources.h"
#include "StructuredSource.h"
#include "StructuredTransactionClosure.h"
#include "StructuredValueUpdates.h"
#include "pycircuit/Analysis/Common/DeclarationIndex.h"
#include "pycircuit/Analysis/Common/FieldAnalysis.h"
#include "pycircuit/Analysis/Common/ParameterBinding.h"
#include "pycircuit/Conversion/GFIRToHWIR.h"
#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "pycircuit/Dialect/ACIR/HardwareAnalysis.h"
#include "pycircuit/Dialect/ACIR/SourceUnitValidation.h"
#include "pycircuit/Dialect/GFIR/GFIROps.h"
#include "pycircuit/Analysis/GFIR/ProgramAnalysis.h"
#include "pycircuit/Transforms/GFIR/ReuseReads.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/AsmParser/AsmParser.h"
#include "mlir/IR/AttrTypeSubElements.h"
#include "mlir/IR/IRMapping.h"
#include "mlir/IR/OperationSupport.h"
#include "mlir/IR/Verifier.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/StringSwitch.h"

#include <algorithm>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <utility>

using namespace mlir;

namespace acir::compiler {
namespace {

StringRef structuredName(StringRef name) {
  return StringSwitch<StringRef>(name)
      .Case("ac.source.module", "gfir.module")
      .Case("ac.source.state", "gfir.var")
      .Case("ac.source.instance", "gfir.instance")
      .Case("ac.source.register", "gfir.register")
      .Case("ac.source.memory.explicit", "gfir.memory.explicit")
      .Case("ac.source.call", "gfir.call")
      .Case("ac.source.result", "gfir.result")
      .Case("ac.source.load", "gfir.read")
      .Case("ac.source.store", "gfir.write")
      .Case("ac.source.if", "gfir.if")
      .Case("ac.source.static_for", "gfir.static_for")
      .Case("ac.source.static_if", "gfir.static_if")
      .Case("ac.source.static_bind", "gfir.static_bind")
      .Case("ac.source.static_yield", "gfir.static_yield")
      .Case("ac.source.loop", "gfir.loop")
      .Case("ac.source.step", "gfir.step")
      .Case("ac.source.ordinal", "gfir.ordinal_bits")
      .Case("ac.source.guard", "gfir.guard")
      .Case("ac.source.effect", "gfir.effect")
      .Case("ac.source.yield", "gfir.yield")
      .Case("ac.source.rule", "gfir.rule")
      .Case("ac.source.method", "gfir.method")
      .Default(name);
}

bool forbiddenSourceOperation(Operation &op) {
  StringRef name = op.getName().getStringRef();
  return llvm::StringSwitch<bool>(name)
      .Cases({"ac.state", "ac.state.read", "ac.state.write", "ac.method",
              "ac.method.call", "ac.transaction", "ac.branch", "ac.formal.write",
              "ac.expect", "ac.observe", "ac.instance", "ac.collection",
              "ac.rule", "ac.system"}, true)
      .Default(name.starts_with("ac.value.") ||
               name.starts_with("ac.math.") ||
               (name.starts_with("ac.source.") &&
                !op.hasTrait<ac::SourceOnlyOpTrait>()));
}

bool isImportSnapshot(Operation *op) {
  auto role = op->getAttrOfType<StringAttr>("ac.declaration_role");
  return role && role.getValue() == "import_snapshot";
}

LogicalResult verifyEnvelope(ModuleOp unit, StringRef kind) {
  auto unitKind = unit->getAttrOfType<StringAttr>("ac.source.unit_kind");
  auto stage = unit->getAttrOfType<StringAttr>("ac.source.stage");
  if (!unitKind || unitKind.getValue() != kind || !stage ||
      stage.getValue() != "source")
    return unit.emitOpError() << "expected ac.source.unit_kind=" << kind
                              << " and ac.source.stage=source";
  auto owner = unit->getAttrOfType<DictionaryAttr>("ac.source_owner");
  if (!owner)
    return unit.emitOpError("Source ACIR unit requires ac.source_owner");
  if (failed(ac::detail::verifySourceOwner(
          owner, [&] { return unit.emitOpError(); })))
    return failure();
  for (Operation &op : unit.getBody()->getOperations()) {
    bool allowed = isa<ac::StructOp, ac::EnumOp, ac::TypeAliasOp, ac::ConstantOp>(op);
    if (kind == "implementation")
      allowed |= isa<func::FuncOp, ac::SourceModuleOp, ac::SourceModuleImportOp>(op) ||
                 ac::detail::isExplicitStorageImport(dyn_cast<ac::ModuleImportOp>(op));
    else
      allowed |= isa<ac::SourceModuleImportOp, func::FuncOp>(op);
    if (!allowed)
      return op.emitOpError() << "operation is not allowed in a Source ACIR " << kind;
  }
  if (kind == "implementation")
    if (unit->walk([&](Operation *op) {
          if (forbiddenSourceOperation(*op)) {
            op->emitOpError("operation is forbidden in ACIR");
            return WalkResult::interrupt();
          }
          return WalkResult::advance();
        }).wasInterrupted())
      return failure();
  return success();
}

// Source ACIR carries one authored assertion row per source site. A registered
// template or a private specialization may have several bodies for that site.
LogicalResult verifyAuthoredAssertions(ac::SourceModuleOp module, DictionaryAttr owner,
                                       ArrayAttr group, bool compact,
                                       ac::detail::SourceCheckBudget &budget) {
  if (!group && !compact)
    return success();

  Builder builder(module.getContext());
  using Sites = llvm::SetVector<Attribute>;
  struct Callable {
    Operation *operation;
    ArrayAttr declaration;
    StringAttr oldTemplate;
    Sites present;
  };
  SmallVector<Callable> callables;
  DenseMap<ArrayAttr, Sites> byDeclaration;
  SmallVector<size_t, 2> depths;
  for (Operation &op : module.getBody().front()) {
    if (!isa<ac::SourceMethodOp, ac::SourceRuleOp>(op))
      continue;
    if (failed(budget.debit(1, &op)))
      return failure();
    ArrayAttr declaration;
    StringAttr oldTemplate;
    if (auto row = op.getAttrOfType<DictionaryAttr>("template")) {
      declaration = row.getAs<ArrayAttr>("declaration_path");
      if (!declaration)
        oldTemplate = row.getAs<StringAttr>("callee");
    } else if (auto occurrence = op.getAttrOfType<DictionaryAttr>("occurrence")) {
      if (auto site = occurrence.getAs<DictionaryAttr>("site"))
        declaration = site.getAs<ArrayAttr>("ast_path");
    }
    if (declaration) {
      if (declaration.empty())
        declaration = {};
      else if (byDeclaration.try_emplace(declaration).second &&
               !llvm::is_contained(depths, declaration.size()))
        depths.push_back(declaration.size());
    }
    callables.push_back({&op, declaration, oldTemplate, {}});
  }

  llvm::sort(depths, std::greater<size_t>());
  llvm::MapVector<DictionaryAttr, LocationAttr> authored;
  if (group && failed(ac::detail::readAuthoredSites(
                   owner, builder.getArrayAttr({group}),
                   [&](ac::detail::AuthoredSite row) -> LogicalResult {
      if (failed(budget.debit(1, module)))
        return failure();
      if (row.operation.getValue() != "ac.expect")
        return success();
      auto site = row.occurrence.getAs<DictionaryAttr>("site");
      auto path = site.getAs<ArrayAttr>("ast_path");
      if (!authored.try_emplace(site, row.location).second)
        return module.emitOpError("duplicate authored Source ACIR assertion");
      for (size_t depth : depths) {
        if (depth >= path.size())
          continue;
        if (failed(budget.debit(depth, module)))
          return failure();
        auto prefix = builder.getArrayAttr(path.getValue().take_front(depth));
        auto declared = byDeclaration.find(prefix);
        if (declared != byDeclaration.end()) {
          declared->second.insert(site);
          break;
        }
      }
      return success();
    }, [&] { return module.emitOpError(); })))
    return failure();

  auto missing = [&](Operation *callable, DictionaryAttr site) -> LogicalResult {
    Location location = callable->getLoc();
    if (auto source = authored.lookup(site))
      location = source;
    auto error = mlir::emitError(
        location, "authored assertion is missing from its Source ACIR callable body");
    error.attachNote(callable->getLoc()) << "Source ACIR callable declared here";
    return failure();
  };
  DenseSet<Attribute> present;
  DenseMap<StringAttr, const Callable *> oldTemplates;
  for (auto &callable : callables) {
    Sites *scope = callable.declaration
                       ? &byDeclaration.find(callable.declaration)->second
                       : nullptr;
    auto walked = callable.operation->walk([&](ac::SourceEffectOp effect) {
      if (effect.getKind() != "assert")
        return WalkResult::advance();
      if (failed(budget.debit(1, effect)))
        return WalkResult::interrupt();
      auto site = effect.getSiteAttr();
      if (!site || !authored.count(site) || (scope && !scope->contains(site))) {
        effect.emitOpError("assertion has no authored site in its Source ACIR callable");
        return WalkResult::interrupt();
      }
      if (!callable.present.insert(site)) {
        effect.emitOpError("duplicate authored assertion in its Source ACIR callable");
        return WalkResult::interrupt();
      }
      present.insert(site);
      return WalkResult::advance();
    });
    if (walked.wasInterrupted())
      return failure();
    if (scope && scope->size() != callable.present.size()) {
      for (auto site : *scope)
        if (!callable.present.contains(site))
          return missing(callable.operation, cast<DictionaryAttr>(site));
    }
    if (callable.oldTemplate) {
      auto [first, inserted] = oldTemplates.try_emplace(callable.oldTemplate, &callable);
      if (inserted)
        continue;
      const auto &other = *first->second;
      for (auto site : other.present) {
        if (failed(budget.debit(1, callable.operation)))
          return failure();
        if (!callable.present.contains(site))
          return missing(callable.operation, cast<DictionaryAttr>(site));
      }
      for (auto site : callable.present) {
        if (failed(budget.debit(1, other.operation)))
          return failure();
        if (!other.present.contains(site))
          return missing(other.operation, cast<DictionaryAttr>(site));
      }
    }
  }
  if (present.size() != authored.size())
    for (const auto &entry : authored)
      if (!present.contains(entry.first))
        return missing(module, entry.first);
  return success();
}

void walkNominalTypes(Operation &op,
                      llvm::function_ref<void(ac::StructType)> onStruct,
                      llvm::function_ref<void(ac::EnumType)> onEnum) {
  DenseSet<Attribute> attributes;
  DenseSet<Type> types;
  std::function<void(Attribute)> walkAttribute;
  std::function<void(Type)> walkType;
  walkAttribute = [&](Attribute attribute) {
    if (!attribute || !attributes.insert(attribute).second) return;
    attribute.walkImmediateSubElements(walkAttribute, walkType);
  };
  walkType = [&](Type type) {
    if (!type || !types.insert(type).second) return;
    if (auto record = dyn_cast<ac::StructType>(type)) onStruct(record);
    if (auto enumeration = dyn_cast<ac::EnumType>(type)) onEnum(enumeration);
    type.walkImmediateSubElements(walkAttribute, walkType);
  };
  for (Type type : op.getOperandTypes()) walkType(type);
  for (Type type : op.getResultTypes()) walkType(type);
  for (Region &region : op.getRegions())
    for (Block &block : region)
      for (Type type : block.getArgumentTypes()) walkType(type);
  walkAttribute(op.getDiscardableAttrDictionary());
  walkAttribute(op.getPropertiesAsAttribute());
}

bool isStructuredHandle(Type type) {
  return isa<ac::StateType, ac::ModuleRefType, ac::QueueType,
             ac::PrimitiveType>(type);
}

// Source ACIR captures resource identities as SSA handles. The upstream GFIR schema
// refers to those same declarations by symbol, including in isolated Rules.
// A module reference reaches a call or an instance actual through a static
// position: a declared operation (state, instance or resource) or a
// reference formal of the module being cloned.
struct ReferenceTarget {
  Operation *operation = nullptr;
  std::optional<unsigned> formal;
};

class StructuredCloner {
public:
  StructuredCloner(ModuleOp package, IRMapping &mapping,
                   const llvm::StringMap<Operation *> &modules,
                   const analysis::DeclarationIndex &declarations,
                   analysis::FieldIndex &fieldIndex,
                   HierarchyMode hierarchy = HierarchyMode::Default)
      : package(package), context(package.getContext()), mapping(mapping),
        modules(modules), declarations(declarations), fieldIndex(fieldIndex),
        hierarchy(hierarchy) {
    captureBudget.setPhase("structured Method data captures");
  }

  FailureOr<Operation *> clone(Operation &source, Block *destination = nullptr,
                               bool guardYield = false) {
    if (source.hasAttr("ac.exact_width"))
      return source.emitOpError("exact Bits width must resolve before GFIR");
    Builder builder(context);
    if (isa<ac::SourceQueueOp, ac::SourceMemoryOp>(source)) {
      auto declarations = materializeStructuredResource(source, package);
      if (failed(declarations))
        return failure();
      return insertPrefixes(*declarations, destination, declarations->back());
    }

    StringRef old = source.getName().getStringRef();
    StringRef target = guardYield ? "gfir.guard" : structuredName(old);
    if (source.hasTrait<ac::SourceOnlyOpTrait>() && target == old &&
        !isa<ac::SourceStructSetOp, ac::SourceTableSetOp, ac::SourceMatchOp>(source))
      return source.emitOpError("Source ACIR operation has no GFIR mapping");

    OperationState state(source.getLoc(), OperationName(target, context));
    NamedAttrList attrs(source.getAttrs());
    if (!source.hasAttr("ac.verification_observer"))
      attrs.erase("ac.origin");
    if (!isa<ac::SourceRegisterOp, ac::SourceExplicitMemoryOp>(source))
      attrs.erase("occurrence");
    if (isa<ac::ModuleImportOp>(source))
      attrs.erase("ac.declaration_role");
    SmallVector<Value> operands(source.getOperands());
    SmallVector<Type> results(source.getResultTypes());
    if (auto module = dyn_cast<ac::SourceModuleOp>(source)) {
      attrs.erase("parameters");
      attrs.erase("argument_kinds");
      attrs.erase("result_kinds");
      attrs.erase("ac.return_form");
      attrs.erase("root_kind");
      attrs.erase("execution_model");
      attrs.erase("system_samples");
      attrs.erase("ac.clock_rates");
      attrs.erase("ac.declaration_role");
      // Loop templates refer to instances within the authored definition.
      // Closing transactions can merge definitions and rename their children.
      if (hierarchy != HierarchyMode::Preserve)
        attrs.erase("ac.static_loops");
      // Reference formals leave the data signature before anything reads them.
      if (hierarchy == HierarchyMode::Preserve &&
          (failed(referenceFormals(module, attrs)) ||
           failed(verifyStaticReferences(module))))
        return failure();
    }
    if (isa<ac::SourceStateOp>(source)) {
      attrs.erase("source_kind");
      results.clear();
    }
    if (auto instance = dyn_cast<ac::SourceInstanceOp>(source)) {
      if (instance->hasAttr("integer_actuals") ||
          (hierarchy != HierarchyMode::Preserve && !instance.getParams().empty()))
        return instance.emitOpError("symbolic GFIR requires a statically specialized instance");
      results.clear();
      if (hierarchy == HierarchyMode::Preserve) {
        // Reference actuals become names; the handle operands do not survive.
        auto actuals = referenceActuals(instance, attrs);
        if (failed(actuals))
          return failure();
        operands.clear();
        if (!actuals->empty())
          attrs.set("ref_actuals", *actuals);
      }
    }
    if (auto load = dyn_cast<ac::SourceLoadOp>(source)) {
      auto owner = resolveHandle(load.getState());
      if (failed(owner))
        return load.emitOpError("state handle must resolve to a local declaration");
      attrs.clear();
      attrs.set("state", reference(owner->operation));
      results = {load.getState().getType().getPayload()};
      operands.clear();
    }
    if (auto store = dyn_cast<ac::SourceStoreOp>(source)) {
      auto owner = resolveHandle(store.getState());
      if (failed(owner))
        return store.emitOpError("state handle must resolve to a local declaration");
      if (store.getIndices().size() > 1)
        return store.emitOpError("symbolic GFIR state updates require a rank-one index");
      attrs.set("state", reference(owner->operation));
      operands.erase(operands.begin());
    }
    if (auto call = dyn_cast<ac::SourceCallOp>(source)) {
      Operation *receiver = nullptr;
      std::optional<unsigned> formal;
      if (Value handle = call.getReceiver()) {
        auto owner = resolveHandle(handle);
        if (failed(owner))
          return call.emitOpError("call receiver has no static GFIR symbol");
        receiver = owner->operation;
        formal = owner->formal;
      }
      if (isa_and_nonnull<ac::SourceQueueOp, ac::SourceMemoryOp>(receiver)) {
        auto operations =
            materializeStructuredResourceCall(call, *receiver, package);
        if (failed(operations))
          return failure();
        Operation *copy = operations->back();
        for (auto [oldResult, newResult] :
             llvm::zip(source.getResults(), copy->getResults()))
          mapping.map(oldResult, newResult);
        return insertPrefixes(*operations, destination, copy);
      }
      attrs.clear();
      if (formal) {
        // A borrowed instance is scheduled by its owner, never by the borrower.
        if (!call.getInterfaceAttr())
          return call.emitOpError("a module reference cannot be evaluated as a graph");
        attrs.set("ref_receiver", FlatSymbolRefAttr::get(formals[*formal].name));
      } else if (receiver) {
        attrs.set("receiver", reference(receiver));
      }
      if (auto interface = call.getInterfaceAttr())
        attrs.set("interface", interface);
      operands.assign(call.getInputs().begin(), call.getInputs().end());
      if (hierarchy == HierarchyMode::Default &&
          failed(appendCallCaptures(call, operands)))
        return failure();
    }
    if (isa<ac::SourceRuleOp, ac::SourceMethodOp>(source)) {
      if (failed(bindDataCaptures(source, operands, attrs, builder)))
        return failure();
    }
    if (isa<ac::SourceEffectOp>(source)) {
      for (StringRef name : {"check_id", "observation_id", "location"})
        attrs.erase(name);
    }
    if (guardYield) {
      results.clear();
      auto control = attrs.get("ac.authored_control");
      attrs.clear();
      if (control)
        attrs.set("ac.authored_control", control);
    }
    state.addOperands(operands);
    state.addTypes(results);
    state.addAttributes(attrs.getAttrs());
    bool guarded = isa<ac::SourceRuleOp, ac::SourceMethodOp>(source) &&
                   source.getNumRegions() == 2;
    for (unsigned index = 0; index < source.getNumRegions(); ++index)
      if (!guarded || index != 1)
        state.addRegion();
    Operation *copy = Operation::create(state);
    if (failed(cloneRegions(source, *copy, guarded))) {
      copy->destroy();
      return failure();
    }
    if (auto load = dyn_cast<ac::SourceLoadOp>(source)) {
      auto projected = projectLoad(load, copy, destination);
      if (failed(projected))
        return failure();
      copy = *projected;
    }
    for (auto [oldResult, newResult] :
         llvm::zip(source.getResults(), copy->getResults()))
      mapping.map(oldResult, newResult);
    return copy;
  }

private:
  // Default links transport Method captures as extra call arguments.
  // Hierarchy links bind them on the Method's receiver instead.
  FailureOr<SmallVector<Value>> callCaptures(ac::SourceCallOp call) {
    auto interface = call.getInterfaceAttr();
    if (!interface)
      return SmallVector<Value>{};
    if (call.getSelf()) {
      auto method = ac::findSourceMethod(call->getParentOfType<ac::SourceModuleOp>(),
                                    interface);
      if (method)
        return dataCaptures(*method);
      return SmallVector<Value>{};
    }
    auto owner = resolveHandle(call.getReceiver());
    if (failed(owner))
      return failure();
    auto instance = dyn_cast<ac::SourceInstanceOp>(owner->operation);
    if (!instance)
      return SmallVector<Value>{};
    auto module = dyn_cast_or_null<ac::SourceModuleOp>(modules.lookup(instance.getCallee()));
    auto method = module ? ac::findSourceMethod(module, interface) : ac::SourceMethodOp{};
    if (!method)
      return SmallVector<Value>{};
    auto captures = dataCaptures(*method);
    if (failed(captures) || captures->empty())
      return captures;

    // The graph already has exactly one structural binding for this instance.
    // Forward its actual inputs or outputs into the Method's ordered caller.
    ac::SourceCallOp binding;
    for (auto *user : instance.getHandle().getUsers()) {
      if (failed(captureBudget.debit(1, call)))
        return failure();
      auto evaluation = dyn_cast<ac::SourceCallOp>(user);
      if (!evaluation || evaluation.getInterfaceAttr() ||
          evaluation.getReceiver() != instance.getHandle())
        continue;
      if (binding)
        return call.emitOpError("Method receiver has multiple structural bindings");
      binding = evaluation;
    }
    if (!binding)
      return call.emitOpError("Method receiver is missing its structural binding");

    Block &graph = module.getBody().front();
    auto outputs = cast<ac::SourceYieldOp>(graph.back()).getOperands();
    SmallVector<Value> actuals;
    for (Value value : *captures) {
      if (auto argument = dyn_cast<BlockArgument>(value);
          argument && argument.getOwner() == &graph) {
        unsigned index = llvm::count_if(
            graph.getArguments().take_front(argument.getArgNumber()),
            [](BlockArgument prior) { return !isa<ac::ModuleRefType>(prior.getType()); });
        if (index >= binding.getInputs().size())
          return call.emitOpError("Method capture is missing its bound input");
        actuals.push_back(binding.getInputs()[index]);
      } else {
        auto output = llvm::find(outputs, value);
        if (output == outputs.end())
          return call.emitOpError("cross-instance Method data capture must be a bound graph input or output");
        actuals.push_back(binding.getOutputs()[output - outputs.begin()]);
      }
    }
    return actuals;
  }

  FailureOr<SmallVector<Value>> dataCaptures(Operation &owner) {
    if (auto found = capturedValues.find(&owner); found != capturedValues.end())
      return found->second;
    if (activeCaptures.size() == 256 || !activeCaptures.insert(&owner).second)
      return owner.emitOpError("recursive or excessively nested Method capture");
    auto leave = llvm::scope_exit([&] { activeCaptures.erase(&owner); });
    ValueRange direct = isa<ac::SourceRuleOp>(owner)
                            ? ValueRange(cast<ac::SourceRuleOp>(owner).getCaptures())
                            : ValueRange(cast<ac::SourceMethodOp>(owner).getCaptures());
    llvm::SetVector<Value> values;
    for (Value value : direct)
      if (!isStructuredHandle(value.getType()))
        values.insert(value);
    if (hierarchy == HierarchyMode::Default &&
        owner.walk([&](ac::SourceCallOp call) {
          auto inherited = callCaptures(call);
          if (failed(inherited))
            return WalkResult::interrupt();
          if (inherited->empty())
            return WalkResult::advance();
          if (failed(captureBudget.debit(1 + inherited->size(), call)))
            return WalkResult::interrupt();
          values.insert(inherited->begin(), inherited->end());
          return WalkResult::advance();
        }).wasInterrupted())
      return failure();
    auto result = values.takeVector();
    capturedValues.try_emplace(&owner, result.begin(), result.end());
    return SmallVector<Value>(result.begin(), result.end());
  }

  LogicalResult bindDataCaptures(Operation &owner, SmallVectorImpl<Value> &operands,
                                 NamedAttrList &attrs, Builder &builder) {
    auto captures = dataCaptures(owner);
    if (failed(captures))
      return failure();
    auto signature = cast<FunctionType>(
        owner.getAttrOfType<TypeAttr>("function_type").getValue());
    SmallVector<Type> signatureInputs;
    if (isa<ac::SourceMethodOp>(owner)) {
      attrs.erase("argument_names");
      attrs.erase("argument_kinds");
      attrs.erase("sym_visibility");
      attrs.erase("result_kinds");
      if (hierarchy == HierarchyMode::Preserve) {
        operands.assign(captures->begin(), captures->end());
        return success();
      }
      llvm::append_range(signatureInputs, signature.getInputs());
      operands.clear();
    } else {
      attrs.erase("template");
      operands.assign(captures->begin(), captures->end());
    }
    llvm::append_range(signatureInputs, ValueRange(*captures).getTypes());
    attrs.set("function_type",
              TypeAttr::get(builder.getFunctionType(signatureInputs, signature.getResults())));
    return success();
  }

  LogicalResult appendCallCaptures(ac::SourceCallOp call,
                                   SmallVectorImpl<Value> &operands) {
    auto captures = callCaptures(call);
    if (failed(captures))
      return failure();
    if (captures->empty())
      return success();
    Operation *caller = call->getParentOfType<ac::SourceRuleOp>();
    if (!caller)
      caller = call->getParentOfType<ac::SourceMethodOp>();
    auto bindings = captureArguments.find(caller);
    if (bindings == captureArguments.end())
      return call.emitOpError("Method data capture requires an ordered caller");
    for (Value capture : *captures) {
      Value argument = bindings->second.lookup(capture);
      if (!argument)
        return call.emitOpError("unbound Method capture at the call site");
      operands.push_back(argument);
    }
    return success();
  }

  FailureOr<ReferenceTarget> resolveHandle(Value handle) {
    while (auto argument = dyn_cast<BlockArgument>(handle)) {
      Operation *owner = argument.getOwner()->getParentOp();
      unsigned ordinal = argument.getArgNumber();
      if (auto rule = dyn_cast<ac::SourceRuleOp>(owner)) {
        if (ordinal >= rule.getCaptures().size())
          return failure();
        handle = rule.getCaptures()[ordinal];
      } else if (auto method = dyn_cast<ac::SourceMethodOp>(owner)) {
        unsigned arguments = method.getFunctionType().getNumInputs();
        if (ordinal < arguments || ordinal - arguments >= method.getCaptures().size())
          return failure();
        handle = method.getCaptures()[ordinal - arguments];
      } else if (hierarchy != HierarchyMode::Preserve ||
                 !formalOrdinals.contains(handle)) {
        return failure();
      } else {
        break; // An entry argument of the cloned module: a reference formal.
      }
    }
    if (auto formal = formalOrdinals.find(handle); formal != formalOrdinals.end())
      return ReferenceTarget{nullptr, formal->second};
    Operation *definition = handle.getDefiningOp();
    if (!definition || !SymbolTable::getSymbolName(definition))
      return failure();
    return ReferenceTarget{definition, std::nullopt};
  }

  // A hierarchy link keeps reference formals out of the data signature.
  LogicalResult referenceFormals(ac::SourceModuleOp module, NamedAttrList &attrs) {
    formals.clear();
    formalOrdinals.clear();
    Builder builder(context);
    auto names = module.getInputNamesAttr();
    SmallVector<Type> inputs;
    SmallVector<Attribute> inputNames, rows;
    for (BlockArgument argument : module.getBody().front().getArguments()) {
      auto reference = dyn_cast<ac::ModuleRefType>(argument.getType());
      if (argument.getArgNumber() >= names.size())
        return module.emitOpError("module input has no port name");
      auto name = cast<StringAttr>(names[argument.getArgNumber()]);
      if (!reference) {
        inputs.push_back(argument.getType());
        inputNames.push_back(name);
        continue;
      }
      // Integer specialization is decided per instance; a formal's type
      // cannot name one specialization.
      auto definition = dyn_cast_if_present<ac::SourceModuleOp>(
          modules.lookup(reference.getModule().getValue()));
      auto parameters = definition ? definition.getParametersAttr() : ArrayAttr();
      if (parameters && !parameters.empty())
        return module.emitOpError("module reference formal ")
               << name.getValue() << " accepts a module with integer parameters, "
                  "which a reference cannot bind";
      formalOrdinals[argument] = unsigned(rows.size());
      formals.push_back({name, reference.getModule()});
      rows.push_back(builder.getDictionaryAttr({
          builder.getNamedAttr("name", name),
          builder.getNamedAttr("target", reference.getModule())}));
    }
    attrs.set("function_type", TypeAttr::get(builder.getFunctionType(
        inputs, module.getFunctionType().getResults())));
    attrs.set("input_names", builder.getArrayAttr(inputNames));
    if (!rows.empty())
      attrs.set("ref_formals", builder.getArrayAttr(rows));
    return success();
  }

  // A reference is a static name. Anything that computes, stores or forwards
  // one as data has no hierarchy representation.
  LogicalResult verifyStaticReferences(ac::SourceModuleOp module) {
    auto refuse = [&](Operation *op) {
      op->emitOpError("a module reference must stay a static formal or "
                      "instance: it cannot be computed, stored or passed as data");
      return WalkResult::interrupt();
    };
    auto isReference = [](Value value) {
      return isa<ac::ModuleRefType>(value.getType());
    };
    return module->walk([&](Operation *op) -> WalkResult {
      // An instance yields its own handle and takes references as actuals.
      if (op == module.getOperation() || isa<ac::SourceInstanceOp>(op))
        return WalkResult::advance();
      for (auto [index, operand] : llvm::enumerate(op->getOpOperands()))
        if (isReference(operand.get()) &&
            !(isa<ac::SourceRuleOp, ac::SourceMethodOp>(op) ||
              (isa<ac::SourceCallOp>(op) && index == 0 &&
               cast<ac::SourceCallOp>(op).getReceiver())))
          return refuse(op);
      for (Value result : op->getResults())
        if (isReference(result))
          return refuse(op);
      // Only the capture arguments of an ordered body may carry a reference.
      for (Region &region : op->getRegions())
        for (Block &block : region)
          for (BlockArgument argument : block.getArguments())
            if (isReference(argument) && !isa<ac::SourceRuleOp, ac::SourceMethodOp>(op))
              return refuse(op);
      return WalkResult::advance();
    }).wasInterrupted()
               ? failure()
               : success();
  }

  // An instance takes one actual per reference formal of its callee: a
  // formal of this module that is forwarded, or a declared instance.
  FailureOr<ArrayAttr> referenceActuals(ac::SourceInstanceOp instance, NamedAttrList &attrs) {
    struct CalleeFormal { Type type; StringAttr name; };
    SmallVector<CalleeFormal> accepted;
    auto definition = dyn_cast_if_present<ac::SourceModuleOp>(
        modules.lookup(instance.getCallee()));
    if (definition) {
      auto names = definition.getInputNamesAttr();
      for (BlockArgument argument : definition.getBody().front().getArguments())
        if (isa<ac::ModuleRefType, ac::QueueType>(argument.getType()))
          accepted.push_back({argument.getType(),
                              cast<StringAttr>(names[argument.getArgNumber()])});
    }
    auto params = instance.getParams();
    if (params.size() != accepted.size())
      return instance.emitOpError(
          "instance reference actuals must match the callee's reference formals");
    Builder builder(context);
    SmallVector<Attribute> rows;
    NamedAttrList endpoints;
    for (auto [actual, formal] : llvm::zip(params, accepted)) {
      if (auto queue = dyn_cast<ac::QueueType>(formal.type)) {
        auto fifo = actual.getDefiningOp<ac::SourceQueueOp>();
        if (!fifo || !fifo->hasAttr("ac.async_fifo") ||
            !ac::areEquivalentHardwareTypes(fifo.getElement(), queue.getPayload()))
          return instance.emitOpError("AsyncFIFO requires a System allocation with matching payload");
        endpoints.set(formal.name, reference(fifo));
        continue;
      }
      if (actual.getType() != formal.type)
        return instance.emitOpError(
            "instance reference actual does not accept the callee formal's module type");
      DictionaryAttr row;
      if (auto ordinal = formalOrdinals.find(actual); ordinal != formalOrdinals.end()) {
        row = builder.getDictionaryAttr({
            builder.getNamedAttr("formal", formal.name),
            builder.getNamedAttr("kind", builder.getStringAttr("forwarded_formal")),
            builder.getNamedAttr("symbol",
                                 FlatSymbolRefAttr::get(formals[ordinal->second].name))});
      } else if (auto local = actual.getDefiningOp<ac::SourceInstanceOp>()) {
        row = builder.getDictionaryAttr({
            builder.getNamedAttr("formal", formal.name),
            builder.getNamedAttr("kind", builder.getStringAttr("local_instance")),
            builder.getNamedAttr("symbol", reference(local))});
      } else {
        return instance.emitOpError("instance reference actual must be a reference "
                                    "formal or a declared instance of this module");
      }
      rows.push_back(row);
    }
    if (!endpoints.empty())
      attrs.set("ac.async_bindings", endpoints.getDictionary(context));
    return builder.getArrayAttr(rows);
  }

  FlatSymbolRefAttr reference(Operation *op) {
    return FlatSymbolRefAttr::get(SymbolTable::getSymbolName(op));
  }

  Operation *insertPrefixes(ArrayRef<Operation *> operations, Block *destination,
                            Operation *last) {
    for (Operation *prefix : operations.drop_back()) {
      destination->push_back(prefix);
      for (Value value : prefix->getResults())
        mapping.map(value, value);
    }
    return last;
  }

  FailureOr<Operation *> projectLoad(ac::SourceLoadOp load, Operation *read,
                                    Block *destination) {
    SmallVector<Operation *> chain{read};
    auto refuse = [&]() -> FailureOr<Operation *> {
      for (auto *op : llvm::reverse(chain))
        op->destroy();
      return load.emitOpError("cannot project the state path into symbolic GFIR");
    };
    Type type = read->getResult(0).getType();
    if (auto fields = load.getFieldsAttr()) {
      for (Attribute raw : fields) {
        auto record = dyn_cast<ac::StructType>(type);
        auto declaration = record ? declarations.lookup<ac::StructOp>(
                                        record.getName().getValue())
                                  : ac::StructOp{};
        if (!declaration)
          return refuse();
        auto field = fieldIndex.lookup(declaration, dyn_cast<StringAttr>(raw),
                                       load);
        if (failed(field) || !*field)
          return refuse();
        type = (*field)->declaredType;
        OperationState state(load.getLoc(), ac::StructGetOp::getOperationName());
        state.addOperands(chain.back()->getResult(0));
        state.addTypes(type);
        state.addAttribute("field", raw);
        chain.push_back(Operation::create(state));
      }
    }
    if (!load.getIndices().empty()) {
      auto table = dyn_cast<ac::TableType>(type);
      if (!table || load.getIndices().size() != 1 || table.getShape().size() != 1)
        return refuse();
      OperationState state(load.getLoc(), ac::TableGetOp::getOperationName());
      state.addOperands({chain.back()->getResult(0), load.getIndices().front()});
      Builder builder(context);
      state.addTypes({table.getElementType(), ac::BitsType::get(
          context, ac::MathIntAttr::get(context, llvm::APSInt::getUnsigned(1)))});
      chain.push_back(Operation::create(state));
    }
    return insertPrefixes(chain, destination, chain.back());
  }

  Block *cloneBlockArguments(Block &source, Region &destination) {
    auto *block = new Block();
    destination.push_back(block);
    Operation *owner = source.getParentOp();
    auto method = dyn_cast<ac::SourceMethodOp>(owner);
    auto rule = dyn_cast<ac::SourceRuleOp>(owner);
    unsigned explicitArguments = method ? method.getFunctionType().getNumInputs()
                                        : rule ? 0 : source.getNumArguments();
    for (BlockArgument argument : source.getArguments().take_front(explicitArguments))
      // A reference formal is a name, not a graph value.
      if (hierarchy != HierarchyMode::Preserve ||
          !isa<ac::ModuleRefType>(argument.getType()))
        mapping.map(argument, block->addArgument(argument.getType(), argument.getLoc()));
    if (method || rule) {
      auto &arguments = captureArguments[owner];
      for (Value capture : capturedValues.find(owner)->second) {
        auto argument = block->addArgument(capture.getType(), capture.getLoc());
        arguments.try_emplace(capture, argument);
        mapping.map(argument, argument);
      }
      ValueRange direct = method ? ValueRange(method.getCaptures())
                                 : ValueRange(rule.getCaptures());
      for (auto [argument, capture] :
           llvm::zip_equal(source.getArguments().drop_front(explicitArguments), direct))
        if (Value actual = arguments.lookup(capture))
          mapping.map(argument, actual);
    }
    return block;
  }

  LogicalResult appendBlock(Block &source, Block &destination, bool guard = false) {
    for (Operation &op : source) {
      // The root allocation is recorded once in the System channel table.
      if (isa<ac::SourceQueueOp>(op) && op.hasAttr("ac.async_fifo")) {
        if (!source.getParentOp()->hasAttr("ac.clock_rates") ||
            llvm::any_of(op.getUsers(), [](Operation *use) {
              return !isa<ac::SourceInstanceOp>(use);
            }))
          return op.emitOpError("AsyncFIFO must bind direct children of a clocked System");
        continue;
      }
      auto copy = clone(op, &destination, guard && op.hasTrait<OpTrait::IsTerminator>());
      if (failed(copy))
        return failure();
      destination.push_back(*copy);
    }
    return success();
  }

  LogicalResult remapBlock(Block &block) {
    for (Operation &op : block)
      for (OpOperand &operand : op.getOpOperands()) {
        Value mapped = mapping.lookupOrNull(operand.get());
        if (!mapped)
          return op.emitOpError("operand is outside the selected definition closure");
        operand.set(mapped);
      }
    return success();
  }

  LogicalResult cloneRegions(Operation &source, Operation &copy, bool guarded) {
    if (guarded) {
      Block &body = source.getRegion(0).front();
      Block &guard = source.getRegion(1).front();
      Block *destination = cloneBlockArguments(body, copy.getRegion(0));
      if (guard.getNumArguments() != body.getNumArguments())
        return source.emitOpError("guard arguments differ from body arguments");
      for (auto [argument, original] : llvm::zip(guard.getArguments(), body.getArguments()))
        if (Value mapped = mapping.lookupOrNull(original))
          mapping.map(argument, mapped);
      if (failed(appendBlock(guard, *destination, true)) ||
          failed(appendBlock(body, *destination)))
        return failure();
      return remapBlock(*destination);
    }
    for (auto [oldRegion, newRegion] :
         llvm::zip(source.getRegions(), copy.getRegions())) {
      for (Block &block : oldRegion)
        cloneBlockArguments(block, newRegion);
      for (auto [oldBlock, newBlock] :
           llvm::zip(oldRegion, newRegion))
        if (failed(appendBlock(oldBlock, newBlock)))
          return failure();
      for (Block &block : newRegion)
        if (failed(remapBlock(block)))
          return failure();
    }
    return success();
  }

  ModuleOp package;
  MLIRContext *context;
  IRMapping &mapping;
  const llvm::StringMap<Operation *> &modules;
  const analysis::DeclarationIndex &declarations;
  analysis::FieldIndex &fieldIndex;
  HierarchyMode hierarchy;
  // Reference formals of the module being cloned, by ordinal.
  struct ReferenceFormal { StringAttr name; FlatSymbolRefAttr target; };
  SmallVector<ReferenceFormal> formals;
  DenseMap<Value, unsigned> formalOrdinals;
  ac::detail::SourceCheckBudget captureBudget{ac::HardwareSourceCheckLimits{}};
  DenseSet<Operation *> activeCaptures;
  DenseMap<Operation *, SmallVector<Value>> capturedValues;
  DenseMap<Operation *, DenseMap<Value, Value>> captureArguments;
};

class Linker {
public:
  Linker(ArrayRef<StructuredLinkUnit> units, ac::detail::EmitError emitError,
         HierarchyMode hierarchy = HierarchyMode::Default)
      : units(units), emitError(emitError), hierarchy(hierarchy),
        context(units.front().body->getContext()), builder(context) {}

  LogicalResult verifyOnly() { return admit(/*requireOwningDefinitions=*/false); }

  FailureOr<OwningOpRef<ModuleOp>> run(StringRef top, StringRef resetSemantics,
                                      DictionaryAttr parameterOverrides,
                                      StringRef execution) {
    if (resetSemantics != "strict" && resetSemantics != "if_one")
      return emitError() << "reset semantics must be strict or if_one";
    if (failed(admit(/*requireOwningDefinitions=*/true)))
      return failure();

    StringRef rootName = top;
    if (rootName.consume_front("@")) {
      std::string spelling = ("@" + rootName).str();
      auto parsed = dyn_cast_or_null<FlatSymbolRefAttr>(
          parseAttribute(spelling, context));
      if (!parsed)
        return emitError() << "invalid structured link root: " << top;
      rootName = parsed.getValue();
    }
    auto root = modules_.find(rootName);
    if (root == modules_.end())
      return emitError() << "no supplied Source ACIR unit provides @" << rootName;
    auto entry = cast<ac::SourceModuleOp>(root->second);
    // A hierarchy link proves writes on the selected instances in GFIR.
    // Unreachable definitions have no transactions in this design.
    if (hierarchy == HierarchyMode::Preserve)
      return buildSelection(entry, resetSemantics, parameterOverrides, execution);

    // Hardware links also validate potential writers outside the selection.
    // Preserve their original declarations before specializing the root.
    auto supplied = modules_;
    auto result = buildSelection(entry, resetSemantics, parameterOverrides, execution);
    if (failed(result))
      return failure();
    if (failed(validateUnselectedWrites(supplied, resetSemantics, **result)))
      return failure();
    return result;
  }

private:
  LogicalResult selectExecution(ModuleOp package, StringRef execution) {
    if (execution.empty())
      return success();
    auto model = package->getAttrOfType<DictionaryAttr>("gfir.execution_model");
    auto profile = model ? model.getAs<StringAttr>("profile") : StringAttr();
    if (!profile || (profile.getValue() != "clocked_fixedpoint_v1" &&
                     profile.getValue() != "request_response_v1"))
      return emitError() << "structured execution selection requires a checked model";
    package->setAttr("gfir.execution_selection", builder.getStringAttr(execution));
    return success();
  }

  // A validation root shares the already admitted source declarations. Its
  // specialization, closure and GFIR are private to that root.
  Linker(const Linker &admitted,
         const llvm::StringMap<Operation *> &supplied)
      : units(admitted.units), emitError(admitted.emitError),
        hierarchy(admitted.hierarchy),
        context(admitted.context), builder(context), modules_(supplied),
        functions_(admitted.functions_), declarations_(admitted.declarations_),
        storageImports_(admitted.storageImports_),
        operationOwners_(admitted.operationOwners_), sourceSites_(admitted.sourceSites_),
        constantSymbols_(admitted.constantSymbols_), admittedOwners_(admitted.admittedOwners_) {}

  FailureOr<OwningOpRef<ModuleOp>>
  buildSelection(ac::SourceModuleOp entry, StringRef resetSemantics,
                 DictionaryAttr parameterOverrides, StringRef execution) {
    root_ = entry;
    if (root_->hasAttr("ac.clock_rates") && hierarchy != HierarchyMode::Preserve)
      return root_.emitOpError("clock schedules require behavioral --preserve-hierarchy linking");
    if (llvm::any_of(root_.getFunctionType().getInputs(),
                     [](Type type) { return isa<ac::ModuleRefType, ac::QueueType>(type); }))
      return root_.emitOpError("structured root has unbound instance parameters");
    auto sourceUnit = root_->getParentOfType<ModuleOp>();
    if (failed(specializeRoot(parameterOverrides)))
      return failure();
    if (auto model = root_.getExecutionModelAttr(); model && model.get("worker")) {
      auto projected = projectStructuredRequests(root_, sourceUnit, modules_, execution);
      if (failed(projected))
        return failure();
      operationOwners_[projected->get()] = operationOwners_.lookup(root_);
      if (auto sites = sourceSites_.lookup(root_))
        sourceSites_[projected->get()] = sites;
      modules_[root_.getSymName()] = projected->get();
      projectedRoot_ = std::move(*projected);
      root_ = projectedRoot_.get();
    }
    request(root_);

    for (size_t index = 0; index < worklist_.size(); ++index)
      if (failed(collect(worklist_[index])))
        return failure();
    if (failed(validateClosure()))
      return failure();
    if (failed(buildPackage(resetSemantics)) ||
        failed(selectExecution(*package_, execution)))
      return failure();
    return std::move(package_);
  }

  LogicalResult validateUnselectedWrites(
      const llvm::StringMap<Operation *> &supplied, StringRef resetSemantics,
      ModuleOp selectedPackage) {
    SmallVector<ac::SourceModuleOp> candidates;
    for (auto &entry : supplied) {
      auto module = cast<ac::SourceModuleOp>(entry.getValue());
      auto kind = module.getRootKindAttr();
      if (selected_.contains(module) || (kind && kind.getValue() == "system") ||
          llvm::any_of(module.getFunctionType().getInputs(),
                       [](Type type) { return isa<ac::ModuleRefType, ac::QueueType>(type); }))
        continue;
      if (auto parameters = module.getParametersAttr(); parameters &&
          llvm::any_of(parameters, [](Attribute parameter) {
            return !cast<DictionaryAttr>(parameter).get("default");
          }))
        continue;
      if (mayShareStructuredState(module))
        candidates.push_back(module);
    }
    llvm::sort(candidates, [](ac::SourceModuleOp left, ac::SourceModuleOp right) {
      return left.getSymName() < right.getSymName();
    });
    if (candidates.empty())
      return success();
    // Private proof closures share the same work budget as the selected one.
    // None of their expanded operations enter the published GFIR.
    ac::detail::SourceCheckBudget budget(ac::HardwareSourceCheckLimits{});
    if (failed(acir::detail::materializeStructuredHardware(selectedPackage, &budget)))
      return failure();
    DenseSet<Operation *> verified;
    for (ac::SourceModuleOp module : candidates) {
      if (verified.contains(module))
        continue;
      Linker validation(*this, supplied);
      auto program = validation.buildSelection(module, resetSemantics, {}, {});
      if (failed(program) ||
          failed(acir::detail::materializeStructuredHardware(**program, &budget)))
        return failure();
      for (Operation *definition : validation.selected_)
        if (auto checked = dyn_cast<ac::SourceModuleOp>(definition);
            checked && supplied.lookup(checked.getSymName()) == definition)
          verified.insert(definition);
    }
    return success();
  }

  // Specialization edits only clones. Keep one analysis per original unit,
  // with stable references across recursive insertion of other units.
  using SourceAnalyses = std::map<Operation *, ac::HardwareAnalysis>;

  LogicalResult specializeRoot(DictionaryAttr overrides) {
    if ((!overrides || overrides.empty()) &&
        llvm::none_of(modules_, [](auto &entry) {
          auto parameters = cast<ac::SourceModuleOp>(entry.second).getParametersAttr();
          return parameters && !parameters.empty();
        }))
      return success();

    specializedRootBody_ = OwningOpRef<ModuleOp>(ModuleOp::create(root_.getLoc()));
    originalModules_ = modules_;
    specializationBudget_.setPhase("structured integer specialization");
    SourceAnalyses analyses;
    auto specialized = specializeModule(root_, {}, {}, overrides, root_, analyses);
    if (failed(specialized))
      return failure();
    stripStructuredProvenance(*specializedRootBody_);
    root_ = *specialized;
    return success();
  }

  // Group all references with the same bound integer values under one
  // definition in the closed GFIR. The selected root keeps its public symbol.
  FailureOr<ac::SourceModuleOp>
  specializeModule(ac::SourceModuleOp source, ArrayAttr actuals,
                   const ac::HardwareBindings &parent, DictionaryAttr overrides,
                   Operation *site, SourceAnalyses &analyses) {
    if (!activeSpecializations_.insert(source).second)
      return site->emitOpError("module instance graph is cyclic");
    auto leave = llvm::make_scope_exit(
        [&] { activeSpecializations_.erase(source); });
    if (failed(specializationBudget_.debit(1, site)))
      return failure();

    auto parameters = source.getParametersAttr();
    if (actuals && actuals.size() != (parameters ? parameters.size() : 0))
      return site->emitOpError("integer instance parameter arity mismatch");
    auto sourceUnit = source->getParentOfType<ModuleOp>();
    const auto &analysis =
        analyses.try_emplace(sourceUnit.getOperation(), sourceUnit).first->second;
    const analysis::ParameterList formals{parameters, {}};
    analysis::ParameterArguments arguments = overrides;
    if (actuals)
      arguments = analysis::ParameterList{actuals, {}};
    auto bindInteger = [&](analysis::IntegerArgument arg)
        -> FailureOr<Attribute> {
      auto evaluated = analysis.evaluateStatic(arg.value, arg.scope, site);
      if (failed(evaluated))
        return failure();
      if (!isa<ac::MathIntAttr>(*evaluated))
        return source.emitOpError("integer parameter requires a static integer ")
               << arg.name;
      return *evaluated;
    };
    auto bound = analysis::bindParameters(
        source, formals, arguments, actuals ? &parent : nullptr,
        [&] { return source.emitOpError(); }, bindInteger, /*resolveType=*/{},
        {.missingInteger = "missing required integer parameter",
         .unknownName = "unknown integer root parameter"});
    if (failed(bound))
      return failure();
    const auto &bindings = *bound;
    auto boundValues =
        analysis::orderedParameters(context, formals, bindings).integers;
    auto key = std::make_pair(source.getOperation(), Attribute(boundValues));
    if (ac::SourceModuleOp cached = specializations_.lookup(key))
      return cached;

    SmallVector<std::pair<ac::SourceInstanceOp, ac::SourceModuleOp>> children;
    for (auto instance : source.getBody().front().getOps<ac::SourceInstanceOp>()) {
      auto child = dyn_cast_or_null<ac::SourceModuleOp>(
          originalModules_.lookup(instance.getCallee()));
      if (!child)
        return instance.emitOpError("no supplied Source ACIR unit provides @")
               << instance.getCallee();
      auto staticArguments =
          instance->getAttrOfType<ArrayAttr>("integer_actuals");
      auto selected = specializeModule(child, staticArguments, bindings, {},
                                       instance, analyses);
      if (failed(selected))
        return failure();
      if (*selected != child || staticArguments)
        children.emplace_back(instance, *selected);
    }
    if (boundValues.empty() && children.empty()) {
      specializations_.try_emplace(key, source);
      return source;
    }

    IRMapping mapping;
    Operation *copy = source->clone(mapping);
    specializedRootBody_->getBody()->push_back(copy);
    copy->removeAttr("parameters");
    if (source != root_ && !boundValues.empty()) {
      std::string symbol;
      do {
        symbol = (Twine(source.getSymName()) + "__pyc_int_" +
                  Twine(nextIntegerSpecialization_++)).str();
      } while (modules_.contains(symbol));
      SymbolTable::setSymbolName(copy, builder.getStringAttr(symbol));
    }
    LogicalResult status = success();
    AttrTypeReplacer replacer;
    replacer.addReplacement(
        [&](ac::StaticExprAttr expression) -> std::optional<Attribute> {
          Attribute bound = analysis.substituteAttribute(expression, bindings);
          return bound != expression ? std::optional<Attribute>(bound)
                                     : std::nullopt;
        });
    replacer.addReplacement([&](Type type) -> std::optional<Type> {
      if (!isa<ac::BitsType, ac::TableType>(type))
        return std::nullopt;
      auto bound = analysis.resolveType(type, bindings, source);
      if (failed(bound)) {
        status = failure();
        return std::nullopt;
      }
      return *bound != type ? std::optional<Type>(*bound) : std::nullopt;
    });
    replacer.recursivelyReplaceElementsIn(copy, /*replaceAttrs=*/true,
                                          /*replaceLocs=*/false,
                                          /*replaceTypes=*/true);
    if (failed(status))
      return failure();
    auto checked = copy->walk([&](ac::BitsExtractOp boundary) {
      if (!boundary->hasAttr("ac.exact_width"))
        return WalkResult::advance();
      auto input = analysis.getPackedWidth(boundary.getInput().getType(), {},
                                           boundary);
      auto output = analysis.getPackedWidth(boundary.getResult().getType(), {},
                                            boundary);
      if (failed(input) || failed(output))
        return WalkResult::interrupt();
      if (*input != *output) {
        boundary.emitOpError("bound Bits widths disagree at an exact boundary");
        return WalkResult::interrupt();
      }
      boundary->removeAttr("ac.exact_width");
      return WalkResult::advance();
    });
    if (checked.wasInterrupted())
      return failure();
    for (auto [instance, child] : children) {
      auto occurrence = cast<ac::SourceInstanceOp>(mapping.lookup(instance.getOperation()));
      auto callee = FlatSymbolRefAttr::get(context, child.getSymName());
      occurrence->setAttr("callee", callee);
      occurrence->removeAttr("integer_actuals");
      occurrence.getHandle().setType(ac::ModuleRefType::get(context, callee));
    }
    if (!children.empty())
      retypeSpecializedCalls(cast<ac::SourceModuleOp>(copy));
    operationOwners_[copy] = operationOwners_.lookup(source);
    if (auto sites = sourceSites_.lookup(source))
      sourceSites_[copy] = sites;
    auto variant = cast<ac::SourceModuleOp>(copy);
    modules_[variant.getSymName()] = variant;
    specializations_.try_emplace(key, variant);
    return variant;
  }

  void retypeSpecializedCalls(ac::SourceModuleOp module) {
    auto retypeCaptures = [&](auto callable, unsigned explicitInputs) {
      for (auto [index, capture] : llvm::enumerate(callable.getCaptures())) {
        unsigned argument = explicitInputs + index;
        callable.getBody().front().getArgument(argument).setType(capture.getType());
        if (!callable.getGuard().empty())
          callable.getGuard().front().front().getArgument(argument).setType(
              capture.getType());
      }
    };
    for (Operation &op : module.getBody().front()) {
      if (auto rule = dyn_cast<ac::SourceRuleOp>(op)) {
        retypeCaptures(rule, 0);
        rule->setAttr("function_type", TypeAttr::get(FunctionType::get(
            context, rule.getCaptures().getTypes(),
            rule.getFunctionType().getResults())));
      } else if (auto method = dyn_cast<ac::SourceMethodOp>(op)) {
        retypeCaptures(method, method.getFunctionType().getNumInputs());
      }
    }
    module.walk([&](ac::SourceCallOp call) {
      call->setAttr("function_type", TypeAttr::get(FunctionType::get(
          context, call->getOperandTypes(), call->getResultTypes())));
    });
  }

  LogicalResult admit(bool requireOwningDefinitions) {
    SmallVector<ModuleOp> headers;
    bool hasNamespaceImports = false;
    bool hasModuleContracts = false;
    for (StructuredLinkUnit unit : units) {
      if (!unit.body || !unit.header)
        return emitError() << "structured link requires body/interface pairs";
      if (failed(verifyEnvelope(unit.body, "implementation")) ||
          failed(verifyEnvelope(unit.header, "interface")) ||
          failed(verify(unit.body)) || failed(verify(unit.header)))
        return failure();
      auto owner = unit.body->getAttrOfType<DictionaryAttr>("ac.source_owner");
      bool compact = unit.body->hasAttr("ac.source.compact");
      if (!admittedOwners_.insert(owner).second)
        return unit.body.emitOpError("duplicate Source ACIR source owner in link input");
      auto expected = extractStructuredSourceInterface(unit.body);
      if (failed(expected))
        return failure();
      if (!OperationEquivalence::isEquivalentTo(
              (*expected)->getOperation(), unit.header.getOperation(),
              OperationEquivalence::IgnoreLocations))
        return unit.header.emitOpError(
            "Source ACIR interface is stale or differs from the body-derived interface. "
            "Rebuild the source unit.");
      auto interface =
          ac::verifyStructuredSourceInterfaceStructure(unit.header, emitError);
      if (failed(interface))
        return failure();
      hasNamespaceImports |= interface->interfaces.size() > 1 ||
                             !interface->importBindings.empty();
      if (Attribute raw = unit.header->getAttr(detail::moduleContractsAttr)) {
        auto contracts = dyn_cast<DictionaryAttr>(raw);
        if (!contracts)
          return unit.header.emitOpError("Source ACIR Module import contracts must be a dictionary");
        for (NamedAttribute record : contracts) {
          auto digest = dyn_cast<StringAttr>(record.getValue());
          if (!digest || digest.getValue().size() != 64 ||
              !llvm::all_of(digest.getValue(), [](char character) {
                return llvm::isDigit(character) ||
                       (character >= 'a' && character <= 'f');
              }))
            return unit.header.emitOpError("invalid Source ACIR Module import contract digest");
        }
        hasModuleContracts = true;
      }
      headers.push_back(unit.header);
      // Rich Source ACIR artifacts remain linkable alongside new compact units.
      if (requireOwningDefinitions && !unit.body->hasAttr("ac.source.compact")) {
        OwningOpRef<ModuleOp> compact(cast<ModuleOp>(unit.body->clone()));
        stripStructuredProvenance(*compact);
        unit.body = *compact;
        normalizedBodies_.push_back(std::move(compact));
      }
      if (Attribute rawSites = unit.body->getAttr(ac::detail::sourceSitesAttr)) {
        auto table = dyn_cast<ArrayAttr>(rawSites);
        if (!table)
          return unit.body.emitOpError("source provenance must be an array");
        SymbolTable symbols(unit.body);
        for (Attribute raw : table) {
          auto group = dyn_cast<ArrayAttr>(raw);
          auto definition = group && group.size() == 3
                                ? dyn_cast<FlatSymbolRefAttr>(group[0])
                                : FlatSymbolRefAttr();
          Operation *subject = definition ? symbols.lookup(definition.getValue())
                                          : nullptr;
          if (!isa_and_nonnull<ac::SourceModuleOp, ac::StructOp, ac::EnumOp>(subject) ||
              isImportSnapshot(subject) ||
              !sourceSites_.try_emplace(subject, group).second)
            return unit.body.emitOpError("invalid source provenance subject");
        }
      }
      for (Operation &op : unit.body.getBody()->getOperations()) {
        StringAttr name = SymbolTable::getSymbolName(&op);
        if (!name)
          return op.emitOpError("Source ACIR top-level declaration requires a symbol");
        operationOwners_[&op] = owner;
        if (auto module = dyn_cast<ac::SourceModuleOp>(op)) {
          if (failed(verifyAuthoredAssertions(module, owner, sourceSites_.lookup(&op),
                                             compact, authoredCheckBudget_)))
            return failure();
          if (!modules_.try_emplace(module.getSymName(), module).second)
            return module.emitOpError("duplicate module definition in link input");
        } else if (auto function = dyn_cast<func::FuncOp>(op)) {
          // Only the owning unit publishes a helper definition. A consumer
          // keeps an external import snapshot; those are resolved against the
          // definitions once every unit has been admitted.
          if (isImportSnapshot(&op))
            helperSnapshots_.push_back(function);
          else if (!functions_.try_emplace(function.getSymName(), function)
                       .second)
            return function.emitOpError(
                "duplicate helper definition in link input");
        } else if (isa<ac::StructOp, ac::EnumOp, ac::TypeAliasOp>(op)) {
          auto found = declarations_.find(name.getValue());
          if (found != declarations_.end()) {
            // A consumer retains an imported copy of a nominal declaration.
            // It must be the same declaration, modulo its import role.
            if (!OperationEquivalence::isEquivalentTo(
                    found->second, &op, OperationEquivalence::IgnoreLocations) &&
                !detail::sameDeclaration(found->second, &op))
              return op.emitOpError("conflicting nominal type declaration");
          }
          // Prefer the owning unit's definition over an imported copy, so
          // the package credits the unit that publishes the declaration.
          if (found == declarations_.end() || !isImportSnapshot(&op))
            declarations_[name.getValue()] = &op;
        } else if (auto constant = dyn_cast<ac::ConstantOp>(op)) {
          constantSymbols_.insert(
              FlatSymbolRefAttr::get(context, constant.getSymName()));
        } else if (auto imported = dyn_cast<ac::ModuleImportOp>(op)) {
          auto [existing, inserted] = storageImports_.try_emplace(imported.getSymName(), &op);
          if (!inserted &&
              !OperationEquivalence::isEquivalentTo(existing->second, &op,
                                                     OperationEquivalence::IgnoreLocations))
            return imported.emitOpError("conflicting explicit storage declaration");
        }
      }
    }
    if (requireOwningDefinitions && (hasNamespaceImports || hasModuleContracts)) {
      auto registry = SourceHeaderRegistry::create(context, headers, emitError);
      if (failed(registry))
        return failure();
      llvm::StringMap<std::string> digests;
      for (ModuleOp header : headers) {
        auto contracts = header->getAttrOfType<DictionaryAttr>(detail::moduleContractsAttr);
        if (!contracts)
          continue;
        for (NamedAttribute record : contracts) {
          StringRef name = record.getName().getValue();
          auto digest = digests.find(name);
          if (digest == digests.end()) {
            auto symbol = FlatSymbolRefAttr::get(context, name);
            Operation *declaration = registry->lookupDeclaration(symbol);
            if (!isa_and_nonnull<ac::SourceModuleImportOp>(declaration))
              return header.emitOpError()
                     << "Source ACIR Module import contract has no owning declaration: " << symbol;
            digest = digests.try_emplace(name,
                         detail::moduleContractDigest(declaration)).first;
          }
          if (digest->second != cast<StringAttr>(record.getValue()).getValue())
            return header.emitOpError()
                   << "Source ACIR Module import contract differs from its owning declaration: @"
                   << name << ". Rebuild the consumer source unit.";
        }
      }
    }
    // Every import snapshot must resolve to the owning definition of the
    // explicitly supplied units and equal it. A single published unit is
    // checked on its own, without the units it imports.
    if (requireOwningDefinitions)
      for (func::FuncOp snapshot : helperSnapshots_) {
        auto found = functions_.find(snapshot.getSymName());
        if (found == functions_.end())
          return snapshot.emitOpError(
              "import snapshot has no owning helper definition in link input");
        if (!detail::sameDeclaration(found->second, snapshot.getOperation()))
          return snapshot.emitOpError(
              "import snapshot differs from its owning helper definition");
      }
    return success();
  }

  void request(Operation *definition) {
    if (selected_.insert(definition).second)
      worklist_.push_back(definition);
  }

  LogicalResult requestModule(StringRef name, Operation &use) {
    auto found = modules_.find(name);
    if (found == modules_.end())
      return use.emitOpError() << "no supplied Source ACIR unit provides @" << name;
    if (auto role = cast<ac::SourceModuleOp>(found->second).getRootKindAttr();
        role && role.getValue() == "system")
      return use.emitOpError("a System is root-only and cannot be a structural child");
    request(found->second);
    return success();
  }

  LogicalResult requestFunction(StringRef name, Operation &use) {
    auto found = functions_.find(name);
    if (found == functions_.end())
      return use.emitOpError() << "no supplied Source ACIR unit provides helper @" << name;
    request(found->second);
    return success();
  }

  LogicalResult collect(Operation *definition) {
    LogicalResult status = success();
    auto nominal = [&](StringRef name) {
      auto found = declarations_.find(name);
      if (found == declarations_.end()) {
        status = definition->emitOpError()
                 << "no supplied Source ACIR unit declares nominal type " << name;
        return;
      }
      request(found->second);
    };
    auto onStruct = [&](ac::StructType type) { nominal(type.getName().getValue()); };
    auto onEnum = [&](ac::EnumType type) { nominal(type.getName().getValue()); };
    auto walkTypes = [&](Operation &op) {
      walkNominalTypes(op, onStruct, onEnum);
      if (auto call = dyn_cast<func::CallOp>(op))
        if (failed(requestFunction(call.getCallee(), op)))
          status = failure();
      if (auto instance = dyn_cast<ac::SourceInstanceOp>(op))
        if (failed(requestModule(instance.getCallee(), *instance.getOperation())))
          status = failure();
      if (isa<ac::SourceRegisterOp, ac::SourceExplicitMemoryOp>(op)) {
        auto callee = op.getAttrOfType<FlatSymbolRefAttr>("callee");
        Operation *imported = storageImports_.lookup(callee.getValue());
        if (!imported)
          status = op.emitOpError("explicit storage has no imported primitive definition");
        else
          request(imported);
      }
      if (auto call = dyn_cast<ac::SourceCallOp>(op))
        if (Value receiver = call.getReceiver())
          if (auto reference = dyn_cast<ac::ModuleRefType>(receiver.getType()))
            if (failed(requestModule(reference.getModule().getValue(),
                                     *call.getOperation())))
              status = failure();
      // A reference formal only names its target. The hierarchy re-read
      // binds calls on that target, so its definition must be selected too.
      if (hierarchy == HierarchyMode::Preserve) {
        auto requestReference = [&](Type type) {
          if (auto reference = dyn_cast<ac::ModuleRefType>(type))
            if (failed(requestModule(reference.getModule().getValue(), op)))
              status = failure();
        };
        for (Type type : op.getOperandTypes())
          requestReference(type);
        for (Type type : op.getResultTypes())
          requestReference(type);
        for (Region &region : op.getRegions())
          for (Block &block : region)
            for (Type type : block.getArgumentTypes())
              requestReference(type);
      }
    };
    walkTypes(*definition);
    definition->walk([&](Operation *op) {
      if (op != definition) walkTypes(*op);
    });
    return status;
  }

  LogicalResult validateClosure() {
    for (Operation *definition : selected_)
      if (auto module = dyn_cast<ac::SourceModuleOp>(definition))
        if (module.getParametersAttr() && !module.getParametersAttr().empty())
          return module.emitOpError(
              "structured v1 does not admit integer module parameters");

    DenseMap<Operation *, SmallVector<Operation *>> calls;
    DenseMap<Operation *, ac::SourceModuleOp> callableModules;
    for (Operation *definition : selected_) {
      auto module = dyn_cast<ac::SourceModuleOp>(definition);
      if (!module) continue;
      for (Operation &op : module.getBody().front())
        if (isa<ac::SourceRuleOp, ac::SourceMethodOp>(op)) {
          callableModules[&op] = module;
          calls.try_emplace(&op);
        }
    }
    for (auto &[callable, module] : callableModules) {
      callable->walk([&](ac::SourceCallOp call) {
        auto interface = call.getInterfaceAttr();
        if (!interface) return;
        ac::SourceModuleOp calleeModule;
        if (call.getSelf()) calleeModule = module;
        else if (Value receiver = call.getReceiver())
          if (auto reference = dyn_cast<ac::ModuleRefType>(receiver.getType()))
            calleeModule = dyn_cast_or_null<ac::SourceModuleOp>(
                modules_.lookup(reference.getModule().getValue()));
        if (!calleeModule) return;
        auto callee = ac::findSourceMethod(calleeModule, interface);
        if (callee) calls[callable].push_back(callee);
      });
    }
    DenseMap<Operation *, unsigned> color;
    std::function<LogicalResult(Operation *)> visit = [&](Operation *op)
        -> LogicalResult {
      if (color[op] == 2) return success();
      if (color[op] == 1) return op->emitOpError("method call graph is cyclic");
      color[op] = 1;
      for (Operation *callee : calls[op])
        if (failed(visit(callee))) return failure();
      color[op] = 2;
      return success();
    };
    for (auto &[callable, module] : callableModules)
      if (failed(visit(callable))) return failure();
    return success();
  }

  LogicalResult emitDeclaration(Operation *declaration) {
    unsigned state = emissionState_.lookup(declaration);
    if (state == 2) return success();
    if (state == 1)
      return declaration->emitOpError("nominal type declaration cycle");
    emissionState_[declaration] = 1;
    auto dependency = [&](StringRef name) {
      Operation *declarationDependency = declarations_.lookup(name);
      if (declarationDependency && declarationDependency != declaration &&
          selected_.contains(declarationDependency) &&
          failed(emitDeclaration(declarationDependency)))
        emissionFailed_ = true;
    };
    walkNominalTypes(
        *declaration,
        [&](ac::StructType type) { dependency(type.getName().getValue()); },
        [&](ac::EnumType type) { dependency(type.getName().getValue()); });
    if (emissionFailed_) return failure();
    IRMapping mapping;
    StructuredCloner cloner(*package_, mapping, modules_, emittedDeclarations_,
                            emittedFields_, hierarchy);
    auto copy = cloner.clone(*declaration);
    if (failed(copy)) return failure();
    package_->getBody()->push_back(*copy);
    emittedDeclarations_.add(**copy);
    emissionState_[declaration] = 2;
    return success();
  }

  LogicalResult emitDefinition(Operation *definition) {
    unsigned state = emissionState_.lookup(definition);
    if (state == 2) return success();
    if (state == 1) {
      if (isa<ac::SourceModuleOp>(definition))
        return definition->emitOpError("module instance graph is cyclic");
      return definition->emitOpError("pure helper call graph is cyclic");
    }
    emissionState_[definition] = 1;
    SmallVector<Operation *> dependencies;
    if (isa<ac::SourceModuleOp>(definition)) {
      definition->walk([&](ac::SourceInstanceOp instance) {
        dependencies.push_back(modules_.lookup(instance.getCallee()));
      });
    }
    definition->walk([&](func::CallOp call) {
      dependencies.push_back(functions_.lookup(call.getCallee()));
    });
    for (Operation *dependency : dependencies)
      if (dependency && selected_.contains(dependency) &&
          failed(emitDefinition(dependency)))
        return failure();
    IRMapping mapping;
    StructuredCloner cloner(*package_, mapping, modules_, emittedDeclarations_,
                            emittedFields_, hierarchy);
    OwningOpRef<ac::SourceModuleOp> preparedModule;
    if (auto module = dyn_cast<ac::SourceModuleOp>(definition)) {
      auto captured = prepareStructuredQueues(module);
      if (failed(captured))
        return failure();
      preparedModule = std::move(*captured);
    }
    auto copy = cloner.clone(preparedModule ? *preparedModule->getOperation() : *definition);
    if (failed(copy)) return failure();
    if (auto module = dyn_cast<ac::SourceModuleOp>(definition)) {
      DictionaryAttr owner = module.getSourceOwnerAttr();
      if (!owner) owner = operationOwners_.lookup(module);
      (*copy)->setAttr("source_owner", owner);
    }
    package_->getBody()->push_back(*copy);
    emissionState_[definition] = 2;
    return success();
  }

  void selectClockedDefinitions() {
    DenseSet<Operation *> clocked;
    for (auto module : package_->getOps<gfir::ModuleOp>()) {
      if (module.getSymName() == root_.getSymName() && root_.getRootKindAttr() &&
          root_.getRootKindAttr().getValue() == "system")
        clocked.insert(module);
      for (Operation &op : module.getBody().front()) {
        if (isa<gfir::VarOp, gfir::RuleOp, gfir::MethodOp>(op))
          clocked.insert(module);
        if (auto instance = dyn_cast<gfir::InstanceOp>(op))
          if (isa_and_nonnull<gfir::PrimitiveOp>(SymbolTable::lookupSymbolIn(
                  *package_, instance.getCalleeAttr())))
            clocked.insert(module);
      }
    }
    bool changed = true;
    while (changed) {
      changed = false;
      for (auto module : package_->getOps<gfir::ModuleOp>()) {
        if (clocked.contains(module))
          continue;
        for (auto instance : module.getBody().front().getOps<gfir::InstanceOp>())
          if (clocked.contains(SymbolTable::lookupSymbolIn(
                  *package_, instance.getCalleeAttr()))) {
            changed |= clocked.insert(module).second;
            break;
          }
      }
    }
    for (auto module : package_->getOps<gfir::ModuleOp>()) {
      auto domains = module->getAttrOfType<ArrayAttr>("domains");
      if (domains && llvm::any_of(domains, [](Attribute attr) {
            return cast<StringAttr>(attr).getValue() != "default";
          }))
        continue;
      if (clocked.contains(module))
        module->setAttr("domains", builder.getArrayAttr({builder.getStringAttr("default")}));
      else
        module->removeAttr("domains");
    }
  }

  LogicalResult rejectConstantReferences() {
    if (constantSymbols_.empty()) return success();
    DenseSet<Attribute> checkedAttributes;
    DenseSet<Type> checkedTypes;
    bool unresolved = false;
    std::function<void(Attribute)> checkAttribute;
    std::function<void(Type)> checkType;
    checkAttribute = [&](Attribute attribute) {
      if (!attribute || !checkedAttributes.insert(attribute).second) return;
      if (auto symbol = dyn_cast<SymbolRefAttr>(attribute)) {
        if (constantSymbols_.contains(FlatSymbolRefAttr::get(
                context, symbol.getRootReference().getValue())))
          unresolved = true;
        return;
      }
      if (auto dictionary = dyn_cast<DictionaryAttr>(attribute)) {
        for (NamedAttribute field : dictionary)
          if (field.getName() != "origin" && field.getName() != "location" &&
              field.getName() != "ac.origin")
            checkAttribute(field.getValue());
        return;
      }
      attribute.walkImmediateSubElements(checkAttribute, checkType);
    };
    checkType = [&](Type type) {
      if (type && checkedTypes.insert(type).second)
        type.walkImmediateSubElements(checkAttribute, checkType);
    };
    package_->walk([&](Operation *op) {
      for (NamedAttribute attribute : op->getAttrs())
        if (attribute.getName() != "ac.origin") checkAttribute(attribute.getValue());
      for (Type type : op->getOperandTypes()) checkType(type);
      for (Type type : op->getResultTypes()) checkType(type);
      for (Region &region : op->getRegions())
        for (Block &block : region)
          for (Type type : block.getArgumentTypes()) checkType(type);
    });
    if (unresolved)
      return emitError() << "source constant has a remaining semantic reference";
    return success();
  }

  LogicalResult buildRoot(StringRef resetSemantics) {
    StringRef kind = "module";
    if (auto rootKind = root_.getRootKindAttr()) kind = rootKind.getValue();
    OperationState state(root_.getLoc(), gfir::RootOp::getOperationName());
    state.addAttribute("callee", FlatSymbolRefAttr::get(context, root_.getSymName()));
    state.addAttribute("kind", builder.getStringAttr(kind));
    auto *canonical = SymbolTable::lookupSymbolIn(*package_, root_.getSymNameAttr());
    if (!canonical)
      return root_.emitOpError("missing converted GFIR root");
    auto declaredDomains = canonical->getAttrOfType<ArrayAttr>("domains");
    SmallVector<Attribute> domains;
    if (auto rates = root_->getAttrOfType<DictionaryAttr>("ac.clock_rates")) {
      // Use the ordinary named-domain root ABI. Clock controls are internal
      // to the System, with one common reset and one input per clock source.
      if (kind != "system" || rates.empty())
        return root_.emitOpError("clock rates require a closed System");
      state.addAttribute("ac.clock_rates", rates);
      NamedAttrList fifos;
      for (auto fifo : root_.getBody().front().getOps<ac::SourceQueueOp>())
        if (fifo->hasAttr("ac.async_fifo"))
          fifos.set(fifo.getSymNameAttr(), builder.getDictionaryAttr({
              builder.getNamedAttr("depth", fifo.getDepthAttr()),
              builder.getNamedAttr("element", fifo.getElementAttr())}));
      if (!fifos.empty())
        state.addAttribute("ac.async_fifos", fifos.getDictionary(context));
      auto bit = ac::BitsType::get(context, ac::MathIntAttr::get(
          context, llvm::APSInt::getUnsigned(1)));
      auto &block = canonical->getRegion(0).front();
      SmallVector<Attribute> names, inputs;
      auto pin = [&](unsigned index) {
        return builder.getDictionaryAttr({
            builder.getNamedAttr("input", builder.getI64IntegerAttr(index))});
      };
      for (auto [i, rate] : llvm::enumerate(rates)) {
        names.push_back(rate.getName());
        inputs.push_back(builder.getStringAttr("pyc_clk_" + std::to_string(i)));
        block.addArgument(bit, root_.getLoc());
        domains.push_back(builder.getDictionaryAttr({
            builder.getNamedAttr("name", rate.getName()),
            builder.getNamedAttr("edge", builder.getStringAttr("rising")),
            builder.getNamedAttr("clock", pin(i)),
            builder.getNamedAttr("reset", pin(rates.size()))}));
      }
      inputs.push_back(builder.getStringAttr("pyc_rst"));
      block.addArgument(bit, root_.getLoc());
      canonical->setAttr("domains", builder.getArrayAttr(names));
      canonical->setAttr("input_names", builder.getArrayAttr(inputs));
      canonical->setAttr("function_type", TypeAttr::get(
          builder.getFunctionType(block.getArgumentTypes(), {})));
    } else if (declaredDomains) {
      for (Attribute raw : declaredDomains) {
        StringRef name = cast<StringAttr>(raw).getValue();
        domains.push_back(builder.getDictionaryAttr(
            {builder.getNamedAttr("name", raw),
             builder.getNamedAttr("edge", builder.getStringAttr("rising")),
             builder.getNamedAttr("clock", builder.getDictionaryAttr(
                 {builder.getNamedAttr("generated",
                                       builder.getStringAttr("pyc_clk"))})),
             builder.getNamedAttr("reset", builder.getDictionaryAttr(
                 {builder.getNamedAttr("generated",
                                       builder.getStringAttr("pyc_rst"))}))}));
      }
    }
    state.addAttribute("domains", builder.getArrayAttr(domains));
    SmallVector<NamedAttribute> policy;
    policy.push_back(builder.getNamedAttr(
        "reset", builder.getStringAttr(resetSemantics)));
    if (DictionaryAttr model = root_.getExecutionModelAttr())
      (*package_)->setAttr("gfir.execution_model", model);
    state.addAttribute("execution_policy", builder.getDictionaryAttr(policy));
    if (DictionaryAttr samples = root_.getSystemSamplesAttr())
      state.addAttribute("system_samples", samples);
    package_->getBody()->push_back(Operation::create(state));
    return success();
  }

  LogicalResult buildPackage(StringRef resetSemantics) {
    package_ = OwningOpRef<ModuleOp>(ModuleOp::create(root_.getLoc()));
    (*package_)->setAttr("gfir.contract", builder.getI64IntegerAttr(1));
    (*package_)->setAttr("gfir.profile", builder.getStringAttr("pycircuit-v1"));
    // The flag selects the experimental representation; the re-read decides
    // from it alone how to bind the package.
    if (hierarchy == HierarchyMode::Preserve)
      (*package_)->setAttr("gfir.hierarchy", builder.getI64IntegerAttr(1));
    // Preserve ownership for all admitted source units, including facades and
    // empty units. Only selected definitions are emitted into the package.
    SmallVector<Attribute> owners(admittedOwners_.begin(), admittedOwners_.end());
    llvm::sort(owners, [](Attribute left, Attribute right) {
      return ac::detail::compareClosedSourceStructure(left, right) < 0;
    });
    (*package_)->setAttr("ac.source_units", builder.getArrayAttr(owners));
    for (Operation *definition : worklist_)
      if (isa<ac::StructOp, ac::EnumOp, ac::TypeAliasOp, ac::ModuleImportOp>(definition) &&
          failed(emitDeclaration(definition)))
        return failure();
    emissionState_.clear();
    // A hierarchy link keeps every selected definition. An unsupported
    // expression is diagnosed, never closed.
    bool closeTransactions =
        hierarchy == HierarchyMode::Default &&
        needsStructuredTransactionClosure(worklist_, modules_);
    for (Operation *definition : worklist_) {
      if ((isa<func::FuncOp>(definition) ||
           (!closeTransactions && isa<ac::SourceModuleOp>(definition))) &&
          failed(emitDefinition(definition)))
        return failure();
    }
    if (closeTransactions) {
      auto closed = closeStructuredTransactions(root_, modules_);
      if (failed(closed) || failed(emitDefinition(closed->get().getOperation())))
        return failure();
    }
    if (failed(inlineStructuredHelpers(*package_)) ||
        failed(lowerStructuredValueUpdates(*package_)))
      return failure();
    gfir::reuseUnboundReads(*package_);
    if (failed(pruneUnusedStructuredRuleValues(*package_)))
      return failure();
    selectClockedDefinitions();
    if (failed(buildRoot(resetSemantics)) || failed(rejectConstantReferences()))
      return failure();
    stripStructuredProvenance(*package_);
    if (failed(attachSourceSites(owners)))
      return failure();
    if (failed(verify(*package_)))
      return failure();
    // A hierarchy package is published only once it binds on its own.
    if (hierarchy == HierarchyMode::Preserve) {
      auto program = gfir::analyzeProgram(*package_);
      if (failed(program))
        return failure();
      // Resolve Methods only after the existing instance binding. A rewrite
      // invalidates the borrowed plan, including table uses and call sites.
      if (gfir::reuseBoundReads(*program)) {
        if (failed(verify(*package_)))
          return failure();
        program = gfir::analyzeProgram(*package_);
        if (failed(program))
          return failure();
      }
      program->tables.annotate();
    } else {
      gfir::TableAnalysis tables;
      if (failed(gfir::analyzeTables(*package_, ac::HardwareAnalysis(*package_), tables)))
        return failure();
      tables.annotate();
    }
    WalkResult residual = package_->walk([](Operation *op) {
      if (op->hasTrait<ac::SourceOnlyOpTrait>()) {
        op->emitOpError("ACIR source operation cannot appear in GFIR");
        return WalkResult::interrupt();
      }
      return WalkResult::advance();
    });
    if (residual.wasInterrupted()) return failure();
    return success();
  }

  LogicalResult attachSourceSites(ArrayRef<Attribute> owners) {
    DenseMap<Attribute, SmallVector<Attribute>> tables;
    DenseSet<Attribute> retainedGroups;
    DenseMap<Attribute, NamedAttrList> aliases;
    for (const auto &[subject, group] : sourceSites_) {
      // Declaration-only sources keep their inventory, including unused
      // nominals. Modules contribute only when selected for this design.
      if (!isa<ac::StructOp, ac::EnumOp>(subject) && !selected_.contains(subject))
        continue;
      auto owner = operationOwners_.lookup(subject);
      if (retainedGroups.insert(group).second)
        tables[owner].push_back(group);
      auto actual = SymbolTable::getSymbolName(subject);
      if (cast<FlatSymbolRefAttr>(group[0]).getValue() != actual.getValue())
        aliases[owner].set(actual, group[0]);
    }
    SmallVector<Attribute> records;
    for (Attribute owner : owners) {
      auto found = tables.find(owner);
      if (found == tables.end())
        continue;
      auto &groups = found->second;
      llvm::sort(groups, [](Attribute lhs, Attribute rhs) {
        return cast<FlatSymbolRefAttr>(cast<ArrayAttr>(lhs)[0]).getValue() <
               cast<FlatSymbolRefAttr>(cast<ArrayAttr>(rhs)[0]).getValue();
      });
      records.push_back(builder.getArrayAttr(
          {owner, builder.getArrayAttr(groups), aliases[owner].getDictionary(context)}));
    }
    if (!records.empty())
      (*package_)->setAttr(ac::detail::sourceSitesAttr, builder.getArrayAttr(records));
    // Authored sites travel through cloning, then become references to the
    // selected and sorted side table. Repeated invocations share one row.
    using SiteKey = std::pair<Attribute, Attribute>;
    DenseMap<SiteKey, DenseI32ArrayAttr> references;
    SmallVector<std::pair<Operation *, SiteKey>> sites;
    package_->walk([&](Operation *op) {
      if (auto effect = dyn_cast<gfir::EffectOp>(op)) {
        auto site = effect->removeAttr("site");
        if (!site)
          return;
        auto name = builder.getStringAttr(effect.getKind() == "assert" ?
                                             "ac.expect" : "ac.observe");
        SiteKey key{name, site};
        references.try_emplace(key);
        sites.emplace_back(effect, key);
      } else if (auto control = op->removeAttr("ac.authored_control")) {
        SiteKey key{builder.getStringAttr("ac.control"), control};
        references.try_emplace(key);
        sites.emplace_back(op, key);
      }
    });
    if (sites.empty())
      return success();
    for (auto [file, raw] : llvm::enumerate(records)) {
      auto record = cast<ArrayAttr>(raw);
      auto owner = cast<DictionaryAttr>(record[0]);
      for (auto [definition, group] : llvm::enumerate(cast<ArrayAttr>(record[1]))) {
        unsigned row = 0, control = 0;
        if (failed(ac::detail::readAuthoredSites(
                owner, builder.getArrayAttr({group}),
                [&](ac::detail::AuthoredSite authored) -> LogicalResult {
                  auto ordinal = row++;
                  Attribute site = authored.occurrence.get("site");
                  if (authored.operation.getValue() == "ac.control")
                    site = builder.getArrayAttr({cast<ArrayAttr>(group)[0],
                                                 builder.getI32IntegerAttr(control++)});
                  auto ref = references.find({authored.operation, site});
                  if (ref == references.end())
                    return success();
                  if (ref->second)
                    return emitError() << "duplicate authored source site";
                  if (std::max({size_t(file), size_t(definition), size_t(ordinal)}) >
                      size_t(std::numeric_limits<int32_t>::max()))
                    return emitError() << "authored source reference is too large";
                  ref->second = builder.getDenseI32ArrayAttr({
                      int32_t(file), int32_t(definition), int32_t(ordinal)});
                  return success();
                }, emitError)))
          return failure();
      }
    }
    for (auto &[op, site] : sites)
      if (auto reference = references.lookup(site))
        op->setAttr(isa<gfir::EffectOp>(op) ? "source_site" : "ac.control_site", reference);
    return success();
  }

  ArrayRef<StructuredLinkUnit> units;
  ac::detail::EmitError emitError;
  HierarchyMode hierarchy;
  MLIRContext *context;
  Builder builder;
  SmallVector<OwningOpRef<ModuleOp>> normalizedBodies_;
  llvm::StringMap<Operation *> modules_;
  llvm::StringMap<Operation *> functions_;
  SmallVector<func::FuncOp> helperSnapshots_;
  llvm::StringMap<Operation *> declarations_;
  // Target declarations are complete before any module is projected. Keep
  // live package lookups for resources created while cloning definitions.
  analysis::DeclarationIndex emittedDeclarations_;
  analysis::FieldIndex emittedFields_;
  llvm::StringMap<Operation *> storageImports_;
  DenseMap<Operation *, DictionaryAttr> operationOwners_;
  DenseMap<Operation *, ArrayAttr> sourceSites_;
  DenseSet<Attribute> constantSymbols_;
  DenseSet<Operation *> selected_;
  SmallVector<Operation *> worklist_;
  DenseSet<Attribute> admittedOwners_;
  DenseMap<Operation *, unsigned> emissionState_;
  bool emissionFailed_ = false;
  ac::SourceModuleOp root_;
  OwningOpRef<ModuleOp> specializedRootBody_;
  llvm::StringMap<Operation *> originalModules_;
  DenseMap<std::pair<Operation *, Attribute>, ac::SourceModuleOp> specializations_;
  DenseSet<Operation *> activeSpecializations_;
  ac::detail::SourceCheckBudget authoredCheckBudget_{ac::HardwareSourceCheckLimits{}};
  ac::detail::SourceCheckBudget specializationBudget_{ac::HardwareSourceCheckLimits{}};
  unsigned nextIntegerSpecialization_ = 0;
  OwningOpRef<ac::SourceModuleOp> projectedRoot_;
  OwningOpRef<ModuleOp> package_;
};

} // namespace

FailureOr<OwningOpRef<ModuleOp>>
linkStructuredUnits(ArrayRef<StructuredLinkUnit> units, StringRef top,
                    ac::detail::EmitError emitError, StringRef resetSemantics,
                    DictionaryAttr parameterOverrides, StringRef execution,
                    HierarchyMode hierarchy) {
  if (units.empty())
    return emitError() << "structured link requires at least one Source ACIR unit";
  Linker linker(units, emitError, hierarchy);
  return linker.run(top, resetSemantics, parameterOverrides, execution);
}

LogicalResult verifyStructuredSourceUnit(ModuleOp body, ModuleOp header,
                                         ac::detail::EmitError emitError) {
  StructuredLinkUnit storage[] = {{body, header}};
  Linker linker(storage, emitError);
  return linker.verifyOnly();
}

FailureOr<gfir::ModuleOp>
verifyStructuredPackage(ModuleOp package, ac::detail::EmitError emitError) {
  if (package->hasAttr("ac.source.stage") ||
      package->hasAttr("ac.source.unit_kind"))
    return package.emitOpError("ACIR source unit envelope cannot appear in GFIR");
  auto contract = package->getAttrOfType<IntegerAttr>("gfir.contract");
  auto profile = package->getAttrOfType<StringAttr>("gfir.profile");
  if (!contract || contract.getValue() != 1 || !profile ||
      profile.getValue() != "pycircuit-v1")
    return package.emitOpError()
           << "structured package requires gfir.contract=1 and pycircuit-v1";
  if (auto hierarchy = package->getAttr("gfir.hierarchy");
      hierarchy &&
      (!isa<IntegerAttr>(hierarchy) ||
       !cast<IntegerAttr>(hierarchy).getType().isSignlessInteger(64) ||
       cast<IntegerAttr>(hierarchy).getInt() != 1))
    return package.emitOpError(
        "unsupported GFIR hierarchy version; expected gfir.hierarchy = 1 : i64");
  if (failed(verify(package.getOperation())))
    return failure();

  if (Attribute raw = package->getAttr("ac.source_units")) {
    auto owners = dyn_cast<ArrayAttr>(raw);
    if (!owners)
      return package.emitOpError("ac.source_units must be an array");
    for (Attribute value : owners) {
      auto owner = dyn_cast<DictionaryAttr>(value);
      if (!owner)
        return package.emitOpError("ac.source_units entries must be owners");
      if (failed(ac::detail::verifySourceOwner(
              owner, [&] { return package.emitOpError(); })))
        return failure();
    }
  }

  StringSet<> nominalDeclarations;
  for (Operation &op : package.getBody()->getOperations()) {
    if (op.hasTrait<ac::SourceOnlyOpTrait>())
      return op.emitOpError("ACIR source operation cannot appear in GFIR");
    if (!isa<ac::StructOp, ac::EnumOp, ac::TypeAliasOp, func::FuncOp,
             gfir::ModuleOp, gfir::PrimitiveOp, gfir::RootOp>(op) &&
        !ac::detail::isExplicitStorageImport(dyn_cast<ac::ModuleImportOp>(op)))
      return op.emitOpError("operation is not part of a structured package");
    if (auto function = dyn_cast<func::FuncOp>(op))
      if (function.isExternal())
        return function.emitOpError("structured helpers must be definitions");
    if (auto name = SymbolTable::getSymbolName(&op);
        name && isa<ac::StructOp, ac::EnumOp, ac::TypeAliasOp>(op))
      nominalDeclarations.insert(name.getValue());
  }
  auto roots = package.getOps<gfir::RootOp>();
  if (!llvm::hasSingleElement(roots))
    return package.emitOpError("structured package requires exactly one root");
  gfir::RootOp root = *roots.begin();
  auto rootModule = dyn_cast_or_null<gfir::ModuleOp>(
      SymbolTable::lookupSymbolIn(package, root.getCalleeAttr().getValue()));
  if (!rootModule)
    return root.emitOpError("root callee is not a structured module");
  if (llvm::any_of(rootModule.getFunctionType().getInputs(),
                   [](Type type) { return isa<ac::ModuleRefType, ac::QueueType>(type); }))
    return rootModule.emitOpError("structured root has unbound instance parameters");
  if (auto formals = rootModule.getRefFormalsAttr(); formals && !formals.empty())
    return rootModule.emitOpError("structured root has unbound module reference formals");

  LogicalResult status = success();
  SymbolTable symbols(package);
  package->walk([&](Operation *op) {
    for (StringRef name : {"ac.after", "ac.callable_after"}) {
      if (op->hasAttr(name)) {
        status = op->emitOpError("retired callable order in structured package: ")
                 << name;
        return WalkResult::interrupt();
      }
    }
    if (op->hasTrait<ac::SourceOnlyOpTrait>()) {
      status = op->emitOpError("ACIR source operation cannot appear in GFIR");
      return WalkResult::interrupt();
    }
    if (auto call = dyn_cast<func::CallOp>(op))
      if (!isa_and_nonnull<func::FuncOp>(symbols.lookup(call.getCallee()))) {
        status = call.emitOpError("helper call is not closed in the package");
        return WalkResult::interrupt();
      }
    walkNominalTypes(
        *op,
        [&](ac::StructType type) {
          if (!nominalDeclarations.contains(type.getName().getValue()))
            status = op->emitOpError()
                     << "nominal type is not declared in the package: "
                     << type.getName().getValue();
        },
        [&](ac::EnumType type) {
          if (!nominalDeclarations.contains(type.getName().getValue()))
            status = op->emitOpError()
                     << "nominal type is not declared in the package: "
                     << type.getName().getValue();
        });
    return failed(status) ? WalkResult::interrupt() : WalkResult::advance();
  });
  if (failed(status))
    return failure();
  return rootModule;
}

} // namespace acir::compiler
