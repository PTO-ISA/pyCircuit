LogicalResult Importer::inferModuleGraph() {
  SmallVector<SmallVector<size_t>> edges(modules.size());
  for (auto [index, decl] : llvm::enumerate(modules)) {
    for (size_t i = 0; i < decl.sourceInputCount; ++i)
      if (local.contains(decl.inputs[i].name))
        return error() << "module input shadows a source module";
    llvm::StringMap<AstNode> nestedRules;
    llvm::StringSet<> structuralInstances;
    for (size_t i = 0; i < decl.node.array("body").size(); ++i) {
      auto statement = decl.node.item("body", i);
      if (statement.kind() == "FunctionDef" && hasDecorator(statement, "rule"))
        nestedRules[statement.string("name")] = statement;
      if (statement.kind() == "Assign" && statement.array("targets").size() == 1 &&
          statement.item("targets", 0).kind() == "Name" && moduleCall(statement.child("value"))) {
        auto binding = lookupBinding(statement.child("value").child("func"));
        bool direct = false;
        if (binding && binding->category == BindingCategory::Module) {
          if (auto found = local.find(statement.child("value").child("func").string("id")); found != local.end())
            direct = modules[found->second].returnShape != ReturnShape::Mapping || modules[found->second].sourceInputCount;
          if (!direct) structuralInstances.insert(statement.item("targets", 0).string("id"));
        }
      }
    }
    auto structuralRule = [&](const AstNode &rule) {
      bool behavior = false;
      for (size_t i = 0; i < rule.array("body").size(); ++i) {
        auto statement = rule.item("body", i);
        if (docstring(statement) || statement.kind() == "Pass") continue;
        if (statement.kind() == "Assert") { behavior = true; continue; }
        auto call = statement.kind() == "Expr" ? statement.child("value") : AstNode();
        if (call.kind() == "Call" &&
            (intrinsic(call.child("func"), "log") || intrinsic(call.child("func"), "report") ||
             (call.child("func").kind() == "Name" && structuralInstances.contains(call.child("func").string("id"))))) {
          behavior = true; continue;
        }
        return false;
      }
      return behavior;
    };
    auto walk = [&](auto &&self, const AstNode &node,
                    bool controlled) -> LogicalResult {
      if (node.kind() == "FunctionDef" || node.kind() == "Lambda")
        return success();
      controlled |= node.kind() == "If" || node.kind() == "IfExp" ||
                    node.kind() == "BoolOp" || node.kind() == "For" ||
                    node.kind() == "While";
      if (queueCall(node)) {
        if (controlled)
          return error()
                 << "queue allocation under runtime control is unsupported";
        decl.queueDomain = true;
        decl.behavioral = true;
      }
      if (node.kind() == "Call") {
        auto function = node.child("func");
        StringRef name =
            function.kind() == "Name" ? function.string("id") : StringRef();
        auto binding = lookupBinding(function);
        if (binding && binding->category == BindingCategory::Enum)
          return error() << "nominal declaration is not a module constructor";
        if (nestedRules.contains(name) && !structuralRule(nestedRules[name])) {
          if (controlled) return error() << "Rule registration under runtime control is unsupported";
          decl.behavioral = true;
        }
        if (behavioralRules.contains(name)) {
          if (controlled)
            return error() << "behavioral rule calls under runtime control are "
                              "unsupported";
          decl.behavioral = true;
        }
        if (auto found = local.find(name); found != local.end()) {
          edges[index].push_back(found->second);
          if (modules[found->second].methodOwner) {
            if (controlled)
              return error() << "Method owner construction under runtime control is unsupported";
            decl.transactionEffects = true;
            decl.behavioral = true;
          }
          if (modules[found->second].returnShape != ReturnShape::Mapping ||
              !node.array("args").empty()) {
            if (controlled)
              return error() << "direct module calls under runtime control are "
                                "unsupported";
            decl.behavioral = true;
          }
        }
        if (controlled && binding && binding->category == BindingCategory::Module)
          return error() << "direct module calls under runtime control are unsupported";
      }
      for (NamedAttribute field : node.fields()) {
        if (auto child = dyn_cast<DictionaryAttr>(field.getValue())) {
          if (child.getAs<StringAttr>("kind") &&
              failed(self(self, node.child(field.getName().getValue()),
                          controlled)))
            return failure();
        } else if (auto children = dyn_cast<ArrayAttr>(field.getValue())) {
          for (size_t i = 0; i < children.size(); ++i)
            if (auto child = dyn_cast<DictionaryAttr>(children[i]);
                child && child.getAs<StringAttr>("kind"))
              if (failed(self(self, node.item(field.getName().getValue(), i),
                              controlled)))
                return failure();
        }
      }
      return success();
    };
    for (size_t i = 0; i < decl.node.array("body").size(); ++i)
      if (failed(walk(walk, decl.node.item("body", i), false)))
        return failure();
  }
  SmallVector<unsigned> marks(modules.size(), 0);
  auto visit = [&](auto &&self, size_t index) -> LogicalResult {
    if (marks[index] == 1)
      return error() << "recursive module instantiation is unsupported";
    if (marks[index] == 2)
      return success();
    marks[index] = 1;
    bool domain = modules[index].system || modules[index].persistent ||
                  modules[index].queueDomain || modules[index].transactionEffects;
    for (size_t child : edges[index]) {
      if (failed(self(self, child)))
        return failure();
      domain |= modules[child].needsDomain;
      modules[index].transactionEffects |= modules[child].transactionEffects;
      modules[index].behavioral |= modules[child].transactionEffects;
    }
    modules[index].needsDomain = domain;
    marks[index] = 2;
    return success();
  };
  for (size_t i = 0; i < modules.size(); ++i)
    if (failed(visit(visit, i)))
      return failure();
  for (auto &decl : modules) {
    SmallVector<Type> inputs, outputs;
    for (auto &port : decl.inputs)
      inputs.push_back(port.type);
    for (auto &port : decl.outputs)
      outputs.push_back(port.type);
    decl.type = FunctionType::get(b.getContext(), inputs, outputs);
  }
  return success();
}
FailureOr<Value> Importer::stateInitializer(
    const Port &contract, const AstNode &initializer, const AstNode &site,
    OpBuilder &at, FlatSymbolRefAttr symbol, llvm::StringMap<Value> &values,
    llvm::StringMap<Instance *> &instances, bool allowCapturedConstants) {
  ac::HardwareAnalysis analysis(*body);
  ac::HardwareBindings bindings;
  bindings.owner = at.getInsertionBlock()->getParentOp();
  if (failed(ac::detail::verifySourceTemplateType(
          analysis, contract.type, bindings, bindings.owner)))
    return failure();
  // Typed states additionally admit closed captured constants. The structured
  // hardware verifier checks the complete initializer before refinement.
  if (!allowCapturedConstants && !staticInitializer(initializer))
    return error() << "persistent initializer must be a static complete value";
  auto tableType = dyn_cast<ac::TableType>(contract.type);
  auto encoded =
      initializer.kind() == "Constant"
          ? dyn_cast_or_null<DictionaryAttr>(initializer.get("value"))
          : DictionaryAttr();
  auto literalInteger =
      encoded ? encoded.getAs<StringAttr>("integer") : StringAttr();
  bool recursiveZero = literalInteger && literalInteger.getValue() == "0";
  bool completeImage = initializer.kind() == "Tuple" || initializer.kind() == "List";
  bool elementImage = tableType && !recursiveZero && !completeImage;
  Type initType = elementImage ? tableType.getElementType() : contract.type;
  auto init =
      tableType && recursiveZero
          ? constant(contract.type, 0, initializer, at, symbol)
          : expression(initializer, at, symbol, values, instances, initType);
  if (failed(init))
    return failure();
  BindingBoundary initialBoundary{
      {contract.name, initType, contract.node, contract.sourceKind,
       contract.fixedBits || (tableType && isa<ac::BitsType>(initType))},
      true};
  auto convertedInit =
      applyBindingBoundary(*init, initialBoundary, initializer, at, symbol);
  if (failed(convertedInit))
    return failure();
  init = *convertedInit;
  if (elementImage)
    init = createOp(at, site.location(b.getContext(), source.path),
                    ac::TableSplatOp::getOperationName(), {*init},
                    TypeRange{contract.type},
                    {at.getNamedAttr("shape", tableType.getShape())})
               ->getResult(0);
  return *init;
}

