// Consume immutable inference plans; only runtime SSA evaluation occurs here.
const MemoryCallPlan *Importer::memoryPlan(const AstNode &call,
                                           FlatSymbolRefAttr symbol) {
  auto site = sourceOccurrence(b, symbol, call);
  for (const auto &plan : memoryPlans)
    if (plan.occurrence == site)
      return &plan;
  return nullptr;
}
LogicalResult
Importer::bindMemoryInputs(const MemoryCallPlan &plan, Operation *instance,
                           OpBuilder &at, FlatSymbolRefAttr symbol,
                           llvm::StringMap<Value> &values,
                           llvm::StringMap<Instance *> &instances) {
  if (!values.contains("pyc_clk") || !values.contains("pyc_rst"))
    return error() << "memory binding lacks its inferred physical domain";
  SmallVector<Value> inputs(plan.inputTypes.size() + 2);
  inputs[plan.clockPosition] = values["pyc_clk"];
  inputs[plan.resetPosition] = values["pyc_rst"];
  if (!plan.handleName.empty()) {
    for (auto [i, type] : llvm::enumerate(plan.inputTypes)) {
      auto idle = inactiveCarrier(type, plan.call, at, symbol);
      if (failed(idle)) return failure();
      inputs[i + 2] = *idle;
    }
    instance->setOperands(inputs);
    return success();
  }
  auto pins = lowerRawMemoryInputs(plan, at, symbol, values, instances);
  if (failed(pins))
    return failure();
  llvm::copy(*pins, inputs.begin() + 2);
  instance->setOperands(inputs);
  return success();
}

FailureOr<SmallVector<Value>>
Importer::lowerRawMemoryInputs(const MemoryCallPlan &plan, OpBuilder &at,
                               FlatSymbolRefAttr symbol,
                               llvm::StringMap<Value> &values,
                               llvm::StringMap<Instance *> &instances) {
  SmallVector<Value> inputs;
  for (auto [i, actual] : llvm::enumerate(plan.actuals)) {
    auto value =
        expression(actual, at, symbol, values, instances, plan.inputTypes[i]);
    if (failed(value))
      return failure();
    StringRef name = plan.inputNames[i];
    bool control =
        name == "ren" || name == "ren0" || name == "ren1" || name == "wvalid";
    bool address = name.starts_with("raddr") || name == "waddr";
    if (control) {
      if (failed(predicateView(*value, actual, symbol)))
        return failure();
    } else {
      if (address && fixedValues.contains(*value) &&
          !ac::areEquivalentHardwareTypes(value->getType(), plan.inputTypes[i]))
        return mlir::emitError(actual.location(b.getContext(), source.path))
               << "memory address width disagrees with depth-derived signature";
      auto converted = unsignedBoundary(*value, plan.inputTypes[i], actual, at,
                                        symbol, !address);
      if (failed(converted))
        return failure();
      value = *converted;
    }
    inputs.push_back(*value);
  }
  return inputs;
}
FailureOr<bool> Importer::bindMemoryResults(
    const AstNode &statement, OpBuilder &at, FlatSymbolRefAttr symbol,
    llvm::StringMap<Value> &values, llvm::StringMap<Instance *> &instances,
    SmallVectorImpl<Instance> &instanceStorage) {
  auto call = statement.child("value");
  if (memoryKind(call).empty())
    return false;
  auto plan = memoryPlan(call, symbol);
  if (!plan)
    return error()
           << "memory allocation has no initialized source binding plan";
  auto found = directCallSites.find(plan->occurrence);
  if (found == directCallSites.end() || found->second.bound)
    return error() << "memory allocation must bind once at its lexical site";
  if (!plan->handleName.empty() &&
      (values.contains(plan->handleName) || instances.contains(plan->handleName) ||
       nestedRuleBinding(plan->handleName)))
    return error() << "Memory handle requires a fresh immutable name";
  for (const auto &name : plan->resultNames)
    if (values.contains(name) || nestedRuleBinding(name))
      return error() << "memory result shadows an existing hardware value '"
                     << name << "'";
  if (failed(bindMemoryInputs(*plan, found->second.op, at, symbol, values,
                              instances)))
    return failure();
  found->second.bound = true;
  if (!plan->handleName.empty()) {
    Instance instance;
    instance.name = plan->handleName;
    instance.node = statement;
    instance.callee = plan->callee;
    instance.parameters = plan->parameters;
    instance.typeArguments = plan->typeArguments;
    instance.op = found->second.op;
    instance.bound = instance.valueHandle = true;
    for (auto [i, type] : llvm::enumerate(plan->inputTypes))
      instance.inputs.push_back({plan->inputNames[i], type, call, std::nullopt, true});
    auto annotation = call.child("func").child("slice");
    instance.outputs.push_back({"result", plan->resultTypes.front(), annotation,
                               annotationKind(annotation), fixedAnnotation(annotation)});
    instanceStorage.push_back(std::move(instance));
    instances[plan->handleName] = &instanceStorage.back();
  }
  for (auto [i, name] : llvm::enumerate(plan->resultNames)) {
    Value value = found->second.op->getResult(i);
    values[name] = value;
    if (plan->resultFixedBits[i])
      fixedValues.insert(value);
  }
  return true;
}

Instance *Importer::memoryInstance(Instance *instance) const {
  if (!instance || !instance->op ||
      !isa<ac::InstanceOp>(instance->op) ||
      !instance->op->hasAttr("ac.source_memory"))
    return nullptr;
  return instance;
}
