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
          else {
            auto view = headers.lookupModule(binding->symbol);
            direct = view && view.hasSourceCallContract();
          }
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
        if (!local.contains(name) && binding &&
            binding->category == BindingCategory::Module) {
          auto view = headers.lookupModule(binding->symbol);
          if (view && view.domainInputs)
            decl.queueDomain |= !view.domainInputs.empty();
          if (view && view.semanticKind &&
              view.semanticKind.getValue() == "transactions") {
            decl.transactionEffects = true;
            decl.behavioral = true;
            if (methodOwner(function) && controlled)
              return error() << "Method owner construction under runtime "
                                "control is unsupported";
          }
          if (view && view.hasSourceCallContract()) {
            if (controlled)
              return error() << "direct module calls under runtime control are "
                                "unsupported";
            decl.behavioral = true;
          }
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
    if (decl.needsDomain && !structuredSource) {
      for (StringRef pin : {StringRef("pyc_clk"), StringRef("pyc_rst")}) {
        if (llvm::any_of(decl.inputs,
                         [&](const Port &port) { return port.name == pin; }) ||
            llvm::any_of(decl.outputs,
                         [&](const Port &port) { return port.name == pin; }) ||
            llvm::any_of(decl.parameters, [&](const Parameter &parameter) {
              return parameter.name == pin;
            }))
          return error() << "reserved physical domain port name '" << pin
                         << "'";
        decl.inputs.push_back(
            {pin.str(), bits(1, decl.node, decl.symbol), decl.node, {}, false});
      }
    }
    SmallVector<Type> inputs, outputs;
    for (auto &port : decl.inputs)
      inputs.push_back(port.type);
    for (auto &port : decl.outputs)
      outputs.push_back(port.type);
    decl.type = FunctionType::get(b.getContext(), inputs, outputs);
    if (!structuredSource && failed(serializeSourceCall(decl)))
      return failure();
  }
  return success();
}
FailureOr<Value> Importer::forwardModuleValue(StringRef name,
                                              FlatSymbolRefAttr symbol) {
  auto found = forwardCallBindings.find(name);
  if (!activeBehavioralDecl || activeBehavioralDecl->symbol != symbol ||
      found == forwardCallBindings.end())
    return error() << "unknown hardware value '" << name << "'";
  if (!found->second.eligible)
    return error() << "ambiguous forward module result '" << name << "'";
  // Never visit the future call's actuals here. They bind at its lexical site.
  return directCallSites.find(found->second.site)
      ->second.op->getResult(found->second.ordinal);
}
FailureOr<SmallVector<StringRef>>
Importer::moduleResultTargets(const AstNode &assignment, size_t arity) {
  if (assignment.kind() != "Assign" || assignment.array("targets").size() != 1)
    return error() << "tuple module results require one flat Tuple target";
  auto target = assignment.item("targets", 0);
  if (target.kind() != "Tuple" || target.array("elts").size() != arity)
    return error() << "tuple module result target arity must match its declaration";
  SmallVector<StringRef> result;
  for (size_t i = 0; i < arity; ++i) {
    auto element = target.item("elts", i);
    if (element.kind() != "Name")
      return error() << "tuple module result targets must be ordinary Names";
    StringRef name = element.string("id");
    if (failed(requireNestedRuleDataTarget(name, assignment)))
      return failure();
    if (name.empty() || names.contains(name) || structs.contains(name) ||
        enums.contains(name) ||
        (behavioralRules.contains(name) && !nestedRuleBinding(name)) ||
        llvm::is_contained(ArrayRef<StringRef>{"pyc_clk", "pyc_rst", "module",
                                               "rule", "method", "system", "log",
                                               "report", "bool", "int", "range",
                                               "Annotated", "tuple"}, name))
      return error() << "tuple module result target shadows a protected binding: '"
                     << name << "'";
    if (llvm::is_contained(result, name))
      return error() << "tuple module result targets must be distinct Names";
    result.push_back(name);
  }
  return result;
}
LogicalResult Importer::bindCallableResults(
    const AstNode &assignment, ValueRange results, OpBuilder &at,
    FlatSymbolRefAttr symbol, llvm::StringMap<Value> &values,
    llvm::StringMap<Instance *> &instances,
    const llvm::StringSet<> &forbidden,
    llvm::StringMap<BindingBoundary> *boundaries) {
  auto targets = moduleResultTargets(assignment, results.size());
  if (failed(targets)) return failure();
  SmallVector<PreparedLocalBinding, 2> destinations;
  for (auto [index, name] : llvm::enumerate(*targets)) {
    if (forbidden.contains(name) || instances.contains(name) ||
        queueResultNames.contains(name) || memoryResultNames.contains(name))
      return error() << "tuple callable result cannot write a protected owner: '"
                     << name << "'";
    auto boundary = boundaries && boundaries->contains(name)
        ? boundaries->lookup(name)
        : inferredBoundary(name, results[index], assignment);
    destinations.push_back({name, std::move(boundary)});
  }
  // Callable tuples use existing declaration boundaries, but do not introduce
  // inferred boundaries into the caller environment.
  return bindLocalValues(destinations, results, assignment.child("value"), at,
                         symbol, values);
}