FailureOr<SmallVector<Value>>
Importer::lowerReturn(const ModuleDecl &decl, const AstNode &node,
                      OpBuilder &at, llvm::StringMap<Value> &values,
                      llvm::StringMap<Instance *> &instances) {
  SmallVector<Value> outputs;
  if (decl.returnShape == ReturnShape::None) {
    if (node && !(node.kind() == "Constant" && isa<UnitAttr>(node.get("value"))))
      return error() << "None Module cannot return an ordinary value";
    return outputs;
  }
  if (decl.returnShape == ReturnShape::Struct) {
    auto value = expression(node, at, decl.symbol, values, instances,
                            decl.outputs.front().type);
    if (failed(value))
      return failure();
    const Port &output = decl.outputs.front();
    auto converted = output.sourceKind
        ? applyBindingBoundary(*value, BindingBoundary{output, true}, node,
                               at, decl.symbol)
        : unsignedBoundary(*value, output.type, node, at, decl.symbol,
                           output.fixedBits);
    if (failed(converted))
      return failure();
    outputs.push_back(*converted);
    return outputs;
  }
  if (node.kind() == "Name") {
    if (auto *binding = nestedRuleBinding(node.string("id"))) {
      if (failed(requireNestedRuleDataVisible(node.string("id"), node))) return failure();
      if (binding->results.size() != decl.outputs.size())
        return error() << "Rule result arity differs from Module output signature";
      for (auto [result, output] : llvm::zip(binding->results, decl.outputs)) {
        auto converted = applyBindingBoundary(result, BindingBoundary{output, true},
                                               node, at, decl.symbol);
        if (failed(converted)) return failure();
        outputs.push_back(*converted);
      }
      return outputs;
    }
  }
  bool tuple = decl.returnShape == ReturnShape::Tuple;
  if (tuple) {
    if (node.kind() != "Tuple" || node.array("elts").size() != decl.outputs.size())
      return error() << "tuple module return requires an explicit Tuple with matching arity";
  } else if (node.kind() != "Dict" ||
             node.array("keys").size() != decl.outputs.size())
    return error() << "return requires matching named output mapping";
  for (size_t i = 0; i < decl.outputs.size(); ++i) {
    if (!tuple) {
      auto key = dyn_cast_or_null<StringAttr>(node.item("keys", i).get("value"));
      if (!key || key.getValue() != decl.outputs[i].name)
        return error() << "return output key/order mismatch";
    }
    AstNode element = node.item(tuple ? "elts" : "values", i);
    auto value = expression(element, at, decl.symbol, values,
                            instances, decl.outputs[i].type);
    if (failed(value))
      return failure();
    auto sourceKind = valueInfo(*value).sourceKind;
    if (decl.outputs[i].sourceKind && sourceKind &&
        decl.outputs[i].sourceKind != sourceKind)
      return error() << "source Boolean and Integer kinds cannot be implicitly "
                        "converted";
    auto converted = tuple && decl.outputs[i].sourceKind
                         ? applyBindingBoundary(
                               *value, BindingBoundary{decl.outputs[i], true},
                               element, at, decl.symbol)
                         : unsignedBoundary(*value, decl.outputs[i].type, element,
                                            at, decl.symbol,
                                            decl.outputs[i].fixedBits);
    if (failed(converted))
      return failure();
    outputs.push_back(*converted);
  }
  return outputs;
}
