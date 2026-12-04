#include "StructuredTransactionClosure.h"

#include "Dialect/ACIR/SourceCheckBudget.h"
#include "pycircuit/Dialect/ACIR/ACIRTypes.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/IRMapping.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/Twine.h"

#include <algorithm>
#include <deque>

using namespace mlir;

namespace acir::compiler {
namespace {

struct Occurrence;
struct ScopedValue {
  Occurrence *owner;
  Value value;
};

struct Occurrence {
  sac::ModuleOp module;
  std::string path;
  Occurrence *parent = nullptr;
  StringAttr instanceName;
  ArrayAttr observationOwner;
  DenseMap<Value, Occurrence *> receivers;
  DenseMap<Value, ScopedValue> aliases;
  IRMapping graph;
  DenseMap<StringAttr, StringAttr> names;
};

// Localize storage and graph values in one domain before expanding ordered
// calls. Each lexical declaration has a distinct binding per occurrence.
class TransactionClosure {
public:
  TransactionClosure(sac::ModuleOp source,
                     const llvm::StringMap<Operation *> &definitions)
      : source(source), definitions(definitions), builder(source.getContext()) {
    budget.setPhase("structured transaction closure");
  }
  FailureOr<OwningOpRef<sac::ModuleOp>> run();

private:
  LogicalResult enumerate(Occurrence &scope);
  FailureOr<Value> graphValue(Occurrence &scope, Value old);
  LogicalResult cloneGraph(Occurrence &scope);
  LogicalResult bindGraph();
  LogicalResult cloneRule(Occurrence &scope, sac::RuleOp rule, Operation *copy);
  FailureOr<Value> value(Occurrence &scope, IRMapping &mapping, Value operand);
  LogicalResult cloneBlock(Occurrence &scope, Block &old, OpBuilder &at,
                           IRMapping &mapping, bool terminator);
  LogicalResult inlineMethod(Occurrence &scope, sac::CallOp call, OpBuilder &at,
                             IRMapping &caller);
  LogicalResult cloneGuard(Occurrence &scope, Operation &callable, OpBuilder &at,
                           IRMapping &mapping);
  StringAttr name(Occurrence &scope, StringAttr original);