FailureOr<SmallVector<Value>> Importer::bindCallableArguments(
    const AstNode &call, ArrayRef<Port> inputs, OpBuilder &at,
    FlatSymbolRefAttr symbol, llvm::StringMap<Value> &values,
    llvm::StringMap<Instance *> &instances,
    ArrayRef<unsigned> deferredReferences) {
  SmallVector<StringRef> names;
  for (const Port &port : inputs) names.push_back(port.name);
  SmallVector<size_t> evaluationOrder;
  auto actuals = normalizeCallArguments(call, names, error,
      "callable argument arity mismatch", &evaluationOrder);
  if (failed(actuals)) return failure();
  SmallVector<Value> arguments(inputs.size());
  // Bind by formal identity while evaluating effectful Method actuals in their
  // source order. Keyword permutation must not reorder candidate updates.
  auto bind = [&](size_t index) -> LogicalResult {
    const auto &actual = (*actuals)[index];
    const auto &port = inputs[index];
    auto value = port.type
        ? lowerBoundExpression(actual, BindingBoundary{port, true}, at, symbol,
                                values, instances)
        : expression(actual, at, symbol, values, instances);
    if (failed(value)) return failure();
    arguments[index] = *value;
    return success();
  };
  for (size_t index : evaluationOrder)
    if (!llvm::is_contained(deferredReferences, index) && failed(bind(index)))
      return failure();
  // Owner actuals denote the candidate at call entry, after all ordinary
  // argument expressions have executed. Saved value actuals remain snapshots.
  for (size_t index : evaluationOrder)
    if (llvm::is_contained(deferredReferences, index) && failed(bind(index)))
      return failure();
  return arguments;
}

FailureOr<bool> Importer::bindModuleResults(
    const AstNode &assignment, OpBuilder &at, FlatSymbolRefAttr symbol,
    llvm::StringMap<Value> &values, llvm::StringMap<Instance *> &instances,
    const llvm::StringSet<> &forbidden) {
  auto call = assignment.child("value");
  if (!moduleCall(call) || methodOwner(call.child("func")))
    return false;
  auto callee = callable(call.child("func"));
  if (failed(callee))
    return failure();
  if (callee->returnShape != ReturnShape::Tuple)
    return false;
  auto targets = moduleResultTargets(assignment, callee->results.size());
  if (failed(targets))
    return failure();
  for (StringRef name : *targets)
    if (forbidden.contains(name) || instances.contains(name) ||
        queueResultNames.contains(name) || memoryResultNames.contains(name))
      return error() << "tuple module result cannot write a protected owner: '"
                     << name << "'";
  auto results = directModuleResults(call, at, symbol, values, instances);
  if (failed(results))
    return failure();
  SmallVector<PreparedLocalBinding, 2> destinations;
  for (auto [index, name] : llvm::enumerate(*targets))
    destinations.push_back(
        {name, inferredBoundary(name, (*results)[index], assignment)});
  if (failed(bindLocalValues(destinations, *results, call, at, symbol, values)))
    return failure();
  return true;
}
LogicalResult Importer::registerDirectModuleHandle(
    StringRef name, const AstNode &assignment, const CallableDecl &contract,
    OpBuilder &at, FlatSymbolRefAttr symbol,
    SmallVectorImpl<Instance> &storage,
    llvm::StringMap<Instance *> &instances) {
  auto call = assignment.child("value");
  auto site = directCallSites.find(sourceOccurrence(at, symbol, call));
  if (site == directCallSites.end() || !site->second.bound || !site->second.callee)
    return error() << "named Module instance lacks its actual allocation";
  auto binding = lookupBinding(call.child("func"));
  Operation *op = site->second.op;
  // Both callers reserve their complete module-body allocation inventory
  // before publishing pointers into this existing instance store.
  if (storage.size() == storage.capacity())
    return error() << "named Module instance exceeds its reserved inventory";
  op->setAttr("instance_name", at.getStringAttr(name));
  storage.push_back({name.str(), assignment, contract.symbol,
                     binding ? binding->declaration : nullptr});
  Instance &instance = storage.back();
  instance.op = op;
  instance.bound = true;
  instance.valueHandle = true;
  instance.returnShape = contract.returnShape;
  const CallableDecl &actual = *site->second.callee;
  instance.parameters = actual.parameters;
  instance.typeArguments = actual.typeArguments;
  instance.inputs = actual.inputs;
  instance.outputs = actual.results;
  instances[name] = &instance;
  return success();
}

