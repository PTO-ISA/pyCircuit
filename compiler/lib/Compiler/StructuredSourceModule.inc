namespace {
// Suffix of the capture key that carries a named instance's handle.
constexpr char kInstanceHandleSuffix[] = "#handle";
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
      b.getNamedAttr("output_names", portNames(b, decl.outputs)),
      b.getNamedAttr("domains",
                     b.getArrayAttr({b.getStringAttr("default")})),
      b.getNamedAttr("root_kind",
                     b.getStringAttr(decl.system ? "system" : "module"))};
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
  if (decl.systemSamples)
    moduleAttrs.push_back(
        b.getNamedAttr("system_samples", decl.systemSamples));
  Operation *module = createOp(
      b, decl.node.location(b.getContext(), source.path), "sac.module", {}, {},
      moduleAttrs, 1);
  recordSourceSite("ac.module", decl.symbol, decl.node);
  if (failed(validateExecutionModelDeclaration(module, decl.executionModel)))
    return failure();
  Block *graph = new Block();
  module->getRegion(0).push_back(graph);
  OpBuilder at = OpBuilder::atBlockEnd(graph);

  llvm::StringMap<Value> moduleValues;
  for (const Port &input : mergedInputs) {
    Value value = graph->addArgument(input.type, input.node.location(
                                                   b.getContext(), source.path));
    moduleValues[input.name] = value;
    if (!isa<ac::ModuleRefType>(input.type)) {
      remember(value, input.sourceKind);
      if (input.fixedBits)
        fixedValues.insert(value);
    }
  }
  llvm::StringMap<StateOwner> states;
  llvm::StringMap<Value> stateHandles;
  llvm::StringMap<Instance *> instances;
  auto *previousBehavioralDecl = activeBehavioralDecl;
  activeBehavioralDecl = &decl;
  auto restoreBehavioralDecl = llvm::scope_exit(
      [&] { activeBehavioralDecl = previousBehavioralDecl; });

  auto boundHardwareIdentity = [&](StringRef name) {
    return names.contains(name) || structs.contains(name) ||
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
    if (isa<ac::BitsType>(value.getType()) && isa<ac::BitsType>(type) &&
        ac::areEquivalentHardwareTypes(value.getType(), type))
      return boundaryBitsIdentity(value, type, node, builder, decl.symbol);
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
      return error() << "SAC persistent state requires an annotated Name and "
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
    // SAC can retain the literal itself as the state initializer.  Besides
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
            !isa_and_nonnull<ac::BitsConstantOp>(source.getDefiningOp()) ||
            !analysis.isStaticEvaluable(extract.getLow(), {}))
          return value;
        auto low = analysis.evaluateStatic(extract.getLow(), {}, extract);
        if (failed(low))
          return failure();
        auto integer = dyn_cast<ac::MathIntAttr>(*low);
        if (!integer ||
            !llvm::APSInt(integer.getCanonicalValue()).isZero())
          return value;
        fixedValues.insert(source);
        if (extract->use_empty())
          extract->erase();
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
        at, statement.location(b.getContext(), source.path), "sac.state",
        {*exactInitial}, {ac::StateType::get(b.getContext(), *type)},
        {at.getNamedAttr("sym_name", at.getStringAttr(name)),
         at.getNamedAttr("source_kind",
                         at.getStringAttr(table ? "table" : "nominal"))});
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
                        "sac.load", {stateHandles.lookup(name)},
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

  // A child Module call is one sac.instance per call, named after the callee,
  // and one sac.call that evaluates it where its results are used. The callee
  // is a local Module or an imported sac.module.import of the registry; the
  // link stage resolves the symbol against the supplied closure.
  llvm::StringSet<> declaredNames;
  for (const auto &entry : states)
    declaredNames.insert(entry.first());
  // Module-graph locals created by plain assignments. Unlike inputs and
  // states, a local may be rebound by a later module call result; the graph
  // keeps both SSA values.
  llvm::StringSet<> moduleLocals;
  // Every named child instance keeps its handle here, even when the Name
  // itself binds the child's outputs: the Name still names the child for
  // method calls.
  llvm::StringMap<Value> instanceHandles;
  SmallVector<std::unique_ptr<Instance>> registerStorage;
  auto registerCallee = [&](const AstNode &call) -> ac::ModuleImportOp {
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
    return ac::detail::isExplicitRegisterImport(imported) &&
                   headers.isTrustedBuiltin(imported)
               ? imported
               : ac::ModuleImportOp();
  };
  auto declareRegister = [&](const AstNode &statement, const AstNode &call,
                             StringRef name,
                             ac::ModuleImportOp callee) -> LogicalResult {
    if (declaredNames.contains(name) || moduleValues.contains(name))
      return error() << "explicit register requires a fresh instance name";
    DictionaryAttr attrs = callee->getAttrDictionary();
    auto parameters = bindParameters(attrs, call, decl.symbol);
    auto typeArguments = bindTypeArguments(attrs, call, decl.symbol);
    if (failed(parameters) || failed(typeArguments))
      return failure();
    if (!parameters->empty() || typeArguments->size() != 1)
      return error() << "explicit register requires one payload type argument";

    auto instance = std::make_unique<Instance>();
    instance->name = name.str();
    instance->node = statement;
    instance->callee = FlatSymbolRefAttr::get(callee.getSymNameAttr());
    instance->typeArguments = std::move(*typeArguments);
    auto annotatePort = [&](StringRef portName, Type formal) -> FailureOr<Port> {
      auto type = substitute(formal, attrs, {}, instance->typeArguments);
      if (failed(type))
        return failure();
      if (!isa<ac::TypeParamType>(formal))
        return Port{portName.str(), *type, statement,
                    ac::detail::ValueKind::Boolean, false};
      for (size_t i = 0; i < call.array("keywords").size(); ++i) {
        auto keyword = call.item("keywords", i);
        if (keyword.string("arg") == "T") {
          auto annotation = keyword.child("value");
          return Port{portName.str(), *type, statement,
                      annotationKind(annotation), fixedAnnotation(annotation)};
        }
      }
      return error() << "explicit register requires the T type argument";
    };
    for (auto [pin, formal] :
         llvm::zip_equal(callee.getInputNames(), callee.getFunctionType().getInputs())) {
      auto port = annotatePort(cast<StringAttr>(pin).getValue(), formal);
      if (failed(port))
        return failure();
      instance->inputs.push_back(std::move(*port));
    }
    auto output = annotatePort("q", callee.getFunctionType().getResult(0));
    if (failed(output))
      return failure();
    instance->outputs.push_back(*output);
    if (!SymbolTable::lookupSymbolIn(*body, instance->callee)) {
      Operation *snapshot = callee->clone();
      snapshot->setAttr("ac.declaration_role", b.getStringAttr("import_snapshot"));
      body->getBody()->push_back(snapshot);
    }
    instance->op = createOp(
        at, statement.location(b.getContext(), source.path), "sac.register",
        {}, {output->type},
        {at.getNamedAttr("instance_name", at.getStringAttr(name)),
         at.getNamedAttr("callee", instance->callee),
         at.getNamedAttr("type_arguments", at.getArrayAttr(instance->typeArguments)),
         at.getNamedAttr("occurrence", sourceOccurrence(at, decl.symbol, statement))});
    Value q = instance->op->getResult(0);
    remember(q, output->sourceKind);
    if (output->fixedBits)
      fixedValues.insert(q);
    declaredNames.insert(name);
    instances[name] = instance.get();
    registerStorage.push_back(std::move(instance));
    return success();
  };
  // A queue's raw sides bind once the whole graph exists: a binding may
  // read a child the source declares later, which the graph region admits.
  struct PendingQueueSides {
    Operation *queue;
    SmallVector<std::optional<AstNode>, 3> sides;
    Type payload;
  };
  SmallVector<PendingQueueSides, 0> pendingQueueSides;
  llvm::DenseMap<Value, AstNode> queuePayloadAnnotations;
  auto structuredModuleCall = [&](const AstNode &call,
                                  llvm::StringMap<Value> &values)
      -> FailureOr<SmallVector<Value>> {
    AstNode function = call.child("func");
    auto binding = lookupBinding(function);
    if (!binding || binding->category != BindingCategory::Module)
      return error() << "structured module call requires a Module";
    FunctionType signature;
    SmallVector<StringRef> formals;
    ArrayAttr parameterFormals;
    const ModuleDecl *provider = nullptr;
    if (auto found = local.find(function.string("id"));
        found != local.end()) {
      provider = &modules[found->second];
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
        formals.push_back(provider->inputs[providerIndex].name);
        providerInputTypes.push_back(provider->inputs[providerIndex].type);
        ++providerIndex;
      }
      signature = FunctionType::get(b.getContext(), providerInputTypes,
                                    provider->type.getResults());
    } else if (binding->declaration) {
      if (auto type = binding->declaration->getAttrOfType<TypeAttr>(
              "function_type"))
        signature = dyn_cast<FunctionType>(type.getValue());
      if (auto inputs =
              binding->declaration->getAttrOfType<ArrayAttr>("input_names"))
        for (Attribute raw : inputs)
          formals.push_back(cast<StringAttr>(raw).getValue());
      parameterFormals =
          binding->declaration->getAttrOfType<ArrayAttr>("parameters");
    }
    if (!signature || signature.getNumInputs() != formals.size())
      return error() << "structured module call requires the callee signature";
    SmallVector<Attribute> integerActuals;
    auto actuals = [&]() -> FailureOr<SmallVector<AstNode>> {
      if (!parameterFormals || parameterFormals.empty())
        return normalizeCallArguments(
            call, formals, error,
            "module call arguments differ from the callee declaration");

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
                                  /*directCall=*/true);
      if (failed(bound))
        return failure();
      integerActuals = std::move(*bound);

      SmallVector<Type> specialized(signature.getInputs());
      llvm::append_range(specialized, signature.getResults());
      for (Type &type : specialized) {
        auto resolved = substitute(type, callSignature, integerActuals, {});
        if (failed(resolved))
          return failure();
        type = *resolved;
      }
      ArrayRef<Type> types = specialized;
      unsigned inputCount = signature.getNumInputs();
      signature = FunctionType::get(b.getContext(), types.take_front(inputCount),
                                    types.drop_front(inputCount));
      return moduleActuals(callSignature, call);
    }();
    if (failed(actuals))
      return failure();
    // Module-reference actuals bind the instance itself; ordinary actuals
    // evaluate through the call with the instance as its receiver.
    SmallVector<Value> instanceParams, inputs;
    SmallVector<Type> inputTypes;
    for (auto [index, node] : llvm::enumerate(*actuals)) {
      Type target = signature.getInput(index);
      if (isa<ac::ModuleRefType>(target)) {
        auto value = expression(node, at, decl.symbol, values, instances);
        if (failed(value))
          return failure();
        if ((*value).getType() != target)
          return error() << "instance parameter type differs from its formal";
        instanceParams.push_back(*value);
        continue;
      }
      auto value = expression(node, at, decl.symbol, values, instances,
                              target);
      if (failed(value))
        return failure();
      auto converted = [&]() -> FailureOr<Value> {
        if (isa<ac::BitsType>((*value).getType()) && isa<ac::BitsType>(target) &&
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
      inputs.push_back(*converted);
      inputTypes.push_back(target);
    }
    StringRef calleeName =
        function.kind() == "Name" ? function.string("id") : binding->remote;
    std::string name = calleeName.str();
    for (unsigned suffix = 1; declaredNames.contains(name); ++suffix)
      name = (Twine(calleeName) + "__" + Twine(suffix)).str();
    declaredNames.insert(name);
    Location location = call.location(b.getContext(), source.path);
    Type handleType = ac::ModuleRefType::get(b.getContext(), binding->symbol);
    SmallVector<NamedAttribute> instanceAttrs{
        at.getNamedAttr("sym_name", at.getStringAttr(name)),
        at.getNamedAttr("callee", binding->symbol)};
    if (!integerActuals.empty())
      instanceAttrs.push_back(at.getNamedAttr("integer_actuals",
                                             at.getArrayAttr(integerActuals)));
    Operation *instance = createOp(
        at, location, "sac.instance", instanceParams, {handleType},
        instanceAttrs);
    recordSourceSite("ac.instance", decl.symbol, call, at.getStringAttr(name));
    SmallVector<Type> callInputs{handleType};
    llvm::append_range(callInputs, inputTypes);
    SmallVector<Value> operands{instance->getResult(0)};
    llvm::append_range(operands, inputs);
    Operation *evaluation = createOp(
        at, location, "sac.call", operands, signature.getResults(),
        {at.getNamedAttr(
             "function_type",
             TypeAttr::get(FunctionType::get(b.getContext(), callInputs,
                                             signature.getResults()))),
         at.getNamedAttr("operandSegmentSizes",
                         b.getDenseI32ArrayAttr(
                             {1, static_cast<int32_t>(inputs.size())}))});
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
    llvm::append_range(callResults, evaluation->getResults());
    return callResults;
  };

  // A queue allocation declares one sac.queue resource with its raw sides
  // bound to module inputs: ac.queue[T](depth=, latency=, ready_policy=,
  // in_valid=, in_data=, out_ready=).
  auto structuredQueue = [&](const AstNode &call, StringRef name,
                             llvm::StringMap<Value> &callValues)
      -> FailureOr<Value> {
    AstNode function = call.child("func");
    AstNode annotation = function.child("slice");
    auto payload = portType(annotation, decl.symbol);
    if (failed(payload))
      return failure();
    ac::StaticExprAttr depthExpr, latencyExpr;
    StringRef policy = "downstream_pop";
    std::optional<AstNode> inValidNode, inDataNode, outReadyNode;
    llvm::StringSet<> seen;
    if (!call.array("args").empty())
      return error()
             << "queue bindings and configuration are keyword-only";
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
      } else if (field == "in_valid") {
        inValidNode = keyword.child("value");
      } else if (field == "in_data") {
        inDataNode = keyword.child("value");
      } else if (field == "out_ready") {
        outReadyNode = keyword.child("value");
      } else {
        return error() << "unknown queue argument '" << field << "'";
      }
    }
    if (policy != "local_occupancy" && policy != "downstream_pop")
      return error() << "queue ready_policy requires 'local_occupancy' or "
                        "'downstream_pop'";
    ac::HardwareAnalysis analysis(*body);
    auto configuration = [&](ac::StaticExprAttr expr,
                             int64_t fallback) -> FailureOr<int64_t> {
      if (!expr)
        return fallback;
      auto value = analysis.evaluateStatic(
          expr, {}, at.getBlock()->getParentOp());
      if (failed(value))
        return failure();
      auto integer = dyn_cast<ac::MathIntAttr>(*value);
      if (!integer)
        return error() << "queue configuration requires a static integer";
      int64_t parsed = 0;
      if (integer.getCanonicalValue().getAsInteger(10, parsed))
        return error() << "queue configuration requires a static integer";
      return parsed;
    };
    auto depth = configuration(depthExpr, 2);
    auto latency = configuration(latencyExpr, 1);
    if (failed(depth) || failed(latency))
      return failure();
    SmallVector<int32_t> segments;
    SmallVector<std::optional<AstNode>, 3> sides{inValidNode, inDataNode,
                                                 outReadyNode};
    for (const auto &side : sides)
      segments.push_back(side ? 1 : 0);
    Operation *queue = createOp(
        at, call.location(b.getContext(), source.path), "sac.queue", {},
        {ac::QueueType::get(b.getContext(), *payload)},
        {at.getNamedAttr("sym_name", at.getStringAttr(name)),
         at.getNamedAttr("element", TypeAttr::get(*payload)),
         at.getNamedAttr("depth", at.getI64IntegerAttr(*depth)),
         at.getNamedAttr("latency", at.getI64IntegerAttr(*latency)),
         at.getNamedAttr("policy", at.getStringAttr(policy)),
         at.getNamedAttr("operandSegmentSizes",
                         b.getDenseI32ArrayAttr(segments))});
    pendingQueueSides.push_back({queue, sides, *payload});
    Value handle = queue->getResult(0);
    queuePayloadAnnotations.try_emplace(handle, annotation);
    return handle;
  };

  // A storage memory allocation declares one sac.memory resource:
  // ac.sync_mem[T](depth=), likewise sync_mem_dp and byte_mem. The binding
  // plan that the declaration pass validated carries the depth and payload.
  // The handle is immutable; Rules and methods access the memory through it.
  auto structuredMemory = [&](const AstNode &call, StringRef name)
      -> FailureOr<Value> {
    auto occurrence = sourceOccurrence(b, decl.symbol, call);
    auto plan = llvm::find_if(
        memoryPlans, [&](const MemoryCallPlan &candidate) {
          return candidate.occurrence == occurrence;
        });
    if (plan == memoryPlans.end())
      return error() << "memory allocation has no validated binding plan";
    Type payload = cast<TypeAttr>(plan->typeArguments.front()).getValue();
    return createOp(
               at, call.location(b.getContext(), source.path), "sac.memory", {},
               {ac::PrimitiveType::get(b.getContext(), payload)},
               {at.getNamedAttr("sym_name", at.getStringAttr(name)),
                at.getNamedAttr("element", TypeAttr::get(payload)),
                at.getNamedAttr("kind", at.getStringAttr(memoryKind(call))),
                at.getNamedAttr("depth",
                                at.getI64IntegerAttr(plan->depth))})
        ->getResult(0);
  };

  // The source reads a Rule name as that Rule's value for this cycle. Each
  // declared Rule result is one sac.result in the module graph.
  auto ruleResults = [&](const AstNode &element) -> bool {
    return element.kind() == "Name" && rules.contains(element.string("id"));
  };
  auto lowerRuleResults = [&](const AstNode &element)
      -> FailureOr<SmallVector<Value>> {
    auto found = rules.find(element.string("id"));
    SmallVector<Value> results;
    for (auto [ordinal, type] : llvm::enumerate(found->second.results)) {
      Operation *read = createOp(
          at, element.location(b.getContext(), source.path), "sac.result", {},
          {type},
          {at.getNamedAttr("rule", FlatSymbolRefAttr::get(
                                        b.getContext(), found->first())),
           at.getNamedAttr("ordinal", b.getI64IntegerAttr(ordinal))});
      results.push_back(read->getResult(0));
    }
    return results;
  };
  auto lowerStructuredReturn = [&](AstNode node, llvm::StringMap<Value> &values)
      -> FailureOr<SmallVector<Value>> {
    SmallVector<Value> outputs;
    const bool namedMapping = decl.returnShape == ReturnShape::Mapping;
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
        auto converted = exactType(result, output.type, node, at);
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
        auto call = structuredModuleCall(element, values);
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
      auto converted = exactType(*value, output.type, element, at);
      if (failed(converted))
        return failure();
      outputs.push_back(*converted);
    }
    return outputs;
  };

  auto templateRule = [&](AstNode call) -> SourceCallableDecl * {
    AstNode callee = call.child("func");
    if (call.kind() != "Call" || callee.kind() != "Name")
      return nullptr;
    auto found = rules.find(callee.string("id"));
    return found != rules.end() && !found->second.lexical ? &found->second
                                                          : nullptr;
  };
  auto emitTemplateRule = [&](AstNode call, SourceCallableDecl &callable,
                              bool useResults) -> FailureOr<SmallVector<Value>> {
    StringRef calleeName = call.child("func").string("id");
    SmallVector<StringRef> formalNames;
    for (const Port &formal : callable.inputs)
      formalNames.push_back(formal.name);
    auto actuals = normalizeCallArguments(
        call, formalNames, error,
        "rule template call arguments differ from its declaration");
    if (failed(actuals))
      return failure();
    auto callValues = expressionValues();
    SmallVector<std::pair<std::string, Value>> captures;
    llvm::StringMap<StateOwner> templateStates;
    for (size_t index = 0; index < actuals->size(); ++index) {
      AstNode actualNode = (*actuals)[index];
      StringRef formalName = callable.inputs[index].name;
      Value capture = nullptr;
      if (actualNode.kind() == "Name" &&
          states.contains(actualNode.string("id"))) {
        capture = stateHandles.lookup(actualNode.string("id"));
        templateStates[formalName] =
            states.lookup(actualNode.string("id"));
      } else {
        auto value = expression(actualNode, at, decl.symbol,
                                callValues, instances);
        if (failed(value))
          return failure();
        capture = *value;
      }
      captures.push_back({formalName.str(), capture});
    }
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
        at, call.location(b.getContext(), source.path), "sac.rule",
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
                     "site",
                     sourceOccurrence(at, decl.symbol, call))}))},
        1);

    // Lower the template body into the rule's region.
    Block *ruleBlock = new Block();
    rule->getRegion(0).push_back(ruleBlock);
    llvm::StringMap<Value> ruleValues;
    llvm::StringSet<> ruleLocals;
    for (auto [index, capture] : llvm::enumerate(captures)) {
      Value argument = ruleBlock->addArgument(
          capture.second.getType(), capture.second.getLoc());
      ruleValues[capture.first] = argument;
      if (!templateStates.contains(capture.first)) {
        auto facts = valueInfo(capture.second);
        facts.value = argument;
        recordValueInfo(std::move(facts));
        if (fixedValues.contains(capture.second))
          fixedValues.insert(argument);
      }
    }
    OpBuilder ruleAt = OpBuilder::atBlockEnd(ruleBlock);
    auto &methodsMap = sourceMethods[decl.node.string("name")];
    SourceEffectContext ruleContext{
        &decl, &callable, &templateStates, &instances, &methodsMap,
        false};
    auto *previousEffects = activeSourceEffects;
    activeSourceEffects = &ruleContext;
    auto restoreEffects = llvm::scope_exit(
        [&] { activeSourceEffects = previousEffects; });

    // Simplified ordered-body processor for template rules.
    // The template's if runs both arms in program order; assigned
    // locals become the arm results, and a nested if recurses.
    std::function<LogicalResult(const AstNode &, OpBuilder &,
                                llvm::StringMap<Value> &)>
        lowerTemplateIf = [&](const AstNode &ifStatement,
                              OpBuilder &ifAt,
                              llvm::StringMap<Value> &ifValues)
        -> LogicalResult {
      auto guardValue = pureTest(ifStatement.child("test"), ifAt,
                                    decl.symbol, ifValues, instances);
      if (failed(guardValue))
        return failure();
      auto guard = predicateView(*guardValue,
                                 ifStatement.child("test"), decl.symbol);
      if (failed(guard))
        return failure();
      Location ifLoc = ifStatement.location(b.getContext(), source.path);
      Operation *ifBranch =
          createOp(ifAt, ifLoc, "sac.if", {guard->value}, {}, {}, 2);
      ifBranch->getRegion(0).push_back(new Block());
      ifBranch->getRegion(1).push_back(new Block());
      auto lowerArm = [&](Region &region, StringRef field,
                          llvm::StringMap<Value> &armValues)
          -> LogicalResult {
        OpBuilder armAt = OpBuilder::atBlockEnd(&region.front());
        for (size_t k = 0; k < ifStatement.array(field).size(); ++k) {
          AstNode armStmt = ifStatement.item(field, k);
          if (armStmt.kind() == "Pass" || docstring(armStmt))
            continue;
          if (armStmt.kind() == "If") {
            if (failed(lowerTemplateIf(armStmt, armAt, armValues)))
              return failure();
            continue;
          }
          if (armStmt.kind() != "Assign" ||
              armStmt.array("targets").size() != 1 ||
              armStmt.item("targets", 0).kind() != "Name" ||
              !armStmt.child("value"))
            return error() << "template if arms support ordinary "
                            "Name assignments only";
          StringRef armName = armStmt.item("targets", 0).string("id");
          AstNode armRhs = armStmt.child("value");
          if (templateStates.contains(armName)) {
            auto converted = lowerBoundExpression(
                armRhs, ownerBoundary(templateStates.lookup(armName)),
                armAt, decl.symbol, armValues, instances);
            if (failed(converted))
              return failure();
            auto exact = exactType(
                *converted,
                ownerBoundary(templateStates.lookup(armName))
                    .contract()
                    .type,
                armRhs, armAt);
            if (failed(exact))
              return failure();
            createOp(armAt, armStmt.location(b.getContext(), source.path),
                     "sac.store",
                     {armValues.lookup(armName), *exact}, {}, {});
            continue;
          }
          auto value = expression(armRhs, armAt, decl.symbol, armValues,
                                  instances);
          if (failed(value))
            return failure();
          armValues[armName] = *value;
        }
        return success();
      };
      llvm::StringMap<Value> yesValues(ifValues);
      llvm::StringMap<Value> noValues(ifValues);
      if (failed(lowerArm(ifBranch->getRegion(0), "body", yesValues)))
        return failure();
      if (failed(lowerArm(ifBranch->getRegion(1), "orelse", noValues)))
        return failure();
      SmallVector<StringRef> merged;
      for (const auto &entry : yesValues) {
        StringRef name = entry.first();
        Value incoming = ifValues.lookup(name);
        auto opposite = noValues.find(name);
        if (opposite == noValues.end())
          continue;
        if (entry.second == incoming && opposite->second == incoming)
          continue;
        if (entry.second == opposite->second)
          continue;
        if (entry.second.getType() != opposite->second.getType())
          return error() << "template if branch local '" << name
                         << "' changes its hardware type";
        merged.push_back(name);
      }
      llvm::sort(merged);
      SmallVector<Value> trueValues, falseValues;
      SmallVector<Type> resultTypes;
      for (StringRef name : merged) {
        trueValues.push_back(yesValues.lookup(name));
        falseValues.push_back(noValues.lookup(name));
        resultTypes.push_back(yesValues.lookup(name).getType());
      }
      // One authoritative arm makes the other pass the same boundary,
      // so the join is authoritative like either arm.
      for (auto [index, name] : llvm::enumerate(merged)) {
        Value &yes = trueValues[index], &no = falseValues[index];
        bool yesFixed = fixedValues.contains(yes);
        if (yesFixed == fixedValues.contains(no))
          continue;
        OpBuilder armAt = OpBuilder::atBlockEnd(
            &ifBranch->getRegion(yesFixed ? 1 : 0).front());
        Value &arm = yesFixed ? no : yes;
        auto fixed = unsignedBoundary(arm, arm.getType(), ifStatement,
                                      armAt, decl.symbol);
        if (failed(fixed))
          return failure();
        arm = *fixed;
      }
      {
        OpBuilder thenAt = OpBuilder::atBlockEnd(
            &ifBranch->getRegion(0).front());
        OpBuilder elseAt = OpBuilder::atBlockEnd(
            &ifBranch->getRegion(1).front());
        createOp(thenAt, ifLoc, "sac.yield", trueValues, {}, {});
        createOp(elseAt, ifLoc, "sac.yield", falseValues, {}, {});
      }
      OperationState complete(ifLoc, "sac.if");
      complete.addOperands(guard->value);
      complete.addTypes(resultTypes);
      complete.addRegion()->takeBody(ifBranch->getRegion(0));
      complete.addRegion()->takeBody(ifBranch->getRegion(1));
      Operation *done = ifAt.create(complete);
      ifBranch->erase();
      for (auto [index, name] : llvm::enumerate(merged)) {
        Value joined = done->getResult(index);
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
    SmallVector<Value> yielded;
    bool returned = false;
    std::function<LogicalResult(const AstNode &, OpBuilder &,
                                llvm::StringMap<Value> &,
                                llvm::StringSet<>)>
        lowerTemplateBody = [&](const AstNode &bodyNode, OpBuilder &bodyAt,
                                llvm::StringMap<Value> &bodyValues,
                                llvm::StringSet<> bodyLocals)
            -> LogicalResult {
      for (size_t j = 0; j < bodyNode.array("body").size(); ++j) {
        AstNode bodyStatement = bodyNode.item("body", j);
        if (docstring(bodyStatement) ||
            bodyStatement.kind() == "Pass")
          continue;
        if (returned)
          return error() << "template Rule return must be its final statement";
        if (bodyStatement.kind() == "Return") {
          returned = true;
          AstNode result = bodyStatement.child("value");
          if (callable.results.empty()) {
            if (result && !(result.kind() == "Constant" &&
                            isa<UnitAttr>(result.get("value"))))
              return error() << "a value-returning template Rule requires a result contract";
            continue;
          }
          if (callable.results.size() != callable.resultContracts.size())
            return error() << "template Rule result contracts differ in count";
          SmallVector<AstNode> expressions;
          if (callable.results.size() == 1) {
            expressions.push_back(result);
          } else {
            if (result.kind() != "Tuple" ||
                result.array("elts").size() != callable.results.size())
              return error() << "template Rule must return its declared Tuple results";
            for (size_t index = 0; index < callable.results.size(); ++index)
              expressions.push_back(result.item("elts", index));
          }
          for (auto [index, valueNode] : llvm::enumerate(expressions)) {
            auto value = lowerBoundExpression(
                valueNode, BindingBoundary{callable.resultContracts[index], true},
                bodyAt, decl.symbol, bodyValues, instances);
            if (failed(value))
              return failure();
            auto exact = exactType(*value, callable.results[index], valueNode, bodyAt);
            if (failed(exact))
              return failure();
            yielded.push_back(*exact);
          }
          continue;
        }
        if (bodyStatement.kind() == "If") {
          if (failed(lowerTemplateIf(bodyStatement, bodyAt, bodyValues)))
            return failure();
          continue;
        }
        if (bodyStatement.kind() != "Assign" ||
            bodyStatement.array("targets").size() != 1 ||
            bodyStatement.item("targets", 0).kind() != "Name" ||
            !bodyStatement.child("value"))
          return error() << "template rule body supports ordinary Name "
                            "assignments only";
        StringRef targetName =
            bodyStatement.item("targets", 0).string("id");
        AstNode rhs = bodyStatement.child("value");
        if (templateStates.contains(targetName)) {
          auto converted = lowerBoundExpression(
              rhs,
              ownerBoundary(templateStates.lookup(targetName)),
              bodyAt, decl.symbol, bodyValues, instances);
          if (failed(converted))
            return failure();
          auto exact = exactType(
              *converted,
              ownerBoundary(templateStates.lookup(targetName))
                  .contract()
                  .type,
              rhs, bodyAt);
          if (failed(exact))
            return failure();
          createOp(bodyAt,
                   bodyStatement.location(b.getContext(), source.path),
                   "sac.store",
                   {bodyValues.lookup(targetName), *exact}, {}, {});
          continue;
        }
        auto value = expression(rhs, bodyAt, decl.symbol, bodyValues,
                                instances);
        if (failed(value))
          return failure();
        bodyValues[targetName] = *value;
        bodyLocals.insert(targetName);
      }
      return success();
    };
    if (failed(lowerTemplateBody(callable.declaration, ruleAt,
                                 ruleValues, ruleLocals)))
      return failure();
    if (yielded.size() != callable.results.size())
      return error() << "template Rule requires its declared results";
    createOp(ruleAt, call.location(b.getContext(), source.path),
             "sac.yield", yielded, {}, {});
    SmallVector<Value> results;
    if (useResults) {
      for (auto [ordinal, type] : llvm::enumerate(callable.results)) {
        auto read = createOp(
            at, call.location(b.getContext(), source.path), "sac.result", {},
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

  SmallVector<Value> moduleOutputs;
  bool moduleReturned = false;
  for (size_t i = 0; i < decl.node.array("body").size(); ++i) {
    AstNode statement = decl.node.item("body", i);
    if (docstring(statement) || statement.kind() == "Pass" ||
        statement.kind() == "FunctionDef" || statement.kind() == "AnnAssign" ||
        tableAllocation(statement))
      continue;
    if (moduleReturned)
      return error() << "SAC module return must be the final statement";
    if (statement.kind() == "Return") {
      moduleReturned = true;
      AstNode result = statement.child("value");
      if (auto *callable = templateRule(result)) {
        auto values = emitTemplateRule(result, *callable, /*useResults=*/true);
        if (failed(values))
          return failure();
        if (values->size() != decl.outputs.size())
          return error() << "template Rule result arity differs from Module outputs";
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
      SmallVector<AstNode> targets;
      if (target.kind() == "Tuple")
        for (size_t index = 0; index < target.array("elts").size(); ++index)
          targets.push_back(target.item("elts", index));
      else
        targets.push_back(target);
      for (AstNode leaf : targets)
        if (leaf.kind() != "Name")
          return error() << "SAC module locals require Name targets";
        else if (states.contains(leaf.string("id")) ||
                 instances.contains(leaf.string("id")) ||
                 boundHardwareIdentity(leaf.string("id")))
          return error() << "SAC module local shadows a declared binding";
        else if (moduleValues.contains(leaf.string("id")) &&
                 !moduleLocals.contains(leaf.string("id")))
          return error()
                 << "SAC module locals require fresh Names or rebound locals";
      AstNode rhs = statement.child("value");
      if (auto *callable = templateRule(rhs)) {
        auto results = emitTemplateRule(rhs, *callable, /*useResults=*/true);
        if (failed(results))
          return failure();
        if (results->size() != targets.size())
          return error() << "template Rule results must match assignment targets";
        for (auto [leaf, value] : llvm::zip(targets, *results)) {
          StringRef name = leaf.string("id");
          moduleValues[name] = value;
          moduleLocals.insert(name);
        }
        continue;
      }
      if (auto callee = registerCallee(rhs)) {
        if (target.kind() != "Name")
          return error() << "explicit register allocation requires one Name";
        if (failed(declareRegister(statement, rhs, target.string("id"), callee)))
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
          for (AstNode leaf : targets)
            moduleValues[leaf.string("id")] = aliased->second;
          continue;
        }
      }
      // A queue allocation declares a module resource:
      // ac.queue[T](depth=, latency=, ready_policy=, in_valid=, in_data=,
      // out_ready=) binds its raw sides to module inputs.
      if (target.kind() == "Name" && rhs.kind() == "Call" &&
          rhs.child("func").kind() == "Subscript" &&
          intrinsic(rhs.child("func").child("value"), "queue")) {
        if (targets.size() != 1)
          return error() << "a queue allocation binds one Name";
        auto queue = structuredQueue(rhs, target.string("id"), values);
        if (failed(queue))
          return failure();
        moduleValues[target.string("id")] = *queue;
        continue;
      }
      // A storage memory allocation likewise declares one module resource:
      // ac.sync_mem[T](depth=), sync_mem_dp and byte_mem.
      if (target.kind() == "Name" && !memoryKind(rhs).empty()) {
        if (targets.size() != 1)
          return error() << "a memory allocation binds one Name";
        auto memory = structuredMemory(rhs, target.string("id"));
        if (failed(memory))
          return failure();
        moduleValues[target.string("id")] = *memory;
        continue;
      }
      // A fixed-result producer (table.first, argmin, the encoders) binds
      // its results to ordinary Names, as a pure helper body does.
      if (!fixedResultCall(rhs).empty()) {
        auto bound = bindFixedResults(statement, at, decl.symbol, values,
                                      instances, nullptr, {}, false);
        if (failed(bound) || !*bound)
          return failed(bound) ? failure()
                               : (error() << "fixed-result producer requires "
                                            << "its Tuple of Names");
        for (AstNode leaf : targets) {
          moduleValues[leaf.string("id")] = values.lookup(leaf.string("id"));
          moduleLocals.insert(leaf.string("id"));
        }
        continue;
      }
      SmallVector<Value> results;
      if (moduleCall(rhs)) {
        auto call = structuredModuleCall(rhs, values);
        if (failed(call))
          return failure();
        results.assign(call->begin(), call->end());
        if (call->size() == targets.size() + 1)
          instanceHandles[targets.front().string("id")] = call->front();
      } else {
        auto value = expression(rhs, at, decl.symbol, values, instances);
        if (failed(value))
          return failure();
        results.push_back(*value);
      }
      // A module call's first result is its instance handle; an assignment
      // of one fewer Name discards that handle and consumes the outputs.
      if (results.size() == targets.size() + 1)
        results.erase(results.begin());
      if (targets.size() != results.size())
        return error() << "SAC module assignment targets differ in count "
                          "from the value results";
      for (auto [leaf, result] : llvm::zip(targets, results)) {
        moduleValues[leaf.string("id")] = result;
        moduleLocals.insert(leaf.string("id"));
      }
      continue;
    }
    if (statement.kind() == "Expr") {
      AstNode call = statement.child("value");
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
        auto evaluation = structuredModuleCall(call, callValues);
        if (failed(evaluation))
          return failure();
        continue;
      }
      if (auto *callable = templateRule(call)) {
        if (failed(emitTemplateRule(call, *callable, /*useResults=*/false)))
          return failure();
        continue;
      }
      return error() << "directly nested SAC Rules register automatically; "
                        "other module expression statements are not in the "
                        "initial frontend slice";
    }
    return error() << "unsupported SAC module statement '" << statement.kind()
                   << "'";
  }
  if (!moduleReturned && !decl.outputs.empty())
    return error() << "SAC module requires a final return for declared outputs";
  if (decl.system && moduleReturned)
    return error() << "@system cannot return a value";

  auto &methods = sourceMethods[decl.node.string("name")];
  for (size_t i = 0; i < decl.node.array("body").size(); ++i) {
    AstNode declaration = decl.node.item("body", i);
    if (declaration.kind() != "FunctionDef")
      continue;
    const bool isMethod = hasDecorator(declaration, "method");
    if (!isMethod && !hasDecorator(declaration, "rule"))
      return error() << "SAC lexical helpers are outside the initial frontend "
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
    if (!isMethod && !callable.inputs.empty())
      return error() << "the initial SAC slice supports nested Rules without "
                        "explicit parameters";

    // A callable captures the module values and states its body and guard
    // name, nothing else: an unused capture could bar a Method from the
    // emitter's input-and-literal contract.
    llvm::StringSet<> used;
    std::function<void(const AstNode &)> collectNames =
        [&](const AstNode &node) {
      if (!node)
        return;
      if (node.kind() == "Name")
        used.insert(node.string("id"));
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
    SmallVector<std::pair<std::string, Value>> captures;
    SmallVector<StringRef> valueNames;
    for (const auto &entry : moduleValues)
      if (used.contains(entry.first()))
        valueNames.push_back(entry.first());
    llvm::sort(valueNames);
    for (StringRef name : valueNames)
      captures.push_back({name.str(), moduleValues.lookup(name)});
    SmallVector<StringRef> stateNames;
    for (const auto &entry : stateHandles)
      if (used.contains(entry.first()))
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
      if (used.contains(name))
        captures.push_back({name.str() + kInstanceHandleSuffix,
                           instanceHandles.lookup(name)});
    SmallVector<Type> captureTypes;
    for (const auto &capture : captures)
      captureTypes.push_back(capture.second.getType());
    // A Rule's function_type maps its captures to its results; a Method's
    // function_type maps only its explicit arguments to its results, with
    // the captures following them as body block arguments.
    SmallVector<Type> explicitTypes;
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
    Operation *rule = createOp(
        at, declaration.location(b.getContext(), source.path),
        isMethod ? "sac.method" : "sac.rule",
        llvm::map_to_vector(captures,
                            [](const auto &capture) { return capture.second; }),
        {},
        callableAttrs,
        callable.syntax.guard ? 2 : 1);
    if (!isMethod)
      authoredSites.push_back({b.getStringAttr("ac.rule"),
                               rule->getAttrOfType<DictionaryAttr>("occurrence"),
                               rule->getLoc(), {}});

    auto emitRegion = [&](Region &region, bool guard) -> LogicalResult {
      Block *block = new Block();
      region.push_back(block);
      llvm::StringMap<Value> values;
      llvm::StringSet<> locals;
      // A Method's explicit arguments lead its body block arguments,
      // before the captures, mirroring the function_type mapping.
      for (const Port &input : callable.inputs) {
        Value argument = block->addArgument(
            input.type, declaration.location(b.getContext(), source.path));
        values[input.name] = argument;
        remember(argument, input.sourceKind);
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
        if (captureName.ends_with(kInstanceHandleSuffix)) {
          ruleInstances[captureName.drop_back(sizeof(kInstanceHandleSuffix) - 1)] =
              argument;
          continue;
        }
        values[capture.first] = argument;
        if (auto annotation = queuePayloadAnnotations.lookup(capture.second))
          queuePayloadAnnotations.try_emplace(argument, annotation);
        if (!stateHandles.contains(capture.first)) {
          auto facts = valueInfo(capture.second);
          facts.value = argument;
          recordValueInfo(std::move(facts));
          if (fixedValues.contains(capture.second))
            fixedValues.insert(argument);
        }
      }
      OpBuilder inside = OpBuilder::atBlockEnd(block);
      SourceEffectContext context{&decl,   &callable, &states,
                                  &instances, &methods, guard};
      auto *previousEffects = activeSourceEffects;
      activeSourceEffects = &context;
      auto restoreEffects = llvm::scope_exit(
          [&] { activeSourceEffects = previousEffects; });

      if (guard) {
        AstNode predicateNode = callable.syntax.guard.child("body");
        auto value = expression(predicateNode, inside, decl.symbol, values,
                                instances);
        if (failed(value))
          return failure();
        auto predicate = predicateView(*value, predicateNode, decl.symbol);
        if (failed(predicate))
          return failure();
        createOp(inside, predicateNode.location(b.getContext(), source.path),
                 "sac.yield", {predicate->value}, {}, {});
        return success();
      }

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
          if (!activeSourceEffects || !activeSourceEffects->pureExpression)
            return success();
          auto diagnostic =
              mlir::emitError(call.location(b.getContext(), source.path));
          if (memory)
            return diagnostic << "Memory operations require a Rule body, "
                                 "not a guard or selector";
          return diagnostic << "Method calls are forbidden in branch tests "
                               "and conditional expressions";
        };
        // A bare call of one of this Module's own Methods is sac.call self.
        // A local of the same name shadows the Method.
        if (call.kind() == "Call" && call.child("func").kind() == "Name" &&
            !callValues.contains(call.child("func").string("id"))) {
          StringRef methodName = call.child("func").string("id");
          auto &own = sourceMethods[decl.node.string("name")];
          auto method = own.find(methodName);
          if (method != own.end()) {
            if (failed(refusePure(/*memory=*/false)))
              return failure();
            const SourceCallableDecl &callee = method->second;
            size_t argCount = call.array("args").size();
            if (argCount != callee.inputs.size() ||
                !call.array("keywords").empty())
              return error() << "Method '" << methodName
                             << "' takes its positional arguments only";
            SmallVector<Type> inputTypes;
            for (const Port &input : callee.inputs)
              inputTypes.push_back(input.type);
            SmallVector<Value> actuals;
            for (size_t index = 0; index < argCount; ++index) {
              AstNode actualNode = call.item("args", index);
              auto value = expression(actualNode, callAt, decl.symbol,
                                      callValues, instances, inputTypes[index]);
              if (failed(value))
                return failure();
              auto converted = exactType(*value, inputTypes[index], actualNode,
                                          callAt);
              if (failed(converted))
                return failure();
              actuals.push_back(*converted);
            }
            FunctionType callType =
                FunctionType::get(b.getContext(), inputTypes, callee.results);
            Operation *invocation = createOp(
                callAt, call.location(b.getContext(), source.path),
                "sac.call", actuals, callee.results,
                {callAt.getNamedAttr("self", callAt.getUnitAttr()),
                 callAt.getNamedAttr("interface",
                                     callAt.getStringAttr(methodName)),
                 callAt.getNamedAttr("function_type", TypeAttr::get(callType)),
                 callAt.getNamedAttr(
                     "operandSegmentSizes",
                     b.getDenseI32ArrayAttr(
                         {0, static_cast<int32_t>(argCount)}))},
                0);
            // Results keep their declared contracts so later boundaries
            // accept them, like a module's outputs.
            for (auto [result, contract] : llvm::zip(
                     invocation->getResults(), callee.resultContracts)) {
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
                argument.getArgNumber() >= callable.inputs.size())
              handle = captures[argument.getArgNumber() - callable.inputs.size()].second;
            Operation *allocation = handle.getDefiningOp();
            if (!allocation || allocation->getName().getStringRef() != "sac.memory")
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
              auto width = ac::HardwareAnalysis(*body).getPackedWidth(element, {}, allocation);
              if (failed(width))
                return failure();
              expectedTypes.push_back(element);
              if (arguments->back())
                expectedTypes.push_back(bits(llvm::divideCeil(*width, 8), call, decl.symbol));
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
                "sac.call", operands, resultTypes, attributes, 0);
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
              "sac.call", operands, resultTypes,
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
        Operation *target = SymbolTable::lookupNearestSymbolFrom(
            rule->getParentOp(), refType.getModule());
        // A local module's sac.module is in this unit's symbol table; an
        // imported module's declaration lives in the header registry.
        if (!target || (target->getName().getStringRef() != "sac.module" &&
                        target->getName().getStringRef() != "sac.module.import"))
          target = headers.lookupDeclaration(refType.getModule());
        FunctionType methodType;
        if (target && target->getName().getStringRef() == "sac.module") {
          for (Operation &op : target->getRegion(0).front())
            if (op.getName().getStringRef() == "sac.method" &&
                op.getAttrOfType<StringAttr>("sym_name").getValue() ==
                    methodName) {
              methodType = cast<FunctionType>(
                  op.getAttrOfType<TypeAttr>("function_type").getValue());
              break;
            }
        } else if (target &&
                   target->getName().getStringRef() == "sac.module.import") {
          if (auto table = target->getAttrOfType<ArrayAttr>("methods"))
            for (Attribute raw : table) {
              auto entry = cast<DictionaryAttr>(raw);
              auto name = entry.getAs<StringAttr>("name");
              auto type = entry.getAs<TypeAttr>("type");
              if (name && type && name.getValue() == methodName) {
                methodType = cast<FunctionType>(type.getValue());
                break;
              }
            }
        }
        if (!methodType)
          return error() << "Method '" << methodName
                         << "' is absent from the receiver interface";
        if (failed(refusePure(/*memory=*/false)))
          return failure();
        size_t argCount = call.array("args").size();
        if (argCount != methodType.getNumInputs())
          return error() << "Method call arguments differ from Method '"
                         << methodName << "'";
        SmallVector<Value> actuals;
        for (size_t index = 0; index < argCount; ++index) {
          auto actual = expression(call.item("args", index), callAt,
                                   decl.symbol, callValues, instances,
                                   methodType.getInput(index));
          if (failed(actual))
            return failure();
          actuals.push_back(*actual);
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
            callAt, call.location(b.getContext(), source.path), "sac.call",
            operands, methodType.getResults(),
            {callAt.getNamedAttr("interface", callAt.getStringAttr(methodName)),
             callAt.getNamedAttr("function_type", TypeAttr::get(callType)),
             callAt.getNamedAttr(
                 "operandSegmentSizes",
                 b.getDenseI32ArrayAttr(
                     {1, static_cast<int32_t>(argCount)}))},
            0);
        return std::optional<SmallVector<Value>>(
            llvm::map_to_vector(invocation->getResults(),
                                [](Value value) { return value; }));
      };
      // A Call nested in any expression of this body resolves through the
      // same resolver, for the body and for the nested bodies it lowers.
      auto restoreResolver = llvm::scope_exit([&] {
        structuredCallResolver = nullptr;
      });
      structuredCallResolver = methodCall;

      SmallVector<Value> yielded;
      bool returned = false;
      // A projected assignment of an ordered body: state.field = v,
      // state.rows[i] = v or local.field = v. Through a state it is one
      // sac.store carrying the field path and the indices; through a local
      // it is the functional update of that local, which rebinds it.
      auto lowerProjection =
          [&](const AstNode &target, const AstNode &rhs, OpBuilder &at,
              llvm::StringMap<Value> &values,
              const AstNode &statement) -> LogicalResult {
        StringRef name = assignmentRoot(target);
        if (!states.contains(name) && !values.contains(name))
          return error() << "a projected assignment requires a bound Name";
        Type rootType = states.contains(name) ? states.lookup(name).type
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
        auto converted = exactType(*replacement, selected.type, rhs, at);
        if (failed(converted))
          return failure();
        if (!states.contains(name))
          return updateAssignment(*access, *converted, statement, at,
                                  decl.symbol, values);
        SmallVector<Attribute> fields;
        SmallVector<Value> operands{values.lookup(name), *converted};
        for (auto &step : access->steps) {
          if (step.field) {
            // sac.store applies the field path before the Table indices.
            if (operands.size() > 2)
              return error() << "a projected state store cannot follow a "
                             "Table index with a field";
            fields.push_back(step.field.getAs<StringAttr>("name"));
            continue;
          }
          if (failed(bindAccessIndex(*access, step, at, decl.symbol, values,
                                     instances)))
            return failure();
          operands.push_back(step.index);
        }
        SmallVector<NamedAttribute> attrs;
        if (!fields.empty())
          attrs.push_back(at.getNamedAttr("fields", at.getArrayAttr(fields)));
        createOp(at, statement.location(b.getContext(), source.path),
                 "sac.store", operands, {}, attrs);
        return success();
      };
std::function<LogicalResult(const AstNode &, OpBuilder &,
                            llvm::StringMap<Value> &,
                            llvm::StringSet<> &)>
    emitRuleIf = [&](const AstNode &ifStatement, OpBuilder &ifAt,
                     llvm::StringMap<Value> &ifValues,
                     llvm::StringSet<> &ifLocals) -> LogicalResult {
  auto guardValue = pureTest(ifStatement.child("test"), ifAt, decl.symbol,
                               ifValues, instances);
  if (failed(guardValue))
    return failure();
  auto guard = predicateView(*guardValue, ifStatement.child("test"),
                             decl.symbol);
  if (failed(guard))
    return failure();
  Location ifLoc = ifStatement.location(b.getContext(), source.path);
  Operation *branch =
      createOp(ifAt, ifLoc, "sac.if", {guard->value}, {}, {}, 2);
  branch->getRegion(0).push_back(new Block());
  branch->getRegion(1).push_back(new Block());
  auto lowerArm = [&](Region &region, StringRef field,
                      llvm::StringMap<Value> &armValues) -> LogicalResult {
    OpBuilder armAt = OpBuilder::atBlockEnd(&region.front());
    for (size_t j = 0; j < ifStatement.array(field).size(); ++j) {
      AstNode armStatement = ifStatement.item(field, j);
      if (armStatement.kind() == "Pass" || docstring(armStatement))
        continue;
      if (armStatement.kind() == "If") {
        if (failed(emitRuleIf(armStatement, armAt, armValues, ifLocals)))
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
        SmallVector<NamedAttribute> assertAttrs{
            armAt.getNamedAttr("kind", armAt.getStringAttr("assert")),
            armAt.getNamedAttr(
                "site", sourceOccurrence(armAt, decl.symbol, armStatement)
                            .getAs<DictionaryAttr>("site"))};
        if (*message)
          assertAttrs.push_back(armAt.getNamedAttr("message", *message));
        createOp(armAt, armStatement.location(b.getContext(), source.path),
                 "sac.effect", {predicate->value}, {}, assertAttrs);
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
          createOp(
              armAt, armStatement.location(b.getContext(), source.path),
              "sac.effect", observed, {},
              {armAt.getNamedAttr("kind", armAt.getStringAttr(kind)),
               armAt.getNamedAttr("spec", spec),
               armAt.getNamedAttr(
                   "site",
                   sourceOccurrence(armAt, decl.symbol, armStatement)
                       .getAs<DictionaryAttr>("site"))});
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
      if (armStatement.kind() != "Assign" ||
          armStatement.array("targets").size() != 1 ||
          !armStatement.child("value"))
        return mlir::emitError(armStatement.location(b.getContext(), source.path))
               << "structured Rule if arms support assignments, "
                  "asserts and call effects";
      AstNode armTarget = armStatement.item("targets", 0);
      if (armTarget.kind() != "Name") {
        if (failed(lowerProjection(armTarget, armStatement.child("value"),
                                   armAt, armValues, armStatement)))
          return failure();
        continue;
      }
      StringRef armName = armTarget.string("id");
      AstNode armRhs = armStatement.child("value");
      if (states.contains(armName)) {
        auto converted = lowerBoundExpression(
            armRhs, ownerBoundary(states.lookup(armName)), armAt, decl.symbol,
            armValues, instances);
        if (failed(converted))
          return failure();
        auto exact = exactType(
            *converted,
            ownerBoundary(states.lookup(armName)).contract().type, armRhs,
            armAt);
        if (failed(exact))
          return failure();
        createOp(armAt, armStatement.location(b.getContext(), source.path),
                 "sac.store", {armValues.lookup(armName), *exact}, {}, {});
        continue;
      }
      auto armValue = [&]() -> FailureOr<Value> {
        if (armRhs.kind() == "Call") {
          auto invocation = methodCall(armRhs, armAt, armValues);
          if (failed(invocation))
            return failure();
          if (invocation->has_value()) {
            if (invocation->value().size() != 1)
              return error() << "an if-arm assignment requires one result";
            return invocation->value().front();
          }
        }
        return expression(armRhs, armAt, decl.symbol, armValues, instances);
      }();
      if (failed(armValue))
        return failure();
      armValues[armName] = *armValue;
    }
    return success();
  };
  llvm::StringMap<Value> yesValues(ifValues);
  llvm::StringMap<Value> noValues(ifValues);
  if (failed(lowerArm(branch->getRegion(0), "body", yesValues)))
    return failure();
  if (failed(lowerArm(branch->getRegion(1), "orelse", noValues)))
    return failure();
  SmallVector<StringRef> merged;
  for (const auto &entry : yesValues) {
    StringRef name = entry.first();
    Value incoming = ifValues.lookup(name);
    auto opposite = noValues.find(name);
    if (opposite == noValues.end())
      continue;
    if (entry.second == incoming && opposite->second == incoming)
      continue;
    if (entry.second == opposite->second)
      continue;
    if (entry.second.getType() != opposite->second.getType())
      return error() << "structured Rule branch local '" << name
                     << "' changes its hardware type";
    merged.push_back(name);
  }
  llvm::sort(merged);
  SmallVector<Value> trueValues, falseValues;
  SmallVector<Type> resultTypes;
  for (StringRef name : merged) {
    trueValues.push_back(yesValues.lookup(name));
    falseValues.push_back(noValues.lookup(name));
    resultTypes.push_back(yesValues.lookup(name).getType());
    ifLocals.insert(name);
  }
  // The arms of a merged local share one provenance: when one is already
  // authoritative fixed bits, the other passes the same boundary, so the
  // join is authoritative too and a later boundary accepts it.
  for (auto [index, name] : llvm::enumerate(merged)) {
    Value &yes = trueValues[index], &no = falseValues[index];
    bool yesFixed = fixedValues.contains(yes);
    if (yesFixed == fixedValues.contains(no))
      continue;
    OpBuilder armAt = OpBuilder::atBlockEnd(
        &branch->getRegion(yesFixed ? 1 : 0).front());
    Value &arm = yesFixed ? no : yes;
    auto fixed = unsignedBoundary(arm, arm.getType(), ifStatement, armAt,
                                  decl.symbol);
    if (failed(fixed))
      return failure();
    arm = *fixed;
  }
  {
    OpBuilder thenAt =
        OpBuilder::atBlockEnd(&branch->getRegion(0).front());
    OpBuilder elseAt =
        OpBuilder::atBlockEnd(&branch->getRegion(1).front());
    createOp(thenAt, ifLoc, "sac.yield", trueValues, {}, {});
    createOp(elseAt, ifLoc, "sac.yield", falseValues, {}, {});
  }
  OperationState complete(ifLoc, "sac.if");
  complete.addOperands(guard->value);
  complete.addTypes(resultTypes);
  complete.addRegion()->takeBody(branch->getRegion(0));
  complete.addRegion()->takeBody(branch->getRegion(1));
  Operation *done = ifAt.create(complete);
  branch->erase();
  for (auto [index, name] : llvm::enumerate(merged)) {
    Value joined = done->getResult(index);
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
      // `for name in range(N): ...` with a closed N. The locals the body
      // rebinds are carried through sac.loop, the loop variable is the
      // ordinal, and the loop ends with one natural flag. break, continue,
      // for/else and a return inside the body stay outside this slice.
      std::function<LogicalResult(const AstNode &, OpBuilder &,
                                  llvm::StringMap<Value> &,
                                  llvm::StringSet<> &)>
          lowerLoop = [&](const AstNode &loopStatement, OpBuilder &loopAt,
                          llvm::StringMap<Value> &loopValues,
                          llvm::StringSet<> &loopLocals) -> LogicalResult {
        AstNode iter = loopStatement.child("iter");
        // range is the builtin, not a pycircuit marker: match it by Name.
        if (iter.kind() != "Call" || iter.child("func").kind() != "Name" ||
            iter.child("func").string("id") != "range" ||
            lexicallyShadowed(iter.child("func"), "range") ||
            iter.array("args").size() != 1 || !iter.array("keywords").empty())
          return error() << "a structured loop requires range(N) with one "
                            "closed trip count";
        if (!loopStatement.array("orelse").empty())
          return error() << "a structured loop does not support for/else";
        AstNode target = loopStatement.child("target");
        if (target.kind() != "Name")
          return error() << "a structured loop target must be a Name";
        StringRef variable = target.string("id");
        auto tripExpr = staticExpr(iter.item("args", 0), decl.symbol);
        if (failed(tripExpr))
          return failure();
        ac::HardwareAnalysis analysis(*body);
        auto tripValue = analysis.evaluateStatic(
            *tripExpr, {}, loopAt.getBlock()->getParentOp());
        int64_t trips = 0;
        if (failed(tripValue) ||
            !dyn_cast<ac::MathIntAttr>(*tripValue) ||
            dyn_cast<ac::MathIntAttr>(*tripValue)
                    .getCanonicalValue()
                    .getAsInteger(10, trips) ||
            trips < 0)
          return error() << "a structured loop trip count must be a closed "
                            "nonnegative integer";
        // The statements of the loop body hang off the For node itself.
        AstNode bodyNode = loopStatement;
        // Every Name the body rebinds, through its ifs.
        llvm::StringSet<> rebound;
        std::function<LogicalResult(const AstNode &)> scan =
            [&](const AstNode &stmt) -> LogicalResult {
          StringRef kind = stmt.kind();
          if (docstring(stmt) || kind == "Pass" || kind == "Expr" ||
              kind == "Assert")
            return success();
          if (kind == "Assign" || kind == "AnnAssign") {
            size_t count = kind == "Assign" ? stmt.array("targets").size() : 1;
            for (size_t t = 0; t < count; ++t) {
              AstNode leaf = kind == "Assign" ? stmt.item("targets", t)
                                              : stmt.child("target");
              StringRef root = assignmentRoot(leaf);
              if (root.empty() || leaf.kind() == "Tuple")
                return error() << "a structured loop rebinds ordinary Names "
                                  "or their projections only";
              rebound.insert(root);
            }
            return success();
          }
          if (kind == "If") {
            for (size_t k = 0; k < stmt.array("body").size(); ++k)
              if (failed(scan(stmt.item("body", k))))
                return failure();
            for (size_t k = 0; k < stmt.array("orelse").size(); ++k)
              if (failed(scan(stmt.item("orelse", k))))
                return failure();
            return success();
          }
          if (kind == "For")
            return error() << "a nested structured loop is not supported yet";
          return error() << "unsupported statement inside a structured loop: '"
                         << kind << "'";
        };
        for (size_t k = 0; k < bodyNode.array("body").size(); ++k)
          if (failed(scan(bodyNode.item("body", k))))
            return failure();
        if (rebound.contains(variable))
          return error() << "a structured loop cannot rebind its variable";
        // A rebound state is stored in place; a rebound local that is bound
        // before the loop is carried.
        SmallVector<StringRef> carried;
        SmallVector<StringRef> reboundNames;
        for (const auto &entry : rebound)
          reboundNames.push_back(entry.first());
        llvm::sort(reboundNames);
        for (StringRef name : reboundNames) {
          if (states.contains(name))
            continue;
          if (!loopValues.contains(name))
            return error() << "a loop-rebound local '" << name
                           << "' must be bound before the loop";
          carried.push_back(name);
        }
        llvm::sort(carried);
        SmallVector<Value> initial;
        SmallVector<Type> resultTypes;
        for (StringRef name : carried) {
          initial.push_back(loopValues.lookup(name));
          resultTypes.push_back(loopValues.lookup(name).getType());
        }
        resultTypes.push_back(bits(1, loopStatement, decl.symbol));
        Location loopLoc = loopStatement.location(b.getContext(), source.path);
        Operation *loop = createOp(
            loopAt, loopLoc, "sac.loop", initial, resultTypes,
            {loopAt.getNamedAttr("trip_count",
                                 loopAt.getI64IntegerAttr(trips))},
            1);
        Block *body = new Block();
        loop->getRegion(0).push_back(body);
        Value ordinal = body->addArgument(b.getI64Type(), loopLoc);
        llvm::StringMap<Value> bodyValues(loopValues);
        for (auto [name, value] : llvm::zip(carried, initial)) {
          Value argument = body->addArgument(value.getType(), value.getLoc());
          bodyValues[name] = argument;
          auto facts = valueInfo(value);
          facts.value = argument;
          recordValueInfo(std::move(facts));
          if (fixedValues.contains(value))
            fixedValues.insert(argument);
        }
        OpBuilder bodyAt = OpBuilder::atBlockEnd(body);
        // The ordinal covers every trip index.
        unsigned ordinalWidth = 1;
        while (trips > (int64_t(1) << ordinalWidth))
          ++ordinalWidth;
        Operation *index = createOp(
            bodyAt, loopLoc, "sac.ordinal", {ordinal},
            {bits(ordinalWidth, target, decl.symbol)}, {});
        std::optional<Value> outerVariable;
        if (loopValues.contains(variable)) {
          outerVariable = loopValues.lookup(variable);
          bodyValues.erase(variable);
        }
        bodyValues[variable] = index->getResult(0);
        llvm::StringSet<> bodyLocals(loopLocals);
        // The loop body's statements: assignments, ifs, asserts and calls.
        for (size_t k = 0; k < bodyNode.array("body").size(); ++k) {
          AstNode stmt = bodyNode.item("body", k);
          if (docstring(stmt) || stmt.kind() == "Pass")
            continue;
          if (stmt.kind() == "If") {
            if (failed(emitRuleIf(stmt, bodyAt, bodyValues, bodyLocals)))
              return failure();
            continue;
          }
          if (stmt.kind() == "Expr") {
            AstNode call = stmt.child("value");
            if (call.kind() == "Call") {
              auto invocation = methodCall(call, bodyAt, bodyValues);
              if (failed(invocation))
                return failure();
              if (invocation->has_value())
                continue;
            }
            return error() << "a structured loop body takes call effects "
                              "only";
          }
          if (stmt.kind() == "Assign" &&
              stmt.array("targets").size() == 1 &&
              stmt.item("targets", 0).kind() != "Name") {
            if (failed(lowerProjection(stmt.item("targets", 0),
                                       stmt.child("value"), bodyAt, bodyValues,
                                       stmt)))
              return failure();
            continue;
          }
          if ((stmt.kind() != "Assign" && stmt.kind() != "AnnAssign") ||
              (stmt.kind() == "Assign" &&
               stmt.array("targets").size() != 1) ||
              !stmt.child("value"))
            return error() << "unsupported structured loop statement '"
                           << stmt.kind() << "'";
          StringRef name = stmt.kind() == "AnnAssign"
                               ? stmt.child("target").string("id")
                               : stmt.item("targets", 0).string("id");
          if (states.contains(name)) {
            auto converted = lowerBoundExpression(
                stmt.child("value"), ownerBoundary(states.lookup(name)),
                bodyAt, decl.symbol, bodyValues, instances);
            if (failed(converted))
              return failure();
            auto exact = exactType(
                *converted, ownerBoundary(states.lookup(name)).contract().type,
                stmt.child("value"), bodyAt);
            if (failed(exact))
              return failure();
            createOp(bodyAt, stmt.location(b.getContext(), source.path),
                     "sac.store", {bodyValues.lookup(name), *exact}, {}, {});
            continue;
          }
          if (!bodyValues.contains(name))
            return error() << "a loop-rebound local '" << name
                           << "' must be bound before the loop";
          auto value = [&]() -> FailureOr<Value> {
            if (stmt.child("value").kind() == "Call") {
              auto invocation = methodCall(stmt.child("value"), bodyAt,
                                           bodyValues);
              if (failed(invocation))
                return failure();
              if (invocation->has_value()) {
                if (invocation->value().size() != 1)
                  return error() << "a loop body assignment requires one "
                                  "result";
                return invocation->value().front();
              }
            }
            return expression(stmt.child("value"), bodyAt, decl.symbol,
                              bodyValues, instances);
          }();
          if (failed(value))
            return failure();
          if (bodyValues.lookup(name).getType() != value->getType())
            return error() << "a loop-carried local '" << name
                           << "' changes its hardware type";
          bodyValues[name] = *value;
        }
        SmallVector<Value> next;
        for (StringRef name : carried)
          next.push_back(bodyValues.lookup(name));
        createOp(bodyAt, loopLoc, "sac.step", next, {},
                 {bodyAt.getNamedAttr(
                     "operandSegmentSizes",
                     b.getDenseI32ArrayAttr(
                         {static_cast<int32_t>(next.size()), 0}))});
        // The carried results keep the provenance of their initial values.
        for (auto [position, name] : llvm::enumerate(carried)) {
          Value result = loop->getResult(position);
          auto facts = valueInfo(initial[position]);
          facts.value = result;
          recordValueInfo(std::move(facts));
          if (fixedValues.contains(initial[position]))
            fixedValues.insert(result);
          loopValues[name] = result;
        }
        if (outerVariable)
          loopValues[variable] = *outerVariable;
        else
          loopValues.erase(variable);
        return success();
      };
      for (size_t statementIndex = 0;
           statementIndex < declaration.array("body").size();
           ++statementIndex) {
        AstNode statement = declaration.item("body", statementIndex);
        if (docstring(statement) || statement.kind() == "Pass")
          continue;
        if (returned)
          return error() << "SAC Rule return must be the final statement";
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
          SmallVector<NamedAttribute> attrs{
              inside.getNamedAttr("kind", inside.getStringAttr("assert")),
              inside.getNamedAttr(
                  "site", sourceOccurrence(inside, decl.symbol, statement)
                      .getAs<DictionaryAttr>("site"))};
          if (*message)
            attrs.push_back(inside.getNamedAttr("message", *message));
          createOp(inside, statement.location(b.getContext(), source.path),
                   "sac.effect", {predicate->value}, {}, attrs);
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
            createOp(
                inside, statement.location(b.getContext(), source.path),
                "sac.effect", observed, {},
                {inside.getNamedAttr("kind", inside.getStringAttr(kind)),
                 inside.getNamedAttr("spec", spec),
                 inside.getNamedAttr(
                     "site", sourceOccurrence(inside, decl.symbol, statement)
                      .getAs<DictionaryAttr>("site"))});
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
          return error() << "the initial SAC Rule slice accepts expression "
                            "statements only for log/report";
        }
        if (statement.kind() == "If") {
          if (failed(emitRuleIf(statement, inside, values, locals)))
            return failure();
          continue;
        }
        if (statement.kind() == "Return") {
          returned = true;
          AstNode valueNode = statement.child("value");
          if (callable.results.empty()) {
            if (valueNode &&
                !(valueNode.kind() == "Constant" &&
                  isa<UnitAttr>(valueNode.get("value"))))
              return error() << "None Rule cannot return a value";
            continue;
          }
          if (callable.results.size() != callable.resultContracts.size())
            return error() << "Rule result contracts differ in count";
          // A multi-result Rule returns an ordered Tuple, evaluated one
          // element per declared result.
          if (callable.results.size() != 1) {
            if (valueNode.kind() != "Tuple" ||
                valueNode.array("elts").size() != callable.results.size())
              return error() << "a multi-result Rule returns an ordered Tuple "
                                "matching its declared results";
            for (size_t index = 0; index < callable.results.size(); ++index) {
              AstNode elementNode = valueNode.item("elts", index);
              // An element that is a Method call binds like a single result.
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
                return lowerBoundExpression(
                    elementNode,
                    BindingBoundary{callable.resultContracts[index], true},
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
            continue;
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
          continue;
        }

        if (statement.kind() == "For") {
          if (failed(lowerLoop(statement, inside, values, locals)))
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
          return error() << "unsupported SAC Rule statement '"
                         << statement.kind() << "'";
        }
        // A Tuple target unpacks one multi-result call into ordinary locals.
        if (target.kind() == "Tuple" && rhs && rhs.kind() == "Call") {
          auto invocation = methodCall(rhs, inside, values);
          if (failed(invocation))
            return failure();
          if (!invocation->has_value() ||
              invocation->value().size() != target.array("elts").size())
            return error()
                   << "a tuple assignment requires a matching multi-result "
                      "call";
          for (size_t element = 0; element < target.array("elts").size();
               ++element) {
            AstNode leaf = target.item("elts", element);
            if (leaf.kind() != "Name")
              return error()
                     << "tuple assignment requires ordinary Name targets";
            values[leaf.string("id")] = invocation->value()[element];
            locals.insert(leaf.string("id"));
          }
          continue;
        }
        if ((target.kind() == "Attribute" || target.kind() == "Subscript") &&
            rhs) {
          if (failed(lowerProjection(target, rhs, inside, values, statement)))
            return failure();
          continue;
        }
        if (target.kind() != "Name" || !rhs)
          return error() << "the initial SAC Rule slice assigns ordinary Names";
        StringRef name = target.string("id");
        if (states.contains(name)) {
          if (statement.kind() == "AnnAssign")
            return error() << "persistent state cannot be redeclared in a Rule";
          auto converted = lowerBoundExpression(
              rhs, ownerBoundary(states.lookup(name)), inside, decl.symbol,
              values, instances);
          if (failed(converted))
            return failure();
          auto exact = exactType(*converted,
                                 ownerBoundary(states.lookup(name)).contract().type,
                                 rhs, inside);
          if (failed(exact))
            return failure();
          createOp(inside, statement.location(b.getContext(), source.path),
                   "sac.store", {values.lookup(name), *exact}, {}, {});
          continue;
        }
        if (!locals.contains(name) && values.contains(name))
          return error() << "Rule local cannot rebind a captured input";
        std::optional<BindingBoundary> declared;
        if (statement.kind() == "AnnAssign") {
          auto type = portType(statement.child("annotation"), decl.symbol);
          if (failed(type))
            return failure();
          declared = BindingBoundary{
              Port{name.str(), *type, statement.child("annotation"),
                   annotationKind(statement.child("annotation")),
                   fixedAnnotation(statement.child("annotation"))},
              true};
        }
        if (rhs.kind() == "Call" && !declared) {
          auto invocation = methodCall(rhs, inside, values);
          if (failed(invocation))
            return failure();
          if (invocation->has_value()) {
            if (invocation->value().size() != 1)
              return error()
                     << "an assigned Method call requires one result";
            if (locals.contains(name) &&
                values.lookup(name).getType() !=
                    invocation->value().front().getType())
              return error()
                     << "sequential Rule local changed its hardware type";
            values[name] = invocation->value().front();
            locals.insert(name);
            continue;
          }
        }
        auto value = declared
                         ? lowerBoundExpression(rhs, *declared, inside,
                                                decl.symbol, values, instances)
                         : expression(rhs, inside, decl.symbol, values,
                                      instances);
        if (failed(value))
          return failure();
        if (locals.contains(name) &&
            values.lookup(name).getType() != value->getType())
          return error() << "sequential Rule local changed its hardware type";
        values[name] = *value;
        locals.insert(name);
      }
      if (yielded.size() != callable.results.size())
        return error() << "SAC Rule requires one final return for its declared "
                          "result";
      createOp(inside, declaration.location(b.getContext(), source.path),
               "sac.yield", yielded, {}, {});
      return success();
    };

    if (failed(emitRegion(rule->getRegion(0), /*guard=*/false)))
      return failure();
    if (callable.syntax.guard &&
        failed(emitRegion(rule->getRegion(1), /*guard=*/true)))
      return failure();
    if (!isMethod) {
      if (auto *binding = nestedRuleBinding(declaration.string("name"))) {
        binding->registered = true;
        // Module-level reads of this Rule are sac.result operations in the
        // graph; the legacy result wires stay unused here.
        binding->results.clear();
      }
    }
  }
  for (const auto &reg : registerStorage)
    if (!reg->bound)
      return reg->op->emitOpError("explicit register requires one complete pin binding");
  for (PendingQueueSides &pending : pendingQueueSides) {
    auto values = expressionValues();
    SmallVector<Value> operands;
    for (auto [index, side] : llvm::enumerate(pending.sides)) {
      if (!side)
        continue;
      // The verifier requires the exact element type on in_data; a Bits
      // value that differs only in provenance is retyped with an identity.
      Type expected = index == 1 ? pending.payload : Type();
      auto value = expression(*side, at, decl.symbol, values, instances, expected);
      if (failed(value))
        return failure();
      if (expected && (*value).getType() != expected) {
        auto converted = exactType(*value, expected, *side, at);
        if (failed(converted))
          return failure();
        value = converted;
      }
      operands.push_back(*value);
    }
    pending.queue->setOperands(operands);
  }
  // Execution roles are declared with source names, whereas SAC instance
  // symbols are allocation identities and may be generated from the callee.
  // Preserve the root's binding while the source name environment is available.
  if (decl.executionModel) {
    if (auto worker = decl.executionModel.getAs<StringAttr>("worker")) {
      Value handle = moduleValues.lookup(worker.getValue());
      if (!handle || !isa<ac::ModuleRefType>(handle.getType()))
        handle = instanceHandles.lookup(worker.getValue());
      Operation *instance = handle ? handle.getDefiningOp() : nullptr;
      auto symbol = instance && instance->getName().getStringRef() == "sac.instance"
                        ? instance->getAttrOfType<StringAttr>("sym_name")
                        : StringAttr();
      if (!symbol)
        return module->emitOpError("execution worker must name a directly allocated Module instance");
      NamedAttrList model(decl.executionModel);
      model.set("worker", symbol);
      module->setAttr("execution_model", model.getDictionary(b.getContext()));
    }
  }
  createOp(at, decl.node.location(b.getContext(), source.path), "sac.yield",
           moduleOutputs, {}, {});
  return success();
}
