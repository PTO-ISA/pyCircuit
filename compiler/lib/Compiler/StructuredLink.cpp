#include "StructuredLink.h"

#include "Dialect/ACIR/ACIRSourceContracts.h"
#include "SourceHeaderHelpers.h"
#include "StructuredSource.h"
#include "pycircuit/Dialect/ACIR/ACIROps.h"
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
      .Case("sac.queue", "gfir.queue")
      .Case("sac.memory", "gfir.memory")
      .Case("sac.instance", "gfir.instance")
      .Case("sac.call", "gfir.call")
      .Case("sac.result", "gfir.result")
      .Case("sac.load", "gfir.read")
      .Case("sac.store", "gfir.write")
      .Case("sac.struct.set", "gfir.struct.set")
      .Case("sac.table.set", "gfir.table.set")
      .Case("sac.if", "gfir.if")
      .Case("sac.match", "gfir.switch")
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

FailureOr<DictionaryAttr> asOccurrence(Builder &builder, Attribute value) {
  auto dictionary = dyn_cast_or_null<DictionaryAttr>(value);
  if (!dictionary)
    return failure();
  if (dictionary.getAs<DictionaryAttr>("site") &&
      dictionary.getAs<ArrayAttr>("expansion"))
    return dictionary;
  if (dictionary.getAs<FlatSymbolRefAttr>("definition") &&
      dictionary.getAs<ArrayAttr>("ast_path"))
    return builder.getDictionaryAttr(
        {builder.getNamedAttr("site", dictionary),
         builder.getNamedAttr("expansion", builder.getArrayAttr({}))});
  return failure();
}

