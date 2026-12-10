#include "StructuredExecutionProjection.h"

#include "Dialect/ACIR/HardwareValueProofs.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/IRMapping.h"
#include "mlir/IR/Verifier.h"
#include "llvm/ADT/APSInt.h"

using namespace mlir;

namespace acir::compiler {
namespace {

struct RequestProjection {
  ac::SourceMethodOp submit, take, snapshot;
  ac::SourceMethodOp process;
  ac::SourceInstanceOp worker;
  ac::SourceStateOp accepted, gap;
  Type request, response, bit;
  StringAttr enabled, valid;
  ac::StructOp requestRecord;
};

template <typename Op>
SmallVector<Op> collect(Operation *scope) {
  SmallVector<Op> result;
  scope->walk([&](Op op) { result.push_back(op); });
  return result;
}

/// Resolve the original graph value behind one Rule/Method capture.
Value capturedValue(Value value) {
  auto argument = dyn_cast_or_null<BlockArgument>(value);
  if (!argument)
    return value;
  if (auto rule = dyn_cast<ac::SourceRuleOp>(argument.getOwner()->getParentOp()))
    return rule.getCaptures()[argument.getArgNumber()];
  if (auto method = dyn_cast<ac::SourceMethodOp>(argument.getOwner()->getParentOp())) {
    unsigned inputs = method.getFunctionType().getNumInputs();
    if (argument.getArgNumber() >= inputs)
      return method.getCaptures()[argument.getArgNumber() - inputs];
  }
  return value;
}

bool calls(ac::SourceCallOp call, Value receiver, StringRef method) {
  return capturedValue(call.getReceiver()) == receiver && call.getInterfaceAttr() &&
         call.getInterfaceAttr().getValue() == method;
}

bool belongsToTrueArm(Operation *op, Value record, StringAttr field) {
  auto branch = dyn_cast_or_null<ac::SourceIfOp>(op->getParentOp());
  if (!branch || op->getParentRegion() != &branch.getThenBody())
    return false;
  auto access = branch.getPredicate().getDefiningOp<ac::StructGetOp>();
  return access && access.getFieldAttr() == field && access.getValue() == record;
}

template <typename Callable>
bool unconditional(Callable call, const ac::HardwareAnalysis &analysis) {
  if (call.getGuard().empty())
    return true;
  auto yield = cast<ac::SourceYieldOp>(call.getGuard().front().front().getTerminator());
  return yield.getValues().size() == 1 &&
         ac::detail::literalIs(yield.getValues().front(), 1, analysis, call);
}

bool hasOrderedChecks(Operation *op) {
  return op->walk([](Operation *nested) {
    return isa<ac::SourceEffectOp, ac::SourceGuardOp>(nested) ? WalkResult::interrupt()
                                                 : WalkResult::advance();
  }).wasInterrupted();
}

bool isBitOne(Type type, const ac::HardwareAnalysis &analysis, Operation *site) {
  if (!isa<ac::BitsType>(type))
    return false;
  auto width = analysis.getPackedWidth(type, {}, site);
  return succeeded(width) && *width == 1;
}

FailureOr<RequestProjection> planRequests(
    ac::SourceModuleOp root, const llvm::StringMap<Operation *> &modules,
    const ac::HardwareAnalysis &analysis) {
  auto contract = root.getExecutionModelAttr();
  if (!contract || contract.size() != 13)
    return root.emitOpError("request execution requires its closed role declaration");
  auto role = [&](StringRef name) { return contract.getAs<StringAttr>(name); };
  for (StringRef name : {"worker", "ingress", "egress", "process", "snapshot",
                         "submit", "take", "transfer", "enabled", "valid",
                         "accepted", "wait_state"})
    if (!role(name) || (name != "wait_state" && role(name).getValue().empty()))
      return root.emitOpError() << "missing request execution role: " << name;
  auto interval = contract.getAs<IntegerAttr>("interval");
  if (!interval || (interval.getInt() != 1 && interval.getInt() != 2) ||
      (interval.getInt() == 1) != role("wait_state").getValue().empty() ||
      role("wait_state") == role("accepted"))
    return root.emitOpError("request timing requires interval 1 or 2 with matching private wait state");

  auto signature = root.getFunctionType();
  auto domains = root.getDomainsAttr();
  auto parameters = root.getParametersAttr();
  if (signature.getNumInputs() || signature.getNumResults() ||
      (parameters && !parameters.empty()) || root.getRootKind() == "system" ||
      !domains || domains.size() != 1 ||
      domains[0] != StringAttr::get(root.getContext(), "default"))
    return root.emitOpError("request execution requires a callable-only module in the default domain");

  ac::SourceInstanceOp worker;
  ac::SourceQueueOp ingress, egress;
  ac::SourceStateOp accepted, gap;
  ac::SourceRuleOp transfer;
  RequestProjection plan;
  auto &body = root.getBody().front();
  for (Operation &op : body) {
    if (auto instance = dyn_cast<ac::SourceInstanceOp>(op);
        instance && instance.getSymNameAttr() == role("worker") && !worker)
      worker = instance;
    else if (auto queue = dyn_cast<ac::SourceQueueOp>(op);
             queue && queue.getSymNameAttr() == role("ingress") && !ingress)
      ingress = queue;
    else if (auto queue = dyn_cast<ac::SourceQueueOp>(op);
             queue && queue.getSymNameAttr() == role("egress") && !egress)
      egress = queue;
    else if (auto state = dyn_cast<ac::SourceStateOp>(op);
             state && state.getSymNameAttr() == role("accepted") && !accepted)
      accepted = state;
    else if (auto state = dyn_cast<ac::SourceStateOp>(op);
             state && state.getSymNameAttr() == role("wait_state") && !gap)
      gap = state;
    else if (auto rule = dyn_cast<ac::SourceRuleOp>(op);
             rule && rule.getSymNameAttr() == role("transfer") && !transfer)
      transfer = rule;
    else if (auto method = dyn_cast<ac::SourceMethodOp>(op)) {
      if (method.getSymNameAttr() == role("submit") && !plan.submit)
        plan.submit = method;
      else if (method.getSymNameAttr() == role("take") && !plan.take)
        plan.take = method;
      else if (method.getSymNameAttr() == role("snapshot") && !plan.snapshot)
        plan.snapshot = method;
      else
        return method.emitOpError("extra callable prevents request execution projection");
    } else if (!isa<ac::SourceYieldOp, ac::SourceCallOp, ac::SourceLoadOp, ac::BitsConstantOp>(op)) {
      return op.emitOpError("extra wrapper work prevents request execution projection");
    }
  }
  if (!worker || !ingress || !egress || !accepted || !transfer || !plan.submit ||
      !plan.take || !plan.snapshot || !worker.getParams().empty() ||
      !isa<ac::BitsType>(accepted.getInitial().getType()) ||
      !accepted.getInitial().getDefiningOp<ac::BitsConstantOp>())
    return root.emitOpError("request execution requires one worker, two queues and a known acceptance counter");
  if (interval.getInt() == 2 &&
      (!gap || !isBitOne(gap.getInitial().getType(), analysis, gap) ||
       !gap.getInitial().getDefiningOp<ac::BitsConstantOp>()))
    return root.emitOpError("interval 2 requires one known Bits1 wait state");
  for (auto queue : {ingress, egress})
    if (queue.getPolicy() != "downstream_pop" ||
        cast<IntegerAttr>(queue.getDepthAttr()).getValue().ugt(255) ||
        cast<IntegerAttr>(queue.getLatencyAttr()).getValue().ugt(255) ||
        queue.getInValid() || queue.getInData() || queue.getOutReady())
      return queue.emitOpError("request transport requires a bounded unbound downstream-pop FIFO");
  for (auto call : body.getOps<ac::SourceCallOp>())
    if (call.getReceiver() != worker.getHandle() || call.getInterfaceAttr() ||
        !call.getInputs().empty() || call.getNumResults())
      return call.emitOpError("the worker may only bind to the wrapper's default domain");

  auto workerDef = dyn_cast_or_null<ac::SourceModuleOp>(modules.lookup(worker.getCallee()));
  auto process = workerDef ? ac::findSourceMethod(workerDef, role("process")) : ac::SourceMethodOp();
  if (!process || workerDef.getFunctionType().getNumInputs() ||
      workerDef.getFunctionType().getNumResults() ||
      !unconditional(process, analysis) || hasOrderedChecks(workerDef) ||
      !collect<ac::SourceInstanceOp>(workerDef).empty() ||
      !collect<ac::SourceQueueOp>(workerDef).empty() ||
      !collect<ac::SourceMemoryOp>(workerDef).empty() ||
      !collect<ac::SourceRegisterOp>(workerDef).empty() ||
      !collect<ac::SourceExplicitMemoryOp>(workerDef).empty() ||
      !collect<ac::SourceRuleOp>(workerDef).empty() ||
      !collect<ac::SourceCallOp>(workerDef).empty())
    return root.emitOpError("request execution requires a resource-free worker with an unconditional process method");

  auto offerType = plan.submit.getFunctionType(), takeType = plan.take.getFunctionType();
  auto processType = process.getFunctionType();
  if (offerType.getNumInputs() != 1 || offerType.getNumResults() != 1 ||
      !isBitOne(offerType.getResult(0), analysis, plan.submit) ||
      takeType.getNumInputs() || takeType.getNumResults() != 1 ||
      processType.getNumInputs() != 1 || processType.getNumResults() != 1 ||
      plan.snapshot.getFunctionType().getNumInputs() ||
      !llvm::all_of(plan.snapshot.getFunctionType().getResults(),
                    [](Type type) { return isa<ac::BitsType>(type); }))
    return root.emitOpError("request execution roles have incompatible ABI signatures");
  plan.request = offerType.getInput(0);
  plan.response = takeType.getResult(0);
  plan.bit = offerType.getResult(0);
  plan.enabled = role("enabled");
  plan.valid = role("valid");
  if (!ac::areEquivalentHardwareTypes(plan.request, processType.getInput(0)) ||
      !ac::areEquivalentHardwareTypes(plan.request, ingress.getElement()) ||
      !ac::areEquivalentHardwareTypes(plan.response, processType.getResult(0)) ||
      !ac::areEquivalentHardwareTypes(plan.response, egress.getElement()))
    return root.emitOpError("request, response and transport element types must agree");
  auto findRecord = [&](Type type) {
    auto nominal = dyn_cast<ac::StructType>(type);
    return nominal ? analysis.lookupStruct(nominal) : ac::StructOp();
  };
  auto checkField = [&](ac::StructOp record, StringAttr name) {
    bool found = false;
    if (!record)
      return false;
    for (Attribute raw : record.getFields()) {
      auto field = cast<DictionaryAttr>(raw);
      Type type = field.getAs<TypeAttr>("type").getValue();
      if (!isa<ac::BitsType>(type))
        return false;
      if (field.getAs<StringAttr>("name") == name)
        found = isBitOne(type, analysis, root);
    }
    return found;
  };
  plan.requestRecord = findRecord(plan.request);
  if (!checkField(plan.requestRecord, plan.enabled) ||
      !checkField(findRecord(plan.response), plan.valid))
    return root.emitOpError("request and response must be flat Bits records with a Bits1 protocol field");

  for (auto callable : {plan.submit, plan.take, plan.snapshot})
    if (!unconditional(callable, analysis) || hasOrderedChecks(callable))
      return callable.emitOpError("request execution roles require total guards and no explicit effects");
  if (!unconditional(transfer, analysis) || hasOrderedChecks(transfer))
    return transfer.emitOpError("request transfer requires an unconditional atomic Rule");

  auto returned = [](ac::SourceMethodOp method) {
    return cast<ac::SourceYieldOp>(method.getBody().front().getTerminator()).getValues();
  };
  auto request = plan.submit.getBody().front().getArgument(0);
  auto offer = collect<ac::SourceCallOp>(plan.submit);
  auto counterWrites = collect<ac::SourceStoreOp>(plan.submit);
  if (offer.size() != 1 || !calls(offer.front(), ingress.getHandle(), "push") ||
      offer.front().getInputs().size() != 1 || offer.front().getInputs().front() != request ||
      !belongsToTrueArm(offer.front(), request, plan.enabled) ||
      offer.front()->getParentOp()->getParentOp() != plan.submit ||
      counterWrites.size() != 1 || collect<ac::SourceIfOp>(plan.submit).size() != 1 ||
      !ac::detail::literalIs(returned(plan.submit).front(), 1, analysis, plan.submit))
    return plan.submit.emitOpError("submit must push the enabled request unchanged and acknowledge it once");
  auto counter = counterWrites.front();
  auto add = counter.getValue().getDefiningOp<ac::BitsBinaryOp>();
  auto load = add ? add.getLhs().getDefiningOp<ac::SourceLoadOp>() : ac::SourceLoadOp();
  if (capturedValue(counter.getState()) != accepted.getHandle() ||
      counter.getFieldsAttr() || !counter.getIndices().empty() ||
      counter->getParentRegion() != offer.front()->getParentRegion() ||
      !load || capturedValue(load.getState()) != accepted.getHandle() ||
      load.getFieldsAttr() || !load.getIndices().empty() || add.getOpcode() != "add" ||
      !ac::detail::literalIs(add.getRhs(), 1, analysis, counter))
    return counter.emitOpError("submit must increment the acceptance counter in its enabled arm");

  auto take = collect<ac::SourceCallOp>(plan.take);
  if (take.size() != 1 || !calls(take.front(), egress.getHandle(), "pop") ||
      take.front()->getParentOp() != plan.take || returned(plan.take).front() != take.front().getResult(0) ||
      !collect<ac::SourceStoreOp>(plan.take).empty() || !collect<ac::SourceIfOp>(plan.take).empty())
    return plan.take.emitOpError("take must return the unmodified egress pop");
  auto moves = collect<ac::SourceCallOp>(transfer);
  if (moves.size() != 3 || !calls(moves[0], ingress.getHandle(), "pop") ||
      !calls(moves[1], worker.getHandle(), role("process").getValue()) ||
      !calls(moves[2], egress.getHandle(), "push") ||
      moves[0]->getBlock() != moves[1]->getBlock() ||
      moves[1].getInputs().size() != 1 || moves[2].getInputs().size() != 1 ||
      moves[1].getInputs().front() != moves[0].getResult(0) ||
      moves[2].getInputs().front() != moves[1].getResult(0) ||
      !belongsToTrueArm(moves[2], moves[1].getResult(0), plan.valid) ||
      moves[2]->getParentOp()->getBlock() != moves[1]->getBlock())
    return transfer.emitOpError("transfer must move one ingress result through process to the valid egress arm");

  auto transferWrites = collect<ac::SourceStoreOp>(transfer);
  auto branches = collect<ac::SourceIfOp>(transfer);
  if (gap) {
    auto wait = dyn_cast_or_null<ac::SourceIfOp>(moves[0]->getParentOp());
    auto read = wait ? wait.getPredicate().getDefiningOp<ac::SourceLoadOp>() : ac::SourceLoadOp();
    if (!wait || wait->getParentOp() != transfer || moves[0]->getParentRegion() != &wait.getElseBody() ||
        !read || capturedValue(read.getState()) != gap.getHandle() ||
        read.getFieldsAttr() || !read.getIndices().empty() ||
        branches.size() != 2 || transferWrites.size() != 2)
      return transfer.emitOpError("interval 2 transfer must issue only in the clear wait-state arm");
    bool cleared = false, set = false;
    for (auto write : transferWrites) {
      if (capturedValue(write.getState()) != gap.getHandle() || write.getFieldsAttr() ||
          !write.getIndices().empty())
        return write.emitOpError("interval 2 may update only its private wait state");
      cleared |= write->getParentRegion() == &wait.getThenBody() &&
                 ac::detail::literalIs(write.getValue(), 0, analysis, write);
      set |= write->getParentRegion() == &wait.getElseBody() &&
             ac::detail::literalIs(write.getValue(), 1, analysis, write);
    }
    if (!cleared || !set)
      return transfer.emitOpError("interval 2 requires exactly one stall cycle between offers");
  } else if (moves[0]->getParentOp() != transfer || !transferWrites.empty() || branches.size() != 1) {
    return transfer.emitOpError("interval 1 transfer cannot depend on hidden timing state");
  }

  for (auto call : collect<ac::SourceCallOp>(plan.snapshot)) {
    auto callee = call.getInterfaceAttr() ? ac::findSourceMethod(workerDef, call.getInterfaceAttr()) : ac::SourceMethodOp();
    if (capturedValue(call.getReceiver()) != worker.getHandle() || !callee || callee == process ||
        !unconditional(callee, analysis) || !collect<ac::SourceStoreOp>(callee).empty())
      return call.emitOpError("snapshot may only call a read-only worker method");
  }
  if (!collect<ac::SourceStoreOp>(plan.snapshot).empty())
    return plan.snapshot.emitOpError("snapshot must be read-only");
  if (gap)
    for (auto read : collect<ac::SourceLoadOp>(plan.snapshot))
      if (capturedValue(read.getState()) == gap.getHandle())
        return read.emitOpError("snapshot cannot expose private timing state");
  plan.process = process;
  plan.worker = worker;
  plan.accepted = accepted;
  plan.gap = gap;
  return plan;
}

Operation *create(OpBuilder &builder, Location loc, StringRef name,
                  ValueRange operands, TypeRange results = {},
                  ArrayRef<NamedAttribute> attributes = {}, unsigned regions = 0) {
  OperationState state(loc, name);
  state.addOperands(operands);
  state.addTypes(results);
  state.addAttributes(attributes);
  for (unsigned index = 0; index < regions; ++index)
    state.addRegion();
  return builder.create(state);
}

LogicalResult removeTransport(ac::SourceModuleOp module, StringRef snapshot,
                              ac::SourceStateOp gap) {
  Block &graph = module.getBody().front();
  for (auto rule : llvm::make_early_inc_range(graph.getOps<ac::SourceRuleOp>()))
    rule.erase();
  for (auto method : llvm::make_early_inc_range(graph.getOps<ac::SourceMethodOp>()))
    if (method.getSymName() != snapshot)
      method.erase();
  for (auto queue : llvm::make_early_inc_range(graph.getOps<ac::SourceQueueOp>())) {
    if (!queue->use_empty())
      return queue.emitOpError("transport handle escapes the verified execution roles");
    queue.erase();
  }
  if (gap) {
    for (Operation *user : llvm::make_early_inc_range(gap.getHandle().getUsers())) {
      if (!isa<ac::SourceLoadOp>(user) || !user->use_empty())
        return gap.emitOpError("private wait state escapes the verified transport");
      user->erase();
    }
    gap.erase();
  }
  return success();
}

/// Both views use the same submitted value, worker and architectural snapshot.
/// Timing retains the autonomous transfer and queue contracts. Functional
/// replaces just those verified roles with one transaction per enabled offer.
LogicalResult materializeBoundary(ac::SourceModuleOp module, RequestProjection &plan,
                                  const IRMapping &mapping, bool timing) {
  Block &graph = module.getBody().front();
  OpBuilder builder(module.getContext());
  Location loc = module.getLoc();
  if (!timing) {
    auto gap = plan.gap ? mapping.lookup(plan.gap.getHandle()).getDefiningOp<ac::SourceStateOp>()
                       : ac::SourceStateOp();
    if (failed(removeTransport(module, plan.snapshot.getSymName(), gap)))
      return failure();
  }
  Value request = graph.addArgument(plan.request, loc);
  Value active = graph.addArgument(plan.bit, loc);
  Value consume;
  if (timing)
    consume = graph.addArgument(plan.bit, loc);
  auto beginRule = [&](StringRef name, ValueRange captures, TypeRange results) {
    builder.setInsertionPoint(graph.getTerminator());
    auto rule = cast<ac::SourceRuleOp>(create(
        builder, loc, ac::SourceRuleOp::getOperationName(), captures, {},
        {builder.getNamedAttr("sym_name", builder.getStringAttr(name)),
         builder.getNamedAttr("function_type", TypeAttr::get(
             builder.getFunctionType(captures.getTypes(), results)))}, 1));
    auto &block = rule.getBody().emplaceBlock();
    for (Value capture : captures)
      block.addArgument(capture.getType(), loc);
    builder.setInsertionPointToEnd(&block);
    return rule;
  };
  auto call = [&](ac::SourceMethodOp method, ValueRange inputs, Value receiver = {}) {
    auto signature = method.getFunctionType();
    SmallVector<Type> argumentTypes;
    if (receiver)
      argumentTypes.push_back(receiver.getType());
    llvm::append_range(argumentTypes, signature.getInputs());
    return ac::SourceCallOp::create(
        builder, loc, signature.getResults(), receiver,
        receiver ? UnitAttr() : builder.getUnitAttr(), method.getSymNameAttr(),
        IntegerAttr(), TypeAttr::get(builder.getFunctionType(argumentTypes, signature.getResults())), inputs);
  };
  auto one = [&](Type type) {
    auto literal = ac::MathIntAttr::get(builder.getContext(), llvm::APSInt::getUnsigned(1));
    return create(builder, loc, ac::BitsConstantOp::getOperationName(), {}, {type},
                  {builder.getNamedAttr("value", literal)})->getResult(0);
  };
  auto field = [&](Value record, StringAttr name, Type type) {
    return create(builder, loc, ac::StructGetOp::getOperationName(), {record}, {type},
                  {builder.getNamedAttr("field", name)})->getResult(0);
  };
  auto compare = [&](StringRef predicate, Value left, Value right) {
    return create(builder, loc, ac::BitsCompareOp::getOperationName(), {left, right}, {plan.bit},
                  {builder.getNamedAttr("predicate", builder.getStringAttr(predicate))})->getResult(0);
  };

  // A separate validation Rule keeps unknown checks out of the FIFO's offer
  // proposal. All Rules still share one hardware commit boundary.
  auto validation = beginRule("__pyc_validate_request", {request, active}, {});
  auto &validationBody = validation.getBody().front();
  Value incoming = validationBody.getArgument(0);
  ac::SourceGuardOp::create(builder, loc, validationBody.getArgument(1));
  ac::SourceGuardOp::create(builder, loc, field(incoming, plan.enabled, plan.bit));
  Value trueBit = one(plan.bit), known = trueBit;
  for (Attribute raw : plan.requestRecord.getFields()) {
    auto item = cast<DictionaryAttr>(raw);
    auto value = field(incoming, item.getAs<StringAttr>("name"), item.getAs<TypeAttr>("type").getValue());
    auto hasValue = compare("case_eq", compare("eq", value, value), trueBit);
    known = create(builder, loc, ac::BitsBinaryOp::getOperationName(), {known, hasValue}, {plan.bit},
                   {builder.getNamedAttr("opcode", builder.getStringAttr("and"))})->getResult(0);
  }
  create(builder, loc, ac::SourceEffectOp::getOperationName(), {known}, {},
         {builder.getNamedAttr("kind", builder.getStringAttr("assert")),
          builder.getNamedAttr("message", builder.getStringAttr("execution admission requires known request data"))});
  ac::SourceYieldOp::create(builder, loc, ValueRange{});

  ac::SourceRuleOp offer, completion;
  if (timing) {
    offer = beginRule("__pyc_timing_offer", {request, active}, {plan.bit});
    ac::SourceGuardOp::create(builder, loc, offer.getBody().front().getArgument(1));
    ac::SourceYieldOp::create(
        builder, loc, call(plan.submit, {offer.getBody().front().getArgument(0)}).getOutputs());
    completion = beginRule("__pyc_timing_consume", {consume}, {plan.response});
    ac::SourceGuardOp::create(builder, loc, completion.getBody().front().getArgument(0));
    ac::SourceYieldOp::create(builder, loc, call(plan.take, {}).getOutputs());
  } else {
    offer = beginRule("__pyc_functional_offer", {active}, {plan.bit});
    ac::SourceGuardOp::create(builder, loc, offer.getBody().front().getArgument(0));
    ac::SourceYieldOp::create(builder, loc, ValueRange{one(plan.bit)});

    Value worker = mapping.lookup(plan.worker.getHandle());
    Value accepted = mapping.lookup(plan.accepted.getHandle());
    completion = beginRule("__pyc_functional_execute", {request, active, accepted, worker}, {plan.response});
    auto &execute = completion.getBody().front();
    auto packet = execute.getArgument(0);
    ac::SourceGuardOp::create(builder, loc, execute.getArgument(1));
    ac::SourceGuardOp::create(builder, loc, field(packet, plan.enabled, plan.bit));
    auto counter = execute.getArgument(2);
    Type counterType = plan.accepted.getInitial().getType();
    Value current = ac::SourceLoadOp::create(builder, loc, counterType, counter, ValueRange{}, ArrayAttr());
    auto next = create(builder, loc, ac::BitsBinaryOp::getOperationName(),
                       {current, one(counterType)}, {counterType},
                       {builder.getNamedAttr("opcode", builder.getStringAttr("add"))})->getResult(0);
    ac::SourceStoreOp::create(builder, loc, counter, next, ValueRange{}, ArrayAttr(),
                         ArrayAttr());
    ac::SourceYieldOp::create(builder, loc, call(plan.process, {packet}, execute.getArgument(3)).getOutputs());
  }
  auto snapshot = beginRule("__pyc_execution_snapshot", {}, plan.snapshot.getFunctionType().getResults());
  ac::SourceYieldOp::create(builder, loc, call(plan.snapshot, {}).getOutputs());

  builder.setInsertionPoint(graph.getTerminator());
  SmallVector<Value> outputs;
  for (auto rule : {offer, completion, snapshot})
    for (auto [index, type] : llvm::enumerate(rule.getFunctionType().getResults()))
      outputs.push_back(ac::SourceResultOp::create(
          builder, loc, type, FlatSymbolRefAttr::get(rule.getSymNameAttr()),
          builder.getI64IntegerAttr(index)));
  graph.getTerminator()->setOperands(outputs);
  module.setFunctionType(builder.getFunctionType(graph.getArgumentTypes(), ValueRange(outputs).getTypes()));
  SmallVector<StringRef> inputNames{"request", "active"};
  if (timing)
    inputNames.push_back("consume");
  module.setInputNamesAttr(builder.getStrArrayAttr(inputNames));
  SmallVector<Attribute> outputNames{builder.getStringAttr("ack"), builder.getStringAttr("completion")};
  for (unsigned index = 2; index < outputs.size(); ++index)
    outputNames.push_back(builder.getStringAttr("snapshot_" + std::to_string(index - 2)));
  module.setOutputNamesAttr(builder.getArrayAttr(outputNames));
  module.setExecutionModelAttr(builder.getDictionaryAttr({
      builder.getNamedAttr("profile", builder.getStringAttr("request_response_v1")),
      builder.getNamedAttr("publication_field", plan.valid)}));
  return success();
}

} // namespace

FailureOr<OwningOpRef<ac::SourceModuleOp>> projectStructuredRequests(
    ac::SourceModuleOp root, ModuleOp sourceUnit,
    const llvm::StringMap<Operation *> &modules, StringRef execution) {
  ac::HardwareAnalysis analysis(sourceUnit);
  auto plan = planRequests(root, modules, analysis);
  if (failed(plan))
    return failure();
  IRMapping mapping;
  OwningOpRef<ModuleOp> scratch(ModuleOp::create(root.getLoc()));
  auto view = cast<ac::SourceModuleOp>(root->clone(mapping));
  scratch->getBody()->push_back(view);
  if (failed(materializeBoundary(view, *plan, mapping, execution != "functional")) ||
      failed(verify(scratch->getOperation())))
    return failure();
  view->remove();
  return OwningOpRef<ac::SourceModuleOp>(view);
}

} // namespace acir::compiler
