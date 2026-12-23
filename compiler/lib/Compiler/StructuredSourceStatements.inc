LogicalResult Importer::structuredIfStatement(
    const AstNode &statement, OpBuilder &at, FlatSymbolRefAttr symbol,
    BranchEnvironment &environment) {
  llvm::StringMap<Instance *> instances;
  auto guard = pureTest(statement.child("test"), at, symbol,
                        environment.values, instances);
  if (failed(guard))
    return failure();
  auto predicate = predicateView(*guard, statement.child("test"), symbol);
  if (failed(predicate))
    return failure();

  Location loc = statement.location(b.getContext(), source.path);
  Operation *branch = createOp(at, loc, "ac.source.if", {predicate->value}, {}, {}, 2);
  branch->getRegion(0).push_back(new Block());
  branch->getRegion(1).push_back(new Block());
  auto thenAt = OpBuilder::atBlockEnd(&branch->getRegion(0).front());
  auto elseAt = OpBuilder::atBlockEnd(&branch->getRegion(1).front());
  BranchEnvironment yes = environment;
  BranchEnvironment no = environment;
  AstNode returned;
  if (failed(structuredStatements(statement, "body", thenAt, symbol, yes,
                                  returned)))
    return failure();
  if (returned)
    return error() << "pure helper return inside a branch is unsupported";
  if (failed(structuredStatements(statement, "orelse", elseAt, symbol, no,
                                  returned)))
    return failure();
  if (returned)
    return error() << "pure helper return inside a branch is unsupported";

  SmallVector<StringRef> names;
  for (const auto &entry : yes.values) {
    StringRef name = entry.first();
    Value before = environment.values.lookup(name);
    if (!no.values.contains(name))
      continue;
    if (before && entry.second == before && no.values.lookup(name) == before)
      continue;
    if (entry.second == no.values.lookup(name)) {
      if (before != entry.second)
        environment.values[name] = entry.second;
      continue;
    }
    names.push_back(name);
  }
  llvm::sort(names);
  SmallVector<Value> trueValues, falseValues;
  SmallVector<Type> resultTypes;
  for (StringRef name : names) {
    Value whenTrue = yes.values.lookup(name);
    Value whenFalse = no.values.lookup(name);
    if (whenTrue.getType() != whenFalse.getType()) {
      auto found = environment.boundaries.find(name);
      if (found == environment.boundaries.end() ||
          !found->second.contract().type)
        return error() << "structured branch local '" << name
                       << "' changes its hardware type";
      auto trueValue = applyBindingBoundary(whenTrue, found->second, statement,
                                            thenAt, symbol);
      auto falseValue = applyBindingBoundary(whenFalse, found->second, statement,
                                             elseAt, symbol);
      if (failed(trueValue) || failed(falseValue))
        return failure();
      whenTrue = *trueValue;
      whenFalse = *falseValue;
    }
    if (!ac::areEquivalentHardwareTypes(whenTrue.getType(), whenFalse.getType()))
      return mlir::emitError(statement.location(b.getContext(), source.path))
             << "structured branch local '" << name
             << "' changes its hardware type: then=" << whenTrue.getType()
             << ", else=" << whenFalse.getType();
    if (whenTrue.getType() != whenFalse.getType()) {
      if (!isa<ac::BitsType>(whenTrue.getType()))
        return error() << "structured join requires one canonical type spelling";
      whenFalse = boundaryBitsIdentity(whenFalse, whenTrue.getType(), statement,
                                       elseAt, symbol);
    }
    trueValues.push_back(whenTrue);
    falseValues.push_back(whenFalse);
    resultTypes.push_back(whenTrue.getType());
  }
  createOp(thenAt, loc, "ac.source.yield", trueValues, {}, {});
  createOp(elseAt, loc, "ac.source.yield", falseValues, {}, {});

  OperationState state(loc, "ac.source.if");
  state.addOperands(predicate->value);
  state.addTypes(resultTypes);
  state.addRegion()->takeBody(branch->getRegion(0));
  state.addRegion()->takeBody(branch->getRegion(1));
  Operation *complete = at.create(state);
  branch->erase();
  for (auto [index, name] : llvm::enumerate(names)) {
    Value result = complete->getResult(index);
    Value whenTrue = trueValues[index], whenFalse = falseValues[index];
    auto a = valueInfo(whenTrue), c = valueInfo(whenFalse);
    auto kind = a.sourceKind == c.sourceKind ? a.sourceKind
                                             : std::optional<ac::detail::ValueKind>();
    Attribute closed = a.closedSourceConstant == c.closedSourceConstant
                           ? a.closedSourceConstant
                           : Attribute();
    remember(result, kind, std::nullopt, closed);
    if (fixedValues.contains(whenTrue) && fixedValues.contains(whenFalse))
      fixedValues.insert(result);
    environment.values[name] = result;
  }
  return success();
}