DictionaryAttr syntheticOccurrence(Builder &builder, StringRef definition,
                                   int64_t ordinal = -1) {
  SmallVector<Attribute> path;
  if (ordinal >= 0)
    path.push_back(builder.getDictionaryAttr(
        {builder.getNamedAttr("kind", builder.getStringAttr("index")),
         builder.getNamedAttr("value", builder.getI64IntegerAttr(ordinal))}));
  auto site = builder.getDictionaryAttr(
      {builder.getNamedAttr("definition", FlatSymbolRefAttr::get(
                                             builder.getContext(), definition)),
       builder.getNamedAttr("ast_path", builder.getArrayAttr(path))});
  return builder.getDictionaryAttr(
      {builder.getNamedAttr("site", site),
       builder.getNamedAttr("expansion", builder.getArrayAttr({}))});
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

// Clone just the declaration vocabulary, changing operation names but keeping
// source locations, attributes, regions and SSA structure. Guarded callables
// need one combined destination block and are handled by cloneGuardedBody.
class StructuredCloner {
public:
  StructuredCloner(MLIRContext *context, IRMapping &mapping)
      : context(context), mapping(mapping) {}

  FailureOr<Operation *> clone(Operation &source) {
    StringRef target = structuredName(source.getName().getStringRef());
    if (source.getDialect() && source.getDialect()->getNamespace() == "sac" &&
        target == source.getName().getStringRef())
      return source.emitOpError() << "SAC operation has no Structured GFIR mapping";
    if (isa<sac::ModuleImportOp>(source))
      return source.emitOpError("an import cannot be cloned into a closed package");

    OperationState state(source.getLoc(), OperationName(target, context));
    state.addOperands(source.getOperands());
    state.addTypes(source.getResultTypes());
    NamedAttrList attributes(source.getAttrs());
    if (isa<sac::ModuleOp>(source)) {
      attributes.erase("parameters");
      attributes.erase("root_kind");
    }
    if (isa<sac::StateOp>(source))
      attributes.erase("source_kind");
    if (isa<sac::EffectOp>(source)) {
      attributes.erase("check_id");
      attributes.erase("observation_id");
    }
    state.addAttributes(attributes.getAttrs());
    bool guarded = (isa<sac::RuleOp, sac::MethodOp>(source) &&
                    source.getNumRegions() == 2);
    for (unsigned index = 0; index < source.getNumRegions(); ++index) {
      if (guarded && index == 1)
        continue;
      state.addRegion();
    }
    Operation *copy = Operation::create(state);
    for (auto [oldResult, newResult] :
         llvm::zip(source.getResults(), copy->getResults()))
      mapping.map(oldResult, newResult);
    if (failed(cloneRegions(source, *copy, guarded))) {
      copy->destroy();
      return failure();
    }
    return copy;
  }

private:
  Block *cloneBlockArguments(Block &source, Region &destination) {
    auto *block = new Block();
    destination.push_back(block);
    for (BlockArgument argument : source.getArguments()) {
      BlockArgument copy = block->addArgument(argument.getType(), argument.getLoc());
      mapping.map(argument, copy);
    }
    return block;
  }

  LogicalResult cloneOrdinaryRegion(Region &source, Region &destination) {
    SmallVector<std::pair<Block *, Block *>> blocks;
    for (Block &block : source)
      blocks.push_back({&block, cloneBlockArguments(block, destination)});
    for (auto [oldBlock, newBlock] : blocks)
      if (failed(cloneBlock(*oldBlock, *newBlock)))
        return failure();
    return success();
  }

  LogicalResult cloneGuardedBody(Operation &source, Operation &copy) {
    Region &body = source.getRegion(0);
    Region &guard = source.getRegion(1);
    if (!body.hasOneBlock() || !guard.hasOneBlock())
      return source.emitOpError("guarded callable requires single-block regions");
    Block &oldBody = body.front();
    Block &oldGuard = guard.front();
    Block *newBody = cloneBlockArguments(oldBody, copy.getRegion(0));
    if (oldGuard.getNumArguments() != newBody->getNumArguments())
      return source.emitOpError("guard arguments differ from body arguments");
    for (auto [argument, replacement] :
         llvm::zip(oldGuard.getArguments(), newBody->getArguments()))
      mapping.map(argument, replacement);

    SmallVector<std::pair<Operation *, Operation *>> operations;
    auto append = [&](Operation &op, bool guardYield) -> LogicalResult {
      StringRef target = guardYield ? StringRef("gfir.guard")
                                    : structuredName(op.getName().getStringRef());
      OperationState state(op.getLoc(), OperationName(target, context));
      state.addOperands(op.getOperands());
      if (!guardYield)
        state.addTypes(op.getResultTypes());
      NamedAttrList attributes(op.getAttrs());
      if (isa<sac::EffectOp>(op)) {
        attributes.erase("check_id");
        attributes.erase("observation_id");
      }
      state.addAttributes(attributes.getAttrs());
      for (unsigned index = 0; index < op.getNumRegions(); ++index)
        state.addRegion();
      Operation *cloned = Operation::create(state);
      newBody->push_back(cloned);
      for (auto [oldResult, newResult] :
           llvm::zip(op.getResults(), cloned->getResults()))
        mapping.map(oldResult, newResult);
      operations.push_back({&op, cloned});
      return success();
    };
    for (Operation &op : oldGuard) {
      if (op.hasTrait<OpTrait::IsTerminator>()) {
        if (failed(append(op, true)))
          return failure();
      } else if (failed(append(op, false)))
        return failure();
    }
    for (Operation &op : oldBody)
      if (failed(append(op, false)))
        return failure();

    for (auto [oldOp, newOp] : operations) {
      if (failed(remapOperands(*oldOp, *newOp)))
        return failure();
      // The guard's sac.yield became a resultless gfir.guard and has no regions.
      for (unsigned index = 0; index < oldOp->getNumRegions(); ++index)
        if (failed(cloneOrdinaryRegion(oldOp->getRegion(index),
                                       newOp->getRegion(index))))
          return failure();
    }
    return success();
  }

  LogicalResult cloneBlock(Block &source, Block &destination) {
    SmallVector<std::pair<Operation *, Operation *>> operations;
    for (Operation &op : source) {
      auto copy = clone(op);
      if (failed(copy))
        return failure();
      destination.push_back(*copy);
      operations.push_back({&op, *copy});
    }
    for (auto [oldOp, newOp] : operations)
      if (failed(remapOperands(*oldOp, *newOp)))
        return failure();
    return success();
  }

  LogicalResult remapOperands(Operation &source, Operation &copy) {
    for (unsigned index = 0; index < source.getNumOperands(); ++index) {
      Value mapped = mapping.lookupOrNull(source.getOperand(index));
      if (!mapped)
        return source.emitOpError()
               << "operand is outside the selected definition closure";
      copy.setOperand(index, mapped);
    }
    return success();
  }

  LogicalResult cloneRegions(Operation &source, Operation &copy, bool guarded) {
    if (guarded)
      return cloneGuardedBody(source, copy);
    for (unsigned index = 0; index < source.getNumRegions(); ++index)
      if (failed(cloneOrdinaryRegion(source.getRegion(index),
                                     copy.getRegion(index))))
        return failure();
    return success();
  }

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
    unsigned &state = emissionState_[declaration];
    if (state == 2) return success();
    if (state == 1)
      return declaration->emitOpError("nominal type declaration cycle");
    state = 1;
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
    StructuredCloner cloner(context, mapping);
    auto copy = cloner.clone(*declaration);
    if (failed(copy)) return failure();
    package_->getBody()->push_back(*copy);
    state = 2;
    return success();
  }

  LogicalResult emitDefinition(Operation *definition) {
    unsigned &state = emissionState_[definition];
    if (state == 2) return success();
    if (state == 1) {
      if (isa<sac::ModuleOp>(definition))
        return definition->emitOpError("module instance graph is cyclic");
      return definition->emitOpError("pure helper call graph is cyclic");
    }
    state = 1;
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
    StructuredCloner cloner(context, mapping);
    auto copy = cloner.clone(*definition);
    if (failed(copy)) return failure();
    if (auto module = dyn_cast<sac::ModuleOp>(definition)) {
      DictionaryAttr owner = module.getSourceOwnerAttr();
      if (!owner) owner = operationOwners_.lookup(module);
      (*copy)->setAttr("source_owner", owner);
    }
    package_->getBody()->push_back(*copy);
    state = 2;
    return success();
  }

  LogicalResult assignEffects() {
    Builder &b = builder;
    for (auto module : package_->getOps<gfir::ModuleOp>()) {
      for (Operation &operation : module.getBody().front()) {
        if (!isa<gfir::RuleOp, gfir::MethodOp>(operation)) continue;
        StringAttr symbol = SymbolTable::getSymbolName(&operation);
        std::string qualified = (module.getSymName() + "." + symbol.getValue()).str();
        DictionaryAttr registration;
        if (auto occurrence = operation.getAttrOfType<DictionaryAttr>("occurrence"))
          registration = occurrence;
        if (!registration)
          registration = syntheticOccurrence(b, qualified);
        int64_t observationOrdinal = 0;
        int64_t assertionOrdinal = 0;
        int64_t effectOrdinal = 0;
        WalkResult walk = operation.walk([&](gfir::EffectOp effect) -> WalkResult {
          DictionaryAttr occurrence;
          if (auto site = effect->getAttrOfType<DictionaryAttr>("site")) {
            auto converted = asOccurrence(b, site);
            if (succeeded(converted)) occurrence = *converted;
          }
          if (!occurrence)
            occurrence = syntheticOccurrence(b, qualified, effectOrdinal);
          ++effectOrdinal;
          if (effect.getKind() == "assert") {
            auto identity = b.getDictionaryAttr(
                {b.getNamedAttr("registration", registration),
                 b.getNamedAttr("check", occurrence),
                 b.getNamedAttr("obligation",
                                b.getI64IntegerAttr(assertionOrdinal++))});
            effect->setAttr("check_id", identity);
            effect->removeAttr("observation_id");
          } else {
            auto owner = b.getDictionaryAttr(
                {b.getNamedAttr("instance_path", b.getArrayAttr({}))});
            auto identity = b.getDictionaryAttr(
                {b.getNamedAttr("registration", registration),
                 b.getNamedAttr("site", occurrence),
                 b.getNamedAttr("ordinal",
                                b.getI64IntegerAttr(observationOrdinal++)),
                 b.getNamedAttr("invocation", b.getArrayAttr({})),
                 b.getNamedAttr("owner", owner)});
            effect->setAttr("observation_id", identity);
            effect->removeAttr("check_id");
          }
          effect->removeAttr("site");
          return WalkResult::advance();
        });
        if (walk.wasInterrupted()) return failure();
      }
    }
    return success();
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
    ArrayAttr declaredDomains = root_.getDomainsAttr();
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
    } else {
      domains.push_back(builder.getDictionaryAttr(
          {builder.getNamedAttr("name", builder.getStringAttr("default")),
           builder.getNamedAttr("edge", builder.getStringAttr("rising")),
           builder.getNamedAttr("clock", builder.getDictionaryAttr(
               {builder.getNamedAttr("generated",
                                     builder.getStringAttr("pyc_clk"))})),
           builder.getNamedAttr("reset", builder.getDictionaryAttr(
               {builder.getNamedAttr("generated",
                                     builder.getStringAttr("pyc_rst"))}))}));
    }
    state.addAttribute("domains", builder.getArrayAttr(domains));
    SmallVector<NamedAttribute> policy;
    policy.push_back(builder.getNamedAttr(
        "reset", builder.getStringAttr(resetSemantics)));
    if (DictionaryAttr model = root_.getExecutionModelAttr())
      for (StringRef key : {"profile", "state_output"})
        if (Attribute value = model.get(key))
          policy.push_back(builder.getNamedAttr(key, value));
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
    if (failed(buildRoot(resetSemantics)) || failed(assignEffects()) ||
        failed(rejectConstantReferences()))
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
             gfir::ModuleOp, gfir::RootOp>(op))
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
    if (auto effect = dyn_cast<gfir::EffectOp>(op)) {
      StringRef identity =
          effect.getKind() == "assert" ? "check_id" : "observation_id";
      if (!effect->getAttrOfType<DictionaryAttr>(identity)) {
        status = effect.emitOpError() << "linked effect requires " << identity;
        return WalkResult::interrupt();
      }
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
