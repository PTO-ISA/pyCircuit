#include "StructuredLink.h"

#include "Dialect/ACIR/ACIRSourceContracts.h"
#include "SourceHeaderHelpers.h"
#include "StructuredHelperInlining.h"
#include "StructuredNativeResources.h"
#include "StructuredSource.h"
#include "StructuredValueUpdates.h"
#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "pycircuit/Dialect/ACIR/HardwareAnalysis.h"
#include "pycircuit/Dialect/GFIR/GFIROps.h"
#include "pycircuit/Dialect/SAC/SACOps.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/AsmParser/AsmParser.h"
#include "mlir/IR/AttrTypeSubElements.h"
#include "mlir/IR/IRMapping.h"
#include "mlir/IR/OperationSupport.h"
#include "mlir/IR/Verifier.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/StringSwitch.h"

#include <functional>
#include <string>
#include <utility>

using namespace mlir;

namespace acir::compiler {
namespace {

StringRef structuredName(StringRef name) {
  return StringSwitch<StringRef>(name)
      .Case("sac.module", "gfir.module")
      .Case("sac.state", "gfir.var")
      .Case("sac.instance", "gfir.instance")
      .Case("sac.call", "gfir.call")
      .Case("sac.result", "gfir.result")
      .Case("sac.load", "gfir.read")
      .Case("sac.store", "gfir.write")
      .Case("sac.if", "gfir.if")
      .Case("sac.loop", "gfir.loop")
      .Case("sac.step", "gfir.step")
      .Case("sac.ordinal", "gfir.ordinal_bits")
      .Case("sac.guard", "gfir.guard")
      .Case("sac.effect", "gfir.effect")
      .Case("sac.yield", "gfir.yield")
      .Case("sac.rule", "gfir.rule")
      .Case("sac.method", "gfir.method")
      .Default(name);
}

bool forbiddenSacOperation(Operation &op) {
  StringRef name = op.getName().getStringRef();
  return llvm::StringSwitch<bool>(name)
      .Cases({"ac.state", "ac.state.read", "ac.state.write", "ac.method",
              "ac.method.call", "ac.transaction", "ac.branch", "ac.formal.write",
              "ac.expect", "ac.observe", "ac.instance", "ac.collection",
              "ac.rule", "ac.system"}, true)
      .Default(name.starts_with("ac.value.") ||
               name.starts_with("ac.math.") ||
               name.starts_with("ac.source."));
}

bool isImportSnapshot(Operation *op) {
  auto role = op->getAttrOfType<StringAttr>("ac.declaration_role");
  return role && role.getValue() == "import_snapshot";
}

LogicalResult verifyEnvelope(ModuleOp unit, StringRef kind) {
  auto unitKind = unit->getAttrOfType<StringAttr>("sac.unit_kind");
  auto stage = unit->getAttrOfType<StringAttr>("sac.stage");
  if (!unitKind || unitKind.getValue() != kind || !stage ||
      stage.getValue() != "source")
    return unit.emitOpError() << "expected sac.unit_kind=" << kind
                              << " and sac.stage=source";
  auto owner = unit->getAttrOfType<DictionaryAttr>("ac.source_owner");
  if (!owner)
    return unit.emitOpError("SAC unit requires ac.source_owner");
  if (failed(ac::detail::verifySourceOwner(
          owner, [&] { return unit.emitOpError(); })))
    return failure();
  for (Operation &op : unit.getBody()->getOperations()) {
    bool allowed = isa<ac::StructOp, ac::EnumOp, ac::TypeAliasOp>(op);
    if (kind == "implementation")
      allowed |= isa<ac::ConstantOp, func::FuncOp, sac::ModuleOp,
                     sac::ModuleImportOp>(op);
    else
      allowed |= isa<sac::ModuleImportOp, func::FuncOp>(op);
    if (!allowed)
      return op.emitOpError() << "operation is not allowed in a SAC " << kind;
  }
  if (kind == "implementation")
    if (unit->walk([&](Operation *op) {
          if (forbiddenSacOperation(*op)) {
            op->emitOpError("operation is forbidden in Structured Source ACIR");
            return WalkResult::interrupt();
          }
          return WalkResult::advance();
        }).wasInterrupted())
      return failure();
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

// SAC captures resource identities as SSA handles. The upstream GFIR schema
// refers to those same declarations by symbol, including in isolated Rules.
class StructuredCloner {
public:
  StructuredCloner(ModuleOp package, IRMapping &mapping)
      : package(package), context(package.getContext()), mapping(mapping) {}

  FailureOr<Operation *> clone(Operation &source, Block *destination = nullptr,
                               bool guardYield = false) {
    Builder builder(context);
    if (isa<sac::QueueOp, sac::MemoryOp>(source)) {
      auto declarations = materializeStructuredResource(source, package);
      if (failed(declarations))
        return failure();
      return insertPrefixes(*declarations, destination, declarations->back());
    }

    StringRef old = source.getName().getStringRef();
    StringRef target = guardYield ? "gfir.guard" : structuredName(old);
    if (old.starts_with("sac.") && target == old &&
        !isa<sac::StructSetOp, sac::TableSetOp, sac::MatchOp>(source))
      return source.emitOpError("SAC operation has no Structured GFIR mapping");

    OperationState state(source.getLoc(), OperationName(target, context));
    NamedAttrList attrs(source.getAttrs());
    attrs.erase("ac.origin");
    attrs.erase("occurrence");
    SmallVector<Value> operands(source.getOperands());
    SmallVector<Type> results(source.getResultTypes());
    if (auto module = dyn_cast<sac::ModuleOp>(source)) {
      attrs.erase("parameters");
      attrs.erase("root_kind");
      attrs.erase("execution_model");
      attrs.erase("system_samples");
      attrs.erase("ac.declaration_role");
    }
    if (isa<sac::StateOp>(source)) {
      attrs.erase("source_kind");
      results.clear();
    }
    if (auto instance = dyn_cast<sac::InstanceOp>(source)) {
      if (!instance.getParams().empty())
        return instance.emitOpError("symbolic GFIR requires a statically specialized instance");
      results.clear();
    }
    if (auto load = dyn_cast<sac::LoadOp>(source)) {
      auto owner = resolveHandle(load.getState());
      if (failed(owner))
        return load.emitOpError("state handle must resolve to a local declaration");
      attrs.clear();
      attrs.set("state", reference(*owner));
      results = {load.getState().getType().getPayload()};
      operands.clear();
    }
    if (auto store = dyn_cast<sac::StoreOp>(source)) {
      auto owner = resolveHandle(store.getState());
      if (failed(owner))
        return store.emitOpError("state handle must resolve to a local declaration");
      if (store.getIndices().size() > 1)
        return store.emitOpError("symbolic GFIR state updates require a rank-one index");
      attrs.set("state", reference(*owner));
      operands.erase(operands.begin());
    }
    if (auto call = dyn_cast<sac::CallOp>(source)) {
      Operation *receiver = nullptr;
      if (Value handle = call.getReceiver()) {
        auto owner = resolveHandle(handle);
        if (failed(owner))
          return call.emitOpError("call receiver has no static GFIR symbol");
        receiver = *owner;
      }
      if (isa_and_nonnull<sac::QueueOp, sac::MemoryOp>(receiver)) {
        auto operations = materializeStructuredResourceCall(call, *receiver);
        if (failed(operations))
          return failure();
        Operation *copy = operations->back();
        for (auto [oldResult, newResult] :
             llvm::zip(source.getResults(), copy->getResults()))
          mapping.map(oldResult, newResult);
        return insertPrefixes(*operations, destination, copy);
      }
      attrs.clear();
      if (receiver)
        attrs.set("receiver", reference(receiver));
      if (auto interface = call.getInterfaceAttr())
        attrs.set("interface", interface);
      operands.assign(call.getInputs().begin(), call.getInputs().end());
    }
    if (isa<sac::RuleOp>(source)) {
      llvm::erase_if(operands, [](Value value) {
        return isStructuredHandle(value.getType());
      });
      SmallVector<Type> captures;
      llvm::append_range(captures, ValueRange(operands).getTypes());
      auto signature = cast<FunctionType>(
          source.getAttrOfType<TypeAttr>("function_type").getValue());
      attrs.set("function_type",
                TypeAttr::get(builder.getFunctionType(captures, signature.getResults())));
      attrs.erase("template");
    }
    if (auto method = dyn_cast<sac::MethodOp>(source)) {
      if (llvm::any_of(method.getCaptures(), [](Value value) {
            return !isStructuredHandle(value.getType());
          }))
        return method.emitOpError("method data captures require explicit arguments in symbolic GFIR");
      attrs.erase("argument_names");
      operands.clear();
    }
    if (isa<sac::EffectOp>(source)) {
      for (StringRef name : {"check_id", "observation_id", "site", "location"})
        attrs.erase(name);
    }
    if (guardYield) {
      results.clear();
      attrs.clear();
    }
    state.addOperands(operands);
    state.addTypes(results);
    state.addAttributes(attrs.getAttrs());
    bool guarded = isa<sac::RuleOp, sac::MethodOp>(source) &&
                   source.getNumRegions() == 2;
    for (unsigned index = 0; index < source.getNumRegions(); ++index)
      if (!guarded || index != 1)
        state.addRegion();
    Operation *copy = Operation::create(state);
    if (failed(cloneRegions(source, *copy, guarded))) {
      copy->destroy();
      return failure();
    }
    if (auto load = dyn_cast<sac::LoadOp>(source)) {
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
  FailureOr<Operation *> resolveHandle(Value handle) {
    while (auto argument = dyn_cast<BlockArgument>(handle)) {
      Operation *owner = argument.getOwner()->getParentOp();
      unsigned ordinal = argument.getArgNumber();
      if (auto rule = dyn_cast<sac::RuleOp>(owner)) {
        if (ordinal >= rule.getCaptures().size())
          return failure();
        handle = rule.getCaptures()[ordinal];
      } else if (auto method = dyn_cast<sac::MethodOp>(owner)) {
        unsigned arguments = method.getFunctionType().getNumInputs();
        if (ordinal < arguments || ordinal - arguments >= method.getCaptures().size())
          return failure();
        handle = method.getCaptures()[ordinal - arguments];
      } else {
        return failure();
      }
    }
    Operation *definition = handle.getDefiningOp();
    if (!definition || !SymbolTable::getSymbolName(definition))
      return failure();
    return definition;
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

  FailureOr<Operation *> projectLoad(sac::LoadOp load, Operation *read,
                                    Block *destination) {
    SmallVector<Operation *> chain{read};
    auto refuse = [&]() -> FailureOr<Operation *> {
      for (auto *op : llvm::reverse(chain))
        op->destroy();
      return load.emitOpError("cannot project the state path into symbolic GFIR");
    };
    Type type = read->getResult(0).getType();
    if (auto fields = load.getFieldsAttr()) {
      ac::HardwareAnalysis hardware(package);
      for (Attribute raw : fields) {
        auto record = dyn_cast<ac::StructType>(type);
        auto declaration = record ? hardware.lookupStruct(record) : ac::StructOp{};
        if (!declaration)
          return refuse();
        auto declared = declaration.getFields();
        auto field = llvm::find_if(declared, [&](Attribute entry) {
          return cast<DictionaryAttr>(entry).get("name") == raw;
        });
        if (field == declared.end())
          return refuse();
        type = cast<DictionaryAttr>(*field).getAs<TypeAttr>("type").getValue();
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
    unsigned explicitArguments = source.getNumArguments();
    if (auto method = dyn_cast<sac::MethodOp>(owner))
      explicitArguments = method.getFunctionType().getNumInputs();
    for (BlockArgument argument : source.getArguments()) {
      if ((isa<sac::RuleOp>(owner) && isStructuredHandle(argument.getType())) ||
          argument.getArgNumber() >= explicitArguments)
        continue;
      mapping.map(argument, block->addArgument(argument.getType(), argument.getLoc()));
    }
    return block;
  }

  LogicalResult appendBlock(Block &source, Block &destination, bool guard = false) {
    for (Operation &op : source) {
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
};

class Linker {
public:
  Linker(ArrayRef<StructuredLinkUnit> units, ac::detail::EmitError emitError)
      : units(units), emitError(emitError),
        context(units.front().body->getContext()), builder(context) {}

  LogicalResult verifyOnly() { return admit(/*requireOwningDefinitions=*/false); }

  FailureOr<OwningOpRef<ModuleOp>> run(StringRef top, StringRef resetSemantics) {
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
      return emitError() << "no supplied SAC unit provides @" << rootName;
    root_ = cast<sac::ModuleOp>(root->second);
    if (llvm::any_of(root_.getFunctionType().getInputs(),
                     [](Type type) { return isa<ac::ModuleRefType>(type); }))
      return root_.emitOpError("structured root has unbound instance parameters");
    request(root_);

    for (size_t index = 0; index < worklist_.size(); ++index)
      if (failed(collect(worklist_[index])))
        return failure();
    if (failed(validateClosure()))
      return failure();
    if (failed(buildPackage(resetSemantics)))
      return failure();
    return std::move(package_);
  }

private:
  LogicalResult admit(bool requireOwningDefinitions) {
    DenseSet<Attribute> owners;
    for (StructuredLinkUnit unit : units) {
      if (!unit.body || !unit.header)
        return emitError() << "structured link requires body/interface pairs";
      if (failed(verifyEnvelope(unit.body, "implementation")) ||
          failed(verifyEnvelope(unit.header, "interface")) ||
          failed(verify(unit.body)) || failed(verify(unit.header)))
        return failure();
      auto owner = unit.body->getAttrOfType<DictionaryAttr>("ac.source_owner");
      if (!owners.insert(owner).second)
        return unit.body.emitOpError("duplicate SAC source owner in link input");
      auto expected = extractStructuredSourceInterface(unit.body);
      if (failed(expected))
        return failure();
      if (!OperationEquivalence::isEquivalentTo(
              (*expected)->getOperation(), unit.header.getOperation(),
              OperationEquivalence::IgnoreLocations))
        return unit.header.emitOpError(
            "SAC interface is stale or differs from the body-derived interface");
      // Rich SAC artifacts remain linkable alongside new compact units.
      if (requireOwningDefinitions && !unit.body->hasAttr("sac.compact")) {
        OwningOpRef<ModuleOp> compact(cast<ModuleOp>(unit.body->clone()));
        stripStructuredProvenance(*compact);
        unit.body = *compact;
        normalizedBodies_.push_back(std::move(compact));
      }
      for (Operation &op : unit.body.getBody()->getOperations()) {
        StringAttr name = SymbolTable::getSymbolName(&op);
        if (!name)
          return op.emitOpError("SAC top-level declaration requires a symbol");
        operationOwners_[&op] = owner;
        if (auto module = dyn_cast<sac::ModuleOp>(op)) {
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
    if (selected_.insert(definition).second) {
      worklist_.push_back(definition);
      auto owner = operationOwners_.find(definition);
      if (owner != operationOwners_.end())
        usedOwners_.insert(owner->second);
    }
  }

  LogicalResult requestModule(StringRef name, Operation &use) {
    auto found = modules_.find(name);
    if (found == modules_.end())
      return use.emitOpError() << "no supplied SAC unit provides @" << name;
    request(found->second);
    return success();
  }

  LogicalResult requestFunction(StringRef name, Operation &use) {
    auto found = functions_.find(name);
    if (found == functions_.end())
      return use.emitOpError() << "no supplied SAC unit provides helper @" << name;
    request(found->second);
    return success();
  }

  LogicalResult collect(Operation *definition) {
    LogicalResult status = success();
    auto nominal = [&](StringRef name) {
      auto found = declarations_.find(name);
      if (found == declarations_.end()) {
        status = definition->emitOpError()
                 << "no supplied SAC unit declares nominal type " << name;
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
      if (auto instance = dyn_cast<sac::InstanceOp>(op))
        if (failed(requestModule(instance.getCallee(), *instance.getOperation())))
          status = failure();
      if (auto call = dyn_cast<sac::CallOp>(op))
        if (Value receiver = call.getReceiver())
          if (auto reference = dyn_cast<ac::ModuleRefType>(receiver.getType()))
            if (failed(requestModule(reference.getModule().getValue(),
                                     *call.getOperation())))
              status = failure();
    };
    walkTypes(*definition);
    definition->walk([&](Operation *op) {
      if (op != definition) walkTypes(*op);
    });
    return status;
  }

  LogicalResult validateClosure() {
    for (Operation *definition : selected_)
      if (auto module = dyn_cast<sac::ModuleOp>(definition))
        if (module.getParametersAttr() && !module.getParametersAttr().empty())
          return module.emitOpError(
              "structured v1 does not admit integer module parameters");

    DenseMap<Operation *, SmallVector<Operation *>> calls;
    DenseMap<Operation *, sac::ModuleOp> callableModules;
    for (Operation *definition : selected_) {
      auto module = dyn_cast<sac::ModuleOp>(definition);
      if (!module) continue;
      for (Operation &op : module.getBody().front())
        if (isa<sac::RuleOp, sac::MethodOp>(op)) {
          callableModules[&op] = module;
          calls.try_emplace(&op);
        }
    }
    for (auto &[callable, module] : callableModules) {
      callable->walk([&](sac::CallOp call) {
        auto interface = call.getInterfaceAttr();
        if (!interface) return;
        sac::ModuleOp calleeModule;
        if (call.getSelf()) calleeModule = module;
        else if (Value receiver = call.getReceiver())
          if (auto reference = dyn_cast<ac::ModuleRefType>(receiver.getType()))
            calleeModule = dyn_cast_or_null<sac::ModuleOp>(
                modules_.lookup(reference.getModule().getValue()));
        if (!calleeModule) return;
        auto callee = sac::findMethod(calleeModule, interface);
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
    StructuredCloner cloner(*package_, mapping);
    auto copy = cloner.clone(*declaration);
    if (failed(copy)) return failure();
    package_->getBody()->push_back(*copy);
    emissionState_[declaration] = 2;
    return success();
  }

  LogicalResult emitDefinition(Operation *definition) {
    unsigned state = emissionState_.lookup(definition);
    if (state == 2) return success();
    if (state == 1) {
      if (isa<sac::ModuleOp>(definition))
        return definition->emitOpError("module instance graph is cyclic");
      return definition->emitOpError("pure helper call graph is cyclic");
    }
    emissionState_[definition] = 1;
    SmallVector<Operation *> dependencies;
    if (isa<sac::ModuleOp>(definition)) {
      definition->walk([&](sac::InstanceOp instance) {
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
    StructuredCloner cloner(*package_, mapping);
    auto copy = cloner.clone(*definition);
    if (failed(copy)) return failure();
    if (auto module = dyn_cast<sac::ModuleOp>(definition)) {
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
    if (declaredDomains) {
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
    SmallVector<Attribute> owners(usedOwners_.begin(), usedOwners_.end());
    llvm::sort(owners, [](Attribute left, Attribute right) {
      return ac::detail::compareClosedSourceStructure(left, right) < 0;
    });
    (*package_)->setAttr("ac.source_units", builder.getArrayAttr(owners));
    for (Operation *definition : worklist_)
      if (isa<ac::StructOp, ac::EnumOp, ac::TypeAliasOp>(definition) &&
          failed(emitDeclaration(definition)))
        return failure();
    emissionState_.clear();
    for (Operation *definition : worklist_)
      if (isa<sac::ModuleOp, func::FuncOp>(definition) &&
          failed(emitDefinition(definition)))
        return failure();
    if (failed(inlineStructuredHelpers(*package_)) ||
        failed(lowerStructuredValueUpdates(*package_)))
      return failure();
    selectClockedDefinitions();
    if (failed(buildRoot(resetSemantics)) || failed(rejectConstantReferences()))
      return failure();
    stripStructuredProvenance(*package_);
    if (failed(verify(*package_)))
      return failure();
    WalkResult residual = package_->walk([](Operation *op) {
      if (op->getDialect() && op->getDialect()->getNamespace() == "sac") {
        op->emitOpError("residual SAC operation after structured link");
        return WalkResult::interrupt();
      }
      return WalkResult::advance();
    });
    if (residual.wasInterrupted()) return failure();
    return success();
  }

  ArrayRef<StructuredLinkUnit> units;
  ac::detail::EmitError emitError;
  MLIRContext *context;
  Builder builder;
  SmallVector<OwningOpRef<ModuleOp>> normalizedBodies_;
  llvm::StringMap<Operation *> modules_;
  llvm::StringMap<Operation *> functions_;
  SmallVector<func::FuncOp> helperSnapshots_;
  llvm::StringMap<Operation *> declarations_;
  DenseMap<Operation *, DictionaryAttr> operationOwners_;
  DenseSet<Attribute> constantSymbols_;
  DenseSet<Operation *> selected_;
  SmallVector<Operation *> worklist_;
  DenseSet<Attribute> usedOwners_;
  DenseMap<Operation *, unsigned> emissionState_;
  bool emissionFailed_ = false;
  sac::ModuleOp root_;
  OwningOpRef<ModuleOp> package_;
};

} // namespace

FailureOr<OwningOpRef<ModuleOp>>
linkStructuredUnits(ArrayRef<StructuredLinkUnit> units, StringRef top,
                    ac::detail::EmitError emitError, StringRef resetSemantics) {
  if (units.empty())
    return emitError() << "structured link requires at least one SAC unit";
  Linker linker(units, emitError);
  return linker.run(top, resetSemantics);
}

LogicalResult verifyStructuredSourceUnit(ModuleOp body, ModuleOp header,
                                         ac::detail::EmitError emitError) {
  StructuredLinkUnit storage[] = {{body, header}};
  Linker linker(storage, emitError);
  return linker.verifyOnly();
}

FailureOr<gfir::ModuleOp>
verifyStructuredPackage(ModuleOp package, ac::detail::EmitError emitError) {
  auto contract = package->getAttrOfType<IntegerAttr>("gfir.contract");
  auto profile = package->getAttrOfType<StringAttr>("gfir.profile");
  if (!contract || contract.getValue() != 1 || !profile ||
      profile.getValue() != "pycircuit-v1")
    return package.emitOpError()
           << "structured package requires gfir.contract=1 and pycircuit-v1";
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
    if (!isa<ac::StructOp, ac::EnumOp, ac::TypeAliasOp, func::FuncOp,
             gfir::ModuleOp, gfir::PrimitiveOp, gfir::RootOp>(op))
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
                   [](Type type) { return isa<ac::ModuleRefType>(type); }))
    return rootModule.emitOpError("structured root has unbound instance parameters");

  LogicalResult status = success();
  SymbolTable symbols(package);
  package->walk([&](Operation *op) {
    if (op->getDialect() && op->getDialect()->getNamespace() == "sac") {
      status = op->emitOpError("residual SAC operation in structured package");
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