LogicalResult Importer::structuredForStatement(
    const AstNode &statement, OpBuilder &at, FlatSymbolRefAttr symbol,
    BranchEnvironment &environment) {
  auto diagnostic = [&] {
    return mlir::emitError(statement.location(b.getContext(), source.path));
  };
  auto range = readLiteralForSyntax(statement, diagnostic, /*allowElse=*/true);
  if (failed(range))
    return failure();
  auto function = statement.child("iter").child("func");
  if (lexicallyShadowed(function, "range") || names.contains("range") ||
      structs.contains("range") || behavioralRules.contains("range"))
    return diagnostic() << "bounded for range builtin is shadowed";
  uint64_t trips = 0;
  if (range->spelling.getAsInteger(10, trips) ||
      trips >= TableQueryBudget::limit(TableQueryResource::Occurrences))
    return diagnostic() << "bounded for occurrences budget exhausted by stop literal";
  auto suite = [&](StringRef field, OpBuilder &builder,
                   BranchEnvironment &scope) -> LogicalResult {
    AstNode returned;
    if (failed(structuredStatements(statement, field, builder, symbol, scope, returned)))
      return failure();
    if (returned)
      return diagnostic() << "pure loop cannot contain a return";
    return success();
  };
  if (!trips) {
    LoopAdmissionSummary capabilities;
    if (failed(preflightForCapabilities(statement, capabilities)))
      return failure();
    return suite("orelse", at, environment);
  }

  llvm::StringSet<> assigned;
  auto target = [&](auto &&self, const AstNode &target) -> void {
    if (target.kind() == "Tuple") {
      for (size_t i = 0; i < target.array("elts").size(); ++i)
        self(self, target.item("elts", i));
    } else if (auto name = assignmentRoot(target); !name.empty()) {
      assigned.insert(name);
    }
  };
  auto scan = [&](auto &&self, const AstNode &node) -> LogicalResult {
    if (failed(chargeLoopDescriptorWork(node, "structured pure loop binding")))
      return failure();
    StringRef kind = node.kind();
    if (kind == "Assign") {
      for (size_t i = 0; i < node.array("targets").size(); ++i)
        target(target, node.item("targets", i));
    } else if (kind == "AnnAssign" || kind == "For") {
      target(target, node.child("target"));
    }
    for (StringRef field : {"body", "orelse", "cases"})
      if (auto children = node.array(field))
        for (size_t i = 0; i < children.size(); ++i)
          if (failed(self(self, node.item(field, i))))
            return failure();
    return success();
  };
  if (failed(scan(scan, statement)))
    return failure();

  StringRef binder = range->target.string("id");
  SmallVector<StringRef> carries;
  for (auto &name : assigned)
    if (environment.values.contains(name.getKey()))
      carries.push_back(name.getKey());
  llvm::sort(carries);
  Location loc = statement.location(b.getContext(), source.path);
  auto tripCount = at.getNamedAttr("trip_count", at.getI64IntegerAttr(trips));
  Type natural = bits(1, statement, symbol);
  SmallVector<Value> initial;
  for (StringRef name : carries)
    initial.push_back(environment.values.lookup(name));
  Operation *draft = createOp(at, loc, "ac.source.loop", initial, {natural}, {tripCount}, 1);
  auto &block = draft->getRegion(0).emplaceBlock();
  auto ordinal = block.addArgument(b.getI64Type(), loc);
  BranchEnvironment scope = environment;
  for (auto [name, value] : llvm::zip_equal(carries, initial)) {
    auto arg = block.addArgument(value.getType(), value.getLoc());
    scope.values[name] = arg;
    // A loop header admits both the initializer and all backedge values.
    remember(arg, valueInfo(value).sourceKind);
    if (fixedValues.contains(value))
      fixedValues.insert(arg);
  }
  auto inside = OpBuilder::atBlockEnd(&block);
  Type indexType = bits(std::max(1u, llvm::Log2_64_Ceil(trips)), range->target, symbol);
  Value index = createOp(inside, loc, "ac.source.ordinal", {ordinal}, {indexType}, {})->getResult(0);
  remember(index, ac::detail::ValueKind::Integer,
           IntegerInterval{llvm::APSInt::getUnsigned(0),
                           llvm::APSInt::getUnsigned(trips)});
  auto oldBinder = scope.boundaries.find(binder);
  if (oldBinder != scope.boundaries.end()) {
    auto converted = applyBindingBoundary(index, oldBinder->second,
                                          range->target, inside, symbol);
    if (failed(converted))
      return failure();
    index = *converted;
  } else {
    scope.boundaries[binder] = inferredBoundary(binder, index, range->target);
  }
  scope.values[binder] = index;
  {
    structuredInductions.emplace_back(binder, index);
    auto leave = llvm::scope_exit([&] { structuredInductions.pop_back(); });
    if (failed(suite("body", inside, scope)))
      return failure();
  }

  SmallVector<StringRef> newBindings;
  for (auto &entry : scope.values)
    if (!environment.values.contains(entry.getKey()))
      newBindings.push_back(entry.getKey());
  llvm::sort(newBindings);
  for (StringRef name : newBindings) {
    Value result = scope.values.lookup(name);
    // This slot is never read in the first iteration: its first value is
    // assigned in the body. Zero merely supplies the uniform carry shape.
    if (!isa<ac::BitsType>(result.getType()))
      return diagnostic() << "first definition inside a pure loop requires a Bits value: "
                          << name;
    auto seed = constant(result.getType(), 0, statement, at, symbol);
    if (failed(seed))
      return failure();
    block.addArgument(result.getType(), result.getLoc());
    initial.push_back(*seed);
    carries.push_back(name);
  }
  SmallVector<Value> next;
  SmallVector<Type> types;
  for (auto [name, before] : llvm::zip_equal(carries, initial)) {
    Value value = scope.values.lookup(name);
    if (!ac::areEquivalentHardwareTypes(value.getType(), before.getType()))
      return diagnostic() << "pure loop carried binding changes hardware type: " << name;
    if (value.getType() != before.getType()) {
      if (!isa<ac::BitsType>(value.getType()))
        return diagnostic() << "pure loop carried aggregate requires one canonical type: "
                            << name;
      value = boundaryBitsIdentity(value, before.getType(), statement, inside, symbol);
    }
    next.push_back(value);
    types.push_back(before.getType());
  }
  createOp(inside, loc, "ac.source.step", next, {},
           {inside.getNamedAttr("operandSegmentSizes", b.getDenseI32ArrayAttr(
               {static_cast<int32_t>(next.size()), 0}))});
  types.push_back(natural);
  OperationState state(loc, "ac.source.loop");
  state.addOperands(initial);
  state.addTypes(types);
  state.addAttributes({tripCount});
  state.addRegion()->takeBody(draft->getRegion(0));
  auto *loop = at.create(state);
  draft->erase();
  for (auto [position, name] : llvm::enumerate(carries)) {
    Value value = loop->getResult(position);
    Value yielded = next[position];
    remember(value, valueInfo(yielded).sourceKind);
    if (fixedValues.contains(yielded))
      fixedValues.insert(value);
    if (auto boundary = scope.boundaries.find(name); boundary != scope.boundaries.end())
      environment.boundaries[name] = boundary->second;
    environment.values[name] = value;
  }
  return suite("orelse", at, environment);
}