FailureOr<Value> Importer::directModuleCall(
    const AstNode &call, OpBuilder &at, FlatSymbolRefAttr symbol,
    llvm::StringMap<Value> &values, llvm::StringMap<Instance *> &instances) {
  auto callee = callable(call.child("func"));
  if (failed(callee))
    return failure();
  if (callee->returnShape == ReturnShape::Tuple)
    return error() << "tuple module call requires direct Tuple unpacking";
  auto results = directModuleResults(call, at, symbol, values, instances);
  if (failed(results))
    return failure();
  if (results->size() != 1)
    return error() << "Module instance without a scalar result cannot be used as a value";
  return results->front();
}
FailureOr<SmallVector<Value>> Importer::directModuleResults(
    const AstNode &call, OpBuilder &at, FlatSymbolRefAttr symbol,
    llvm::StringMap<Value> &values, llvm::StringMap<Instance *> &instances) {
  if (!isa<ac::ModuleOp>(at.getInsertionBlock()->getParentOp()))
    return error() << "direct module calls are only admitted at module scope";
  auto found = directCallSites.find(sourceOccurrence(at, symbol, call));
  if (found == directCallSites.end())
    return error() << "direct module call requires a static module site";
  if (found->second.bound)
    return SmallVector<Value>(found->second.op->getResults());
  if (!found->second.callee)
    return error() << "direct module call lacks its resolved signature";
  const CallableDecl &callee = *found->second.callee;
  auto authored = moduleActuals(callee.signature, call);
  auto references = bindModuleReferences(callee.signature, call, instances);
  if (failed(authored) || failed(references)) return failure();
  auto refFormals = callee.signature.getAs<ArrayAttr>("ac.reference_parameters");
  SmallVector<AstNode> actuals;
  SmallVector<size_t> lexicalOrder;
  for (size_t i = 0; i < authored->size(); ++i) {
    bool reference = refFormals && llvm::any_of(refFormals, [&](Attribute raw) {
      return cast<DictionaryAttr>(raw).getAs<IntegerAttr>("position").getInt() == static_cast<int64_t>(i);
    });
    if (!reference) { lexicalOrder.push_back(actuals.size()); actuals.push_back((*authored)[i]); }
  }
  if (!references->empty())
    found->second.op->setAttr("ac.reference_bindings", *references);
  SmallVector<Value> inputs(callee.inputs.size());
  for (size_t i : lexicalOrder) {
    auto value = lowerBoundExpression(actuals[i],
        BindingBoundary{callee.inputs[i], true}, at, symbol, values, instances);
    if (failed(value)) return failure();
    inputs[i] = *value;
  }
  if (callee.needsDomain) {
    if (!values.contains("pyc_clk") || !values.contains("pyc_rst"))
      return error() << "direct module call lacks inferred physical domain";
    inputs.push_back(values["pyc_clk"]);
    inputs.push_back(values["pyc_rst"]);
  }
  found->second.op->setOperands(inputs);
  found->second.bound = true;
  return SmallVector<Value>(found->second.op->getResults());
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
  // Typed states additionally admit closed captured constants; SourceStateOp
  // verifies the complete actual initializer SSA before publication.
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