  sac::ModuleOp source;
  const llvm::StringMap<Operation *> &definitions;
  OpBuilder builder;
  ac::detail::SourceCheckBudget budget{ac::HardwareSourceCheckLimits{}};
  std::deque<Occurrence> scopes;
  DenseSet<Operation *> activeModules;
  DenseSet<std::pair<Occurrence *, Operation *>> activeMethods;
  llvm::StringSet<> names;
  SmallVector<std::pair<Occurrence *, Operation *>> graphCopies;
  SmallVector<std::tuple<Occurrence *, sac::RuleOp, Operation *>> rules;
  Block *ruleBody = nullptr;
  SmallVector<Value> ruleCaptures;
  DenseMap<Value, Value> captureArguments;
};

LogicalResult TransactionClosure::enumerate(Occurrence &scope) {
  if (activeModules.size() == 256 ||
      !activeModules.insert(scope.module).second)
    return scope.module.emitOpError("recursive or excessively nested instance tree");
  auto leave = llvm::scope_exit([&] { activeModules.erase(scope.module); });
  auto &body = scope.module.getBody().front();
  if (failed(budget.debit(1 + body.getNumArguments(), scope.module)))
    return failure();
  for (Operation &op : body)
    if (auto symbol = op.getAttrOfType<StringAttr>("sym_name"))
      if (!isa<sac::InstanceOp, sac::MethodOp>(op))
        scope.names.try_emplace(symbol, name(scope, symbol));

  DenseMap<Value, sac::CallOp> evaluations;
  for (auto call : body.getOps<sac::CallOp>()) {
    auto receiver = call.getReceiver();
    if (!receiver || !isa<ac::ModuleRefType>(receiver.getType()))
      continue;
    if (call.getInterfaceAttr() || !evaluations.try_emplace(receiver, call).second)
      return call.emitOpError("clocked instance requires one graph binding");
  }
  for (auto instance : body.getOps<sac::InstanceOp>()) {
    if (instance.getDomainsAttr())
      return instance.emitOpError("transaction closure requires instances in the same domain");
    auto callee = definitions.lookup(instance.getCallee());
    if (!isa_and_nonnull<sac::ModuleOp>(callee))
      return instance.emitOpError("instance has no closed definition");
    if (failed(budget.debit(16, instance)))
      return failure();
    auto path = (Twine(scope.path) + "." + instance.getSymName()).str();
    scopes.emplace_back(Occurrence{cast<sac::ModuleOp>(callee), std::move(path),
                                  &scope, instance.getSymNameAttr()});
    scope.receivers.try_emplace(instance.getHandle(), &scopes.back());
  }
  for (auto instance : body.getOps<sac::InstanceOp>()) {
    auto &child = *scope.receivers.lookup(instance.getHandle());
    auto evaluation = evaluations.lookup(instance.getHandle());
    auto &childBody = child.module.getBody().front();
    auto binds = evaluation ? ValueRange(evaluation.getInputs()) : ValueRange();
    auto parameters = instance.getParams();
    unsigned input = 0;
    unsigned parameter = 0;
    for (BlockArgument formal : childBody.getArguments()) {
      if (isa<ac::ModuleRefType>(formal.getType())) {
        auto actual = parameter < parameters.size()
                          ? scope.receivers.lookup(parameters[parameter++]) : nullptr;
        if (!actual)
          return instance.emitOpError("ModuleRef actual has no closed occurrence");
        child.receivers.try_emplace(formal, actual);
      } else {
        if (input >= binds.size())
          return instance.emitOpError("child input has no graph binding");
        child.aliases.try_emplace(formal, ScopedValue{&scope, binds[input++]});
      }
    }
    if (parameter != parameters.size() || input != binds.size())
      return instance.emitOpError("instance binding differs from callee signature");
    if (evaluation) {
      auto outputs = cast<sac::YieldOp>(childBody.getTerminator()).getValues();
      if (outputs.size() != evaluation.getNumResults())
        return evaluation.emitOpError("child result differs from graph binding");
      for (auto [result, output] : llvm::zip_equal(evaluation.getResults(), outputs))
        scope.aliases.try_emplace(result, ScopedValue{&child, output});
    }
  }
  for (auto instance : body.getOps<sac::InstanceOp>())
    if (failed(enumerate(*scope.receivers.lookup(instance.getHandle()))))
      return failure();
  return success();
}

StringAttr TransactionClosure::name(Occurrence &scope, StringAttr original) {
  if (scope.path.empty()) {
    names.insert(original.getValue());
    return original;
  }
  auto spelling = (Twine("__sac_instance") + scope.path + "." +
                   original.getValue()).str();
  while (!names.insert(spelling).second)
    spelling += "_";
  return builder.getStringAttr(spelling);
}

FailureOr<Value> TransactionClosure::graphValue(Occurrence &scope, Value old) {
  Occurrence *owner = &scope;
  DenseSet<std::pair<Occurrence *, Value>> visiting;
  while (!owner->graph.contains(old)) {
    if (failed(budget.debit(1, owner->module)))
      return failure();
    auto alias = owner->aliases.find(old);
    if (alias == owner->aliases.end() || !visiting.insert({owner, old}).second)
      return owner->module.emitOpError("unresolved or cyclic instance graph binding");
    owner = alias->second.owner;
    old = alias->second.value;
  }
  return owner->graph.lookup(old);
}

LogicalResult TransactionClosure::cloneGraph(Occurrence &scope) {
  for (Operation &sourceOp : scope.module.getBody().front().without_terminator()) {
    if (failed(budget.debit(1 + sourceOp.getNumOperands() + sourceOp.getNumResults(),
                            &sourceOp)))
      return failure();
    if (isa<sac::InstanceOp, sac::MethodOp>(sourceOp))
      continue;
    if (auto call = dyn_cast<sac::CallOp>(sourceOp))
      if (call.getReceiver() && isa<ac::ModuleRefType>(call.getReceiver().getType()))
        continue; // The child's graph yield is an SSA alias of this evaluation.
    auto rule = dyn_cast<sac::RuleOp>(sourceOp);
    IRMapping local;
    Operation *copy;
    if (rule) {
      OperationState state(rule.getLoc(), rule->getName());
      state.addAttributes(rule->getAttrs());
      state.addRegion();
      copy = builder.create(state);
    } else {
      copy = builder.clone(sourceOp, local);
    }
    if (auto symbol = sourceOp.getAttrOfType<StringAttr>("sym_name"))
      copy->setAttr("sym_name", scope.names.lookup(symbol));
    if (auto result = dyn_cast<sac::ResultOp>(copy))
      result.setRuleAttr(FlatSymbolRefAttr::get(
          scope.names.lookup(result.getRuleAttr().getAttr())));
    for (auto [original, result] : llvm::zip_equal(sourceOp.getResults(), copy->getResults()))
      scope.graph.map(original, result);
    if (rule)
      rules.emplace_back(&scope, rule, copy);
    else
      graphCopies.emplace_back(&scope, copy);
  }
  return success();
}

LogicalResult TransactionClosure::bindGraph() {
  for (auto [scope, graph] : graphCopies) {
    const auto *sourceBody = &scope->module.getBody().front();
    if (graph->walk([&](Operation *op) {
          for (OpOperand &operand : op->getOpOperands()) {
            Value old = operand.get();
            if (old.getParentBlock() != sourceBody)
              continue;
            auto current = graphValue(*scope, old);
            if (failed(current))
              return WalkResult::interrupt();
            operand.set(*current);
          }
          return WalkResult::advance();
        }).wasInterrupted())
      return failure();
  }
  return success();
}

FailureOr<Value> TransactionClosure::value(Occurrence &scope, IRMapping &mapping,
                                           Value operand) {
  if (Value local = mapping.lookupOrNull(operand))
    return local;
  auto wire = graphValue(scope, operand);
  if (failed(wire))
    return failure();
  auto [it, inserted] = captureArguments.try_emplace(*wire);
  if (inserted) {
    ruleCaptures.push_back(*wire);
    it->second = ruleBody->addArgument(wire->getType(), operand.getLoc());
  }
  mapping.map(operand, it->second);
  return it->second;
}

LogicalResult TransactionClosure::cloneBlock(Occurrence &scope, Block &old,
                                             OpBuilder &at, IRMapping &mapping,
                                             bool terminator) {
  for (Operation &op : old) {
    if (!terminator && op.hasTrait<OpTrait::IsTerminator>())
      continue;
    if (failed(budget.debit(1 + op.getNumOperands() + op.getNumResults(), &op)))
      return failure();
    if (auto call = dyn_cast<sac::CallOp>(op);
        call && (call.getSelf() ||
                 (call.getReceiver() && isa<ac::ModuleRefType>(call.getReceiver().getType())))) {
      if (failed(inlineMethod(scope, call, at, mapping)))
        return failure();
      continue;
    }
    for (Value operand : op.getOperands())
      if (failed(value(scope, mapping, operand)))
        return failure();
    auto *cloned = at.cloneWithoutRegions(op, mapping);
    // The physical instance disappears, but the observation still belongs to
    // the actual receiver of this ordered execution, not the caller's alias.
    if (auto effect = dyn_cast<sac::EffectOp>(op);
        effect && effect.getKind() != "assert" && scope.parent) {
      if (!scope.observationOwner) {
        SmallVector<Attribute> path;
        for (auto *owner = &scope; owner->parent; owner = owner->parent)
          path.push_back(owner->instanceName);
        if (failed(budget.debit(path.size(), effect)))
          return failure();
        std::reverse(path.begin(), path.end());
        scope.observationOwner = builder.getArrayAttr(path);
      }
      cloned->setAttr("logical_owner", scope.observationOwner);
    }
    for (auto [sourceRegion, targetRegion] : llvm::zip_equal(op.getRegions(), cloned->getRegions())) {
      for (Block &block : sourceRegion) {
        auto &target = targetRegion.emplaceBlock();
        IRMapping nested(mapping);
        for (BlockArgument argument : block.getArguments())
          nested.map(argument, target.addArgument(argument.getType(), argument.getLoc()));
        auto inner = OpBuilder::atBlockEnd(&target);
        if (failed(cloneBlock(scope, block, inner, nested, true)))
          return failure();
      }
    }
  }
  return success();
}

LogicalResult TransactionClosure::cloneGuard(Occurrence &scope, Operation &callable,
                                             OpBuilder &at, IRMapping &mapping) {
  if (callable.getNumRegions() == 1)
    return success();
  Block &body = callable.getRegion(0).front();
  Block &guard = callable.getRegion(1).front();
  IRMapping guardMapping;
  for (auto [argument, formal] : llvm::zip_equal(guard.getArguments(), body.getArguments()))
    if (Value mapped = mapping.lookupOrNull(formal))
      guardMapping.map(argument, mapped);
  if (failed(cloneBlock(scope, guard, at, guardMapping, false)))
    return failure();
  auto yield = cast<sac::YieldOp>(guard.getTerminator());
  auto predicate = value(scope, guardMapping, yield.getValues().front());
  if (failed(predicate))
    return failure();
  at.create<sac::GuardOp>(yield.getLoc(), *predicate);
  return success();
}

Value lexicalReceiver(Value handle) {
  while (auto argument = dyn_cast<BlockArgument>(handle)) {
    Operation *owner = argument.getOwner()->getParentOp();
    if (auto rule = dyn_cast<sac::RuleOp>(owner)) {
      handle = rule.getCaptures()[argument.getArgNumber()];
    } else if (auto method = dyn_cast<sac::MethodOp>(owner)) {
      unsigned firstCapture = method.getFunctionType().getNumInputs();
      if (argument.getArgNumber() < firstCapture)
        return {};
      handle = method.getCaptures()[argument.getArgNumber() - firstCapture];
    } else {
      break;
    }
  }
  return handle;
}

LogicalResult TransactionClosure::inlineMethod(Occurrence &scope, sac::CallOp call,
                                                OpBuilder &at, IRMapping &caller) {
  auto *receiver = call.getSelf() ? &scope
                                 : scope.receivers.lookup(lexicalReceiver(call.getReceiver()));
  if (!receiver || !call.getInterfaceAttr())
    return call.emitOpError("Method call has no closed receiver");
  auto method = sac::findMethod(receiver->module, call.getInterfaceAttr());
  if (!method || !activeMethods.insert({receiver, method}).second)
    return call.emitOpError("unresolved or recursive closed Method call");
  auto leave = llvm::scope_exit([&] { activeMethods.erase({receiver, method}); });
  auto &body = method.getBody().front();
  if (body.getNumArguments() != call.getInputs().size() + method.getCaptures().size())
    return call.emitOpError("Method argument and capture count differs from its body");
  IRMapping mapping;
  for (auto [formal, actual] :
       llvm::zip_equal(body.getArguments().take_front(call.getInputs().size()), call.getInputs())) {
    auto operand = value(scope, caller, actual);
    if (failed(operand))
      return failure();
    mapping.map(formal, *operand);
  }
  for (auto [formal, capture] :
       llvm::zip_equal(body.getArguments().drop_front(call.getInputs().size()), method.getCaptures())) {
    // ModuleRefs have identity but no data lane in the caller's Rule.
    if (isa<ac::ModuleRefType>(capture.getType()))
      continue;
    auto operand = value(*receiver, mapping, capture);
    if (failed(operand))
      return failure();
    mapping.map(formal, *operand);
  }
  if (failed(cloneGuard(*receiver, *method, at, mapping)) ||
      failed(cloneBlock(*receiver, body, at, mapping, false)))
    return failure();
  auto outputs = cast<sac::YieldOp>(body.getTerminator()).getValues();
  if (outputs.size() != call.getNumResults())
    return call.emitOpError("closed Method result count differs");
  for (auto [result, output] : llvm::zip_equal(call.getResults(), outputs)) {
    auto operand = value(*receiver, mapping, output);
    if (failed(operand))
      return failure();
    caller.map(result, *operand);
  }
  return success();
}

LogicalResult TransactionClosure::cloneRule(Occurrence &scope, sac::RuleOp rule,
                                            Operation *copy) {
  ruleBody = &copy->getRegion(0).emplaceBlock();
  ruleCaptures.clear();
  captureArguments.clear();
  IRMapping mapping;
  auto at = OpBuilder::atBlockEnd(ruleBody);
  auto &body = rule.getBody().front();
  for (auto [formal, capture] : llvm::zip_equal(body.getArguments(), rule.getCaptures())) {
    if (isa<ac::ModuleRefType>(capture.getType()))
      continue;
    auto operand = value(scope, mapping, capture);
    if (failed(operand))
      return failure();
    mapping.map(formal, *operand);
  }
  if (failed(cloneGuard(scope, *rule, at, mapping)) ||
      failed(cloneBlock(scope, body, at, mapping, true)))
    return failure();
  copy->setOperands(ruleCaptures);
  SmallVector<Type> inputs;
  llvm::append_range(inputs, ValueRange(ruleCaptures).getTypes());
  copy->setAttr("function_type",
      TypeAttr::get(builder.getFunctionType(inputs, rule.getFunctionType().getResults())));
  return success();
}

FailureOr<OwningOpRef<sac::ModuleOp>> TransactionClosure::run() {
  scopes.emplace_back(Occurrence{source, {}});
  auto &root = scopes.front();
  if (failed(enumerate(root)))
    return failure();
  IRMapping mapping;
  OwningOpRef<sac::ModuleOp> closed(cast<sac::ModuleOp>(
      builder.cloneWithoutRegions(*source, mapping)));
  auto &body = closed->getBody().emplaceBlock();
  for (BlockArgument original : source.getBody().front().getArguments())
    root.graph.map(original, body.addArgument(original.getType(), original.getLoc()));
  builder.setInsertionPointToEnd(&body);
  for (auto &scope : scopes)
    if (failed(cloneGraph(scope)))
      return failure();
  if (failed(bindGraph()))
    return failure();
  for (auto [scope, rule, copy] : rules)
    if (failed(cloneRule(*scope, rule, copy)))
      return failure();
  auto yield = cast<sac::YieldOp>(source.getBody().front().getTerminator());
  SmallVector<Value> values;
  for (Value operand : yield.getValues()) {
    auto actual = graphValue(root, operand);
    if (failed(actual))
      return failure();
    values.push_back(*actual);
  }
  builder.create<sac::YieldOp>(yield.getLoc(), values);
  return closed;
}

// Gather the state declarations reachable through calls on the same receiver.
// A declaration may have several field or row writers. The hardware proof
// will resolve the write domains after closure places them on one actual owner.
void collectStateWrites(sac::ModuleOp module, SmallVector<Operation *> pending,
                        DenseSet<Value> &writes, bool *externalCall = nullptr) {
  DenseSet<Operation *> visited;
  while (!pending.empty()) {
    auto *body = pending.pop_back_val();
    if (!visited.insert(body).second)
      continue;
    body->walk([&](Operation *op) {
      if (auto store = dyn_cast<sac::StoreOp>(op)) {
        if (Value state = lexicalReceiver(store.getState()))
          if (state.getDefiningOp<sac::StateOp>())
            writes.insert(state);
      } else if (auto call = dyn_cast<sac::CallOp>(op)) {
        if (!call.getInterfaceAttr())
          return;
        if (call.getSelf()) {
          if (auto method = sac::findMethod(module, call.getInterfaceAttr())) {
            pending.push_back(method);
            if (externalCall)
              // A writable formal may forward the actual state to another
              // Method. Leave its write-domain proof to the bound closure.
              for (Value actual : call.getInputs())
                if (Value state = lexicalReceiver(actual);
                    state && state.getDefiningOp<sac::StateOp>())
                  writes.insert(state);
          }
        } else if (externalCall && call.getReceiver() &&
                   isa<ac::ModuleRefType>(call.getReceiver().getType())) {
          *externalCall = true;
        }
      }
    });
  }
}

} // namespace

bool mayShareStructuredState(sac::ModuleOp module) {
  auto &graph = module.getBody().front();
  for (auto instance : graph.getOps<sac::InstanceOp>())
    if (!instance.getParams().empty())
      return true;

  DenseSet<Value> earlierWrites;
  for (auto rule : graph.getOps<sac::RuleOp>()) {
    DenseSet<Value> writes;
    bool externalCall = false;
    collectStateWrites(module, {rule}, writes, &externalCall);
    if (externalCall)
      return true;
    for (Value state : writes)
      if (!earlierWrites.insert(state).second)
        return true;
  }
  return false;
}

bool needsStructuredTransactionClosure(
    ArrayRef<Operation *> selected, const llvm::StringMap<Operation *> &modules) {
  DenseMap<Operation *, DenseSet<Value>> autonomousWrites, methodWrites;
  auto sharesState = [&](sac::CallOp call, ac::ModuleRefType receiver) {
    auto owner = dyn_cast_or_null<sac::ModuleOp>(modules.lookup(receiver.getModule().getValue()));
    if (!owner || !call.getInterfaceAttr())
      return false;
    auto method = sac::findMethod(owner, call.getInterfaceAttr());
    if (!method)
      return false;
    auto [local, newOwner] = autonomousWrites.try_emplace(owner);
    if (newOwner) {
      SmallVector<Operation *> roots;
      for (auto rule : owner.getBody().front().getOps<sac::RuleOp>())
        roots.push_back(rule);
      collectStateWrites(owner, std::move(roots), local->second);
    }
    if (local->second.empty())
      return false;
    auto [remote, newMethod] = methodWrites.try_emplace(method);
    if (newMethod)
      collectStateWrites(owner, {method}, remote->second);
    return llvm::any_of(remote->second, [&](Value state) {
      return local->second.contains(state);
    });
  };
  return llvm::any_of(selected, [&](Operation *definition) {
    if (!isa<sac::ModuleOp>(definition))
      return false;
    return definition->walk([&](Operation *op) {
      if (auto instance = dyn_cast<sac::InstanceOp>(op); instance && !instance.getParams().empty())
        return WalkResult::interrupt();
      auto call = dyn_cast<sac::CallOp>(op);
      if (!call || !call.getReceiver())
        return WalkResult::advance();
      Type type = call.getReceiver().getType();
      // The ordered GFIR body can bind another instance in a Rule. A
      // Method's external receiver instead belongs to its caller's closure.
      if (isa<ac::QueueType, ac::PrimitiveType, ac::ModuleRefType>(type) &&
          call->getParentOfType<sac::MethodOp>())
        return WalkResult::interrupt();
      if (auto receiver = dyn_cast<ac::ModuleRefType>(type);
          receiver && call->getParentOfType<sac::RuleOp>() && sharesState(call, receiver))
        return WalkResult::interrupt();
      return WalkResult::advance();
    }).wasInterrupted();
  });
}

FailureOr<OwningOpRef<sac::ModuleOp>>
closeStructuredTransactions(sac::ModuleOp root,
                            const llvm::StringMap<Operation *> &modules) {
  return TransactionClosure(root, modules).run();
}

} // namespace acir::compiler
