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
  Operation *branch = createOp(at, loc, "sac.if", {predicate->value}, {}, {}, 2);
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
  createOp(thenAt, loc, "sac.yield", trueValues, {}, {});
  createOp(elseAt, loc, "sac.yield", falseValues, {}, {});

  OperationState state(loc, "sac.if");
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
    if (statement.kind() == "For" || statement.kind() == "While" ||
        statement.kind() == "Match")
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