LogicalResult Importer::structuredStatements(
    const AstNode &parent, StringRef field, OpBuilder &at,
    FlatSymbolRefAttr symbol, BranchEnvironment &environment,
    AstNode &returned) {
  auto &values = environment.values;
  llvm::StringMap<Instance *> instances;
  llvm::StringSet<> noOwners;
  for (size_t i = 0; i < parent.array(field).size(); ++i) {
    AstNode statement = parent.item(field, i);
    if (docstring(statement) || statement.kind() == "Pass")
      continue;
    if (returned)
      return error() << "pure helper statement after return is unsupported";
    if (statement.kind() == "Return") {
      if (failed(fixedResultTargets(statement)))
        return failure();
      returned = statement;
      continue;
    }
    if (statement.kind() == "If") {
      if (failed(structuredIfStatement(statement, at, symbol, environment)))
        return failure();
      continue;
    }
    if (statement.kind() == "For") {
      if (failed(structuredForStatement(statement, at, symbol, environment)))
        return failure();
      continue;
    }
    if (statement.kind() == "Match") {
      if (failed(matchStatement(statement, at, symbol, environment, noOwners)))
        return failure();
      continue;
    }
    if (statement.kind() == "While")
      return error() << "structured pure helper does not yet support '"
                     << statement.kind() << "'";
    if (statement.kind() == "Expr") {
      AstNode call = statement.child("value");
      auto helper = call.kind() == "Call"
                        ? resolveValueHelper(call.child("func"), symbol)
                        : FailureOr<ValueHelperDecl *>(
                              static_cast<ValueHelperDecl *>(nullptr));
      if (failed(helper))
        return failure();
      if (!*helper)
        return error() << "structured pure helper expression statement requires "
                          "a helper call";
      if (failed(valueHelperCall(call, at, symbol, values, instances)))
        return failure();
      continue;
    }
    if (statement.kind() != "Assign" && statement.kind() != "AnnAssign")
      return error() << "unsupported structured pure helper statement '"
                     << statement.kind() << "'";
    auto fixed = bindFixedResults(statement, at, symbol, values, instances,
                                  &environment.boundaries, noOwners, false);
    if (failed(fixed))
      return failure();
    if (*fixed)
      continue;
    AstNode target = statement.kind() == "AnnAssign"
                         ? statement.child("target")
                         : statement.item("targets", 0);
    if (statement.kind() == "Assign" &&
        statement.array("targets").size() != 1)
      return error() << "pure helper assignment requires one target";
    if (target.kind() == "Name") {
      if (failed(lowerLocalAssignment(statement, at, symbol, environment,
                                      instances, LocalBindingPolicy::Ordinary)))
        return failure();
      continue;
    }

    StringRef name = assignmentRoot(target);
    std::optional<BindingBoundary> binding;
    if (statement.kind() == "AnnAssign") {
      auto annotation = statement.child("annotation");
      auto type = portType(annotation, symbol);
      if (failed(type))
        return failure();
      binding = BindingBoundary{{name.str(), *type, annotation,
                                 annotationKind(annotation),
                                 fixedAnnotation(annotation)},
                                true};
    }
    Value rootValue = values.lookup(name);
    auto path = resolveAccessPath(target,
                                  rootValue ? rootValue.getType() : Type(), symbol);
    if (failed(path))
      return failure();
    for (const auto &step : path->steps)
      if (!step.field && !isa<ac::TableType>(step.parentType))
        return error() << "indexed assignment requires a table";
    const auto &selected = path->steps.back();
    binding = selected.field
                  ? BindingBoundary{structFieldPort(selected.field, target), true}
                  : BindingBoundary{{name.str(), selected.type, target, {},
                                     isa<ac::BitsType>(selected.type)},
                                    true};
    std::optional<Type> expected;
    if (binding && binding->contract().type)
      expected = binding->contract().type;
    auto value = expression(statement.child("value"), at, symbol, values,
                            instances, expected);
    if (failed(value))
      return failure();
    auto converted = applyBindingBoundary(*value, *binding,
                                          statement.child("value"), at, symbol);
    if (failed(converted) ||
        failed(updateAssignment(*path, *converted, statement, at, symbol, values)))
      return failure();
  }
  return success();
}
