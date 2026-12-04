// Consume immutable inference plans; only runtime SSA evaluation occurs here.
const MemoryCallPlan *Importer::memoryPlan(const AstNode &call,
                                           FlatSymbolRefAttr symbol) {
  auto site = sourceOccurrence(b, symbol, call);
  for (const auto &plan : memoryPlans)
    if (plan.occurrence == site)
      return &plan;
  return nullptr;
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
