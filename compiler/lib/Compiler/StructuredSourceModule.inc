namespace {
// Suffix of the capture key that carries a named instance's handle.
constexpr char kInstanceHandleSuffix[] = "#handle";

bool hasOrdinalTuplePorts(ArrayAttr ports) {
  if (!ports || ports.empty())
    return false;
  for (auto [index, raw] : llvm::enumerate(ports)) {
    StringRef name = cast<StringAttr>(raw).getValue();
    std::string prefix = "result_" + std::to_string(index);
    if (!name.consume_front(prefix))
      return false;
    unsigned collision;
    if (!name.empty() &&
        (!name.consume_front("_") || name.getAsInteger(10, collision)))
      return false;
  }
  return true;
}
} // namespace

LogicalResult Importer::emitStructuredModule(ModuleDecl &decl) {
  // This is an alternate emission backend for the already prepared source
  // declaration.  All types, literal widths, binding boundaries and expression
  // operations come from the ordinary Importer; only structure and effects are
  // emitted differently.  In particular no legacy transaction or normalized
  // control-flow operation is created on this path.

  // A module's reference parameters are ordinary inputs here: the source
  // order mixes them with ordinary inputs, and each becomes a !ac.module_ref
  // block argument named exactly as declared.
  SmallVector<Port> mergedInputs;
  {
    llvm::StringMap<FlatSymbolRefAttr> referencesByName;
    if (decl.references)
      for (Attribute raw : decl.references)
        if (auto entry = dyn_cast<DictionaryAttr>(raw))
          if (auto name = entry.getAs<StringAttr>("name"))
            if (auto callee = entry.getAs<FlatSymbolRefAttr>("callee"))
              referencesByName[name.getValue()] = callee;
    size_t inputIndex = 0;
    AstNode args = decl.node.child("args");
    for (size_t i = 0; i < args.array("args").size(); ++i) {
      AstNode arg = args.item("args", i);
      auto reference = referencesByName.find(arg.string("arg"));
      if (reference != referencesByName.end()) {
        mergedInputs.push_back(
            {arg.string("arg").str(),
             ac::ModuleRefType::get(b.getContext(), reference->second), arg,
             std::nullopt, false});
        continue;
      }
      if (inputIndex >= decl.inputs.size())
        return error() << "module input mismatch with its declaration";
      mergedInputs.push_back(decl.inputs[inputIndex]);
      ++inputIndex;
    }
  }
  SmallVector<Type> mergedInputTypes;
  for (const Port &input : mergedInputs)
    mergedInputTypes.push_back(input.type);

  auto signature = moduleSignatureAttrs(decl);
  if (failed(signature))
    return failure();
  b.setInsertionPointToEnd(body->getBody());
  ArrayAttr outputNames = portNames(b, decl.outputs);
  SmallVector<NamedAttribute> moduleAttrs{
      b.getNamedAttr("sym_name", b.getStringAttr(decl.symbol.getValue())),
      b.getNamedAttr("source_owner", owner),
      b.getNamedAttr("parameters",
                     signature->getAs<ArrayAttr>("parameters")),
      b.getNamedAttr(
          "function_type",
          TypeAttr::get(FunctionType::get(b.getContext(), mergedInputTypes,
                                          decl.type.getResults()))),
      b.getNamedAttr("input_names", portNames(b, mergedInputs)),
      b.getNamedAttr("output_names", outputNames),
      b.getNamedAttr("domains",
                     b.getArrayAttr({b.getStringAttr("default")})),
      b.getNamedAttr("root_kind",
                     b.getStringAttr(decl.system ? "system" : "module"))};
  if (decl.returnShape == ReturnShape::Tuple)
    moduleAttrs.push_back(b.getNamedAttr("ac.return_form", b.getStringAttr("tuple")));
  else if (decl.returnShape == ReturnShape::Mapping && hasOrdinalTuplePorts(outputNames))
    moduleAttrs.push_back(b.getNamedAttr("ac.return_form", b.getStringAttr("mapping")));
  using ac::detail::ValueKind;
  SmallVector<NamedAttribute> argumentKinds;
  for (const Port &input : mergedInputs) {
    if (input.sourceKind == ValueKind::Boolean)
      argumentKinds.push_back(b.getNamedAttr(input.name, b.getStringAttr("boolean")));
    else if (input.sourceKind == ValueKind::Integer)
      argumentKinds.push_back(b.getNamedAttr(input.name, b.getStringAttr("integer")));
  }
  if (!argumentKinds.empty())
    moduleAttrs.push_back(b.getNamedAttr("argument_kinds", b.getDictionaryAttr(argumentKinds)));
  SmallVector<NamedAttribute> resultKinds;
  for (const Port &output : decl.outputs) {
    StringRef kind;
    if (output.sourceKind == ac::detail::ValueKind::Boolean)
      kind = "boolean";
    else if (output.sourceKind == ac::detail::ValueKind::Integer)
      kind = "integer";
    else if (output.fixedBits && isa<ac::BitsType>(output.type))
      kind = "fixed_bits";
    if (!kind.empty())
      resultKinds.push_back(b.getNamedAttr(output.name, b.getStringAttr(kind)));
  }
  if (!resultKinds.empty())
    moduleAttrs.push_back(b.getNamedAttr("result_kinds", b.getDictionaryAttr(resultKinds)));
  if (decl.executionModel)
    moduleAttrs.push_back(
        b.getNamedAttr("execution_model", decl.executionModel));
  if (decl.clockRates)
    moduleAttrs.push_back(b.getNamedAttr("ac.clock_rates", decl.clockRates));
  if (decl.systemSamples)
    moduleAttrs.push_back(
        b.getNamedAttr("system_samples", decl.systemSamples));
  Operation *module = createOp(
      b, decl.node.location(b.getContext(), source.path), "ac.source.module", {}, {},
      moduleAttrs, 1);
  recordSourceSite("ac.module", decl.symbol, decl.node);
  if (failed(validateExecutionModelDeclaration(module, decl.executionModel)))
    return failure();
  Block *graph = new Block();
  module->getRegion(0).push_back(graph);
  OpBuilder at = OpBuilder::atBlockEnd(graph);

  llvm::StringMap<Value> moduleValues;
  llvm::StringMap<StringAttr> clockDomains;
  llvm::StringSet<> declaredClocks;
  llvm::DenseMap<Value, AstNode> queuePayloadAnnotations;
  for (const Port &input : mergedInputs) {
    Value value = graph->addArgument(input.type, input.node.location(
                                                   b.getContext(), source.path));
    moduleValues[input.name] = value;
    if (isa<ac::QueueType>(input.type))
      queuePayloadAnnotations.try_emplace(
          value, input.node.child("annotation").child("slice"));
    else if (!isa<ac::ModuleRefType>(input.type)) {
      remember(value, input.sourceKind);
      if (input.fixedBits)
        fixedValues.insert(value);
    }
  }
  // Declare all array reads before lowering pins. Producers can be later
  // statements or another iteration of the same syntactic construction site.
  if (decl.graph)
    for (const auto &[key, read] : decl.graph->accesses) {
      auto value = indexedValue(at, read.site.location(b.getContext(), source.path),
                                read.type, "select", {}, {}, {});
      moduleValues[read.name.getValue()] = value;
      if (isa<ac::BitsType>(read.type))
        fixedValues.insert(value);
    }
  llvm::StringMap<StateOwner> states;
  llvm::StringMap<Value> stateHandles;
  llvm::StringMap<Instance *> instances;
  auto *previousBehavioralDecl = activeBehavioralDecl;
  activeBehavioralDecl = &decl;
  auto restoreBehavioralDecl = llvm::scope_exit(
      [&] { activeBehavioralDecl = previousBehavioralDecl; });

  llvm::StringSet<> staticFormalNames;
  for (const Parameter &parameter : decl.parameters)
    staticFormalNames.insert(parameter.name);
  auto boundHardwareIdentity = [&](StringRef name) {
    return staticFormalNames.contains(name) ||
           llvm::is_contained(sourceGrammarBindings, name) || names.contains(name) ||
           structs.contains(name) ||
           enums.contains(name) || behavioralRules.contains(name) ||
           sourceRules[decl.node.string("name")].contains(name) ||
           sourceMethods[decl.node.string("name")].contains(name);
  };

  // Structured operations are typed exactly. A Bits value that differs from
  // the declared type only by provenance is retyped with an identity, in the
  // block that the caller is emitting into.
  auto exactType = [&](Value value, Type type, const AstNode &node,
                       OpBuilder &builder) -> FailureOr<Value> {
    if (value.getType() == type)
      return value;
    if (auto actual = dyn_cast<ac::BitsType>(value.getType())) {
      if (auto expected = dyn_cast<ac::BitsType>(type)) {
        if (ac::areEquivalentHardwareTypes(actual, expected))
          return boundaryBitsIdentity(value, type, node, builder, decl.symbol);
        ac::HardwareAnalysis analysis(*body);
        for (auto bits : {actual, expected}) {
          auto symbolic = hasSymbolicBitsWidth(
              analysis, bits, builder.getInsertionBlock()->getParentOp());
          if (failed(symbolic))
            return failure();
          if (!*symbolic)
            continue;
          // A parameterized value must match the declared Bits width at each
          // actual binding. Lower the identity only after checking that width.
          Value boundary = boundaryBitsIdentity(value, type, node, builder,
                                                decl.symbol);
          boundary.getDefiningOp()->setAttr("ac.exact_width",
                                            builder.getUnitAttr());
          return boundary;
        }
      }
    }
    if (isa<ac::TableType>(value.getType()) && isa<ac::TableType>(type))
      return exactHelperValue(value, type, node, builder, decl.symbol);
    return error() << "structured module value changes the hardware type: "
                      "expected "
                   << type << ", got " << value.getType();
  };

  // `name = ac.table[N, T](init=expr)` is the call form of a persistent Table
  // declaration: one ordinary Name target and a call of the table intrinsic.
  auto tableAllocation = [&](const AstNode &statement) -> bool {
    if (statement.kind() != "Assign" ||
        statement.array("targets").size() != 1 ||
        statement.item("targets", 0).kind() != "Name")
      return false;
    AstNode rhs = statement.child("value");
    return rhs && rhs.kind() == "Call" &&
           rhs.child("func").kind() == "Subscript" &&
           intrinsic(rhs.child("func").child("value"), "table");
  };

  auto bindMethodActual = [&](Value value, const Port &formal,
                              const AstNode &site, OpBuilder &at) -> FailureOr<Value> {
    auto bound = applyBindingBoundary(value, BindingBoundary{formal, true},
                                      site, at, decl.symbol);
    if (failed(bound))
      return failure();
    return exactType(*bound, formal.type, site, at);
  };

  // Helpers are already checked as pure functions in Source ACIR, and their explicit
  // operands include every captured value. Check closure here. GFIR linking
  // checks the actual constant initializer after inlining those functions.
  llvm::DenseSet<Value> closedInitializers;
  auto verifyInitializerClosure = [&](Value initial, Operation *state)
      -> LogicalResult {
    SmallVector<Value> pending{initial};
    while (!pending.empty()) {
      Value value = pending.pop_back_val();
      if (!closedInitializers.insert(value).second)
        continue;
      Operation *producer = value.getDefiningOp();
      if (!producer || producer->getParentOp() != module ||
          (!isa<func::CallOp>(producer) && !isMemoryEffectFree(producer)))
        return state->emitOpError("state initializer requires a closed static expression");
      llvm::append_range(pending, producer->getOperands());
    }
    return success();
  };

  // State declarations are graph children.  Rule bodies capture their handles,
  // not clock/reset pins or a compiler-generated DFF/DFFE instance.
  for (size_t i = 0; i < decl.node.array("body").size(); ++i) {
    AstNode statement = decl.node.item("body", i);
    AstNode target, initializer, annotation;
    bool table = false;
    if (statement.kind() == "AnnAssign") {
      target = statement.child("target");
      initializer = statement.child("value");
      annotation = statement.child("annotation");
    } else if (tableAllocation(statement)) {
      // The call form declares Table state under the contract of its type
      // subscript; init is the complete initializer.
      AstNode call = statement.child("value");
      if (!call.array("args").empty() || call.array("keywords").size() != 1 ||
          call.item("keywords", 0).string("arg") != "init")
        return error() << "table allocation requires exactly init";
      target = statement.item("targets", 0);
      annotation = call.child("func");
      initializer = call.item("keywords", 0).child("value");
      table = true;
    } else {
      continue;
    }
    if (target.kind() != "Name" || !initializer)
      return error() << "Source ACIR persistent state requires an annotated Name and "
                        "a complete initializer";
    StringRef name = target.string("id");
    if (states.contains(name) || moduleValues.contains(name) ||
        boundHardwareIdentity(name) || name == "pyc_clk" ||
        name == "pyc_rst")
      return error() << "persistent owner name is duplicated or protected";
    auto type = portType(annotation, decl.symbol);
    if (failed(type))
      return failure();
    Port contract{name.str(), *type, annotation, annotationKind(annotation),
                  fixedAnnotation(annotation)};
    auto initial = stateInitializer(contract, initializer, statement, at,
                                    decl.symbol, moduleValues, instances,
                                    /*allowCapturedConstants=*/true);
    if (failed(initial))
      return failure();
    Value stateInitial = *initial;
    // The legacy unsigned boundary uses a fresh identity extract to transfer
    // fixed-Bits authority.  When that identity is directly around a literal,
    // Source ACIR can retain the literal itself as the state initializer.  Besides
    // avoiding a redundant graph wire, this keeps reset initialization in its
    // simplest source-level form.  Fold only a proven zero-offset, type-exact
    // identity, at the root and inside the closed aggregate builders; all
    // other initializer expressions retain their existing shape.
    ac::HardwareAnalysis analysis(*body);
    auto foldLiteralIdentity = [&](auto &&self, Value value) -> FailureOr<Value> {
      Operation *op = value.getDefiningOp();
      if (!op)
        return value;
      if (auto extract = dyn_cast<ac::BitsExtractOp>(op)) {
        Value source = extract.getInput();
        if (source.getType() != value.getType() ||
            !isa_and_nonnull<ac::BitsConstantOp>(source.getDefiningOp()))
          return value;
        auto low = analysis.tryEvaluateStatic(extract.getLow(), {}, extract);
        if (failed(low))
          return failure();
        auto integer = dyn_cast<ac::MathIntAttr>(low->value);
        if (!integer ||
            !llvm::APSInt(integer.getCanonicalValue()).isZero())
          return value;
        fixedValues.insert(source);
        if (extract->use_empty()) {
          forgetValueFacts(value);
          extract->erase();
        }
        return source;
      }
      if (!isa<ac::StructCreateOp, ac::TableCreateOp, ac::TableSplatOp>(op))
        return value;
      for (unsigned index = 0; index < op->getNumOperands(); ++index) {
        Value operand = op->getOperand(index);
        auto folded = self(self, operand);
        if (failed(folded))
          return failure();
        if (*folded != operand)
          op->setOperand(index, *folded);
      }
      return value;
    };
    auto folded = foldLiteralIdentity(foldLiteralIdentity, stateInitial);
    if (failed(folded))
      return failure();
    stateInitial = *folded;
    // A helper call or another expression may carry a different Bits
    // provenance than the declared state type.
    auto exactInitial = exactType(stateInitial, *type, initializer, at);
    if (failed(exactInitial))
      return failure();
    Operation *state = createOp(
        at, statement.location(b.getContext(), source.path), "ac.source.state",
        {*exactInitial}, {ac::StateType::get(b.getContext(), *type)},
        {at.getNamedAttr("sym_name", at.getStringAttr(name)),
         at.getNamedAttr("source_kind",
                         at.getStringAttr(table ? "table" : "nominal"))});
    recordSourceSite("ac.instance", decl.symbol, statement, at.getStringAttr(name));
    if (failed(verifyInitializerClosure(*exactInitial, state)))
      return failure();
    states[name] = {name.str(), *type, *exactInitial, state, statement};
    stateHandles[name] = state->getResult(0);
  }

  // A module-scope read observes committed state.  Materialize each such read
  // at its first actual use and retain the binding as an ordinary SSA wire.
  llvm::StringMap<Value> committedReads;
  auto expressionValues = [&]() {
    llvm::StringMap<Value> values(moduleValues);
    for (const auto &entry : states) {
      StringRef name = entry.first();
      Value read = committedReads.lookup(name);
      if (!read) {
        read = createOp(at, entry.second.node.location(b.getContext(),
                                                      source.path),
                        "ac.source.load", {stateHandles.lookup(name)},
                        {entry.second.type}, {})
                   ->getResult(0);
        committedReads[name] = read;
        rememberState(read, entry.second);
      }
      values[name] = read;
    }
    return values;
  };

  auto &rules = sourceRules[decl.node.string("name")];
  const auto &relativeReferences = staticInstanceReferences[decl.symbol.getValue()];
  llvm::StringMap<Value> namedAllocations;

  // A child Module call is one ac.source.instance per call, named after the callee,
  // and one ac.source.call that evaluates it where its results are used. The callee
  // is a local Module or an imported ac.source.module.import of the registry; the
  // link stage resolves the symbol against the supplied closure.
  llvm::StringSet<> declaredNames;
  for (const auto &entry : states)
    declaredNames.insert(entry.first());
  // Module-graph locals created by plain assignments. Unlike inputs and
  // states, a local may be rebound by a later module call result; the graph
  // keeps both SSA values.
  llvm::StringSet<> moduleLocals;
  auto elementType = [&](const AstNode &target) -> Type {
    return decl.graph ? decl.graph->elementTypes.lookup(target.string("id")) : Type();
  };
  auto bindModuleValue = [&](const AstNode &target, Value value) -> LogicalResult {
    if (Type expected = elementType(target)) {
      auto typed = exactType(value, expected, target, at);
      if (failed(typed))
        return failure();
      value = *typed;
    }
    StringRef name = target.string("id");
    bool isHandle = isa<ac::ModuleRefType>(value.getType());
    if (isHandle && moduleValues.contains(name))
      return mlir::emitError(target.location(b.getContext(), source.path))
             << "a Module instance handle requires an unused name: '" << name
             << "'";
    moduleValues[name] = value;
    if (!isHandle)
      moduleLocals.insert(name);
    return success();
  };
  llvm::StringSet<> queueOutputs;
  // Every named child instance keeps its handle here, even when the Name
  // itself binds the child's outputs: the Name still names the child for
  // method calls.
  llvm::StringMap<Value> instanceHandles;
  SmallVector<std::unique_ptr<Instance>> explicitStorage;
  auto explicitStorageCallee = [&](const AstNode &call) -> ac::ModuleImportOp {
    if (call.kind() != "Call")
      return {};
    AstNode constructor = call.child("func");
    if (constructor.kind() == "Name" &&
        (moduleValues.contains(constructor.string("id")) ||
         instances.contains(constructor.string("id"))))
      return {};
    auto binding = lookupBinding(constructor);
    auto imported = binding && binding->builtin
                        ? dyn_cast_or_null<ac::ModuleImportOp>(binding->declaration)
                        : ac::ModuleImportOp();
    return ac::detail::isExplicitStorageImport(imported) &&
                   headers.isTrustedBuiltin(imported)
               ? imported
               : ac::ModuleImportOp();
  };
  auto declareExplicitStorage = [&](const AstNode &statement, const AstNode &call,
                             StringRef name,
                             ac::ModuleImportOp callee) -> LogicalResult {
    if (declaredNames.contains(name) || moduleValues.contains(name))
      return error() << "explicit storage requires a fresh instance name";
    DictionaryAttr attrs = callee->getAttrDictionary();
    auto bindings = bindParameters(attrs, call, decl.symbol);
    if (failed(bindings))
      return failure();
    auto actuals = analysis::orderedParameters(
        b.getContext(), analysis::ParameterList::declarations(attrs), *bindings);
    const bool memory = ac::detail::isExplicitMemoryImport(callee);
    if (actuals.types.size() != 1)
      return error() << "explicit storage requires one payload type argument";

    auto instance = std::make_unique<Instance>();
    instance->name = name.str();
    instance->node = statement;
    instance->callee = FlatSymbolRefAttr::get(callee.getSymNameAttr());
    instance->parameters = actuals.integers.getValue();
    instance->typeArguments = actuals.types.getValue();
    auto annotatePort = [&](StringRef portName, Type formal) -> FailureOr<Port> {
      auto type = substitute(formal, callee.getSymNameAttr(), *bindings);
      if (failed(type))
        return failure();
      if (!isa<ac::TypeParamType>(formal)) {
        const bool predicate = !memory || portName == "clk" ||
                               portName == "rst" || portName == "wvalid" ||
                               portName.starts_with("ren") ||
                               portName.starts_with("rlive");
        return Port{portName.str(), *type, statement,
                    predicate ? ac::detail::ValueKind::Boolean
                              : ac::detail::ValueKind::Integer,
                    !predicate};
      }
      for (size_t i = 0; i < call.array("keywords").size(); ++i) {
        auto keyword = call.item("keywords", i);
        if (keyword.string("arg") == "T") {
          auto annotation = keyword.child("value");
          return Port{portName.str(), *type, statement,
                      annotationKind(annotation), fixedAnnotation(annotation)};
        }
      }
      return error() << "explicit storage requires the T type argument";
    };
    for (auto [pin, formal] :
         llvm::zip_equal(callee.getInputNames(), callee.getFunctionType().getInputs())) {
      auto port = annotatePort(cast<StringAttr>(pin).getValue(), formal);
      if (failed(port))
        return failure();
      instance->inputs.push_back(std::move(*port));
    }
    SmallVector<Type> resultTypes;
    for (auto [pin, formal] : llvm::zip_equal(callee.getOutputNames(),
                                             callee.getFunctionType().getResults())) {
      auto output = annotatePort(cast<StringAttr>(pin).getValue(), formal);
      if (failed(output))
        return failure();
      resultTypes.push_back(output->type);
      instance->outputs.push_back(std::move(*output));
    }
    if (!SymbolTable::lookupSymbolIn(*body, instance->callee)) {
      Operation *snapshot = callee->clone();
      snapshot->setAttr("ac.declaration_role", b.getStringAttr("import_snapshot"));
      body->getBody()->push_back(snapshot);
    }
    SmallVector<NamedAttribute> opAttrs{
        at.getNamedAttr("instance_name", at.getStringAttr(name)),
        at.getNamedAttr("callee", instance->callee),
        at.getNamedAttr("type_arguments", actuals.types),
        at.getNamedAttr("occurrence", sourceOccurrence(at, decl.symbol, statement))};
    if (memory)
      opAttrs.push_back(at.getNamedAttr("parameters", actuals.integers));
    instance->op = createOp(
        at, statement.location(b.getContext(), source.path),
        memory ? "ac.source.memory.explicit" : "ac.source.register", {}, resultTypes, opAttrs);
    recordSourceSite("ac.instance", decl.symbol, statement, at.getStringAttr(name));
    for (auto [result, output] : llvm::zip_equal(instance->op->getResults(),
                                                 instance->outputs)) {
      remember(result, output.sourceKind);
      if (output.fixedBits)
        fixedValues.insert(result);
    }
    declaredNames.insert(name);
    instances[name] = instance.get();
    explicitStorage.push_back(std::move(instance));
    return success();
  };
  struct ModuleCallInputs {
    SmallVector<Value> references;
    SmallVector<Value> inputs;
  };
  using ModuleInputKinds = llvm::SmallDenseMap<unsigned, ValueKind, 4>;
  auto lowerModuleCallInputs = [&](ArrayRef<AstNode> actuals,
                                   FunctionType signature,
                                   const ModuleInputKinds &logicalInputs,
                                   llvm::StringMap<Value> &values,
                                   llvm::StringMap<Instance *> &registers)
      -> FailureOr<ModuleCallInputs> {
    // Module-reference actuals bind the instance itself; ordinary actuals
    // evaluate through the call with the instance as its receiver.
    ModuleCallInputs result;
    for (auto [index, node] : llvm::enumerate(actuals)) {
      Type target = signature.getInput(index);
      if (auto queue = dyn_cast<ac::QueueType>(target)) {
        Value handle = values.lookup(node.string("id"));
        auto allocation = handle ? handle.getDefiningOp<ac::SourceQueueOp>()
                                 : ac::SourceQueueOp();
        if (!allocation || !allocation->hasAttr("ac.async_fifo") ||
            !ac::areEquivalentHardwareTypes(queue.getPayload(),
                                            allocation.getElement()))
          return mlir::emitError(node.location(b.getContext(), source.path))
                 << "AsyncFIFO requires a matching asynchronous queue allocation";
        result.references.push_back(handle);
        continue;
      }
      if (isa<ac::ModuleRefType>(target)) {
        auto value = expression(node, at, decl.symbol, values, registers);
        if (failed(value))
          return failure();
        if ((*value).getType() != target)
          return error() << "instance parameter type differs from its formal";
        result.references.push_back(*value);
        continue;
      }
      auto value = expression(node, at, decl.symbol, values, registers,
                              target);
      if (failed(value))
        return failure();
      auto converted = [&]() -> FailureOr<Value> {
        if (auto kind = logicalInputs.find(index); kind != logicalInputs.end())
          return bindMethodActual(*value, Port{"", target, node, kind->second}, node, at);
        if (isa<ac::BitsType>((*value).getType()) && isa<ac::BitsType>(target) &&
            valueInfo(*value).sourceKind != ac::detail::ValueKind::Boolean &&
            !ac::areEquivalentHardwareTypes((*value).getType(), target)) {
          // A callee's wider unsigned input boundary zero-extends a narrower
          // unsigned Bits actual, matching the legacy module-call boundary.
          ac::HardwareAnalysis analysis(*body);
          auto from = analysis.getPackedWidth((*value).getType(), {},
                                              at.getBlock()->getParentOp());
          auto to = analysis.getPackedWidth(target, {},
                                          at.getBlock()->getParentOp());
          if (failed(from) || failed(to))
            return failure();
          if (*from < *to)
            return createOp(
                at, node.location(b.getContext(), source.path),
                ac::BitsResizeOp::getOperationName(), {*value},
                TypeRange{target},
                {at.getNamedAttr("mode", at.getStringAttr("zext"))})
                ->getResult(0);
        }
        return exactType(*value, target, node, at);
      }();
      if (failed(converted))
        return failure();
      result.inputs.push_back(*converted);
    }
    return result;
  };
  // A direct module actual may reference a later, uniquely bound graph
  // result. Ordinary local wires remain lexical. Queue status binds three
  // immutable result names and participates in the same graph wiring.
  std::optional<llvm::StringMap<unsigned>> graphWrites;
  llvm::StringSet<> graphResultNames;
  llvm::StringMap<size_t> graphModuleResults;
  llvm::StringSet<> explicitPinNames;
  for (size_t index = 0; index < decl.graphSize(); ++index) {
    auto statement = decl.graphStatement(index);
    if (statement.kind() == "Expr") {
      auto call = statement.child("value");
      auto receiver = call.child("func");
      if (call.kind() == "Call" && receiver.kind() == "Name")
        explicitPinNames.insert(receiver.string("id"));
    }
    if (statement.kind() != "Assign" || statement.array("targets").size() != 1)
      continue;
    auto rhs = statement.child("value");
    auto target = statement.item("targets", 0);
    const MemoryCallPlan *memory =
        memoryKind(rhs).empty() ? nullptr : memoryPlan(rhs, decl.symbol);
    if (!moduleCall(rhs) && !(target.kind() == "Tuple" && queueCall(rhs)) &&
        !(memory && memory->handleName.empty()))
      continue;
    auto record = [&](const AstNode &leaf) {
      if (leaf.kind() == "Name") {
        StringRef name = leaf.string("id");
        graphResultNames.insert(name);
        if (moduleCall(rhs))
          graphModuleResults.try_emplace(name, index);
      }
      return success();
    };
    if (failed(forEachAssignmentLeaf(target, record)))
      return failure();
  }
  // Pin expressions capture their ordinary SSA bindings at the source
  // occurrence. Unique Module, Queue and Memory results may be filled in
  // when the rest of the graph has been built.
  struct GraphBindings {
    llvm::StringMap<Value> values;
    llvm::StringMap<Instance *> registers;
    SmallVector<std::string> forwardNames;
  };
  struct PendingModuleInputs {
    Operation *instance;
    Operation *evaluation;
    FunctionType signature;
    ModuleInputKinds logicalInputs;
    SmallVector<AstNode> actuals;
    GraphBindings bindings;
  };
  SmallVector<PendingModuleInputs, 0> pendingModuleInputs;
  struct ExplicitModuleInputs {
    size_t pending;
    SmallVector<StringRef> formals;
    std::unique_ptr<Instance> ports;
  };
  llvm::StringMap<ExplicitModuleInputs> explicitModuleInputs;
  struct PendingQueueSides {
    Operation *queue;
    SmallVector<std::optional<AstNode>, 3> sides;
    Type payload;
    GraphBindings bindings;
  };
  SmallVector<PendingQueueSides, 0> pendingQueueSides;
  struct PendingMemoryInputs {
    Operation *call;
    const MemoryCallPlan *plan;
    GraphBindings bindings;
  };
  SmallVector<PendingMemoryInputs, 0> pendingMemoryInputs;

  auto collectActualNames = [&](auto &&self, DictionaryAttr node,
                                llvm::StringSet<> &names,
                                llvm::StringSet<> *forward) -> void {
    if (!node)
      return;
    auto kind = node.getAs<StringAttr>("kind");
    auto fields = node.getAs<DictionaryAttr>("fields");
    if (!kind || !fields)
      return;
    // A Table lambda can capture existing bindings, but its own scope is
    // not the Module graph and cannot introduce a forward reference.
    if (kind.getValue() == "Lambda")
      forward = nullptr;
    if (kind.getValue() == "Name") {
      auto context = fields.getAs<DictionaryAttr>("ctx");
      auto id = fields.getAs<StringAttr>("id");
      if (id && context &&
          context.getAs<StringAttr>("kind") == b.getStringAttr("Load")) {
        names.insert(id.getValue());
        if (forward)
          forward->insert(id.getValue());
      }
      return;
    }
    for (auto field : fields) {
      if (auto child = dyn_cast<DictionaryAttr>(field.getValue()))
        self(self, child, names, forward);
      else if (auto children = dyn_cast<ArrayAttr>(field.getValue()))
        for (Attribute child : children)
          if (auto childNode = dyn_cast<DictionaryAttr>(child))
            self(self, childNode, names, forward);
    }
  };
  auto freezeGraphBindings = [&](const AstNode &call, ArrayRef<AstNode> actuals,
                                  const llvm::StringMap<Value> &values)
      -> FailureOr<GraphBindings> {
    GraphBindings result;
    llvm::StringSet<> namesUsed, directNames;
    for (const AstNode &actual : actuals)
      collectActualNames(collectActualNames, actual.value, namesUsed, &directNames);
    for (StringRef name : namesUsed.keys()) {
      Value value = values.lookup(name);
      Instance *instance = instances.lookup(name);
      if (value)
        result.values.try_emplace(name, value);
      if (instance)
        result.registers.try_emplace(name, instance);
      if (!value && !instance && directNames.contains(name) &&
          graphResultNames.contains(name)) {
        if (!graphWrites)
          graphWrites.emplace(sourceNameWrites(decl));
        if (graphWrites->lookup(name) != 1 || boundHardwareIdentity(name))
          return mlir::emitError(call.location(b.getContext(), source.path))
                 << "ambiguous forward graph result '" << name << "'";
        result.forwardNames.push_back(name.str());
      }
    }
    llvm::sort(result.forwardNames);
    return result;
  };
  auto bindForwardResults = [&](Operation *site, GraphBindings &bindings)
      -> LogicalResult {
    for (StringRef name : bindings.forwardNames) {
      Value value = moduleValues.lookup(name);
      if (explicitModuleInputs.contains(name)) {
        bindings.registers.try_emplace(name, instances.lookup(name));
        bindings.values.try_emplace(name, value);
        continue;
      }
      if (!value ||
          isa<ac::ModuleRefType, ac::QueueType, ac::PrimitiveType>(value.getType()))
        return site->emitOpError()
               << "forward value '" << name << "' must be a typed graph result";
      bindings.values.try_emplace(name, value);
    }
    return success();
  };
  auto structuredModuleCall = [&](const AstNode &call,
                                  llvm::StringMap<Value> &values,
                                  llvm::StringMap<Instance *> &registers,
                                  StringRef bindingName = {},
                                  bool deferPins = false)
      -> FailureOr<SmallVector<Value>> {
    AstNode function = call.child("func");
    auto binding = lookupBinding(function);
    if (!binding || binding->category != BindingCategory::Module)
      return error() << "structured module call requires a Module";
    FunctionType signature;
    SmallVector<StringRef> formals;
    ArrayAttr parameterFormals;
    const ModuleDecl *provider = nullptr;
    ModuleInputKinds logicalInputs;
    if (auto found = local.find(function.string("id"));
        found != local.end()) {
      provider = &modules[found->second];
      if (provider->system)
        return error() << "a System is root-only and cannot be a structural child";
      if (!provider->parameters.empty()) {
        auto declaration = moduleSignatureAttrs(*provider);
        if (failed(declaration))
          return failure();
        parameterFormals = declaration->getAs<ArrayAttr>("parameters");
      }
      // Merge the reference and ordinary inputs in source order; a
      // reference parameter is an ordinary module_ref input here.
      llvm::StringMap<FlatSymbolRefAttr> refsByName;
      if (provider->references)
        for (Attribute raw : provider->references)
          if (auto entry = dyn_cast<DictionaryAttr>(raw))
            if (auto name = entry.getAs<StringAttr>("name"))
              if (auto callee = entry.getAs<FlatSymbolRefAttr>("callee"))
                refsByName[name.getValue()] = callee;
      AstNode providerArgs = provider->node.child("args");
      SmallVector<Type> providerInputTypes;
      size_t providerIndex = 0;
      for (size_t i = 0; i < providerArgs.array("args").size(); ++i) {
        AstNode arg = providerArgs.item("args", i);
        auto reference = refsByName.find(arg.string("arg"));
        if (reference != refsByName.end()) {
          formals.push_back(arg.string("arg"));
          providerInputTypes.push_back(
              ac::ModuleRefType::get(b.getContext(), reference->second));
          continue;
        }
        if (providerIndex >= provider->inputs.size())
          return error() << "callee input mismatch with its declaration";
        const Port &input = provider->inputs[providerIndex];
        if (input.sourceKind == ValueKind::Boolean || input.sourceKind == ValueKind::Integer)
          logicalInputs.try_emplace(formals.size(), *input.sourceKind);
        formals.push_back(input.name);
        providerInputTypes.push_back(input.type);
        ++providerIndex;
      }
      signature = FunctionType::get(b.getContext(), providerInputTypes,
                                    provider->type.getResults());
    } else if (binding->declaration) {
      if (auto role =
              binding->declaration->getAttrOfType<StringAttr>("root_kind");
          role && role.getValue() == "system")
        return error() << "a System is root-only and cannot be a structural child";
      if (auto type = binding->declaration->getAttrOfType<TypeAttr>(
              "function_type"))
        signature = dyn_cast<FunctionType>(type.getValue());
      if (auto inputs =
              binding->declaration->getAttrOfType<ArrayAttr>("input_names"))
        for (Attribute raw : inputs)
          formals.push_back(cast<StringAttr>(raw).getValue());
      parameterFormals =
          binding->declaration->getAttrOfType<ArrayAttr>("parameters");
      if (auto kinds = binding->declaration->getAttrOfType<DictionaryAttr>("argument_kinds"))
        for (auto [index, name] : llvm::enumerate(formals))
          if (auto kind = kinds.getAs<StringAttr>(name)) {
            if (kind.getValue() == "boolean")
              logicalInputs.try_emplace(index, ValueKind::Boolean);
            else if (kind.getValue() == "integer")
              logicalInputs.try_emplace(index, ValueKind::Integer);
          }
    }
    if (!signature || signature.getNumInputs() != formals.size())
      return error() << "structured module call requires the callee signature";
    bool explicitPins = !bindingName.empty() && explicitPinNames.contains(bindingName);
    // Normalize the static domain keyword beside the other arguments, then
    // remove it before materializing data ports and instance parameters.
    if (decl.clockRates) {
      if (explicitPins || llvm::is_contained(formals, "domain") ||
          call.array("args").size() > formals.size())
        return error() << "a clocked System requires direct calls with domain=";
      formals.push_back("domain");
    }
    ArrayAttr integerActuals;
    auto actuals = [&]() -> FailureOr<SmallVector<AstNode>> {
      if (!parameterFormals || parameterFormals.empty()) {
        if (explicitPins) {
          if (!call.array("args").empty() || !call.array("keywords").empty())
            return error() << "explicit Module allocation accepts only static parameters";
          return SmallVector<AstNode>{};
        }
        return normalizeCallArguments(
            call, formals, error,
            "module call arguments differ from the callee declaration");
      }

      // The direct-call binder keeps static keywords out of the SSA arguments.
      SmallVector<Attribute> portFormals;
      for (StringRef name : formals)
        portFormals.push_back(b.getDictionaryAttr(
            {b.getNamedAttr("name", b.getStringAttr(name))}));
      auto callSignature = b.getDictionaryAttr({
          b.getNamedAttr("sym_name", b.getStringAttr(binding->symbol.getValue())),
          b.getNamedAttr("parameters", parameterFormals),
          b.getNamedAttr("type_parameters", b.getArrayAttr({})),
          b.getNamedAttr("ac.parameters", b.getArrayAttr(portFormals))});
      auto bound = bindParameters(callSignature, call, decl.symbol,
                                  /*directCall=*/!explicitPins);
      if (failed(bound))
        return failure();
      integerActuals = analysis::orderedParameters(
          b.getContext(), {parameterFormals, {}}, *bound).integers;
      auto specialized = substitute(
          signature, callSignature.getAs<StringAttr>("sym_name"), *bound);
      if (failed(specialized))
        return failure();
      signature = cast<FunctionType>(*specialized);
      if (explicitPins)
        return SmallVector<AstNode>{};
      return moduleActuals(callSignature, call);
    }();
    if (failed(actuals))
      return failure();
    StringAttr domain;
    if (decl.clockRates) {
      auto config = actuals->pop_back_val();
      domain = clockDomains.lookup(config.string("id"));
      if (!domain)
        return mlir::emitError(config.location(b.getContext(), source.path))
               << "domain= must name an earlier System clock declaration";
    }
    GraphBindings bindings;
    if (!deferPins) {
      auto frozen = freezeGraphBindings(call, *actuals, values);
      if (failed(frozen))
        return failure();
      bindings = std::move(*frozen);
    }
    ModuleCallInputs pins;
    if (!explicitPins && !deferPins && bindings.forwardNames.empty()) {
      auto lowered = lowerModuleCallInputs(*actuals, signature, logicalInputs, values, registers);
      if (failed(lowered))
        return failure();
      pins = std::move(*lowered);
    }
    StringRef calleeName =
        function.kind() == "Name" ? function.string("id") : binding->remote;
    StringRef nameStem = bindingName.empty() ? calleeName : bindingName;
    std::string name = nameStem.str();
    for (unsigned suffix = 1; declaredNames.contains(name); ++suffix)
      name = (Twine(nameStem) + "__" + Twine(suffix)).str();
    declaredNames.insert(name);
    Location location = call.location(b.getContext(), source.path);
    Type handleType = ac::ModuleRefType::get(b.getContext(), binding->symbol);
    SmallVector<NamedAttribute> instanceAttrs{
        at.getNamedAttr("sym_name", at.getStringAttr(name)),
        at.getNamedAttr("callee", binding->symbol)};
    if (domain)
      instanceAttrs.push_back(at.getNamedAttr(
          "domains", at.getDictionaryAttr({at.getNamedAttr("default", domain)})));
    if (integerActuals && !integerActuals.empty())
      instanceAttrs.push_back(at.getNamedAttr("integer_actuals", integerActuals));
    Operation *instance = createOp(
        at, location, "ac.source.instance", pins.references, {handleType},
        instanceAttrs);
    if (!relativeReferences.empty() && !bindingName.empty())
      namedAllocations.try_emplace(bindingName, instance->getResult(0));
    recordSourceSite("ac.instance", decl.symbol, call, at.getStringAttr(name));
    SmallVector<Type> callInputs{handleType};
    for (Type input : signature.getInputs())
      if (!isa<ac::ModuleRefType, ac::QueueType>(input))
        callInputs.push_back(input);
    SmallVector<Value> operands{instance->getResult(0)};
    llvm::append_range(operands, pins.inputs);
    Operation *evaluation = createOp(
        at, location, "ac.source.call", operands, signature.getResults(),
        {at.getNamedAttr(
             "function_type",
             TypeAttr::get(FunctionType::get(b.getContext(), callInputs,
                                             signature.getResults()))),
         at.getNamedAttr("operandSegmentSizes",
                         b.getDenseI32ArrayAttr(
                             {1, static_cast<int32_t>(pins.inputs.size())}))});
    if (explicitPins) {
      // The separate binding supplies the same ports as a direct call.
      auto ports = std::make_unique<Instance>();
      ports->op = evaluation;
      if (provider) {
        for (auto [result, port] : llvm::zip_equal(signature.getResults(), provider->outputs))
          ports->outputs.push_back({port.name, result, call});
      } else {
        auto names = binding->declaration->getAttrOfType<ArrayAttr>("output_names");
        for (auto [result, raw] : llvm::zip_equal(signature.getResults(), names))
          ports->outputs.push_back({cast<StringAttr>(raw).getValue().str(), result, call});
      }
      instances[bindingName] = ports.get();
      explicitModuleInputs.try_emplace(
          bindingName, ExplicitModuleInputs{pendingModuleInputs.size(),
                                           std::move(formals), std::move(ports)});
    }
    if (explicitPins || deferPins || !bindings.forwardNames.empty())
      pendingModuleInputs.push_back(
          {instance, evaluation, signature, std::move(logicalInputs),
           std::move(*actuals), std::move(bindings)});
    // The source kind of a scalar result is separate from its packed type.
    // For imported modules, the header carries the same facts as the body.
    if (provider) {
      for (auto [result, output] :
           llvm::zip(evaluation->getResults(), provider->outputs)) {
        remember(result, output.sourceKind);
        if (output.fixedBits)
          fixedValues.insert(result);
      }
    } else if (auto kinds = binding->declaration->getAttrOfType<DictionaryAttr>("result_kinds")) {
      auto outputNames = binding->declaration->getAttrOfType<ArrayAttr>("output_names");
      for (auto [result, raw] : llvm::zip_equal(evaluation->getResults(), outputNames)) {
        auto kind = kinds.getAs<StringAttr>(cast<StringAttr>(raw).getValue());
        if (!kind)
          continue;
        if (kind.getValue() == "fixed_bits")
          fixedValues.insert(result);
        else if (kind.getValue() == "boolean")
          remember(result, ac::detail::ValueKind::Boolean);
        else if (kind.getValue() == "integer")
          remember(result, ac::detail::ValueKind::Integer);
      }
    }
    // A module call evaluates to its instance handle followed by its
    // outputs; an assignment of one fewer Name consumes the outputs and
    // discards the handle, and an assignment of exactly one Name to an
    // output-free module binds the handle itself.
    SmallVector<Value> callResults{instance->getResult(0)};
    if (!explicitPins)
      llvm::append_range(callResults, evaluation->getResults());
    return callResults;
  };

  auto hasTupleReturn = [&](const AstNode &call) {
    auto function = call.child("func");
    if (auto found = local.find(function.string("id")); found != local.end())
      return modules[found->second].returnShape == ReturnShape::Tuple;
    auto binding = lookupBinding(function);
    if (!binding || !binding->declaration)
      return false;
    auto declaration = binding->declaration;
    if (auto form = declaration->getAttrOfType<StringAttr>("ac.return_form"))
      return form.getValue() == "tuple";
    // Saved Source ACIR interfaces from before return-form metadata use the
    // canonical ordinal port spelling for authored tuples.
    return hasOrdinalTuplePorts(declaration->getAttrOfType<ArrayAttr>("output_names"));
  };
  auto resultBindingOffset = [&](const AstNode &call, const AstNode &target,
                                  size_t targets, size_t results) -> unsigned {
    if (target.kind() == "Name" && results == 1)
      return 0;
    // An ordinary Module result can be bound together with its receiver.
    // A source tuple already defines its exact number of ordinary outputs.
    if (target.kind() == "Tuple" && results > 1 && targets == results &&
        !hasTupleReturn(call))
      return 0;
    return 1;
  };

  struct PredeclaredModuleCall {
    SmallVector<Value> results;
    size_t pending;
  };
  // Each statement owns one call template, including forward declarations.
  llvm::DenseMap<size_t, PredeclaredModuleCall> predeclaredModuleCalls;
  auto completeGraphNames = [&](ArrayRef<StringRef> names, const AstNode &site,
                                llvm::StringMap<Value> &values)
      -> LogicalResult {
    for (StringRef name : names) {
      auto provider = graphModuleResults.find(name);
      if (values.contains(name) || instances.contains(name) ||
          provider == graphModuleResults.end())
        continue;
      if (!graphWrites)
        graphWrites.emplace(sourceNameWrites(decl));
      if (graphWrites->lookup(name) != 1 || boundHardwareIdentity(name))
        return mlir::emitError(site.location(b.getContext(), source.path))
               << "ambiguous forward graph result '" << name << "'";

      const AstNode statement = decl.graphStatement(provider->second);
      AstNode target = statement.item("targets", 0);
      AstNode call = statement.child("value");
      StringRef bindingName;
      size_t ordinal = 0;
      size_t arity = 1;
      if (target.kind() == "Name") {
        bindingName = target.string("id");
        if (explicitPinNames.contains(bindingName))
          continue;
      } else if (target.kind() == "Tuple") {
        arity = target.array("elts").size();
        while (ordinal < arity && target.item("elts", ordinal).string("id") != name)
          ++ordinal;
        if (ordinal == arity)
          continue;
      } else {
        continue;
      }
      auto existing = predeclaredModuleCalls.find(provider->second);
      if (existing == predeclaredModuleCalls.end()) {
        // The source site owns one allocation. Its results can have uses now,
        // but its actuals must be bound where the declaration is authored.
        size_t pending = pendingModuleInputs.size();
        auto outputs = structuredModuleCall(call, values, instances, bindingName,
                                            /*deferPins=*/true);
        if (failed(outputs))
          return failure();
        existing = predeclaredModuleCalls
            .try_emplace(provider->second, PredeclaredModuleCall{std::move(*outputs), pending})
            .first;
      }
      const auto &outputs = existing->second.results;
      unsigned offset = resultBindingOffset(call, target, arity, outputs.size());
      if (outputs.size() != arity + offset)
        return mlir::emitError(call.location(b.getContext(), source.path))
               << "forward Module result target arity must match its declaration";
      if (ordinal + offset != 0)
        values.try_emplace(name, outputs[ordinal + offset]);
    }
    return success();
  };
  auto completeGraphExpressionValues = [&](const AstNode &expression,
                                           llvm::StringMap<Value> &values) {
    llvm::StringSet<> names, directNames;
    collectActualNames(collectActualNames, expression.value, names, &directNames);
    auto namesInOrder = llvm::to_vector(directNames.keys());
    llvm::sort(namesInOrder);
    return completeGraphNames(namesInOrder, expression, values);
  };
  auto bindDeclaredModuleCall = [&](size_t ordinal, const AstNode &call,
                                   llvm::StringMap<Value> &values,
                                   StringRef bindingName)
      -> FailureOr<SmallVector<Value>> {
    auto existing = predeclaredModuleCalls.find(ordinal);
    if (existing == predeclaredModuleCalls.end())
      return structuredModuleCall(call, values, instances, bindingName);
    auto &pending = pendingModuleInputs[existing->second.pending];
    auto frozen = freezeGraphBindings(call, pending.actuals, values);
    if (failed(frozen))
      return failure();
    pending.bindings = std::move(*frozen);
    return std::move(existing->second.results);
  };

  Block *graphBlock = at.getInsertionBlock();
  auto outerGraphModuleCall = std::move(structuredGraphModuleCall);
  auto restoreGraphModuleCall = llvm::scope_exit([&] {
    structuredGraphModuleCall = std::move(outerGraphModuleCall);
  });
  structuredGraphModuleCall =
      [&](const AstNode &call, OpBuilder &callAt, llvm::StringMap<Value> &values,
          llvm::StringMap<Instance *> &registers) -> FailureOr<Value> {
    if (callAt.getInsertionBlock() != graphBlock)
      return mlir::emitError(call.location(b.getContext(), source.path))
             << "Module calls must bind in the Module graph scope";
    auto outputs = structuredModuleCall(call, values, registers);
    if (failed(outputs))
      return failure();
    if (outputs->size() != 2)
      return mlir::emitError(call.location(b.getContext(), source.path))
             << "a Module call in an expression requires exactly one result";
    return outputs->back();
  };

  // A queue allocation declares one ac.source.queue resource with its raw sides
  // bound to module inputs: ac.queue[T](depth=, latency=, ready_policy=,
  // in_valid=, in_data=, out_ready=).
  auto structuredQueue = [&](const AstNode &call, StringRef name, bool named,
                             const llvm::StringMap<Value> &values)
      -> FailureOr<Value> {
    AstNode function = call.child("func");
    AstNode annotation = function.child("slice");
    if (!named && !fixedAnnotation(annotation) && !nominalAnnotation(annotation) &&
        !(annotation.kind() == "Subscript" &&
          intrinsic(annotation.child("value"), "table")))
      return error() << "queue payload requires fixed bits, a nominal type or an admitted table";
    auto payload = portType(annotation, decl.symbol);
    if (failed(payload))
      return failure();
    ac::StaticExprAttr depthExpr, latencyExpr;
    bool async = intrinsic(function.child("value"), "AsyncFIFO");
    if (async && (!decl.clockRates || !named ||
                  call.array("keywords").size() != 1 ||
                  call.item("keywords", 0).string("arg") != "depth"))
      return mlir::emitError(call.location(b.getContext(), source.path))
             << "AsyncFIFO requires a named System allocation with depth=";
    StringRef policy = named && !async ? "downstream_pop" : "local_occupancy";
    static constexpr StringRef pins[] = {"in_valid", "in_data", "out_ready"};
    SmallVector<std::optional<AstNode>, 3> sides(3);
    llvm::StringSet<> seen;
    size_t positionals = call.array("args").size();
    if (positionals > (named ? 0u : std::size(pins)))
      return error() << "named queue bindings and queue configuration are keyword-only";
    for (size_t index = 0; index < positionals; ++index) {
      AstNode actual = call.item("args", index);
      if (actual.kind() == "Starred")
        return error() << "queue does not admit *args";
      seen.insert(pins[index]);
      sides[index] = actual;
    }
    for (size_t i = 0; i < call.array("keywords").size(); ++i) {
      auto keyword = call.item("keywords", i);
      auto key = dyn_cast_or_null<StringAttr>(keyword.get("arg"));
      if (!key || !seen.insert(key.getValue()).second)
        return error() << "unknown or repeated queue argument";
      StringRef field = key.getValue();
      if (field == "depth" || field == "latency") {
        auto expression = staticExpr(keyword.child("value"), decl.symbol);
        if (failed(expression))
          return failure();
        if (field == "depth")
          depthExpr = *expression;
        else
          latencyExpr = *expression;
      } else if (field == "ready_policy") {
        auto value = keyword.child("value");
        auto text = value.kind() == "Constant"
                        ? dyn_cast_or_null<StringAttr>(value.get("value"))
                        : StringAttr();
        if (!text)
          return error() << "queue ready_policy requires a static string";
        policy = text.getValue();
      } else {
        auto pin = llvm::find(pins, field);
        if (pin == std::end(pins))
          return error() << "unknown queue argument '" << field << "'";
        sides[pin - std::begin(pins)] = keyword.child("value");
      }
    }
    if (!named)
      for (auto [pin, actual] : llvm::zip_equal(pins, sides))
        if (!actual)
          return error() << "missing queue input '" << pin << "'";
    if (sides[0].has_value() != sides[1].has_value())
      return error() << "queue raw input requires in_valid and in_data together";
    if (policy != "local_occupancy" && policy != "downstream_pop")
      return error() << "queue ready_policy requires 'local_occupancy' or "
                        "'downstream_pop'";
    ac::HardwareAnalysis analysis(*body);
    auto configuration = [&](StringRef name, ac::StaticExprAttr expr,
                             uint64_t fallback) -> FailureOr<IntegerAttr> {
      uint64_t size = fallback;
      if (expr) {
        auto value = analysis.evaluateStatic(expr, {}, at.getBlock()->getParentOp());
        if (failed(value))
          return failure();
        auto integer = dyn_cast<ac::MathIntAttr>(*value);
        if (!integer)
          return error() << "queue " << name << " requires a static integer";
        if (integer.getCanonicalValue().getAsInteger(10, size) || !size)
          return error() << "queue " << name << " must be positive and fit u64";
      }
      if (size <= uint64_t(std::numeric_limits<int64_t>::max()))
        return at.getI64IntegerAttr(static_cast<int64_t>(size));
      auto type = IntegerType::get(at.getContext(), 64, IntegerType::Unsigned);
      return IntegerAttr::get(type, llvm::APInt(64, size));
    };
    auto depth = configuration("depth", depthExpr, 2);
    auto latency = configuration("latency", latencyExpr, 1);
    if (failed(depth) || failed(latency))
      return failure();
    SmallVector<int32_t> segments;
    for (const auto &side : sides)
      segments.push_back(side ? 1 : 0);
    Operation *queue = createOp(
        at, call.location(b.getContext(), source.path), "ac.source.queue", {},
        {ac::QueueType::get(b.getContext(), *payload)},
        {at.getNamedAttr("sym_name", at.getStringAttr(name)),
         at.getNamedAttr("element", TypeAttr::get(*payload)),
         at.getNamedAttr("depth", *depth),
         at.getNamedAttr("latency", *latency),
         at.getNamedAttr("policy", at.getStringAttr(policy)),
         at.getNamedAttr("operandSegmentSizes",
                         b.getDenseI32ArrayAttr(segments))});
    if (async)
      queue->setAttr("ac.async_fifo", at.getUnitAttr());
    if (!activeSourceExpansion.empty())
      recordSourceSite("ac.instance", decl.symbol, call, at.getStringAttr(name));
    SmallVector<AstNode, 3> actuals;
    for (const auto &side : sides)
      if (side)
        actuals.push_back(*side);
    auto bindings = freezeGraphBindings(call, actuals, values);
    if (failed(bindings))
      return failure();
    pendingQueueSides.push_back({queue, std::move(sides), *payload,
                                std::move(*bindings)});
    Value handle = queue->getResult(0);
    queuePayloadAnnotations.try_emplace(handle, annotation);
    return handle;
  };

  auto structuredMemory = [&](const MemoryCallPlan &plan,
                              const llvm::StringMap<Value> &values) -> LogicalResult {
    const AstNode &call = plan.call;
    bool raw = plan.handleName.empty();
    std::string stem = raw ? ("memory_" + plan.resultNames.front())
                           : plan.handleName;
    std::string name = stem;
    for (unsigned suffix = 1; declaredNames.contains(name); ++suffix)
      name = (Twine(stem) + "__" + Twine(suffix)).str();
    declaredNames.insert(name);
    Type payload = cast<TypeAttr>(plan.typeArguments.front()).getValue();
    auto handleType = ac::PrimitiveType::get(b.getContext(), payload);
    SmallVector<NamedAttribute> attrs{
        at.getNamedAttr("sym_name", at.getStringAttr(name)),
        at.getNamedAttr("element", TypeAttr::get(payload)),
        at.getNamedAttr("kind", at.getStringAttr(memoryKind(call))),
        at.getNamedAttr("depth", at.getI64IntegerAttr(plan.depth))};
    if (raw)
      attrs.push_back(at.getNamedAttr("access", at.getStringAttr("raw")));
    auto location = call.location(b.getContext(), source.path);
    Value handle = createOp(at, location, "ac.source.memory", {}, {handleType}, attrs)
                       ->getResult(0);
    if (!raw) {
      moduleValues[plan.handleName] = handle;
      return success();
    }
    auto bindings = freezeGraphBindings(call, plan.actuals, values);
    if (failed(bindings))
      return failure();
    auto outputs = ArrayRef(plan.resultTypes).take_front(plan.resultNames.size());
    auto signature = FunctionType::get(b.getContext(), {handleType}, outputs);
    auto *evaluation = createOp(
        at, location, "ac.source.call", {handle}, outputs,
        {at.getNamedAttr("interface", at.getStringAttr("raw")),
         at.getNamedAttr("function_type", TypeAttr::get(signature)),
         at.getNamedAttr("operandSegmentSizes", at.getDenseI32ArrayAttr({1, 0}))});
    pendingMemoryInputs.push_back({evaluation, &plan, std::move(*bindings)});
    for (auto [index, output] : llvm::enumerate(evaluation->getResults())) {
      moduleValues[plan.resultNames[index]] = output;
      if (plan.resultFixedBits[index])
        fixedValues.insert(output);
    }
    return success();
  };

  // The source reads a Rule name as that Rule's value for this cycle. Each
  // declared Rule result is one ac.source.result in the module graph.
  auto ruleResults = [&](const AstNode &element) -> bool {
    if (element.kind() != "Name")
      return false;
    auto found = rules.find(element.string("id"));
    return found != rules.end() && found->second.lexical;
  };
  auto lowerRuleResults = [&](const AstNode &element)
      -> FailureOr<SmallVector<Value>> {
    auto found = rules.find(element.string("id"));
    SmallVector<Value> results;
    for (auto [ordinal, type] : llvm::enumerate(found->second.results)) {
      Operation *read = createOp(
          at, element.location(b.getContext(), source.path), "ac.source.result", {},
          {type},
          {at.getNamedAttr("rule", FlatSymbolRefAttr::get(
                                        b.getContext(), found->first())),
           at.getNamedAttr("ordinal", b.getI64IntegerAttr(ordinal))});
      Value value = read->getResult(0);
      const Port &output = found->second.resultContracts[ordinal];
      remember(value, output.sourceKind);
      if (output.fixedBits)
        fixedValues.insert(value);
      results.push_back(value);
    }
    return results;
  };
  auto lowerStructuredReturn = [&](AstNode node, llvm::StringMap<Value> &values)
      -> FailureOr<SmallVector<Value>> {
    SmallVector<Value> outputs;
    const bool namedMapping = decl.returnShape == ReturnShape::Mapping;
    auto bindOutput = [&](Value value, const Port &port,
                          const AstNode &site) -> FailureOr<Value> {
      // The named structural profile binds compatible hardware pins.
      // An ordinary typed result retains its declared logical source kind.
      if (!namedMapping && port.sourceKind == ac::detail::ValueKind::Integer &&
          valueInfo(value).sourceKind == ac::detail::ValueKind::Boolean)
        return emitError(site.location(b.getContext(), source.path))
               << "source Boolean and Integer kinds cannot be implicitly converted";
      if (!namedMapping && port.sourceKind == ac::detail::ValueKind::Boolean) {
        auto converted = applyBindingBoundary(
            value, BindingBoundary{port, true}, site, at, decl.symbol);
        if (failed(converted))
          return failure();
        value = *converted;
      }
      if (port.fixedBits && value.getType() != port.type &&
          fixedValues.contains(value)) {
        auto converted = unsignedBoundary(value, port.type, site, at,
                                          decl.symbol, /*allowFixedWidening=*/true);
        if (failed(converted))
          return failure();
        value = *converted;
      }
      return exactType(value, port.type, site, at);
    };
    if (decl.returnShape == ReturnShape::None) {
      if (node && !(node.kind() == "Constant" &&
                    isa<UnitAttr>(node.get("value"))))
        return error() << "None Module cannot return an ordinary value";
      return outputs;
    }
    if (ruleResults(node)) {
      auto results = lowerRuleResults(node);
      if (failed(results))
        return failure();
      if (results->size() != decl.outputs.size())
        return error() << "Rule result arity differs from Module output signature";
      for (auto [result, output] : llvm::zip(*results, decl.outputs)) {
        auto converted = bindOutput(result, output, node);
        if (failed(converted))
          return failure();
        outputs.push_back(*converted);
      }
      return outputs;
    }
    SmallVector<AstNode> elements;
    if (decl.returnShape == ReturnShape::Tuple) {
      if (node.kind() != "Tuple" ||
          node.array("elts").size() != decl.outputs.size())
        return error() << "tuple module return requires an explicit Tuple "
                          "with matching arity";
      for (size_t index = 0; index < node.array("elts").size(); ++index)
        elements.push_back(node.item("elts", index));
    } else if (decl.returnShape == ReturnShape::Struct) {
      elements.push_back(node);
    } else {
      if (node.kind() != "Dict" ||
          node.array("keys").size() != decl.outputs.size() ||
          node.array("values").size() != decl.outputs.size())
        return error() << "return requires matching named output mapping";
      for (auto [index, output] : llvm::enumerate(decl.outputs)) {
        AstNode key = node.item("keys", index);
        auto name = key.kind() == "Constant"
                        ? dyn_cast_or_null<StringAttr>(key.get("value"))
                        : StringAttr();
        if (!name || name.getValue() != output.name)
          return error() << "return output key/order mismatch";
        elements.push_back(node.item("values", index));
      }
    }
    for (auto [element, output] : llvm::zip(elements, decl.outputs)) {
      FailureOr<Value> value = failure();
      if (ruleResults(element)) {
        auto results = lowerRuleResults(element);
        if (failed(results))
          return failure();
        if (results->size() != 1)
          return error() << "a Rule with several results cannot supply one "
                            "Module output";
        value = results->front();
      } else if (moduleCall(element)) {
        // A child evaluation whose single output is this Module's output.
        auto call = structuredModuleCall(element, values, instances);
        if (failed(call))
          return failure();
        if (call->size() != 2)
          return error() << "a returned module call requires exactly one "
                            "output";
        value = (*call)[1];
      } else {
        value = expression(element, at, decl.symbol, values, instances,
                           output.type);
      }
      if (failed(value))
        return failure();
      if (namedMapping) {
        value = boundary(*value, output, element, at, decl.symbol);
        if (failed(value))
          return failure();
      }
      auto converted = bindOutput(*value, output, element);
      if (failed(converted))
        return failure();
      outputs.push_back(*converted);
    }
    return outputs;
  };

  auto &methods = sourceMethods[decl.node.string("name")];
  SmallVector<std::pair<StringRef, ValueHelperDecl *>> lexicalHelpers;
  // Aliases and pure computations retain their dependency on a local Rule.
  // A child Module or sampled resource provides a separate interface.
  auto verifyRuleInput = [&](Value value, const AstNode &site) -> LogicalResult {
    SmallVector<Value> pending{value};
    llvm::DenseSet<Value> seen;
    while (!pending.empty()) {
      Value current = pending.pop_back_val();
      if (!seen.insert(current).second)
        continue;
      Operation *producer = current.getDefiningOp();
      if (!producer ||
          isa<ac::SourceStateOp, ac::SourceRegisterOp, ac::SourceQueueOp, ac::SourceMemoryOp>(producer))
        continue;
      if (auto call = dyn_cast<ac::SourceCallOp>(producer);
          call && call.getReceiver() && !call.getInterfaceAttr())
        continue;
      if (isa<ac::SourceResultOp>(producer))
        return mlir::emitError(site.location(b.getContext(), source.path))
               << "local Rule result alias is not a Rule input; wire through a child Module interface";
      if (failed(chargeLoopDescriptorWork(site, "Rule input dependency",
                                         1 + producer->getNumOperands())))
        return failure();
      llvm::append_range(pending, producer->getOperands());
      unsigned ordinal = cast<OpResult>(current).getResultNumber();
      if (isa<ac::SourceIfOp, ac::SourceMatchOp>(producer)) {
        for (Region &arm : producer->getRegions())
          if (!arm.empty() &&
              ordinal < arm.front().getTerminator()->getNumOperands())
            pending.push_back(arm.front().getTerminator()->getOperand(ordinal));
      }
    }
    return success();
  };
  struct BoundRule {
    StringAttr interface;
    FunctionType signature;
    SmallVector<Port> results;
  };
  using RuleOwners = SmallVector<std::pair<unsigned, const StateOwner *>>;
  std::function<FailureOr<BoundRule>(const SourceCallableDecl &, const RuleOwners &)>
      bindInvokedRule;
  auto authoredLocation = [&](OpBuilder &at, const AstNode &site) {
    auto span = sourceSpan(at, source.path, site);
    auto coordinate = [&](StringRef key) {
      return span.getAs<IntegerAttr>(key).getValue().getZExtValue();
    };
    return FileLineColRange::get(
        at.getContext(), source.path, coordinate("line"), coordinate("column"),
        coordinate("end_line"), coordinate("end_column"));
  };
  DenseMap<std::pair<DictionaryAttr, StringAttr>, unsigned> recordedControls;
  auto recordControlSite = [&](Operation *control, const AstNode &site,
                               ac::SourceRuleOp rule) {
    auto occurrence = sourceOccurrence(at, decl.symbol, site);
    auto anchor = rule.getSymNameAttr();
    auto [entry, inserted] =
        recordedControls.try_emplace({occurrence, anchor}, recordedControls.size());
    if (inserted)
      authoredSites.push_back(
          {at.getStringAttr("ac.control"), occurrence, authoredLocation(at, site), anchor});
    control->setAttr("ac.authored_control", at.getArrayAttr({
        decl.symbol, at.getI32IntegerAttr(entry->second)}));
  };
  llvm::DenseSet<std::pair<StringAttr, Attribute>> recordedEffectSites;
  auto emitSourceEffect = [&](OpBuilder &at, const AstNode &statement,
                              StringRef kind, ValueRange values,
                              ArrayRef<NamedAttribute> payload) {
    auto occurrence = sourceOccurrence(at, decl.symbol, statement);
    auto location = statement.location(b.getContext(), source.path);
    SmallVector<NamedAttribute> attrs(payload);
    attrs.push_back(at.getNamedAttr("kind", at.getStringAttr(kind)));
    auto site = occurrence.get("site");
    attrs.push_back(at.getNamedAttr("site", site));
    createOp(at, location, "ac.source.effect", values, {}, attrs);
    auto operation = at.getStringAttr(kind == "assert" ? "ac.expect" : "ac.observe");
    // Multiple registrations of a template share its authored effect span.
    // The distinct Rule registrations still own their runtime observations.
    if (!recordedEffectSites.insert({operation, site}).second)
      return;
    authoredSites.push_back(
        {operation, occurrence, authoredLocation(at, statement), {}});
  };

  auto emitRuleRegion = [&](Region &region, SourceCallableDecl &callable,
                            const AstNode &declaration, bool guard,
                            bool isMethod,
                            ArrayRef<std::pair<std::string, Value>> captures,
                            llvm::StringMap<StateOwner> &ruleStates,
                            ArrayRef<Port> namedReturnContext = {})
      -> LogicalResult {
      auto verifyLocalName = [&](StringRef name, const AstNode &site) -> LogicalResult {
        auto binding = names.find(name);
        if (binding == names.end() || binding->second.category != BindingCategory::Constant)
          return success();
        return mlir::emitError(site.location(b.getContext(), source.path))
               << "Method/Rule binding shadows a protected constant '" << name
               << "'";
      };
      for (const Port &input : callable.inputs)
        if (failed(verifyLocalName(input.name, input.node)))
          return failure();
      ArrayRef<Port> explicitInputs = isMethod ? ArrayRef<Port>(callable.inputs)
                                                : ArrayRef<Port>();
      Block *block = new Block();
      region.push_back(block);
      struct RuleValues : llvm::StringMap<Value> {
        llvm::StringMap<BindingBoundary> declared;
      };
      RuleValues values;
      llvm::StringSet<> locals;
      // A Method's explicit arguments lead its body block arguments,
      // before the captures, mirroring the function_type mapping.
      for (const Port &input : explicitInputs) {
        Value argument = block->addArgument(
            input.type, declaration.location(b.getContext(), source.path));
        values[input.name] = argument;
        locals.insert(input.name);
        remember(argument, input.sourceKind);
        values.declared[input.name] = BindingBoundary{input, true};
        if (input.fixedBits)
          fixedValues.insert(argument);
      }
      // A captured instance handle sits apart from the Name, which may
      // bind that instance's outputs.
      llvm::StringMap<Value> ruleInstances;
      for (auto [index, capture] : llvm::enumerate(captures)) {
        Value argument = block->addArgument(
            capture.second.getType(), capture.second.getLoc());
        StringRef captureName = capture.first;
        if (!lexicalHelpers.empty() &&
            !isa<ac::StateType, ac::ModuleRefType, ac::QueueType,
                 ac::PrimitiveType>(argument.getType()))
          helperCaptureBindings[block].try_emplace(capture.second, argument);
        if (captureName.ends_with(kInstanceHandleSuffix)) {
          ruleInstances[captureName.drop_back(sizeof(kInstanceHandleSuffix) - 1)] =
              argument;
          continue;
        }
        if (!captureName.empty())
          values[captureName] = argument;
        if (!isMethod) {
          auto formal = llvm::find_if(callable.inputs, [&](const Port &input) {
            return input.name == capture.first;
          });
          if (formal != callable.inputs.end()) {
            locals.insert(captureName);
            if (!ruleStates.contains(captureName)) {
              if (formal->node.child("annotation"))
                values.declared[captureName] = BindingBoundary{*formal, true};
              else if (valueInfo(capture.second).sourceKind == ValueKind::Integer)
                values.declared[captureName] =
                    inferredBoundary(captureName, capture.second, formal->node,
                                     /*declared=*/true);
            }
          }
        }
        if (auto annotation = queuePayloadAnnotations.lookup(capture.second))
          queuePayloadAnnotations.try_emplace(argument, annotation);
        if (!ruleStates.contains(capture.first)) {
          auto facts = valueInfo(capture.second);
          facts.value = argument;
          recordValueInfo(std::move(facts));
          if (fixedValues.contains(capture.second))
            fixedValues.insert(argument);
        }
      }
      OpBuilder inside = OpBuilder::atBlockEnd(block);
      SourceEffectContext context{&decl, &callable, &ruleStates};
      auto *previousEffects = activeSourceEffects;
      activeSourceEffects = &context;
      auto restoreEffects = llvm::scope_exit(
          [&] { activeSourceEffects = previousEffects; });

      // A Method call on a captured module-reference handle evaluates to
      // its results; a void Method call is an effect statement with no
      // results. Returns std::nullopt when the call shape is not a method
      // call on such a handle.
      auto methodCall = [&](const AstNode &call, OpBuilder &callAt,
                            llvm::StringMap<Value> &callValues)
          -> FailureOr<std::optional<SmallVector<Value>>> {
        // Like the ordinary call path, a Method, queue or memory access is
        // an effect of the ordered body, never a pure expression: one that
        // is nested in a branch test or a conditional expression is refused
        // at the call, whichever entry resolved it.
        auto refusePure = [&](bool memory) -> LogicalResult {
          if (!guard && !context.pureExpression)
            return success();
          auto diagnostic =
              mlir::emitError(call.location(b.getContext(), source.path));
          if (memory)
            return diagnostic << "Memory operations require a Rule body, "
                                 "not a guard or selector";
          if (guard)
            return diagnostic << "guard cannot call a Method";
          return diagnostic << "Method calls are forbidden in branch tests "
                               "and conditional expressions";
        };
        // A bare call of one of this Module's own Methods is ac.source.call self.
        // A local of the same name shadows the Method.
        if (call.kind() == "Call" && call.child("func").kind() == "Name" &&
            !callValues.contains(call.child("func").string("id"))) {
          StringRef methodName = call.child("func").string("id");
          auto &own = sourceMethods[decl.node.string("name")];
          auto method = own.find(methodName);
          if (method != own.end()) {
            if (failed(refusePure(/*memory=*/false)))
              return failure();
            SourceCallableDecl &callee = method->second;
            StringAttr interface = callAt.getStringAttr(methodName);
            size_t argCount = call.array("args").size();
            if (argCount != callee.inputs.size() ||
                !call.array("keywords").empty())
              return error() << "Method '" << methodName
                             << "' takes its positional arguments only";
            SmallVector<Value> actuals;
            RuleOwners owners;
            llvm::SmallDenseSet<Operation *> distinctOwners;
            for (size_t index = 0; index < argCount; ++index) {
              AstNode actualNode = call.item("args", index);
              const Port &formal = callee.inputs[index];
              auto owner = actualNode.kind() == "Name"
                               ? ruleStates.find(actualNode.string("id"))
                               : ruleStates.end();
              if (callee.syntax.marker == MarkerKind::Rule &&
                  callee.assignedFormals.contains(formal.name) &&
                  owner != ruleStates.end()) {
                if (!distinctOwners.insert(owner->second.op).second)
                  return mlir::emitError(actualNode.location(b.getContext(), source.path))
                         << "overlapping writable owner aliases";
                if (formal.type &&
                    !sameBindingContract(ownerBoundary(owner->second),
                                         BindingBoundary{formal, true}))
                  return mlir::emitError(actualNode.location(b.getContext(), source.path))
                         << "Rule owner formal annotation must match its actual owner";
                owners.emplace_back(index, &owner->second);
                continue;
              }
              if (!formal.type)
                return error() << "an invoked Rule requires resolved input ports";
              auto value = lowerBoundExpression(
                  actualNode, BindingBoundary{formal, true}, callAt, decl.symbol,
                  callValues, instances);
              if (failed(value))
                return failure();
              auto converted = callee.syntax.marker == MarkerKind::Method
                                   ? bindMethodActual(*value, formal, actualNode, callAt)
                                   : exactType(*value, formal.type, actualNode, callAt);
              if (failed(converted))
                return failure();
              actuals.push_back(*converted);
            }
            FunctionType callType = callee.type;
            SmallVector<Port> resultContracts = callee.resultContracts;
            if (callee.syntax.marker == MarkerKind::Rule) {
              auto internal = bindInvokedRule(callee, owners);
              if (failed(internal))
                return failure();
              interface = internal->interface;
              callType = internal->signature;
              resultContracts = std::move(internal->results);
            }
            Operation *invocation = createOp(
                callAt, call.location(b.getContext(), source.path),
                "ac.source.call", actuals, callType.getResults(),
                {callAt.getNamedAttr("self", callAt.getUnitAttr()),
                 callAt.getNamedAttr("interface", interface),
                 callAt.getNamedAttr("function_type", TypeAttr::get(callType)),
                 callAt.getNamedAttr(
                     "operandSegmentSizes",
                     b.getDenseI32ArrayAttr(
                         {0, static_cast<int32_t>(actuals.size())}))},
                0);
            // Results keep their declared contracts so later boundaries
            // accept them, like a module's outputs.
            for (auto [result, contract] : llvm::zip(
                     invocation->getResults(), resultContracts)) {
              if (result.getType() != contract.type)
                continue;
              remember(result, contract.sourceKind);
              if (contract.fixedBits)
                fixedValues.insert(result);
            }
            return std::optional<SmallVector<Value>>(
                llvm::map_to_vector(invocation->getResults(),
                                    [](Value value) { return value; }));
          }
        }
        if (call.kind() != "Call" ||
            call.child("func").kind() != "Attribute" ||
            call.child("func").child("value").kind() != "Name")
          return std::optional<SmallVector<Value>>{};
        StringRef receiverName =
            call.child("func").child("value").string("id");
        StringRef methodName = call.child("func").string("attr");
        auto receiver = callValues.find(receiverName);
        // A Name bound to a child's outputs still names the child: its
        // handle is captured apart.
        auto instance = isa_and_nonnull<ac::ModuleRefType>(
                             receiver != callValues.end()
                                 ? receiver->second.getType()
                                 : Type())
                           ? ruleInstances.end()
                           : ruleInstances.find(receiverName);
        if (receiver == callValues.end() && instance == ruleInstances.end())
          return std::optional<SmallVector<Value>>{};
        Value receiverValue = instance != ruleInstances.end()
                                  ? instance->second
                                  : receiver->second;
        auto refType =
            dyn_cast<ac::ModuleRefType>(receiverValue.getType());
        if (!refType) {
          if (auto memoryType =
                  dyn_cast<ac::PrimitiveType>(receiverValue.getType())) {
            if (failed(refusePure(/*memory=*/true)))
              return failure();
            Value handle = receiverValue;
            if (auto argument = dyn_cast<BlockArgument>(receiverValue);
                argument && argument.getOwner() == block &&
                argument.getArgNumber() >= explicitInputs.size())
              handle = captures[argument.getArgNumber() - explicitInputs.size()].second;
            Operation *allocation = handle.getDefiningOp();
            if (!allocation || allocation->getName().getStringRef() != "ac.source.memory")
              return error() << "Memory receiver requires a statically bound allocation";
            StringRef kind = allocation->getAttrOfType<StringAttr>("kind").getValue();
            bool asynchronous = kind == "byte_mem";
            bool request = methodName == "request", result = methodName == "result";
            bool read = methodName == "read", write = methodName == "write";
            if ((!request && !result && !read && !write) ||
                ((request || result) && asynchronous) || (read && !asynchronous))
              return error() << "unknown Memory operation '" << methodName
                             << "' for " << kind;

            SmallVector<StringRef> formals;
            if (!result)
              formals.push_back("address");
            if (write)
              formals.append({"value", "mask"});
            else if (!asynchronous)
              formals.push_back("port");
            if (call.array("args").size() > (write ? 2u : result ? 0u : 1u))
              return error() << "Memory port and mask arguments are keyword-only";
            SmallVector<size_t> order;
            auto arguments = normalizeCallArguments(
                call, formals, error, "Memory operation argument arity mismatch",
                &order, write || !asynchronous ? 1 : 0);
            if (failed(arguments))
              return failure();

            unsigned port = 0;
            if ((request || result) && arguments->back()) {
              auto expression = staticExpr(arguments->back(), decl.symbol);
              if (failed(expression))
                return failure();
              auto value = ac::HardwareAnalysis(*body).evaluateStatic(
                  *expression, {}, body->getOperation());
              auto integer = succeeded(value) ? dyn_cast<ac::MathIntAttr>(*value)
                                              : ac::MathIntAttr();
              if (!integer)
                return error() << "Memory port requires a closed static Integer";
              llvm::APSInt index(integer.getCanonicalValue());
              unsigned count = kind == "sync_mem_dp" ? 2 : 1;
              if (index.isNegative() || index.getActiveBits() > 32 ||
                  index.getZExtValue() >= count)
                return error() << "Memory port is outside its physical read-port range";
              port = index.getZExtValue();
            }

            Type element = memoryType.getPayload();
            SmallVector<Type> expectedTypes;
            if (!result) {
              auto depth = allocation->getAttrOfType<IntegerAttr>("depth").getInt();
              unsigned addressWidth = std::max(1u, llvm::Log2_64_Ceil(depth));
              expectedTypes.push_back(bits(addressWidth, call, decl.symbol));
            }
            if (write) {
              expectedTypes.push_back(element);
              if (arguments->back()) {
                ac::HardwareAnalysis analysis(*body);
                auto payload = dyn_cast<ac::BitsType>(element);
                auto symbolic =
                    hasSymbolicBitsWidth(analysis, payload, allocation);
                if (failed(symbolic))
                  return failure();
                if (*symbolic) {
                  auto binary = [&](StringRef mode, ac::StaticExprAttr lhs,
                                    unsigned rhs) {
                    NamedAttrList expr(literal(0, call, decl.symbol).getTree());
                    expr.erase("value");
                    expr.set("kind", callAt.getStringAttr("binary"));
                    expr.set("operator", callAt.getStringAttr(mode));
                    expr.set("lhs", lhs);
                    expr.set("rhs", literal(rhs, call, decl.symbol));
                    return ac::StaticExprAttr::get(
                        b.getContext(), expr.getDictionary(b.getContext()));
                  };
                  auto lanes = binary("floordiv",
                                      binary("add", payload.getWidth(), 7), 8);
                  expectedTypes.push_back(ac::BitsType::get(b.getContext(), lanes));
                } else {
                  auto width = analysis.getPackedWidth(element, {}, allocation);
                  if (failed(width))
                    return failure();
                  expectedTypes.push_back(
                      bits(llvm::divideCeil(*width, 8), call, decl.symbol));
                }
              }
            }
            SmallVector<Value> actuals(expectedTypes.size());
            for (size_t index : order) {
              if (index >= expectedTypes.size())
                continue; // The port was already evaluated as a static Integer.
              const AstNode &actualNode = (*arguments)[index];
              Type expected = expectedTypes[index];
              auto value = expression(actualNode, callAt, decl.symbol,
                                      callValues, instances, expected);
              if (failed(value))
                return failure();
              if (index == 0 && fixedValues.contains(*value) &&
                  !ac::areEquivalentHardwareTypes(value->getType(), expected))
                return error() << "memory address width disagrees with depth-derived signature";
              auto converted = index == 1
                                   ? exactType(*value, expected, actualNode, callAt)
                                   : unsignedBoundary(*value, expected, actualNode,
                                                      callAt, decl.symbol, index != 0);
              if (failed(converted))
                return failure();
              actuals[index] = *converted;
            }
            SmallVector<Type> resultTypes;
            if (read || result)
              resultTypes.push_back(element);
            SmallVector<Type> callInputs{receiverValue.getType()};
            llvm::append_range(callInputs, ValueRange(actuals).getTypes());
            FunctionType callType = FunctionType::get(b.getContext(),
                                                      callInputs, resultTypes);
            SmallVector<Value> operands{receiverValue};
            llvm::append_range(operands, actuals);
            SmallVector<NamedAttribute> attributes{
                callAt.getNamedAttr("interface", callAt.getStringAttr(methodName)),
                callAt.getNamedAttr("function_type", TypeAttr::get(callType)),
                callAt.getNamedAttr("operandSegmentSizes", b.getDenseI32ArrayAttr(
                    {1, static_cast<int32_t>(actuals.size())}))};
            if (port)
              attributes.push_back(callAt.getNamedAttr("port", callAt.getI64IntegerAttr(port)));
            Operation *invocation = createOp(
                callAt, call.location(b.getContext(), source.path),
                "ac.source.call", operands, resultTypes, attributes, 0);
            // A response lane is authoritative, like a queue status lane.
            for (Value result : invocation->getResults())
              if (isa<ac::BitsType>(result.getType()))
                fixedValues.insert(result);
            return std::optional<SmallVector<Value>>(
                llvm::map_to_vector(invocation->getResults(),
                                    [](Value value) { return value; }));
          }
          // A queue handle's fixed interfaces: push stages the payload,
          // pop and peek yield it, status yields the three raw views.
          auto queueType =
              dyn_cast<ac::QueueType>(receiverValue.getType());
          if (!queueType)
            return std::optional<SmallVector<Value>>{};
          Type payload = queueType.getPayload();
          SmallVector<Type> argTypes, resultTypes;
          if (methodName == "push") {
            argTypes.push_back(payload);
          } else if (methodName == "pop" || methodName == "peek") {
            resultTypes.push_back(payload);
          } else if (methodName == "status") {
            Type ready = bits(1, call, decl.symbol);
            resultTypes = {ready, ready, payload};
          } else {
            return error() << "unknown queue interface '" << methodName
                           << "'";
          }
          if (failed(refusePure(/*memory=*/false)))
            return failure();
          size_t argCount = call.array("args").size();
          if (argCount != argTypes.size())
            return error() << "queue " << methodName
                          << " argument count differs";
          SmallVector<Value> actuals;
          for (size_t index = 0; index < argCount; ++index) {
            AstNode actualNode = call.item("args", index);
            auto value = expression(actualNode, callAt, decl.symbol,
                                    callValues, instances,
                                    argTypes[index]);
            if (failed(value))
              return failure();
            auto converted = exactType(*value, argTypes[index], actualNode,
                                       callAt);
            if (failed(converted))
              return failure();
            actuals.push_back(*converted);
          }
          SmallVector<Type> callInputs{receiverValue.getType()};
          llvm::append_range(callInputs, argTypes);
          FunctionType callType = FunctionType::get(b.getContext(),
                                                    callInputs, resultTypes);
          SmallVector<Value> operands{receiverValue};
          llvm::append_range(operands, actuals);
          Operation *invocation = createOp(
              callAt, call.location(b.getContext(), source.path),
              "ac.source.call", operands, resultTypes,
              {callAt.getNamedAttr("interface",
                                   callAt.getStringAttr(methodName)),
               callAt.getNamedAttr("function_type",
                                   TypeAttr::get(callType)),
               callAt.getNamedAttr(
                   "operandSegmentSizes",
                   b.getDenseI32ArrayAttr(
                       {1, static_cast<int32_t>(argCount)}))},
              0);
          if (methodName == "status")
            for (Value control : invocation->getResults().take_front(2))
              fixedValues.insert(control);
          if (invocation->getNumResults()) {
            if (auto annotation = queuePayloadAnnotations.lookup(receiverValue)) {
              Value result = invocation->getResults().back();
              remember(result, annotationKind(annotation));
              if (fixedAnnotation(annotation))
                fixedValues.insert(result);
            }
          }
          return std::optional<SmallVector<Value>>(
              llvm::map_to_vector(invocation->getResults(),
                                  [](Value value) { return value; }));
        }
        // Local Method signatures are prepared before any body is emitted.
        // Imported signatures come from the provider's published interface.
        StringRef receiverSymbol = refType.getModule().getValue();
        StringRef receiverLeaf = receiverSymbol;
        if (receiverSymbol.contains('.'))
          receiverLeaf = receiverSymbol.rsplit('.').second;
        const ModuleDecl *localProvider = nullptr;
        if (auto found = local.find(receiverLeaf);
            found != local.end() &&
            modules[found->second].symbol == refType.getModule())
          localProvider = &modules[found->second];
        Operation *imported =
            localProvider ? nullptr : headers.lookupDeclaration(refType.getModule());
        FunctionType methodType;
        const SourceCallableDecl *localMethod = nullptr;
        DictionaryAttr methodArgumentKinds, methodResultKinds;
        if (localProvider) {
          auto catalog = sourceMethods.find(receiverLeaf);
          if (catalog != sourceMethods.end()) {
            auto found = catalog->second.find(methodName);
            if (found != catalog->second.end() &&
                found->second.syntax.marker == MarkerKind::Method) {
              localMethod = &found->second;
              methodType = localMethod->type;
            }
          }
        } else if (imported && isa<ac::SourceModuleImportOp>(imported)) {
          if (auto table = imported->getAttrOfType<ArrayAttr>("methods"))
            for (Attribute raw : table) {
              auto entry = cast<DictionaryAttr>(raw);
              auto name = entry.getAs<StringAttr>("name");
              auto type = entry.getAs<TypeAttr>("type");
              if (name && type && name.getValue() == methodName) {
                methodType = cast<FunctionType>(type.getValue());
                methodArgumentKinds = entry.getAs<DictionaryAttr>("argument_kinds");
                methodResultKinds = entry.getAs<DictionaryAttr>("result_kinds");
                break;
              }
            }
        }
        if (!methodType)
          return error() << "Method '" << methodName
                         << "' is absent from the receiver interface";
        if (failed(refusePure(/*memory=*/false)))
          return failure();
        // A local instance binds parameters for both its graph results and
        // every Method reached through the captured handle.
        Value allocation = receiverValue;
        if (auto capture = dyn_cast<BlockArgument>(allocation);
            capture && capture.getOwner() == block &&
            capture.getArgNumber() >= explicitInputs.size())
          allocation = captures[capture.getArgNumber() - explicitInputs.size()].second;
        if (auto child = allocation.getDefiningOp<ac::SourceInstanceOp>()) {
          if (auto integers = child.getIntegerActualsAttr()) {
            DictionaryAttr parameters;
            if (localProvider) {
              auto signature = moduleSignatureAttrs(*localProvider);
              if (failed(signature))
                return failure();
              parameters = *signature;
            } else {
              parameters = imported->getAttrDictionary();
            }
            auto bindings = bindSourceArguments(
                parameters, analysis::ParameterList{integers, {}});
            if (failed(bindings))
              return failure();
            auto specialized = substitute(
                methodType, parameters.getAs<StringAttr>("sym_name"), *bindings);
            if (failed(specialized))
              return failure();
            methodType = cast<FunctionType>(*specialized);
          }
        }
        size_t argCount = call.array("args").size();
        if (argCount != methodType.getNumInputs() ||
            !call.array("keywords").empty())
          return error() << "Method '" << methodName
                         << "' takes its positional arguments only";
        auto sourceKindAt = [](DictionaryAttr kinds, size_t index)
            -> std::optional<ac::detail::ValueKind> {
          auto kind = kinds ? kinds.getAs<StringAttr>(std::to_string(index))
                            : StringAttr();
          if (kind && kind.getValue() == "boolean")
            return ac::detail::ValueKind::Boolean;
          if (kind && kind.getValue() == "integer")
            return ac::detail::ValueKind::Integer;
          return std::nullopt;
        };
        SmallVector<Value> actuals;
        for (size_t index = 0; index < argCount; ++index) {
          AstNode site = call.item("args", index);
          Type type = methodType.getInput(index);
          auto sourceKind = localMethod ? localMethod->inputs[index].sourceKind
                                        : sourceKindAt(methodArgumentKinds, index);
          Port formal{"", type, site, sourceKind,
                      isa<ac::BitsType>(type) && !sourceKind};
          auto actual = expression(site, callAt, decl.symbol, callValues,
                                   instances, type);
          if (failed(actual))
            return failure();
          auto converted = bindMethodActual(*actual, formal, site, callAt);
          if (failed(converted))
            return failure();
          actuals.push_back(*converted);
        }
        SmallVector<Type> callInputs{receiverValue.getType()};
        // The call signature follows the evaluated actuals: declared types
        // that differ only in provenance stay distinct MLIR types.
        for (Value actual : actuals)
          callInputs.push_back(actual.getType());
        FunctionType callType = FunctionType::get(b.getContext(), callInputs,
                                                  methodType.getResults());
        SmallVector<Value> operands{receiverValue};
        llvm::append_range(operands, actuals);
        Operation *invocation = createOp(
            callAt, call.location(b.getContext(), source.path), "ac.source.call",
            operands, methodType.getResults(),
            {callAt.getNamedAttr("interface", callAt.getStringAttr(methodName)),
             callAt.getNamedAttr("function_type", TypeAttr::get(callType)),
             callAt.getNamedAttr(
                 "operandSegmentSizes",
                 b.getDenseI32ArrayAttr(
                     {1, static_cast<int32_t>(argCount)}))},
            0);
        for (auto [ordinal, result] : llvm::enumerate(invocation->getResults())) {
          if (!isa<ac::BitsType>(result.getType()))
            continue;
          auto sourceKind =
              localMethod ? localMethod->resultContracts[ordinal].sourceKind
                          : sourceKindAt(methodResultKinds, ordinal);
          if (sourceKind)
            remember(result, sourceKind);
          else
            fixedValues.insert(result);
        }
        return std::optional<SmallVector<Value>>(
            llvm::map_to_vector(invocation->getResults(),
                                [](Value value) { return value; }));
      };
      // A Call nested in any expression of this body resolves through the
      // same resolver, for the body and for the nested bodies it lowers.
      auto previousResolver = std::move(structuredCallResolver);
      auto restoreResolver = llvm::scope_exit([&] {
        structuredCallResolver = std::move(previousResolver);
      });
      structuredCallResolver = methodCall;

      if (guard) {
        AstNode predicateNode = callable.syntax.guard.child("body");
        auto value = expression(predicateNode, inside, decl.symbol, values,
                                instances);
        if (failed(value))
          return failure();
        auto predicate = predicateView(*value, predicateNode, decl.symbol);
        if (failed(predicate))
          return failure();
        auto *yield = createOp(inside, predicateNode.location(b.getContext(), source.path),
                               "ac.source.yield", {predicate->value}, {}, {});
        if (auto rule = dyn_cast<ac::SourceRuleOp>(region.getParentOp()))
          recordControlSite(yield, callable.syntax.guard, rule);
        return success();
      }

      SmallVector<Value> yielded;
      bool returned = false;
      // A projected assignment of an ordered body: state.field = v,
      // state.rows[i] = v or local.field = v. Through a state it is one
      // ac.source.store carrying the field path and the indices; through a local
      // it is the functional update of that local, which rebinds it.
      auto lowerProjection =
          [&](const AstNode &target, const AstNode &rhs, OpBuilder &at,
              llvm::StringMap<Value> &values,
              const AstNode &statement) -> LogicalResult {
        StringRef name = assignmentRoot(target);
        if (!ruleStates.contains(name) && !values.contains(name))
          return error() << "a projected assignment requires a bound Name";
        Type rootType = ruleStates.contains(name) ? ruleStates.lookup(name).type
                                              : values.lookup(name).getType();
        auto access = resolveAccessPath(target, rootType, decl.symbol);
        if (failed(access))
          return failure();
        const auto &selected = access->steps.back();
        // A Method call on the right binds like a Name assignment's.
        auto replacement = [&]() -> FailureOr<Value> {
          if (rhs.kind() == "Call") {
            auto invocation = methodCall(rhs, at, values);
            if (failed(invocation))
              return failure();
            if (invocation->has_value()) {
              if (invocation->value().size() != 1)
                return error() << "a projected assignment requires one result";
              return invocation->value().front();
            }
          }
          return expression(rhs, at, decl.symbol, values, instances,
                            selected.type);
        }();
        if (failed(replacement))
          return failure();
        if (selected.field) {
          BindingBoundary field(structFieldPort(selected.field, target), true);
          replacement = applyBindingBoundary(*replacement, field, rhs, at,
                                             decl.symbol);
        } else if (isa<ac::BitsType>(selected.type) &&
                   !fixedValues.contains(*replacement) &&
                   valueInfo(*replacement).sourceKind == ValueKind::Integer) {
          // An inferred Integer's representation alone does not prove that
          // it fits the unsigned Table element.
          replacement = unsignedBoundary(*replacement, selected.type, rhs,
                                          at, decl.symbol);
        }
        if (failed(replacement))
          return failure();
        auto converted = exactType(*replacement, selected.type, rhs, at);
        if (failed(converted))
          return failure();
        if (!ruleStates.contains(name))
          return updateAssignment(*access, *converted, statement, at,
                                  decl.symbol, values);
        SmallVector<Attribute> fields, rowFields;
        SmallVector<Value> operands{values.lookup(name), *converted};
        for (auto &step : access->steps) {
          if (step.field) {
            auto &path = operands.size() == 2 ? fields : rowFields;
            path.push_back(step.field.getAs<StringAttr>("name"));
            continue;
          }
          if (!rowFields.empty())
            return error() << "an indexed state store supports one Table projection";
          if (failed(bindAccessIndex(*access, step, at, decl.symbol, values,
                                     instances)))
            return failure();
          if (!isUnsignedIndex(valueInfo(step.index))) {
            auto site = accessSite(*access, step.depth);
            if (failed(site))
              return failure();
            return mlir::emitError((*site)->child("slice").location(
                       b.getContext(), source.path))
                   << "table index requires proven nonnegative unsigned provenance";
          }
          operands.push_back(step.index);
        }
        SmallVector<NamedAttribute> attrs;
        if (!fields.empty())
          attrs.push_back(at.getNamedAttr("fields", at.getArrayAttr(fields)));
        if (!rowFields.empty())
          attrs.push_back(at.getNamedAttr("row_fields", at.getArrayAttr(rowFields)));
        createOp(at, statement.location(b.getContext(), source.path),
                 "ac.source.store", operands, {}, attrs);
        return success();
      };
      auto ruleLocalBoundary = [&](const AstNode &statement, StringRef name)
          -> FailureOr<BindingBoundary> {
        AstNode annotation = statement.child("annotation");
        auto type = portType(annotation, decl.symbol);
        if (failed(type))
          return failure();
        return BindingBoundary{
            Port{name.str(), *type, annotation, annotationKind(annotation),
                 fixedAnnotation(annotation)},
            true};
      };

      using RuleLocals = llvm::StringSet<>;
      using RuleArm = llvm::function_ref<LogicalResult(unsigned, OpBuilder &,
                                                      RuleValues &)>;
      auto bindOrderedFixedResults =
          [&](const AstNode &statement, OpBuilder &where,
              llvm::StringMap<Value> &values,
              llvm::StringSet<> &locals) -> LogicalResult {
            auto targets = fixedResultTargets(statement);
            if (failed(targets))
              return failure();
            if (!*targets)
              return error() << "fixed-result producer requires its Tuple of Names";
            for (StringRef name : **targets) {
              if (ruleStates.contains(name) && callable.assignedFormals.contains(name))
                return mlir::emitError(statement.location(b.getContext(), source.path))
                       << fixedResultCall(statement.child("value"))
                       << " target cannot write persistent owner formal '" << name << "'";
              if (failed(verifyLocalName(name, statement)))
                return failure();
              if (values.contains(name) && !locals.contains(name))
                return error() << "fixed-result producer cannot rebind a captured input";
            }
            auto bound = bindFixedResults(statement, where, decl.symbol, values,
                                          instances, nullptr, {}, false);
            if (failed(bound))
              return failure();
            for (StringRef name : **targets)
              locals.insert(name);
            return success();
          };
      auto lowerOrderedLocal = [&](const AstNode &statement, const AstNode &target,
                                   OpBuilder &where,
                                   RuleValues &values) -> FailureOr<Value> {
        StringRef name = target.string("id");
        if (failed(verifyLocalName(name, target)))
          return failure();
        AstNode rhs = statement.child("value");
        std::optional<BindingBoundary> boundary;
        bool annotated = statement.kind() == "AnnAssign";
        auto existing = values.declared.find(name);
        if (annotated) {
          if (existing != values.declared.end())
            return mlir::emitError(target.location(b.getContext(), source.path))
                   << "Method/Rule local annotation cannot redeclare a binding";
          auto declared = ruleLocalBoundary(statement, name);
          if (failed(declared))
            return failure();
          boundary = *declared;
        } else if (existing != values.declared.end()) {
          boundary = existing->second;
        } else if (Value previous = values.lookup(name)) {
          if (fixedValues.contains(previous) || valueInfo(previous).sourceKind)
            boundary = inferredBoundary(name, previous, statement);
        }
        auto finish = [&](Value value) -> FailureOr<Value> {
          if (!boundary)
            return value;
          auto converted = applyBindingBoundary(value, *boundary, rhs, where,
                                                decl.symbol);
          if (failed(converted))
            return failure();
          if (!boundary->contract().type)
            return *converted;
          auto exact = exactType(*converted, boundary->contract().type, rhs, where);
          if (succeeded(exact) && annotated)
            values.declared[name] = *boundary;
          return exact;
        };
        if (rhs.kind() == "Call" && !annotated) {
          auto invocation = methodCall(rhs, where, values);
          if (failed(invocation))
            return failure();
          if (invocation->has_value()) {
            if (invocation->value().size() != 1)
              return error() << "an assigned Method call requires one result";
            return finish(invocation->value().front());
          }
        }
        std::optional<Type> expected;
        if (boundary && boundary->contract().type)
          expected = boundary->contract().type;
        auto value = expression(rhs, where, decl.symbol, values, instances, expected);
        if (failed(value))
          return failure();
        return finish(*value);
      };

      auto bindOrderedTuple = [&](const AstNode &target, const AstNode &rhs,
                                  OpBuilder &where, RuleValues &values,
                                  RuleLocals &locals) -> LogicalResult {
        auto invocation = methodCall(rhs, where, values);
        if (failed(invocation))
          return failure();
        if (!invocation->has_value() ||
            invocation->value().size() != target.array("elts").size())
          return error() << "a tuple assignment requires a matching multi-result call";
        for (auto [index, result] : llvm::enumerate(**invocation)) {
          auto leaf = target.item("elts", index);
          auto name = leaf.string("id");
          if (failed(verifyLocalName(name, leaf)))
            return failure();
          if (leaf.kind() != "Name" || ruleStates.contains(name) ||
              (!locals.contains(name) && values.contains(name)))
            return mlir::emitError(leaf.location(b.getContext(), source.path))
                   << "tuple assignment requires ordinary local Name targets";
          if (Value existing = values.lookup(name)) {
            auto typed = exactType(result, existing.getType(), rhs, where);
            if (failed(typed))
              return failure();
            result = *typed;
          }
          values[name] = result;
          locals.insert(name);
        }
        return success();
      };

      auto emitRuleBranch = [&](Value predicate, const AstNode &site,
                                OpBuilder &ifAt, RuleValues &ifValues,
                                RuleLocals &ifLocals, RuleArm lowerArm,
                                AstNode authoredTest = {},
                                StringRef phase = "source branch")
          -> LogicalResult {
        Location ifLoc = site.location(b.getContext(), source.path);
        std::string reason;
        if (!queryBudget.enter(reason))
          return mlir::emitError(ifLoc) << phase << ": " << reason;
        auto leave = llvm::scope_exit([&] { queryBudget.leave(); });
        TableQueryCharge charge;
        bool fits = TableQueryBudget::add(charge, TableQueryResource::Occurrences, 1) &&
                    TableQueryBudget::add(charge, TableQueryResource::Operations, 4) &&
                    TableQueryBudget::add(charge, TableQueryResource::Slots, 12) &&
                    TableQueryBudget::addProduct(charge, TableQueryResource::Slots,
                                                 ifValues.size(), 4) &&
                    TableQueryBudget::addProduct(charge, TableQueryResource::Slots,
                                                 ifValues.declared.size(), 2) &&
                    TableQueryBudget::add(charge, TableQueryResource::Work, 4);
        if (!fits || !queryBudget.reserve(charge, reason))
          return mlir::emitError(ifLoc) << phase << " construction: "
               << (fits ? reason : "operation storage counter exhausted");
        Operation *branch = createOp(ifAt, ifLoc, "ac.source.if", {predicate},
                                     {}, {}, 2);
        branch->getRegion(0).push_back(new Block());
        branch->getRegion(1).push_back(new Block());
        for (auto &entry : ifValues.declared)
          entry.second.shareContract();
        RuleValues yesValues(ifValues);
        RuleValues noValues(ifValues);
        OpBuilder thenAt = OpBuilder::atBlockEnd(&branch->getRegion(0).front());
        OpBuilder elseAt = OpBuilder::atBlockEnd(&branch->getRegion(1).front());
        if (failed(lowerArm(0, thenAt, yesValues)) ||
            failed(lowerArm(1, elseAt, noValues)))
          return failure();
        // An annotation from either arm constrains both values, and it
        // survives even if a later assignment must supply a missing value.
        for (const auto *arm : {&yesValues, &noValues})
          for (const auto &entry : arm->declared) {
            auto [prior, inserted] =
                ifValues.declared.try_emplace(entry.first(), entry.second);
            if (!inserted && !sameBindingBoundary(prior->second, entry.second))
              return mlir::emitError(ifLoc)
                     << "branch declarations have incompatible binding boundaries";
          }
        SmallVector<StringRef> merged;
        for (const auto &entry : yesValues) {
          StringRef name = entry.first();
          Value incoming = ifValues.lookup(name);
          auto opposite = noValues.find(name);
          if (opposite == noValues.end())
            continue;
          if (entry.second == opposite->second) {
            if (entry.second != incoming) {
              // A shared dominating value needs no branch result, but still
              // establishes the lexical binding after both arms.
              ifValues[name] = entry.second;
              if (!name.starts_with("$"))
                ifLocals.insert(name);
            }
            continue;
          }
          merged.push_back(name);
        }
        llvm::sort(merged);
        SmallVector<Value> trueValues, falseValues;
        SmallVector<Type> resultTypes;
        SmallVector<std::optional<PreparedScalarJoin>, 0> scalarJoins;
        auto condition = valueInfo(predicate);
        // This use has already passed predicate admission or comes from an
        // internal one-bit loop marker.
        condition.sourceKind = ValueKind::Boolean;
        for (StringRef name : merged) {
          Value yes = yesValues.lookup(name), no = noValues.lookup(name);
          std::optional<PreparedScalarJoin> scalarJoin;
          auto declared = ifValues.declared.find(name);
          if (!name.starts_with("$") && !ruleStates.contains(name) &&
              isa<ac::BitsType>(yes.getType()) &&
              isa<ac::BitsType>(no.getType())) {
            auto trueChoice = sourceChoice(yes, site);
            auto falseChoice = sourceChoice(no, site);
            if (failed(trueChoice) || failed(falseChoice))
              return failure();
            auto boundary = declared == ifValues.declared.end()
                                ? std::nullopt
                                : std::optional(declared->second);
            auto prepared = prepareScalarJoin(
                condition, *trueChoice, *falseChoice, boundary, site, thenAt,
                elseAt, decl.symbol);
            if (failed(prepared))
              return failure();
            auto trueValue = exactType(prepared->whenTrue, prepared->resultType,
                                       site, thenAt);
            auto falseValue = exactType(prepared->whenFalse, prepared->resultType,
                                        site, elseAt);
            if (failed(trueValue) || failed(falseValue))
              return failure();
            yes = *trueValue;
            no = *falseValue;
            scalarJoin = std::move(*prepared);
          } else if (yes.getType() != no.getType()) {
            return error() << "structured Rule branch local '" << name
                           << "' changes its hardware type";
          }
          trueValues.push_back(yes);
          falseValues.push_back(no);
          resultTypes.push_back(yes.getType());
          scalarJoins.push_back(std::move(scalarJoin));
          if (!name.starts_with("$"))
            ifLocals.insert(name);
        }
        createOp(thenAt, ifLoc, "ac.source.yield", trueValues, {}, {});
        createOp(elseAt, ifLoc, "ac.source.yield", falseValues, {}, {});
        OperationState complete(ifLoc, "ac.source.if");
        complete.addOperands(predicate);
        complete.addTypes(resultTypes);
        complete.addRegion()->takeBody(branch->getRegion(0));
        complete.addRegion()->takeBody(branch->getRegion(1));
        Operation *done = ifAt.create(complete);
        if (auto rule = dyn_cast<ac::SourceRuleOp>(region.getParentOp());
            rule && authoredTest)
          recordControlSite(done, authoredTest, rule);
        branch->erase();
        for (auto [index, name] : llvm::enumerate(merged)) {
          Value joined = done->getResult(index);
          if (const auto &prepared = scalarJoins[index]) {
            auto result = finishScalarJoin(joined, *prepared, condition, site,
                                           ifAt, decl.symbol);
            if (failed(result))
              return failure();
            ifValues[name] = *result;
            continue;
          }
          Value yes = trueValues[index], no = falseValues[index];
          auto kind = valueInfo(yes).sourceKind;
          if (fixedValues.contains(yes) && fixedValues.contains(no))
            fixedValues.insert(joined);
          else if (kind && valueInfo(no).sourceKind == kind)
            remember(joined, kind);
          ifValues[name] = joined;
        }
        return success();
      };

      auto emitOrderedReturn = [&](const AstNode &statement, OpBuilder &inside,
                                   RuleValues &values) -> LogicalResult {
        returned = true;
        AstNode valueNode = statement.child("value");
        // A Module can forward a legacy named result from a directly returned
        // Rule call using its own declared output contract.
        if (callable.inferResults && valueNode.kind() == "Dict" &&
            !namedReturnContext.empty()) {
          callable.returnShape = ReturnShape::Mapping;
          callable.resultContracts.assign(namedReturnContext.begin(),
                                          namedReturnContext.end());
          for (const Port &output : namedReturnContext)
            callable.results.push_back(output.type);
          callable.inferResults = false;
        }
        if (callable.inferResults) {
          const bool tuple = valueNode.kind() == "Tuple";
          if (!valueNode || valueNode.kind() == "Dict")
            return error() << "inferred Rule results require a scalar, "
                              "nominal value or ordered Tuple";
          size_t count = tuple ? valueNode.array("elts").size() : 1;
          if (count == 0)
            return error() << "an inferred Tuple return must be nonempty";
          for (size_t index = 0; index < count; ++index) {
            AstNode element = tuple ? valueNode.item("elts", index) : valueNode;
            auto value = expression(element, inside, decl.symbol, values,
                                    instances);
            if (failed(value))
              return failure();
            auto binding = inferredBoundary("result", *value, element, true);
            if (failed(sourceConstraint(binding.contract())))
              return failure();
            callable.resultContracts.push_back(binding.contract());
            callable.results.push_back(value->getType());
            yielded.push_back(*value);
          }
          callable.returnShape = tuple ? ReturnShape::Tuple : ReturnShape::Struct;
          callable.inferResults = false;
          return success();
        }
        if (callable.results.empty()) {
          if (valueNode &&
              !(valueNode.kind() == "Constant" &&
                isa<UnitAttr>(valueNode.get("value"))))
            return error() << "None Rule cannot return a value";
          return success();
        }
        if (callable.results.size() != callable.resultContracts.size())
          return error() << "Rule result contracts differ in count";
        const bool mapping = callable.returnShape == ReturnShape::Mapping;
        if (!mapping && valueNode.kind() == "Dict")
          return error() << "named Rule return requires a named result mapping";
        if (mapping &&
            (valueNode.kind() != "Dict" ||
             valueNode.array("keys").size() != callable.results.size() ||
             valueNode.array("values").size() != callable.results.size()))
          return error() << "named Rule return requires a matching output mapping";
        // An explicitly Tuple-shaped return is unpacked even with a single
        // field (whose hardware type might itself be an aggregate).
        if (mapping || callable.returnShape == ReturnShape::Tuple) {
          if (!mapping && valueNode.kind() == "Call") {
            auto invocation = methodCall(valueNode, inside, values);
            if (failed(invocation))
              return failure();
            if (invocation->has_value()) {
              auto &results = **invocation;
              if (results.size() != callable.results.size())
                return error() << "returned call results differ from the "
                                  "declared Tuple";
              for (auto [result, type] : llvm::zip(results, callable.results)) {
                auto exact = exactType(result, type, valueNode, inside);
                if (failed(exact))
                  return failure();
                yielded.push_back(*exact);
              }
              return success();
            }
          }
          if (!mapping &&
              (valueNode.kind() != "Tuple" ||
               valueNode.array("elts").size() != callable.results.size()))
            return error() << "a multi-result Rule returns an ordered Tuple "
                              "matching its declared results";
          for (size_t index = 0; index < callable.results.size(); ++index) {
            const Port &contract = callable.resultContracts[index];
            if (mapping) {
              AstNode key = valueNode.item("keys", index);
              auto name = key.kind() == "Constant"
                              ? dyn_cast_or_null<StringAttr>(key.get("value"))
                              : StringAttr();
              if (!name || name.getValue() != contract.name)
                return error()
                       << "named Rule return key disagrees with its result contract";
            }
            AstNode elementNode =
                valueNode.item(mapping ? "values" : "elts", index);
            auto value = [&]() -> FailureOr<Value> {
              if (elementNode.kind() == "Call") {
                auto invocation = methodCall(elementNode, inside, values);
                if (failed(invocation))
                  return failure();
                if (invocation->has_value()) {
                  if (invocation->value().size() != 1)
                    return error() << "a tuple element requires one result";
                  return invocation->value().front();
                }
              }
              return lowerBoundExpression(elementNode,
                                          BindingBoundary{contract, true},
                                          inside, decl.symbol, values, instances);
            }();
            if (failed(value))
              return failure();
            auto exact = exactType(*value, callable.results[index],
                                   elementNode, inside);
            if (failed(exact))
              return failure();
            yielded.push_back(*exact);
          }
          return success();
        }
        auto value = [&]() -> FailureOr<Value> {
          if (valueNode.kind() == "Call") {
            auto invocation = methodCall(valueNode, inside, values);
            if (failed(invocation))
              return failure();
            if (invocation->has_value()) {
              if (invocation->value().size() != 1)
                return error()
                       << "a returned Method call requires one result";
              return invocation->value().front();
            }
          }
          return lowerBoundExpression(
              valueNode,
              BindingBoundary{callable.resultContracts.front(), true},
              inside, decl.symbol, values, instances);
        }();
        if (failed(value))
          return failure();
        auto exact = exactType(*value, callable.results.front(), valueNode,
                               inside);
        if (failed(exact))
          return failure();
        yielded.push_back(*exact);
        return success();
      };

      // These internal entries carry lexical control through the same
      // branch merge as ordinary locals. The keys are not Python Names.
      constexpr StringRef loopLive = "$loop.live";
      constexpr StringRef loopBreak = "$loop.break";
      constexpr StringRef whileBroken = "$while.broken";
      struct LoopMarkers {
        Value yes;
        Value no;
      };
      std::optional<LoopMarkers> loopMarkers;
      std::function<LogicalResult(const AstNode &, OpBuilder &, RuleValues &,
                                  RuleLocals &)> emitRuleIf;
      std::function<LogicalResult(const AstNode &, OpBuilder &, RuleValues &,
                                  RuleLocals &)> emitRuleMatch;
      std::function<LogicalResult(const AstNode &, OpBuilder &, RuleValues &,
                                  RuleLocals &, bool)> lowerLoop;
      std::function<LogicalResult(const AstNode &, StringRef, size_t, OpBuilder &,
                                  RuleValues &, RuleLocals &, bool)> emitRuleSuite;
      emitRuleSuite = [&](const AstNode &suite, StringRef field, size_t begin,
                          OpBuilder &armAt, RuleValues &armValues,
                          RuleLocals &ifLocals, bool naturalExit) -> LogicalResult {
        for (size_t j = begin; j < suite.array(field).size(); ++j) {
          AstNode armStatement = suite.item(field, j);
          if (armStatement.kind() == "Pass" || docstring(armStatement))
            continue;
          if (returned)
            return mlir::emitError(armStatement.location(b.getContext(), source.path))
                   << "statement after Method/Rule return";
          if (armStatement.kind() == "Return") {
            if (!naturalExit)
              return mlir::emitError(armStatement.location(b.getContext(), source.path))
                     << "return in a Method/Rule branch is unsupported";
            if (failed(emitOrderedReturn(armStatement, armAt, armValues)))
              return failure();
            continue;
          }
          if (loopMarkers) {
            Value live = armValues.lookup(loopLive);
            if (live != loopMarkers->yes) {
              if (live == loopMarkers->no)
                return success();
              return emitRuleBranch(live, armStatement, armAt, armValues,
                                    ifLocals,
                                    [&](unsigned arm, OpBuilder &at, RuleValues &scope) {
                if (arm)
                  return success();
                scope[loopLive] = loopMarkers->yes;
                return emitRuleSuite(suite, field, j, at, scope, ifLocals, false);
              });
            }
            if (armStatement.kind() == "Break" || armStatement.kind() == "Continue") {
              armValues[loopLive] = loopMarkers->no;
              if (armStatement.kind() == "Break")
                armValues[loopBreak] = loopMarkers->yes;
              return success();
            }
          }
          if (armStatement.kind() == "If") {
            if (failed(emitRuleIf(armStatement, armAt, armValues, ifLocals)))
              return failure();
            continue;
          }
          if (armStatement.kind() == "Match") {
            if (failed(emitRuleMatch(armStatement, armAt, armValues, ifLocals)))
              return failure();
            continue;
          }
          if (armStatement.kind() == "For" || armStatement.kind() == "While") {
            if (failed(lowerLoop(armStatement, armAt, armValues, ifLocals,
                                 naturalExit)))
              return failure();
            continue;
          }
          if (armStatement.kind() == "Assert") {
            auto condition = expression(armStatement.child("test"), armAt,
                                        decl.symbol, armValues, instances);
            if (failed(condition))
              return failure();
            auto predicate = predicateView(*condition,
                                           armStatement.child("test"),
                                           decl.symbol);
            if (failed(predicate))
              return failure();
            auto message = sourceAssertMessage(armStatement);
            if (failed(message))
              return failure();
            SmallVector<NamedAttribute> assertAttrs;
            if (*message)
              assertAttrs.push_back(armAt.getNamedAttr("message", *message));
            emitSourceEffect(armAt, armStatement, "assert", {predicate->value},
                             assertAttrs);
            continue;
          }
          if (armStatement.kind() == "Expr") {
            AstNode armCall = armStatement.child("value");
            if (armCall.kind() == "Call" &&
                (intrinsic(armCall.child("func"), "log") ||
                 intrinsic(armCall.child("func"), "report"))) {
              SmallVector<AstNode, 4> items;
              DictionaryAttr spec;
              StringRef kind;
              if (failed(buildObservation(armStatement, items, spec, kind)))
                return failure();
              SmallVector<Value> observed;
              for (AstNode item : items) {
                auto observedValue = [&]() -> FailureOr<Value> {
                  if (item.kind() == "Call") {
                    auto invocation = methodCall(item, armAt, armValues);
                    if (failed(invocation))
                      return failure();
                    if (invocation->has_value()) {
                      if (invocation->value().size() != 1)
                        return error()
                               << "an observed Method call requires one result";
                      return invocation->value().front();
                    }
                  }
                  return lowerObservationValue(item, armAt, decl.symbol,
                                               armValues, instances);
                }();
                if (failed(observedValue))
                  return failure();
                observed.push_back(*observedValue);
              }
              emitSourceEffect(armAt, armStatement, kind, observed,
                               {armAt.getNamedAttr("spec", spec)});
              continue;
            }
            if (armCall.kind() != "Call")
              return mlir::emitError(armStatement.location(b.getContext(), source.path))
                     << "structured Rule if arms support assignments, "
                        "asserts and call effects";
            auto invocation = methodCall(armCall, armAt, armValues);
            if (failed(invocation))
              return failure();
            if (invocation->has_value()) {
              // A call statement discards its results; its effects remain.
              continue;
            }
            return mlir::emitError(armStatement.location(b.getContext(), source.path))
                   << "structured Rule if arms support call effects only, got '"
                   << armCall.child("func").kind() << "' " << armStatement.kind()
                   << " receiver="
                   << (armCall.child("func").child("value").kind() == "Name"
                           ? armCall.child("func").child("value").string("id")
                           : StringRef("?"))
                   << " method=" << armCall.child("func").string("attr");
          }
          if (!fixedResultCall(armStatement.child("value")).empty()) {
            if (failed(bindOrderedFixedResults(armStatement, armAt, armValues,
                                              ifLocals)))
              return failure();
            continue;
          }
          bool annotated = armStatement.kind() == "AnnAssign";
          if ((!annotated && (armStatement.kind() != "Assign" ||
                             armStatement.array("targets").size() != 1)) ||
              !armStatement.child("value"))
            return mlir::emitError(armStatement.location(b.getContext(), source.path))
                   << "structured Rule if arms support assignments, "
                      "asserts and call effects";
          AstNode armTarget = annotated ? armStatement.child("target")
                                        : armStatement.item("targets", 0);
          if (annotated && armTarget.kind() != "Name")
            return error() << "a Rule annotation requires an ordinary Name";
          if (armTarget.kind() == "Tuple") {
            if (failed(bindOrderedTuple(armTarget, armStatement.child("value"),
                                        armAt, armValues, ifLocals)))
              return failure();
            continue;
          }
          if (armTarget.kind() != "Name") {
            if (failed(lowerProjection(armTarget, armStatement.child("value"),
                                       armAt, armValues, armStatement)))
              return failure();
            continue;
          }
          StringRef armName = armTarget.string("id");
          AstNode armRhs = armStatement.child("value");
          if (ruleStates.contains(armName)) {
            if (annotated)
              return error() << "persistent state cannot be redeclared in a Rule";
            auto converted = lowerBoundExpression(
                armRhs, ownerBoundary(ruleStates.lookup(armName)), armAt, decl.symbol,
                armValues, instances);
            if (failed(converted))
              return failure();
            auto exact = exactType(
                *converted,
                ownerBoundary(ruleStates.lookup(armName)).contract().type, armRhs,
                armAt);
            if (failed(exact))
              return failure();
            createOp(armAt, armStatement.location(b.getContext(), source.path),
                     "ac.source.store", {armValues.lookup(armName), *exact}, {}, {});
            continue;
          }
          if (!ifLocals.contains(armName) && armValues.contains(armName))
            return error() << "Rule local cannot rebind a captured input";
          auto armValue = lowerOrderedLocal(armStatement, armTarget, armAt, armValues);
          if (failed(armValue))
            return failure();
          armValues[armName] = *armValue;
          ifLocals.insert(armName);
        }
        return success();
      };
      emitRuleIf = [&](const AstNode &statement, OpBuilder &at,
                       RuleValues &scope, RuleLocals &locals) -> LogicalResult {
        AstNode test = statement.child("test");
        Block *block = at.getInsertionBlock();
        Operation *previous = block->empty() ? nullptr : &block->back();
        auto value = pureTest(test, at, decl.symbol, scope, instances);
        if (failed(value))
          return failure();
        auto guard = predicateView(*value, test, decl.symbol);
        if (failed(guard))
          return failure();
        auto *control = guard->value.getDefiningOp();
        auto rule = dyn_cast<ac::SourceRuleOp>(region.getParentOp());
        if (rule && isa_and_nonnull<ac::BitsCompareOp, ac::BitsUnaryOp,
                                  ac::BitsBinaryOp, ac::BitsSelectOp>(control) &&
            control->getBlock() == block &&
            (!previous || (previous != control && previous->isBeforeInBlock(control))))
          recordControlSite(control, test, rule);
        return emitRuleBranch(guard->value, statement, at, scope, locals,
                              [&](unsigned index, OpBuilder &arm, RuleValues &values) {
          return emitRuleSuite(statement, index ? "orelse" : "body", 0,
                               arm, values, locals, false);
        }, test);
      };
      emitRuleMatch = [&](const AstNode &statement, OpBuilder &at,
                          RuleValues &scope, RuleLocals &locals) -> LogicalResult {
        auto prepared = prepareMatch(statement, at, decl.symbol, scope, instances);
        if (failed(prepared))
          return failure();
        auto next = [&](auto &&self, size_t index, OpBuilder &at,
                        RuleValues &scope) -> LogicalResult {
          if (index == prepared->arms.size())
            return success();
          const auto &arm = prepared->arms[index];
          if (arm.catchAll)
            return emitRuleSuite(arm.originalSite, "body", 0, at, scope, locals, false);
          if (failed(chargeLoopDescriptorWork(arm.originalSite, "structured match arm")))
            return failure();
          auto predicate = predicateView(prepared->predicates[index],
                                         arm.originalSite, decl.symbol);
          if (failed(predicate))
            return failure();
          return emitRuleBranch(predicate->value, arm.originalSite, at, scope,
                                locals, [&](unsigned alternative, OpBuilder &armAt,
                                            RuleValues &armScope) {
            if (alternative)
              return self(self, index + 1, armAt, armScope);
            return emitRuleSuite(arm.originalSite, "body", 0, armAt, armScope, locals, false);
          }, arm.originalSite.child("pattern"));
        };
        return next(next, 0, at, scope);
      };
      // Keep one copy of the carried locals, guard and body. For a While,
      // the proof supplies a finite number of guard evaluations.
      lowerLoop = [&](const AstNode &loopStatement, OpBuilder &loopAt,
                          RuleValues &loopValues,
                          llvm::StringSet<> &loopLocals,
                          bool naturalExit) -> LogicalResult {
        const bool isWhile = loopStatement.kind() == "While";
        AstNode target;
        StringRef variable;
        int64_t trips = 1;
        if (!isWhile) {
          for (size_t k = 0; k < loopStatement.array("orelse").size(); ++k)
            if (containsSourceWhile(loopStatement.item("orelse", k)))
              return mlir::emitError(loopStatement.location(b.getContext(), source.path))
                     << "source while in for else is unsupported";
          AstNode iter = loopStatement.child("iter");
          // range is the builtin, not a pycircuit marker: match it by Name.
          if (iter.kind() != "Call" || iter.child("func").kind() != "Name" ||
              iter.child("func").string("id") != "range" ||
              lexicallyShadowed(iter.child("func"), "range") ||
              iter.array("args").size() != 1 || !iter.array("keywords").empty())
            return error() << "a structured loop requires range(N) with one "
                              "closed trip count";
          target = loopStatement.child("target");
          if (target.kind() != "Name")
            return error() << "a structured loop target must be a Name";
          variable = target.string("id");
          if (failed(verifyLocalName(variable, target)))
            return failure();
          if (ruleStates.contains(variable))
            return error() << "a structured loop cannot bind persistent state as its index";
          if (!loopLocals.contains(variable) && loopValues.contains(variable))
            return error() << "Rule loop index cannot rebind a captured input";
          auto tripExpr = staticExpr(iter.item("args", 0), decl.symbol, &loopValues);
          if (failed(tripExpr))
            return failure();
          ac::HardwareAnalysis analysis(*body);
          auto tripValue = analysis.evaluateStatic(
              *tripExpr, {}, loopAt.getBlock()->getParentOp());
          if (failed(tripValue) ||
              !dyn_cast<ac::MathIntAttr>(*tripValue) ||
              dyn_cast<ac::MathIntAttr>(*tripValue)
                      .getCanonicalValue()
                      .getAsInteger(10, trips) ||
              trips < 0)
            return error() << "a structured loop trip count must be a closed "
                              "nonnegative integer";
        }
        // The statements of the loop body hang off the For node itself.
        AstNode bodyNode = loopStatement;
        // Every Name the body rebinds, through its ifs.
        llvm::StringSet<> rebound;
        bool hasBreak = false, hasContinue = false;
        std::function<LogicalResult(const AstNode &, bool)> scan =
            [&](const AstNode &stmt, bool ownsControl) -> LogicalResult {
          StringRef kind = stmt.kind();
          if (docstring(stmt) || kind == "Pass" || kind == "Expr" ||
              kind == "Assert")
            return success();
          if (kind == "Assign" || kind == "AnnAssign") {
            size_t count = kind == "Assign" ? stmt.array("targets").size() : 1;
            for (size_t t = 0; t < count; ++t) {
              AstNode leaf = kind == "Assign" ? stmt.item("targets", t)
                                              : stmt.child("target");
              if (leaf.kind() == "Tuple") {
                for (size_t j = 0; j < leaf.array("elts").size(); ++j) {
                  auto element = leaf.item("elts", j);
                  if (element.kind() != "Name")
                    return error() << "a loop tuple rebind requires ordinary Names";
                  rebound.insert(element.string("id"));
                }
                continue;
              }
              StringRef root = assignmentRoot(leaf);
              if (root.empty())
                return error() << "a structured loop rebinds ordinary Names "
                                  "or their projections only";
              rebound.insert(root);
            }
            return success();
          }
          if (kind == "If") {
            for (size_t k = 0; k < stmt.array("body").size(); ++k)
              if (failed(scan(stmt.item("body", k), ownsControl)))
                return failure();
            for (size_t k = 0; k < stmt.array("orelse").size(); ++k)
              if (failed(scan(stmt.item("orelse", k), ownsControl)))
                return failure();
            return success();
          }
          if (kind == "Match") {
            for (size_t k = 0; k < stmt.array("cases").size(); ++k) {
              AstNode arm = stmt.item("cases", k);
              for (size_t j = 0; j < arm.array("body").size(); ++j)
                if (failed(scan(arm.item("body", j), ownsControl)))
                  return failure();
            }
            return success();
          }
          if (kind == "Break" || kind == "Continue") {
            hasBreak |= ownsControl && kind == "Break";
            hasContinue |= ownsControl && kind == "Continue";
            return success();
          }
          if (kind == "For" || kind == "While") {
            if (AstNode binder = stmt.child("target"); binder.kind() == "Name")
              rebound.insert(binder.string("id"));
            for (size_t k = 0; k < stmt.array("body").size(); ++k)
              if (failed(scan(stmt.item("body", k), false)))
                return failure();
            // The nested loop owns its body, but has finished by the time
            // its else suite runs.
            for (size_t k = 0; k < stmt.array("orelse").size(); ++k)
              if (failed(scan(stmt.item("orelse", k), ownsControl)))
                return failure();
            return success();
          }
          return error() << "unsupported statement inside a structured loop: '"
                         << kind << "'";
        };
        for (size_t k = 0; trips && k < bodyNode.array("body").size(); ++k)
          if (failed(scan(bodyNode.item("body", k), true)))
            return failure();
        // Each entry sets the index from the ordinal. Its last assigned value
        // remains visible after the loop, including assignments before a break.
        Type ordinalType;
        bool inferredBinder = false;
        Location loopLoc = loopStatement.location(b.getContext(), source.path);
        if (!isWhile && trips) {
          unsigned ordinalWidth = std::max(1u, llvm::Log2_64_Ceil(trips));
          ordinalType = bits(ordinalWidth, target, decl.symbol);
          rebound.insert(variable);
          Value previous = loopValues.lookup(variable);
          inferredBinder = !previous ||
                           (valueInfo(previous).sourceKind == ValueKind::Integer &&
                            !fixedValues.contains(previous) &&
                            !loopValues.declared.contains(variable));
          if (inferredBinder) {
            auto initial = constant(ordinalType, 0, target, loopAt, decl.symbol);
            if (failed(initial))
              return failure();
            // This seed carries the lexical binding out of the loop. The
            // ordinal overwrites it even when the loop immediately breaks.
            remember(*initial, ac::detail::ValueKind::Integer);
            fixedValues.erase(*initial);
            loopValues[variable] = *initial;
          }
          loopLocals.insert(variable);
        }
        // Persistent state uses the transaction candidate. A carried SSA
        // local needs an incoming binding for paths that skip its assignment.
        SmallVector<StringRef> carried;
        SmallVector<StringRef> reboundNames;
        for (const auto &entry : rebound)
          reboundNames.push_back(entry.first());
        llvm::sort(reboundNames);
        for (StringRef name : reboundNames) {
          if (ruleStates.contains(name) || !loopValues.contains(name))
            continue;
          carried.push_back(name);
        }
        llvm::sort(carried);
        SmallVector<Value> initial;
        SmallVector<Type> resultTypes;
        for (StringRef name : carried) {
          initial.push_back(loopValues.lookup(name));
          resultTypes.push_back(loopValues.lookup(name).getType());
        }
        Type bit = bits(1, loopStatement, decl.symbol);
        if (isWhile && hasBreak) {
          // Carry explicit break separately from the condition becoming false.
          // Both stop the loop, but only the former skips the source else.
          auto initialBreak = constant(bit, 0, loopStatement, loopAt, decl.symbol);
          if (failed(initialBreak))
            return failure();
          carried.push_back(whileBroken);
          initial.push_back(*initialBreak);
          resultTypes.push_back(bit);
        }
        resultTypes.push_back(bit);
        Operation *loop = createOp(
            loopAt, loopLoc, "ac.source.loop", initial, resultTypes,
            {loopAt.getNamedAttr("trip_count",
                                 loopAt.getI64IntegerAttr(trips))},
            1);
        Block *body = new Block();
        loop->getRegion(0).push_back(body);
        Value ordinal = body->addArgument(b.getI64Type(), loopLoc);
        RuleValues bodyValues(loopValues);
        for (auto [name, value] : llvm::zip(carried, initial)) {
          Value argument = body->addArgument(value.getType(), value.getLoc());
          bodyValues[name] = argument;
          auto facts = valueInfo(value);
          facts.value = argument;
          facts.closedSourceConstant = {};
          facts.interval.reset();
          recordValueInfo(std::move(facts));
          if (fixedValues.contains(value))
            fixedValues.insert(argument);
          if (auto declared = bodyValues.declared.find(name);
              declared != bodyValues.declared.end() &&
              declared->second.contract().sourceKind == ValueKind::Integer &&
              declared->second.integerMode == IntegerBoundaryMode::Range)
            remember(argument, ValueKind::Integer);
        }
        OpBuilder bodyAt = OpBuilder::atBlockEnd(body);
        llvm::StringSet<> bodyLocals(loopLocals);
        auto constantBit = [&](bool value) {
          return createOp(bodyAt, loopLoc, "ac.bits.constant", {},
                          {resultTypes.back()},
                          {bodyAt.getNamedAttr("value", ac::MathIntAttr::get(
                              b.getContext(), llvm::APSInt::getUnsigned(value)))})
              ->getResult(0);
        };
        if (trips && !isWhile) {
          Value index = createOp(bodyAt, loopLoc, "ac.source.ordinal", {ordinal},
                                 {ordinalType}, {})->getResult(0);
          const IntegerInterval indexRange{llvm::APSInt::getUnsigned(0),
                                           llvm::APSInt::getUnsigned(trips)};
          remember(index, ac::detail::ValueKind::Integer, indexRange);
          Value binding = loopValues.lookup(variable);
          bool fixed = fixedValues.contains(binding);
          if (auto declared = bodyValues.declared.find(variable);
              declared != bodyValues.declared.end()) {
            auto coerced = applyBindingBoundary(index, declared->second, target,
                                                bodyAt, decl.symbol);
            if (failed(coerced))
              return failure();
            index = *coerced;
          } else if (fixed || ordinalType != binding.getType()) {
            auto coerced = unsignedBoundary(index, binding.getType(), target,
                                            bodyAt, decl.symbol);
            if (failed(coerced))
              return failure();
            index = *coerced;
            if (!fixed) {
              fixedValues.erase(index);
              remember(index, ac::detail::ValueKind::Integer, indexRange);
            }
          }
          bodyValues[variable] = index;
        }
        Value stop;
        if (trips) {
          const auto inductionCount = structuredInductions.size();
          if (!isWhile)
            structuredInductions.emplace_back(variable, bodyValues.lookup(variable));
          auto restoreInductions = llvm::scope_exit(
              [&] { structuredInductions.resize(inductionCount); });
          auto outerMarkers = std::exchange(loopMarkers, std::nullopt);
          auto restoreLoop = llvm::scope_exit(
              [&] { loopMarkers = std::move(outerMarkers); });
          if (hasBreak || hasContinue) {
            loopMarkers = LoopMarkers{constantBit(true), constantBit(false)};
            bodyValues[loopLive] = loopMarkers->yes;
            bodyValues[loopBreak] = loopMarkers->no;
          }
          if (!isWhile) {
            if (failed(emitRuleSuite(loopStatement, "body", 0, bodyAt,
                                     bodyValues, bodyLocals, false)))
              return failure();
            if (hasBreak)
              stop = bodyValues.lookup(loopBreak);
          } else {
            auto test = loopStatement.child("test");
            auto condition = pureTest(test, bodyAt, decl.symbol, bodyValues, instances);
            if (failed(condition))
              return failure();
            auto predicate = predicateView(*condition, test, decl.symbol);
            if (failed(predicate))
              return failure();
            auto compare = condition->getDefiningOp<ac::BitsCompareOp>();
            auto unproved = [&]() {
              return mlir::emitError(test.location(b.getContext(), source.path))
                     << "structured while requires a strict unsigned counter "
                        "comparison and unconditional unit progress";
            };
            if (!compare || (compare.getPredicate() != "ult" &&
                             compare.getPredicate() != "ugt"))
              return unproved();
            auto isCarried = [&](Value value) {
              auto argument = dyn_cast<BlockArgument>(value);
              return argument && argument.getOwner() == body &&
                     argument.getArgNumber() > 0;
            };
            Value counter = compare.getLhs(), bound = compare.getRhs();
            bool ascending = compare.getPredicate() == "ult";
            if (!isCarried(counter)) {
              std::swap(counter, bound);
              ascending = !ascending;
            }
            if (!isCarried(counter))
              return unproved();
            auto argument = cast<BlockArgument>(counter);
            unsigned slot = argument.getArgNumber() - 1;
            ac::HardwareAnalysis analysis(*this->body);
            auto width = analysis.getPackedWidth(counter.getType(), {}, loop);
            if (failed(width))
              return failure();
            if (*width == 0 || *width >= 63)
              return error() << "structured while expansion limit exceeded";
            auto literal = [&](Value value) -> std::optional<uint64_t> {
              auto op = value ? value.getDefiningOp<ac::BitsConstantOp>()
                              : ac::BitsConstantOp();
              auto attr = op ? ac::directBitsConstantInteger(op.getValue())
                             : ac::MathIntAttr();
              uint64_t number = 0;
              if (!attr || attr.getCanonicalValue().getAsInteger(10, number))
                return std::nullopt;
              return number;
            };
            uint64_t max = (uint64_t{1} << *width) - 1;
            uint64_t start = literal(initial[slot]).value_or(ascending ? 0 : max);
            uint64_t end = literal(bound).value_or(ascending ? max : 0);
            uint64_t distance = ascending ? (end > start ? end - start : 0)
                                          : (start > end ? start - end : 0);
            if (distance >= ac::HardwareSourceCheckLimits{}.maxWorkUnits)
              return error() << "structured while expansion limit exceeded";
            // One final guard evaluation distinguishes termination from a
            // reached unknown, including at the maximum counter distance.
            loop->setAttr("trip_count", loopAt.getI64IntegerAttr(distance + 1));
            constexpr StringRef whileStop = "$while.stop";
            Value running = constantBit(false);
            Value stopped = constantBit(true);
            bodyValues[whileStop] = running;
            auto unitUpdate = [&](Value updated) {
              auto step = updated.getDefiningOp<ac::BitsBinaryOp>();
              return step && step.getOpcode() == (ascending ? "add" : "sub") &&
                     ((step.getLhs() == counter && literal(step.getRhs()) == 1) ||
                      (ascending && step.getRhs() == counter &&
                       literal(step.getLhs()) == 1));
            };
            llvm::DenseMap<Value, bool> choices;
            auto selectedBy = [](Value value) -> Operation * {
              Operation *op = value ? value.getDefiningOp() : nullptr;
              return op && op->getName().getStringRef() == "ac.source.if" ? op : nullptr;
            };
            auto simplify = [&](auto &&self, Value value, unsigned depth) -> Value {
              while (Operation *select = selectedBy(value)) {
                if (depth++ >= 128)
                  return value;
                Value test = self(self, select->getOperand(0), depth);
                auto chosen = choices.find(test);
                auto known = literal(test);
                if (chosen == choices.end() && !known)
                  return value;
                bool taken = chosen != choices.end() ? chosen->second : *known != 0;
                unsigned index = cast<OpResult>(value).getResultNumber();
                value = select->getRegion(taken ? 0 : 1).front()
                            .getTerminator()->getOperand(index);
              }
              return value;
            };
            auto progresses = [&](auto &&self, Value updated, Value broken,
                                  unsigned depth) -> bool {
              if (depth >= 128 ||
                  failed(chargeLoopDescriptorWork(test, "structured while progress proof")))
                return false;
              updated = simplify(simplify, updated, 0);
              broken = simplify(simplify, broken, 0);
              if (unitUpdate(updated) || literal(broken) == 1)
                return true;
              Operation *selected = selectedBy(broken);
              if (!selected)
                selected = selectedBy(updated);
              if (!selected)
                return false;
              Value test = simplify(simplify, selected->getOperand(0), 0);
              if (!choices.try_emplace(test, true).second)
                return false;
              auto leave = llvm::scope_exit([&] { choices.erase(test); });
              if (!self(self, updated, broken, depth + 1))
                return false;
              choices[test] = false;
              return self(self, updated, broken, depth + 1);
            };
            if (failed(emitRuleBranch(predicate->value, test, bodyAt, bodyValues,
                                      bodyLocals, [&](unsigned arm, OpBuilder &at,
                                                      RuleValues &scope) -> LogicalResult {
                  if (arm) {
                    scope[whileStop] = stopped;
                    return success();
                  }
                  if (failed(emitRuleSuite(loopStatement, "body", 0, at, scope,
                                           bodyLocals, false)))
                    return failure();
                  Value updated = scope.lookup(carried[slot]);
                  Value broken = hasBreak ? scope.lookup(loopBreak) : running;
                  if (!progresses(progresses, updated, broken, 0))
                    return unproved();
                  if (hasBreak) {
                    scope[whileStop] = broken;
                    scope[whileBroken] = broken;
                  }
                  return success();
                }, test)))
              return failure();
            stop = bodyValues.lookup(whileStop);
          }
        }
        SmallVector<Value> next;
        for (auto [position, name] : llvm::enumerate(carried)) {
          Value value = bodyValues.lookup(name);
          if (value.getType() != initial[position].getType()) {
            BlockArgument carriedArgument = body->getArgument(position + 1);
            if (!inferredBinder || name != variable ||
                valueInfo(value).sourceKind != ValueKind::Integer ||
                !isa<ac::BitsType>(value.getType()) || !carriedArgument.use_empty())
              return error() << "a loop-carried local '" << name
                             << "' changes its hardware type";
            // Only the last assignment escapes. Each iteration overwrites the
            // binder before use, so the carry's seed and argument may take
            // the representation proved for that assignment.
            initial[position].setType(value.getType());
            carriedArgument.setType(value.getType());
            loop->getResult(position).setType(value.getType());
          }
          next.push_back(value);
        }
        const size_t incomingCount = carried.size();
        SmallVector<StringRef> fresh;
        if (trips && !isWhile && !hasBreak && !hasContinue)
          for (const auto &entry : bodyValues)
            if (!entry.first().starts_with("$") &&
                !loopValues.contains(entry.first()) &&
                isa<ac::BitsType>(entry.second.getType()))
              fresh.push_back(entry.first());
        if (!fresh.empty()) {
          llvm::sort(fresh);
          TableQueryCharge charge;
          std::string reason;
          if (!TableQueryBudget::add(charge, TableQueryResource::Operations,
                                     fresh.size()) ||
              !TableQueryBudget::addProduct(charge, TableQueryResource::Slots,
                                             fresh.size(), 3) ||
              !queryBudget.reserve(charge, reason))
            return mlir::emitError(loopLoc)
                   << "source loop local carries exceed the analysis budget"
                   << (reason.empty() ? "" : ": " + reason);
          OpBuilder beforeLoop(loop);
          auto types = llvm::to_vector(loop->getResultTypes());
          types.pop_back();
          for (StringRef name : fresh) {
            Value value = bodyValues.lookup(name);
            // Every iteration defines this binding before it is used. The
            // zero seed only gives the unused body argument a uniform type.
            auto seed = constant(value.getType(), 0, loopStatement, beforeLoop,
                                 decl.symbol);
            if (failed(seed))
              return failure();
            body->addArgument(value.getType(), value.getLoc());
            carried.push_back(name);
            initial.push_back(*seed);
            next.push_back(value);
            types.push_back(value.getType());
            loopLocals.insert(name);
          }
          types.push_back(bit);
          OperationState expanded(loopLoc, "ac.source.loop");
          expanded.addOperands(initial);
          expanded.addTypes(types);
          expanded.addAttributes(loop->getAttrs());
          expanded.addRegion()->takeBody(loop->getRegion(0));
          auto *replacement = beforeLoop.create(expanded);
          loop->erase();
          loop = replacement;
        }
        int32_t carriedCount = next.size();
        if (stop)
          next.push_back(stop);
        createOp(bodyAt, loopLoc, "ac.source.step", next, {},
                 {bodyAt.getNamedAttr(
                     "operandSegmentSizes",
                     b.getDenseI32ArrayAttr({carriedCount, stop ? 1 : 0}))});
        for (auto [position, name] : llvm::enumerate(carried)) {
          Value result = loop->getResult(position);
          const bool freshBinding = position >= incomingCount;
          Value factSource = freshBinding ? next[position] : initial[position];
          auto facts = valueInfo(factSource);
          facts.value = result;
          facts.closedSourceConstant = {};
          if (!freshBinding) {
            facts.interval.reset();
            if (name == variable)
              facts.interval = valueInfo(next[position]).interval;
          }
          recordValueInfo(std::move(facts));
          if (fixedValues.contains(factSource))
            fixedValues.insert(result);
          else if ((freshBinding || name == variable) &&
                   arithmeticValues.contains(next[position]))
            arithmeticValues.insert(result);
          if (auto declared = bodyValues.declared.find(name);
              declared != bodyValues.declared.end()) {
            if (name != variable &&
                declared->second.contract().sourceKind == ValueKind::Integer &&
                declared->second.integerMode == IntegerBoundaryMode::Range)
              remember(result, ValueKind::Integer);
            loopValues.declared[name] = declared->second;
          }
          if (name != whileBroken)
            loopValues[name] = result;
        }
        if (!loopStatement.array("orelse").empty()) {
          if (!hasBreak) {
            if (failed(emitRuleSuite(loopStatement, "orelse", 0, loopAt,
                                     loopValues, loopLocals, naturalExit)))
              return failure();
          } else {
            Value control = isWhile ? loop->getResult(carried.size() - 1)
                                    : loop->getResults().back();
            if (failed(emitRuleBranch(control, loopStatement, loopAt, loopValues,
                                      loopLocals, [&](unsigned arm, OpBuilder &at,
                                                      RuleValues &scope) {
                  if (arm == (isWhile ? 0 : 1))
                    return success();
                  return emitRuleSuite(loopStatement, "orelse", 0, at, scope, loopLocals,
                                       false);
                }, {}, "source loop-else branch")))
              return failure();
          }
        }
        return success();
      };
      for (size_t statementIndex = 0;
           statementIndex < declaration.array("body").size();
           ++statementIndex) {
        AstNode statement = declaration.item("body", statementIndex);
        if (docstring(statement) || statement.kind() == "Pass")
          continue;
        if (returned)
          return error() << "statement after Method/Rule return";
        if (statement.kind() == "Assert") {
          auto condition = expression(statement.child("test"), inside,
                                      decl.symbol, values, instances);
          if (failed(condition))
            return failure();
          auto predicate = predicateView(*condition, statement.child("test"),
                                         decl.symbol);
          auto message = sourceAssertMessage(statement);
          if (failed(predicate) || failed(message))
            return failure();
          SmallVector<NamedAttribute> attrs;
          if (*message)
            attrs.push_back(inside.getNamedAttr("message", *message));
          emitSourceEffect(inside, statement, "assert", {predicate->value},
                           attrs);
          continue;
        }
        if (statement.kind() == "Expr") {
          AstNode call = statement.child("value");
          if (call.kind() == "Call" &&
              (intrinsic(call.child("func"), "log") ||
               intrinsic(call.child("func"), "report"))) {
            SmallVector<AstNode, 4> items;
            DictionaryAttr spec;
            StringRef kind;
            if (failed(buildObservation(statement, items, spec, kind)))
              return failure();
            SmallVector<Value> observed;
            for (AstNode item : items) {
              auto observedValue = [&]() -> FailureOr<Value> {
                if (item.kind() == "Call") {
                  auto invocation = methodCall(item, inside, values);
                  if (failed(invocation))
                    return failure();
                  if (invocation->has_value()) {
                    if (invocation->value().size() != 1)
                      return error()
                             << "an observed Method call requires one result";
                    return invocation->value().front();
                  }
                }
                return lowerObservationValue(item, inside, decl.symbol,
                                             values, instances);
              }();
              if (failed(observedValue))
                return failure();
              observed.push_back(*observedValue);
            }
            emitSourceEffect(inside, statement, kind, observed,
                             {inside.getNamedAttr("spec", spec)});
            continue;
          }
          if (call.kind() == "Call") {
            auto invocation = methodCall(call, inside, values);
            if (failed(invocation))
              return failure();
            if (invocation->has_value()) {
              // A call statement discards its results; its effects remain.
              continue;
            }
          }
          return error() << "the initial Source ACIR Rule slice accepts expression "
                            "statements only for log/report";
        }
        if (statement.kind() == "If") {
          if (failed(emitRuleIf(statement, inside, values, locals)))
            return failure();
          continue;
        }
        if (statement.kind() == "Match") {
          if (failed(emitRuleMatch(statement, inside, values, locals)))
            return failure();
          continue;
        }
        if (statement.kind() == "Return") {
          if (failed(emitOrderedReturn(statement, inside, values)))
            return failure();
          continue;
        }

        if (statement.kind() == "For" || statement.kind() == "While") {
          if (failed(lowerLoop(statement, inside, values, locals, true)))
            return failure();
          continue;
        }
        AstNode target, rhs;
        if (statement.kind() == "Assign" &&
            statement.array("targets").size() == 1) {
          target = statement.item("targets", 0);
          rhs = statement.child("value");
        } else if (statement.kind() == "AnnAssign") {
          target = statement.child("target");
          rhs = statement.child("value");
        } else {
          return error() << "unsupported Source ACIR Rule statement '"
                         << statement.kind() << "'";
        }
        if (!fixedResultCall(rhs).empty()) {
          if (failed(bindOrderedFixedResults(statement, inside, values, locals)))
            return failure();
          continue;
        }
        // A Tuple target unpacks one multi-result call into ordinary locals.
        if (target.kind() == "Tuple" && rhs) {
          if (failed(bindOrderedTuple(target, rhs, inside, values, locals)))
            return failure();
          continue;
        }
        if ((target.kind() == "Attribute" || target.kind() == "Subscript") &&
            rhs) {
          if (failed(lowerProjection(target, rhs, inside, values, statement)))
            return failure();
          continue;
        }
        if (target.kind() != "Name" || !rhs)
          return error() << "the initial Source ACIR Rule slice assigns ordinary Names";
        StringRef name = target.string("id");
        if (ruleStates.contains(name)) {
          if (statement.kind() == "AnnAssign")
            return error() << "persistent state cannot be redeclared in a Rule";
          auto converted = lowerBoundExpression(
              rhs, ownerBoundary(ruleStates.lookup(name)), inside, decl.symbol,
              values, instances);
          if (failed(converted))
            return failure();
          auto exact = exactType(*converted,
                                 ownerBoundary(ruleStates.lookup(name)).contract().type,
                                 rhs, inside);
          if (failed(exact))
            return failure();
          createOp(inside, statement.location(b.getContext(), source.path),
                   "ac.source.store", {values.lookup(name), *exact}, {}, {});
          continue;
        }
        if (!locals.contains(name) && values.contains(name))
          return error() << "Rule local cannot rebind a captured input";
        auto value = lowerOrderedLocal(statement, target, inside, values);
        if (failed(value))
          return failure();
        Value previous = values.lookup(name);
        if (previous && locals.contains(name) &&
            previous.getType() != value->getType() &&
            statement.kind() != "AnnAssign" &&
            (valueInfo(previous).sourceKind != ValueKind::Integer ||
             fixedValues.contains(previous) ||
             values.declared.contains(name)))
          return error() << "sequential Rule local changed its hardware type";
        values[name] = *value;
        locals.insert(name);
      }
      if (yielded.size() != callable.results.size())
        return error() << "Source ACIR Rule requires one final return for its declared "
                          "result";
      createOp(inside, declaration.location(b.getContext(), source.path),
               "ac.source.yield", yielded, {}, {});
      return success();
  };

  // Share one invoked body between all call sites that bind the same
  // formal ordinals to the same statically declared state owners.
  llvm::StringMap<BoundRule> invokedRules;
  llvm::StringSet<> bindingInvokedRules;
  bindInvokedRule = [&](const SourceCallableDecl &callee,
                        const RuleOwners &owners) -> FailureOr<BoundRule> {
    StringRef name = callee.declaration.string("name");
    std::string key = name.str();
    for (auto [ordinal, owner] : owners)
      key += (Twine("|") + Twine(ordinal) + "@" +
              SymbolTable::getSymbolName(owner->op).getValue()).str();
    if (auto cached = invokedRules.find(key); cached != invokedRules.end())
      return cached->second;
    if (callee.lexical)
      return error() << "an invoked Rule requires resolved value-only ports";
    if (!bindingInvokedRules.insert(name).second)
      return error() << "recursive invoked Rule '" << name << "'";
    auto finish = llvm::scope_exit([&] { bindingInvokedRules.erase(name); });

    std::string stem = ("__pyc_rule_" + Twine(name)).str(), symbol = stem;
    for (unsigned suffix = 1; methods.contains(symbol) ||
         declaredNames.contains(symbol); ++suffix)
      symbol = (Twine(stem) + "__" + Twine(suffix)).str();
    declaredNames.insert(symbol);
    auto callableName = at.getStringAttr(symbol);
    SourceCallableDecl bound = callee;
    llvm::StringMap<StateOwner> boundStates;
    SmallVector<std::pair<std::string, Value>> captures;
    SmallVector<Value> handles;
    SmallVector<Type> inputs;
    bound.inputs.clear();
    for (auto [index, port] : llvm::enumerate(callee.inputs)) {
      auto match = llvm::find_if(owners, [&](const auto &entry) {
        return entry.first == index;
      });
      if (match == owners.end()) {
        bound.inputs.push_back(port);
        inputs.push_back(port.type);
        continue;
      }
      auto &owner = *match->second;
      boundStates[port.name] = owner;
      Value handle = owner.op->getResult(0);
      captures.emplace_back(port.name, handle);
      handles.push_back(handle);
    }
    bound.type = FunctionType::get(b.getContext(), inputs, bound.results);
    Operation *method = createOp(
        at, callee.declaration.location(b.getContext(), source.path),
        "ac.source.method", handles, {},
        {at.getNamedAttr("sym_name", callableName),
         at.getNamedAttr("sym_visibility", at.getStringAttr("private")),
         at.getNamedAttr("function_type", TypeAttr::get(bound.type)),
         at.getNamedAttr(
             "occurrence", sourceOccurrence(at, decl.symbol, callee.declaration))},
        callee.syntax.guard ? 2 : 1);
    if (failed(emitRuleRegion(method->getRegion(0), bound, callee.declaration,
                              false, true, captures, boundStates)) ||
        (callee.syntax.guard &&
         failed(emitRuleRegion(method->getRegion(1), bound, callee.declaration,
                               true, true, captures, boundStates))))
      return failure();
    auto signature = FunctionType::get(b.getContext(), inputs, bound.results);
    method->setAttr("function_type", TypeAttr::get(signature));
    return invokedRules.try_emplace(
        key, BoundRule{callableName, signature, std::move(bound.resultContracts)})
        .first->second;
  };

  auto templateRule = [&](AstNode call) -> SourceCallableDecl * {
    AstNode callee = call.child("func");
    if (call.kind() != "Call" || callee.kind() != "Name")
      return nullptr;
    auto found = rules.find(callee.string("id"));
    return found != rules.end() && !found->second.lexical ? &found->second
                                                          : nullptr;
  };
  using RuleCaptures = SmallVector<std::pair<std::string, Value>>;
  auto bindRuleActuals = [&](const SourceCallableDecl &callable,
                             ArrayRef<AstNode> actuals,
                             llvm::StringMap<StateOwner> &ruleStates)
      -> FailureOr<RuleCaptures> {
    auto callValues = expressionValues();
    SmallVector<std::pair<std::string, Value>> captures;
    llvm::StringSet<> writableOwners;
    for (size_t index = 0; index < actuals.size(); ++index) {
      AstNode actualNode = actuals[index];
      const Port &formal = callable.inputs[index];
      StringRef formalName = formal.name;
      Value capture = nullptr;
      if (actualNode.kind() == "Name" &&
          callable.assignedFormals.contains(formalName) &&
          states.contains(actualNode.string("id"))) {
        StringRef ownerName = actualNode.string("id");
        const StateOwner &owner = states.find(ownerName)->second;
        if (!writableOwners.insert(ownerName).second)
          return error() << "overlapping writable owner aliases";
        if (formal.type &&
            !sameBindingContract(ownerBoundary(owner),
                                 BindingBoundary{formal, true}))
          return error() << "Rule owner formal annotation must match its actual owner";
        capture = stateHandles.lookup(ownerName);
        ruleStates[formalName] = owner;
      } else {
        auto value = formal.type
                         ? lowerBoundExpression(actualNode,
                                                BindingBoundary{formal, true},
                                                at, decl.symbol, callValues,
                                                instances)
                         : expression(actualNode, at, decl.symbol, callValues,
                                      instances);
        if (failed(value))
          return failure();
        if (callable.lexical && failed(verifyRuleInput(*value, actualNode)))
          return failure();
        capture = *value;
      }
      captures.push_back({formalName.str(), capture});
    }
    return captures;
  };

  auto emitTemplateRule = [&](AstNode call, SourceCallableDecl callable,
                              bool useResults,
                              ArrayRef<Port> namedReturnContext = {})
      -> FailureOr<SmallVector<Value>> {
    StringRef calleeName = call.child("func").string("id");
    SmallVector<StringRef> formalNames;
    for (const Port &formal : callable.inputs)
      formalNames.push_back(formal.name);
    auto actuals = normalizeCallArguments(
        call, formalNames, error,
        "rule template call arguments differ from its declaration");
    if (failed(actuals))
      return failure();
    llvm::StringMap<StateOwner> templateStates;
    auto captured = bindRuleActuals(callable, *actuals, templateStates);
    if (failed(captured))
      return failure();
    auto &captures = *captured;
    std::string instanceName = calleeName.str();
    for (unsigned suffix = 1; declaredNames.contains(instanceName);
         ++suffix)
      instanceName = (Twine(calleeName) + "__" + Twine(suffix)).str();
    declaredNames.insert(instanceName);
    SmallVector<Type> captureTypes;
    for (const auto &capture : captures)
      captureTypes.push_back(capture.second.getType());
    FunctionType ruleType = FunctionType::get(b.getContext(),
                                              captureTypes,
                                              callable.results);
    Operation *rule = createOp(
        at, call.location(b.getContext(), source.path), "ac.source.rule",
        llvm::map_to_vector(
            captures, [](const auto &c) { return c.second; }),
        {},
        {at.getNamedAttr("sym_name", at.getStringAttr(instanceName)),
         at.getNamedAttr("function_type", TypeAttr::get(ruleType)),
         at.getNamedAttr(
             "template",
             at.getDictionaryAttr({
                 at.getNamedAttr(
                     "callee",
                     at.getStringAttr(calleeName)),
                 at.getNamedAttr(
                     "declaration_path",
                     sourceOccurrence(at, decl.symbol, callable.declaration)
                         .getAs<DictionaryAttr>("site").get("ast_path")),
                 at.getNamedAttr(
                     "site",
                     sourceOccurrence(at, decl.symbol, call))}))},
        callable.syntax.guard ? 2 : 1);
    recordSourceSite("ac.rule", decl.symbol, call, b.getStringAttr(instanceName));

    if (failed(emitRuleRegion(rule->getRegion(0), callable,
                              callable.declaration, false, false, captures,
                              templateStates, namedReturnContext)))
      return failure();
    if (callable.syntax.guard &&
        failed(emitRuleRegion(rule->getRegion(1), callable,
                              callable.declaration, true, false, captures,
                              templateStates)))
      return failure();
    rule->setAttr("function_type", TypeAttr::get(FunctionType::get(
                                       b.getContext(), captureTypes, callable.results)));
    SmallVector<Value> results;
    if (useResults) {
      for (auto [ordinal, type] : llvm::enumerate(callable.results)) {
        auto read = createOp(
            at, call.location(b.getContext(), source.path), "ac.source.result", {},
            TypeRange{type},
            {at.getNamedAttr("rule",
                             FlatSymbolRefAttr::get(b.getContext(), instanceName)),
             at.getNamedAttr("ordinal", b.getI64IntegerAttr(ordinal))});
        Value value = read->getResult(0);
        const Port &output = callable.resultContracts[ordinal];
        remember(value, output.sourceKind);
        if (output.fixedBits)
          fixedValues.insert(value);
        results.push_back(value);
      }
    }
    return results;
  };

  auto emitLexicalCallable = [&](const AstNode &declaration) -> LogicalResult {
    const bool isMethod = hasDecorator(declaration, "method");
    if (!isMethod && !hasDecorator(declaration, "rule"))
      return error() << "Source ACIR lexical helpers are outside the initial frontend "
                        "slice";
    auto found = isMethod ? methods.find(declaration.string("name"))
                          : rules.find(declaration.string("name"));
    if (found == (isMethod ? methods.end() : rules.end())) {
      if (isMethod)
        return error() << "Method is absent from its prepared source binding";
      return error() << "nested Rule is absent from its prepared source binding";
    }
    if (!isMethod && !found->second.lexical)
      return error()
             << "nested Rule is absent from its prepared source binding";
    SourceCallableDecl &callable = found->second;

    llvm::StringSet<> formalNames;
    for (const Port &input : callable.inputs)
      formalNames.insert(input.name);
    llvm::StringMap<StateOwner> stateAliases;
    auto *ruleStates = &states;
    if (!callable.inputs.empty()) {
      stateAliases = states;
      for (const Port &input : callable.inputs)
        stateAliases.erase(input.name);
      ruleStates = &stateAliases;
    }
    RuleCaptures captures;
    if (!isMethod && !callable.inputs.empty()) {
      AstNode arguments = declaration.child("args");
      if (arguments.array("defaults").size() != callable.inputs.size())
        return error() << "an autonomous Rule formal requires a default binding";
      SmallVector<AstNode> actuals;
      for (size_t index = 0; index < callable.inputs.size(); ++index)
        actuals.push_back(arguments.item("defaults", index));
      auto captured = bindRuleActuals(callable, actuals, *ruleStates);
      if (failed(captured))
        return failure();
      captures = std::move(*captured);
    }

    // A local assignment target does not read the module's value of that
    // name. State writes still require the owning state handle.
    llvm::StringSet<> used, reads;
    std::function<void(const AstNode &)> collectNames =
        [&](const AstNode &node) {
      if (!node)
        return;
      if (node.kind() == "Name") {
        StringRef name = node.string("id");
        used.insert(name);
        if (node.child("ctx").kind() != "Store")
          reads.insert(name);
      }
      for (NamedAttribute field : node.fields()) {
        if (auto child = dyn_cast<DictionaryAttr>(field.getValue())) {
          if (child.getAs<StringAttr>("kind"))
            collectNames(node.child(field.getName().getValue()));
        } else if (auto children = dyn_cast<ArrayAttr>(field.getValue())) {
          for (size_t k = 0; k < children.size(); ++k)
            if (auto child = dyn_cast<DictionaryAttr>(children[k]);
                child && child.getAs<StringAttr>("kind"))
              collectNames(node.item(field.getName().getValue(), k));
        }
      }
    };
    collectNames(declaration);
    collectNames(callable.syntax.guard);
    SmallVector<StringRef> valueNames;
    for (const auto &entry : moduleValues)
      if (reads.contains(entry.first()) && !formalNames.contains(entry.first()))
        valueNames.push_back(entry.first());
    llvm::sort(valueNames);
    for (StringRef name : valueNames) {
      Value capture = moduleValues.lookup(name);
      if (failed(verifyRuleInput(capture, declaration)))
        return failure();
      captures.push_back({name.str(), capture});
    }
    SmallVector<StringRef> stateNames;
    for (const auto &entry : stateHandles)
      if (used.contains(entry.first()) && !formalNames.contains(entry.first()))
        stateNames.push_back(entry.first());
    llvm::sort(stateNames);
    for (StringRef name : stateNames)
      captures.push_back({name.str(), stateHandles.lookup(name)});
    SmallVector<StringRef> instanceNames;
    for (const auto &entry : instanceHandles)
      instanceNames.push_back(entry.first());
    llvm::sort(instanceNames);
    // The handle travels under a key of its own: the Name itself may
    // bind the instance's outputs and is captured separately.
    for (StringRef name : instanceNames)
      if (used.contains(name) && !formalNames.contains(name))
        captures.push_back({name.str() + kInstanceHandleSuffix,
                           instanceHandles.lookup(name)});
    SmallVector<StringRef> selectedReferences;
    for (const auto &entry : relativeReferences)
      if (reads.contains(entry.first()))
        selectedReferences.push_back(entry.first());
    llvm::sort(selectedReferences);
    for (StringRef name : selectedReferences) {
      const auto &reference = relativeReferences.find(name)->second;
      auto diagnostic = [&] {
        return mlir::emitError(
            reference.declaration.location(b.getContext(), source.path));
      };
      if (reference.ancestorDepth || reference.childNames.size() != 1)
        return diagnostic()
               << "Rule receiver must be a direct child or declared Module-reference interface";
      StringRef child = reference.childNames.front().getValue();
      // A selector names an authored allocation, never a wire, a forwarded
      // reference formal, or a generated instance symbol of the same spelling.
      auto allocation = graphModuleResults.find(child);
      if (!namedAllocations.contains(child) &&
          allocation != graphModuleResults.end() &&
          decl.graphStatement(allocation->second).item("targets", 0).kind() == "Name") {
        llvm::StringMap<Value> forwardValues;
        if (failed(completeGraphNames({child}, reference.declaration,
                                      forwardValues)))
          return failure();
      }
      Value handle = namedAllocations.lookup(child);
      if (!handle)
        return diagnostic() << "instance_ref names no direct child '" << child
                            << "'";
      if (cast<ac::ModuleRefType>(handle.getType()).getModule() !=
          reference.expectedModule)
        return diagnostic() << "instance_ref provider does not match the "
                               "nominal Module of direct child '"
                            << child << "'";
      captures.push_back({name.str() + kInstanceHandleSuffix, handle});
    }
    // A helper closes over its declaration-time SSA values. A caller can
    // use the helper after a local Name has been rebound to a different SSA
    // value, so carry the original binding separately from authored Names.
    for (auto [name, helper] : lexicalHelpers) {
      if (!used.contains(name) || formalNames.contains(name) || moduleValues.contains(name))
        continue;
      if (failed(lowerValueHelper(*helper)))
        return failure();
      for (const auto &capture : helper->captures) {
        if (failed(verifyRuleInput(capture.second, declaration)))
          return failure();
        if (llvm::none_of(captures, [&](const auto &existing) {
              return existing.second == capture.second;
            }))
          captures.push_back({{}, capture.second});
      }
    }
    SmallVector<Type> captureTypes;
    for (const auto &capture : captures)
      captureTypes.push_back(capture.second.getType());
    // A Rule's function_type maps its captures to its results; a Method's
    // function_type maps only its explicit arguments to its results, with
    // the captures following them as body block arguments.
    SmallVector<Type> explicitTypes;
    if (isMethod)
      for (const Port &input : callable.inputs)
        explicitTypes.push_back(input.type);
    FunctionType callableType =
        isMethod ? FunctionType::get(b.getContext(), explicitTypes,
                                     callable.results)
                 : FunctionType::get(b.getContext(), captureTypes,
                                     callable.results);
    SmallVector<NamedAttribute> callableAttrs{
        at.getNamedAttr("sym_name",
                        at.getStringAttr(declaration.string("name"))),
        at.getNamedAttr("function_type", TypeAttr::get(callableType)),
        at.getNamedAttr(
            "occurrence", sourceOccurrence(at, decl.symbol, declaration))};
    if (isMethod && !callable.inputs.empty()) {
      SmallVector<Attribute> argumentNames;
      for (const Port &input : callable.inputs)
        argumentNames.push_back(at.getStringAttr(input.name));
      callableAttrs.push_back(
          at.getNamedAttr("argument_names", at.getArrayAttr(argumentNames)));
    }
    if (isMethod) {
      auto appendValueKinds = [&](StringRef name, ArrayRef<Port> ports) {
        SmallVector<NamedAttribute> kinds;
        for (auto [ordinal, port] : llvm::enumerate(ports)) {
          StringRef kind;
          if (port.sourceKind == ac::detail::ValueKind::Boolean)
            kind = "boolean";
          else if (port.sourceKind == ac::detail::ValueKind::Integer)
            kind = "integer";
          if (!kind.empty())
            kinds.push_back(at.getNamedAttr(std::to_string(ordinal),
                                            at.getStringAttr(kind)));
        }
        if (!kinds.empty())
          callableAttrs.push_back(at.getNamedAttr(name, at.getDictionaryAttr(kinds)));
      };
      appendValueKinds("argument_kinds", callable.inputs);
      appendValueKinds("result_kinds", callable.resultContracts);
    }
    Operation *rule = createOp(
        at, declaration.location(b.getContext(), source.path),
        isMethod ? "ac.source.method" : "ac.source.rule",
        llvm::map_to_vector(captures,
                            [](const auto &capture) { return capture.second; }),
        {},
        callableAttrs,
        callable.syntax.guard ? 2 : 1);
    if (!isMethod)
      authoredSites.push_back({b.getStringAttr("ac.rule"),
                               rule->getAttrOfType<DictionaryAttr>("occurrence"),
                               rule->getLoc(),
                               rule->getAttrOfType<StringAttr>("sym_name")});

    if (failed(emitRuleRegion(rule->getRegion(0), callable, declaration,
                              false, isMethod, captures, *ruleStates)))
      return failure();
    if (callable.syntax.guard &&
        failed(emitRuleRegion(rule->getRegion(1), callable, declaration,
                              true, isMethod, captures, *ruleStates)))
      return failure();
    if (!isMethod) {
      rule->setAttr("function_type", TypeAttr::get(FunctionType::get(
                                       b.getContext(), captureTypes, callable.results)));
      if (auto *binding = nestedRuleBinding(declaration.string("name"))) {
        binding->registered = true;
        // Module-level reads of this Rule are ac.source.result operations in the
        // graph; the legacy result wires stay unused here.
        binding->results.clear();
      }
    }
    return success();
  };

  llvm::StringMap<BindingBoundary> ordinaryBoundaries;
  auto emitOrdinaryModuleStatement = [&](size_t ordinal) -> LogicalResult {
    llvm::StringSet<> protectedNames(staticFormalNames);
    for (StringRef name : sourceGrammarBindings)
      protectedNames.insert(name);
    for (const Port &input : mergedInputs)
      protectedNames.insert(input.name);
    for (const auto &state : states)
      protectedNames.insert(state.first());
    for (const auto &output : queueOutputs)
      protectedNames.insert(output.first());
    // Only an unconditional whole-slot binding may drive a static wire.
    if (decl.graph)
      for (const auto &element : decl.graph->elementTypes)
        protectedNames.insert(element.first());
    for (const auto &instance : instanceHandles)
      protectedNames.insert(instance.first());
    for (const auto &binding : moduleValues)
      if (isa<ac::ModuleRefType, ac::QueueType, ac::PrimitiveType>(
              binding.second.getType()))
        protectedNames.insert(binding.first());
    auto values = expressionValues();
    if (failed(moduleStatement(decl, ordinal, at, values, ordinaryBoundaries,
                               instances, protectedNames)))
      return failure();
    for (const auto &entry : values) {
      if (protectedNames.contains(entry.first()))
        continue;
      moduleValues[entry.first()] = entry.second;
      moduleLocals.insert(entry.first());
    }
    return success();
  };

  SmallVector<Value> moduleOutputs;
  bool moduleReturned = false;
  // Elaborate static construction in source order.
  for (size_t i = 0; i < decl.graphSize(); ++i) {
    AstNode statement = decl.graphStatement(i);
    if (staticReferenceAssignments.contains(namespaceSite(statement)))
      continue;
    if (statement.kind() == "FunctionDef") {
      if (statement.array("decorator_list").empty()) {
        if (failed(declareValueHelper(statement, decl.symbol, moduleValues)))
          return failure();
        auto name = statement.string("name");
        auto key = (Twine(decl.symbol.getValue()) + "." + name).str();
        lexicalHelpers.emplace_back(name, valueHelpers.find(key)->second.get());
        continue;
      }
      // Rule captures belong to this declaration's lexical environment
      // even when its result type and empty signature are already known.
      if (hasDecorator(statement, "rule") && failed(emitLexicalCallable(statement)))
        return failure();
      continue;
    }
    if (docstring(statement) || statement.kind() == "Pass" ||
        statement.kind() == "AnnAssign" ||
        tableAllocation(statement))
      continue;
    if (moduleReturned)
      return error() << "Source ACIR module return must be the final statement";
    if (statement.kind() == "If" || statement.kind() == "Match" ||
        statement.kind() == "For") {
      if (failed(emitOrdinaryModuleStatement(i)))
        return failure();
      continue;
    }
    if (statement.kind() == "Return") {
      moduleReturned = true;
      AstNode result = statement.child("value");
      if (auto *callable = templateRule(result)) {
        auto namedOutputs = decl.returnShape == ReturnShape::Mapping
                                ? ArrayRef<Port>(decl.outputs)
                                : ArrayRef<Port>{};
        auto values = emitTemplateRule(result, *callable, /*useResults=*/true,
                                       namedOutputs);
        if (failed(values))
          return failure();
        if (values->size() != decl.outputs.size())
          return error() << "Rule registration return contract disagrees with Module outputs";
        for (auto [value, output] : llvm::zip(*values, decl.outputs)) {
          auto converted = exactType(value, output.type, result, at);
          if (failed(converted))
            return failure();
          moduleOutputs.push_back(*converted);
        }
        continue;
      }
      auto values = expressionValues();
      auto outputs = lowerStructuredReturn(result, values);
      if (failed(outputs))
        return failure();
      moduleOutputs.assign(outputs->begin(), outputs->end());
      continue;
    }
    if (statement.kind() == "Assign" &&
        statement.array("targets").size() == 1) {
      AstNode target = statement.item("targets", 0);
      if (target.kind() == "Attribute" || target.kind() == "Subscript") {
        if (failed(emitOrdinaryModuleStatement(i)))
          return failure();
        continue;
      }
      SmallVector<AstNode> targets;
      if (target.kind() == "Tuple")
        for (size_t index = 0; index < target.array("elts").size(); ++index)
          targets.push_back(target.item("elts", index));
      else
        targets.push_back(target);
      for (AstNode leaf : targets)
        if (leaf.kind() != "Name")
          return error() << "Source ACIR module locals require Name targets";
        else if (staticFormalNames.contains(leaf.string("id")))
          return mlir::emitError(leaf.location(b.getContext(), source.path))
                 << "a Module local cannot rebind a static parameter";
        else if (decl.returnShape == ReturnShape::Mapping &&
                 !decl.transactionEffects && moduleLocals.contains(leaf.string("id")))
          return mlir::emitError(leaf.location(b.getContext(), source.path))
                 << "a structural Module cannot rebind an ordinary local";
        else if (states.contains(leaf.string("id")) ||
                 instanceHandles.contains(leaf.string("id")) ||
                 instances.contains(leaf.string("id")) ||
                 boundHardwareIdentity(leaf.string("id")))
          return mlir::emitError(leaf.location(b.getContext(), source.path))
                 << "a Module local cannot rebind a declared owner, "
                    "instance or imported binding";
        else if (moduleValues.contains(leaf.string("id")) &&
                 !moduleLocals.contains(leaf.string("id")))
          return mlir::emitError(leaf.location(b.getContext(), source.path))
                 << "a Module local cannot rebind an input or allocation";
      AstNode rhs = statement.child("value");
      if (rhs.kind() == "Call" && intrinsic(rhs.child("func"), "domain")) {
        auto clock = rhs.item("keywords", 0).child("value");
        auto name = clock.kind() == "Constant" ? clock.string("value")
                                                : StringRef();
        if (!decl.clockRates || target.kind() != "Name" ||
            !rhs.array("args").empty() || rhs.array("keywords").size() != 1 ||
            rhs.item("keywords", 0).string("arg") != "clock" || name.empty() ||
            !decl.clockRates.get(name) || !declaredClocks.insert(name).second)
          return mlir::emitError(rhs.location(b.getContext(), source.path))
                 << "domain(clock=...) requires a unique configured System clock";
        clockDomains.try_emplace(target.string("id"), at.getStringAttr(name));
        staticFormalNames.insert(target.string("id"));
        continue;
      }
      if (auto *callable = templateRule(rhs)) {
        auto results = emitTemplateRule(rhs, *callable, /*useResults=*/true);
        if (failed(results))
          return failure();
        if (results->size() != targets.size())
          return error() << "template Rule results must match assignment targets";
        for (auto [leaf, value] : llvm::zip(targets, *results))
          if (failed(bindModuleValue(leaf, value)))
            return failure();
        continue;
      }
      if (auto callee = explicitStorageCallee(rhs)) {
        if (target.kind() != "Name" || elementType(target))
          return error() << "explicit storage allocation requires one Name";
        if (failed(declareExplicitStorage(statement, rhs, target.string("id"),
                                          callee)))
          return failure();
        continue;
      }
      auto values = expressionValues();
      // A module-reference Name aliases that reference directly: an
      // instance handle is not a hardware expression.
      if (rhs.kind() == "Name") {
        auto aliased = moduleValues.find(rhs.string("id"));
        if (aliased != moduleValues.end() &&
            isa<ac::ModuleRefType>(aliased->second.getType())) {
          Value handle = aliased->second;
          for (AstNode leaf : targets)
            if (failed(bindModuleValue(leaf, handle)))
              return failure();
          continue;
        }
      }
      // A queue allocation declares a module resource:
      // ac.queue[T](depth=, latency=, ready_policy=, in_valid=, in_data=,
      // out_ready=) binds its raw sides to module inputs.
      if (queueCall(rhs)) {
        if (rhs.child("func").kind() != "Subscript")
          return error() << "queue requires an explicit payload type";
        auto names = queueTargets(statement);
        if (failed(names))
          return failure();
        for (StringRef name : *names)
          if (moduleValues.contains(name) || enums.contains(name) ||
              sourceMethods[decl.node.string("name")].contains(name) ||
              rules.contains(name))
            return mlir::emitError(target.location(b.getContext(), source.path))
                   << "queue target cannot shadow an existing binding: '" << name << "'";
        bool named = names->size() == 1;
        StringRef stem = named ? names->front() : StringRef("queue");
        std::string name = stem.str();
        for (unsigned suffix = 1; declaredNames.contains(name); ++suffix)
          name = (Twine(stem) + "__" + Twine(suffix)).str();
        declaredNames.insert(name);
        auto queue = structuredQueue(rhs, name, named, values);
        if (failed(queue))
          return failure();
        if (named) {
          if (elementType(target))
            return error() << "ac.array holds values, not Queue handles";
          moduleValues[names->front()] = *queue;
          continue;
        }
        Type control = bits(1, rhs, decl.symbol);
        Type payload = cast<ac::QueueType>(queue->getType()).getPayload();
        SmallVector<Type> resultTypes{control, control, payload};
        auto signature =
            FunctionType::get(b.getContext(), {queue->getType()}, resultTypes);
        auto *status = createOp(
            at, rhs.location(b.getContext(), source.path), "ac.source.call", {*queue},
            resultTypes,
            {at.getNamedAttr("interface", at.getStringAttr("status")),
             at.getNamedAttr("function_type", TypeAttr::get(signature)),
             at.getNamedAttr("operandSegmentSizes",
                             at.getDenseI32ArrayAttr({1, 0}))});
        auto annotation = rhs.child("func").child("slice");
        for (auto [index, output] : llvm::enumerate(status->getResults())) {
          queueOutputs.insert((*names)[index]);
          if (elementType(targets[index])) {
            if (failed(bindModuleValue(targets[index], output)))
              return failure();
          } else {
            moduleValues[(*names)[index]] = output;
          }
          if (index < 2 || fixedAnnotation(annotation))
            fixedValues.insert(output);
          else
            remember(output, annotationKind(annotation));
        }
        continue;
      }
      if (!memoryKind(rhs).empty()) {
        const MemoryCallPlan *plan = memoryPlan(rhs, decl.symbol);
        if (!plan)
          return error() << "memory allocation has no validated binding plan";
        if (failed(structuredMemory(*plan, values)))
          return failure();
        continue;
      }
      // A fixed-result producer (table.first, argmin, the encoders) binds
      // its results to ordinary Names, as a pure helper body does.
      if (!fixedResultCall(rhs).empty()) {
        auto bound = bindFixedResults(statement, at, decl.symbol, values,
                                      instances, nullptr, {}, !decl.behavioral);
        if (failed(bound) || !*bound)
          return failed(bound) ? failure()
                               : (error() << "fixed-result producer requires "
                                            << "its Tuple of Names");
        for (AstNode leaf : targets)
          if (failed(bindModuleValue(leaf, values.lookup(leaf.string("id")))))
            return failure();
        continue;
      }
      SmallVector<Value> results;
      if (ruleResults(rhs)) {
        auto read = lowerRuleResults(rhs);
        if (failed(read))
          return failure();
        results.assign(read->begin(), read->end());
        if (results.size() == targets.size() + 1)
          results.erase(results.begin());
      } else if (moduleCall(rhs)) {
        llvm::StringSet<> outputs;
        for (AstNode target : targets)
          if (!outputs.insert(target.string("id")).second)
            return mlir::emitError(target.location(b.getContext(), source.path))
                   << "tuple Module result targets must be distinct Names";
        StringRef bindingName = target.kind() == "Name" ? target.string("id")
                                                      : StringRef();
        auto call = bindDeclaredModuleCall(i, rhs, values, bindingName);
        if (failed(call))
          return failure();
        if (target.kind() == "Name" &&
            (call->size() == 2 || explicitModuleInputs.contains(bindingName)))
          instanceHandles[targets.front().string("id")] = call->front();
        unsigned offset = resultBindingOffset(rhs, target, targets.size(), call->size());
        results.assign(call->begin() + offset, call->end());
      } else {
        if (failed(completeGraphExpressionValues(rhs, values)))
          return failure();
        std::optional<Type> expected;
        if (Type type = elementType(target))
          expected = type;
        auto value = expression(rhs, at, decl.symbol, values, instances, expected);
        if (failed(value))
          return failure();
        results.push_back(*value);
      }
      if (targets.size() != results.size())
        return error() << "Source ACIR module assignment targets differ in count "
                          "from the value results";
      for (auto [leaf, result] : llvm::zip(targets, results))
        if (failed(bindModuleValue(leaf, result)))
          return failure();
      continue;
    }
    if (statement.kind() == "Expr") {
      AstNode call = statement.child("value");
      auto receiver = call.child("func");
      if (call.kind() == "Call" && receiver.kind() == "Name") {
        auto found = explicitModuleInputs.find(receiver.string("id"));
        if (found != explicitModuleInputs.end()) {
          auto &binding = found->second;
          if (binding.ports->bound)
            return error() << "each structural instance requires one complete binding";
          auto actuals = normalizeCallArguments(
              call, binding.formals, error,
              "Module binding arguments differ from the callee declaration");
          if (failed(actuals))
            return failure();
          auto bindings = freezeGraphBindings(call, *actuals, expressionValues());
          if (failed(bindings))
            return failure();
          auto &pending = pendingModuleInputs[binding.pending];
          pending.actuals = std::move(*actuals);
          pending.bindings = std::move(*bindings);
          binding.ports->bound = true;
          continue;
        }
      }
      if (call.kind() == "Call" && call.child("func").kind() == "Name" &&
          instances.contains(call.child("func").string("id"))) {
        auto bound = moduleInstanceBinding(call, at, decl.symbol,
                                           expressionValues(), instances);
        if (failed(bound))
          return failure();
        if (*bound)
          continue;
      }
      if (call.kind() == "Call" && moduleCall(call)) {
        // A bare child Module call instantiates the callee and evaluates it;
        // its outputs, if any, stay unused here.
        auto callValues = expressionValues();
        auto evaluation = structuredModuleCall(call, callValues, instances);
        if (failed(evaluation))
          return failure();
        continue;
      }
      if (auto *callable = templateRule(call)) {
        if (failed(emitTemplateRule(call, *callable, /*useResults=*/false)))
          return failure();
        continue;
      }
      if (call.kind() == "Call") {
        auto helper = resolveValueHelper(call.child("func"), decl.symbol);
        if (failed(helper))
          return failure();
        if (*helper) {
          auto callValues = expressionValues();
          if (failed(valueHelperCall(call, at, decl.symbol, callValues, instances)))
            return failure();
          continue;
        }
      }
      return error() << "directly nested Source ACIR Rules register automatically; "
                        "other module expression statements are not in the "
                        "initial frontend slice";
    }
    return error() << "unsupported Source ACIR module statement '" << statement.kind()
                   << "'";
  }
  if (decl.clockRates && declaredClocks.size() != decl.clockRates.size())
    return error() << "each configured clock requires a domain declaration";
  if (!moduleReturned && !decl.outputs.empty())
    return error() << "Source ACIR module requires a final return for declared outputs";
  if (decl.system && moduleReturned)
    return error() << "@system cannot return a value";

  for (size_t i = 0; i < decl.node.array("body").size(); ++i) {
    AstNode declaration = decl.node.item("body", i);
    if (declaration.kind() != "FunctionDef" ||
        declaration.array("decorator_list").empty() ||
        hasDecorator(declaration, "rule"))
      continue;
    if (failed(emitLexicalCallable(declaration)))
      return failure();
  }
  for (const auto &storage : explicitStorage)
    if (!storage->bound)
      return storage->op->emitOpError("explicit storage requires one complete pin binding");
  for (const auto &entry : explicitModuleInputs)
    if (!entry.second.ports->bound)
      return entry.second.ports->op->emitOpError("structural Module requires one complete pin binding");
  for (PendingModuleInputs &pending : pendingModuleInputs) {
    if (failed(bindForwardResults(pending.evaluation, pending.bindings)))
      return failure();
    auto pins = lowerModuleCallInputs(pending.actuals, pending.signature,
                                      pending.logicalInputs, pending.bindings.values,
                                      pending.bindings.registers);
    if (failed(pins))
      return failure();
    pending.instance->setOperands(pins->references);
    SmallVector<Value> operands{pending.instance->getResult(0)};
    llvm::append_range(operands, pins->inputs);
    pending.evaluation->setOperands(operands);
    pending.evaluation->setAttr(
        "operandSegmentSizes",
        b.getDenseI32ArrayAttr({1, static_cast<int32_t>(pins->inputs.size())}));
  }
  for (PendingQueueSides &pending : pendingQueueSides) {
    if (failed(bindForwardResults(pending.queue, pending.bindings)))
      return failure();
    SmallVector<Value> operands;
    for (auto [index, side] : llvm::enumerate(pending.sides)) {
      if (!side)
        continue;
      // The verifier requires the exact element type on in_data; a Bits
      // value that differs only in provenance is retyped with an identity.
      std::optional<Type> expected;
      if (index == 1)
        expected = pending.payload;
      auto value = expression(*side, at, decl.symbol, pending.bindings.values,
                              pending.bindings.registers, expected);
      if (failed(value))
        return failure();
      if (!expected && failed(predicateView(*value, *side, decl.symbol)))
        return failure();
      if (expected && value->getType() != *expected) {
        auto converted = exactType(*value, *expected, *side, at);
        if (failed(converted))
          return failure();
        value = converted;
      }
      operands.push_back(*value);
    }
    pending.queue->setOperands(operands);
  }
  for (PendingMemoryInputs &pending : pendingMemoryInputs) {
    if (failed(bindForwardResults(pending.call, pending.bindings)))
      return failure();
    auto pins = lowerRawMemoryInputs(*pending.plan, at, decl.symbol,
                                     pending.bindings.values,
                                     pending.bindings.registers);
    if (failed(pins))
      return failure();
    SmallVector<Value> operands{pending.call->getOperand(0)};
    llvm::append_range(operands, *pins);
    pending.call->setOperands(operands);
    pending.call->setAttr(
        "operandSegmentSizes",
        b.getDenseI32ArrayAttr({1, static_cast<int32_t>(pins->size())}));
    pending.call->setAttr(
        "function_type",
        TypeAttr::get(FunctionType::get(b.getContext(), ValueRange(operands).getTypes(),
                                       pending.call->getResultTypes())));
  }
  // Execution roles are declared with source names, whereas Source ACIR instance
  // symbols are allocation identities and may be generated from the callee.
  // Preserve the root's binding while the source name environment is available.
  if (decl.executionModel) {
    if (auto worker = decl.executionModel.getAs<StringAttr>("worker")) {
      Value handle = moduleValues.lookup(worker.getValue());
      if (!handle || !isa<ac::ModuleRefType>(handle.getType()))
        handle = instanceHandles.lookup(worker.getValue());
      Operation *instance = handle ? handle.getDefiningOp() : nullptr;
      auto symbol = instance && instance->getName().getStringRef() == "ac.source.instance"
                        ? instance->getAttrOfType<StringAttr>("sym_name")
                        : StringAttr();
      if (!symbol)
        return module->emitOpError("execution worker must name a directly allocated Module instance");
      NamedAttrList model(decl.executionModel);
      model.set("worker", symbol);
      module->setAttr("execution_model", model.getDictionary(b.getContext()));
    }
  }
  if (decl.graph && !decl.graph->roots.empty()) {
#include "StructuredConstruction.inc"
  }
  createOp(at, decl.node.location(b.getContext(), source.path), "ac.source.yield",
           moduleOutputs, {}, {});
  return success();
}
