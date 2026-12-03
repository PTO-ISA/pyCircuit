static std::string sourceRuleSpecializationKey(FlatSymbolRefAttr owner,
                                               StringRef name,
                                               const SourceCallableDecl &callable) {
  std::string key = (owner.getValue() + "|" + name).str();
  for (const Port &port : callable.inputs)
    if (auto alias = callable.stateFormals.find(port.name); alias != callable.stateFormals.end())
      key += "|" + port.name + "=" + alias->second;
  return key;
}

LogicalResult Importer::scanStaticInstanceReferences() {
  auto diagnostic = [&](const AstNode &site) {
    diagnosticFailed = true;
    return mlir::emitError(site.location(b.getContext(), source.path));
  };
  llvm::DenseSet<DictionaryAttr> admittedCalls;
  for (const auto &module : modules) {
    auto &references = staticInstanceReferences[module.symbol.getValue()];
    llvm::StringSet<> preceding;
    for (const auto &input : module.inputs) preceding.insert(input.name);
    for (const auto &parameter : module.parameters) preceding.insert(parameter.name);
    if (module.references)
      for (Attribute raw : module.references)
        preceding.insert(cast<DictionaryAttr>(raw).getAs<StringAttr>("name").getValue());
    bool returned = false;
    for (size_t i = 0; i < module.node.array("body").size(); ++i) {
      auto statement = module.node.item("body", i);
      auto value = statement.child("value");
      bool intrinsicCall = value.kind() == "Call" &&
                           intrinsic(value.child("func"), "instance_ref");
      auto alias = value.kind() == "Name" ? references.find(value.string("id"))
                                          : references.end();
      if (intrinsicCall || alias != references.end()) {
        if (returned)
          return diagnostic(statement) << "static instance reference declaration after Module return is unsupported";
        if (statement.kind() != "Assign" || statement.array("targets").size() != 1 ||
            statement.item("targets", 0).kind() != "Name")
          return diagnostic(statement) << "instance_ref requires one unannotated immutable Module-body Name";
        StringRef name = statement.item("targets", 0).string("id");
        if (preceding.contains(name) || references.contains(name) || names.contains(name) ||
            structs.contains(name) || enums.contains(name))
          return diagnostic(statement) << "static instance reference requires a fresh immutable binding";
        StaticInstanceReference reference;
        if (intrinsicCall) {
          auto args = value.array("args");
          if (args.empty() || !value.array("keywords").empty() || args.size() > 129)
            return diagnostic(value) << "instance_ref requires a Module provider and at most 128 literal path components";
          auto provider = lookupBinding(value.item("args", 0));
          if (!provider || provider->category != BindingCategory::Module || !provider->symbol)
            return diagnostic(value.item("args", 0)) << "instance_ref first argument must resolve to a Module provider";
          bool ordinary = false;
          for (const auto &candidate : modules)
            if (candidate.symbol == provider->symbol) ordinary = !candidate.system;
          if (provider->declaration)
            ordinary = isa<ac::ModuleImportOp>(provider->declaration) &&
                       !provider->declaration->hasAttr("primitive_kind") &&
                       !provider->declaration->hasAttr("ac.root_kind");
          if (!ordinary)
            return diagnostic(value.item("args", 0)) << "instance_ref requires an ordinary Module provider; System and primitive providers are unsupported";
          admittedCalls.insert(namespaceSite(value));
          reference.expectedModule = provider->symbol;
          bool descended = false;
          for (size_t k = 1; k < args.size(); ++k) {
            auto item = value.item("args", k);
            auto component = item.kind() == "Constant"
                                 ? dyn_cast_or_null<StringAttr>(item.get("value")) : StringAttr();
            if (!component)
              return diagnostic(item) << "instance_ref path requires literal strings";
            if (component.getValue() == "..") {
              if (descended)
                return diagnostic(item) << "instance_ref parent steps must precede child names";
              ++reference.ancestorDepth;
            } else {
              if (failed(ac::detail::verifyPythonAstIdentifier(component.getValue(), true,
                         [&] { return diagnostic(item); })))
                return failure();
              descended = true;
              reference.childNames.push_back(component);
            }
          }
          if (!reference.ancestorDepth && reference.childNames.empty() &&
              reference.expectedModule != module.symbol)
            return diagnostic(value) << "empty instance_ref path requires the current Module provider";
        } else {
          reference = alias->second;
        }
        if (failed(chargeLoopDescriptorWork(statement, "static instance reference binding",
                                            16 + 4 * reference.childNames.size())))
          return failure();
        reference.declaration = statement;
        references.try_emplace(name, std::move(reference));
        staticReferenceAssignments.insert(namespaceSite(statement));
      }
      if (statement.kind() == "Return") returned = true;
      if (statement.kind() == "FunctionDef") preceding.insert(statement.string("name"));
      if (statement.kind() == "Assign")
        for (size_t k = 0; k < statement.array("targets").size(); ++k)
          preceding.insert(assignmentRoot(statement.item("targets", k)));
      if (statement.kind() == "AnnAssign" || statement.kind() == "AugAssign")
        preceding.insert(assignmentRoot(statement.child("target")));
    }
    auto uses = [&](auto &&self, const AstNode &node) -> LogicalResult {
      if (failed(chargeLoopDescriptorWork(node, "static instance reference use")))
        return failure();
      if (node.kind() == "Assign" && staticReferenceAssignments.contains(namespaceSite(node)))
        return success();
      if (node.kind() == "Name" && references.contains(node.string("id")))
        return diagnostic(node) << "static instance reference is immutable and receiver-only";
      if (node.kind() == "arg" && references.contains(node.string("arg")))
        return diagnostic(node) << "static instance reference cannot be shadowed by a callable argument";
      if ((node.kind() == "FunctionDef" || node.kind() == "ClassDef") &&
          references.contains(node.string("name")))
        return diagnostic(node) << "static instance reference cannot be rebound by a declaration";
      if (node.kind() == "Call" && intrinsic(node.child("func"), "instance_ref"))
        return diagnostic(node) << "instance_ref declaration requires direct Module-body assignment";
      bool receiver = node.kind() == "Call" && node.child("func").kind() == "Attribute" &&
                      node.child("func").child("value").kind() == "Name" &&
                      references.contains(node.child("func").child("value").string("id"));
      for (NamedAttribute field : node.fields()) {
        if (receiver && field.getName().getValue() == "func") continue;
        if (auto child = dyn_cast<DictionaryAttr>(field.getValue())) {
          if (child.getAs<StringAttr>("kind") &&
              failed(self(self, node.child(field.getName().getValue())))) return failure();
        } else if (auto children = dyn_cast<ArrayAttr>(field.getValue()))
          for (size_t k = 0; k < children.size(); ++k)
            if (auto child = dyn_cast<DictionaryAttr>(children[k]);
                child && child.getAs<StringAttr>("kind") &&
                failed(self(self, node.item(field.getName().getValue(), k)))) return failure();
      }
      return success();
    };
    for (size_t i = 0; i < module.node.array("body").size(); ++i)
      if (failed(uses(uses, module.node.item("body", i)))) return failure();
  }
  // Unused global callables still cannot hide an illegal reference declaration.
  // This checks trusted syntax only; topology demands remain emitted-call owned.
  auto scope = [&](auto &&self, const AstNode &node) -> LogicalResult {
    if (failed(chargeLoopDescriptorWork(node, "static instance reference scope"))) return failure();
    if (node.kind() == "Call" && intrinsic(node.child("func"), "instance_ref") &&
        !admittedCalls.contains(namespaceSite(node)))
      return diagnostic(node) << "instance_ref declaration requires direct Module-body assignment";
    for (NamedAttribute field : node.fields()) {
      if (auto child = dyn_cast<DictionaryAttr>(field.getValue())) {
        if (child.getAs<StringAttr>("kind") &&
            failed(self(self, node.child(field.getName().getValue())))) return failure();
      } else if (auto children = dyn_cast<ArrayAttr>(field.getValue()))
        for (size_t k = 0; k < children.size(); ++k)
          if (auto child = dyn_cast<DictionaryAttr>(children[k]);
              child && child.getAs<StringAttr>("kind") &&
              failed(self(self, node.item(field.getName().getValue(), k)))) return failure();
    }
    return success();
  };
  return scope(scope, source.module);
}

LogicalResult Importer::scanSourceCallables() {
  llvm::StringMap<SmallVector<std::pair<AstNode, CapturedCallableSyntax>, 0>>
      staged;
  for (size_t i = 0; i < source.module.array("body").size(); ++i) {
    AstNode module = source.module.item("body", i);
    if (module.kind() != "FunctionDef" ||
        (!hasDecorator(module, "module") && !hasDecorator(module, "system")))
      continue;
    StringRef moduleName = module.string("name");
    for (size_t j = 0; j < module.array("body").size(); ++j) {
      AstNode declaration = module.item("body", j);
      if (declaration.kind() != "FunctionDef")
        continue;
      bool marked = false;
      for (size_t k = 0; k < declaration.array("decorator_list").size(); ++k) {
        AstNode decorator = declaration.item("decorator_list", k);
        AstNode target =
            decorator.kind() == "Call" ? decorator.child("func") : decorator;
        auto resolved = resolveBinding(target);
        marked |= resolved && (resolved->marker == MarkerKind::Rule ||
                               resolved->marker == MarkerKind::Method);
      }
      if (!marked)
        continue;
      auto syntax = readCallableSyntax(
          declaration,
          [&](const AstNode &node) { return resolveBinding(node); }, error);
      if (failed(syntax)) {
        return failure();
      }
      if (syntax->after) return error() << "source after is retired; independent Rules read current state";
      staged[moduleName].push_back({declaration, *syntax});
      if (syntax->marker == MarkerKind::Rule) transactionModuleNames.insert(moduleName);
      if (syntax->marker == MarkerKind::Method)
        methodOwnerNames.insert(moduleName);
      if (syntax->marker == MarkerKind::Rule && (syntax->guard || syntax->after))
        transactionModuleNames.insert(moduleName);
      if (syntax->marker != MarkerKind::Rule || syntax->guard)
        continue;
      // Only statement-arm observations need the typed route here. Assertions
      // and unconditional observations retain their existing behavioral route.
      // In particular, selectors and nested helper/loop bodies are not scanned.
      struct PendingStatement {
        AstNode node;
        bool inArm;
      };
      SmallVector<PendingStatement, 0> pending;
      auto enqueue = [&](const AstNode &parent, StringRef field,
                         bool inArm) -> LogicalResult {
        for (size_t k = parent.array(field).size(); k != 0; --k) {
          TableQueryCharge charge;
          std::string reason;
          // item() copies the path, then appends two steps. Pay possible
          // copy-and-grow storage, retained-step moves and both appends before
          // constructing that AstNode.
          uint64_t pathCapacity =
              3 * std::max(parent.path.size(), AstNode().path.capacity()) + 1;
          bool fits = TableQueryBudget::addProduct(
                          charge, TableQueryResource::Slots, pathCapacity,
                          (sizeof(AstStep) + 7) / 8) &&
                      TableQueryBudget::addProduct(
                          charge, TableQueryResource::Work,
                          parent.path.size(), 2) &&
                      TableQueryBudget::add(charge, TableQueryResource::Work, 2);
          size_t capacity = pending.capacity();
          if (pending.size() == capacity) {
            capacity = 2 * capacity + 1;
            fits &= TableQueryBudget::addProduct(
                        charge, TableQueryResource::Slots, capacity,
                        (sizeof(PendingStatement) + 7) / 8) &&
                    TableQueryBudget::add(charge, TableQueryResource::Work,
                                          pending.size());
          }
          if (!fits || !queryBudget.reserve(charge, reason))
            return error() << (fits ? reason
                                   : "source callable scan budget exhausted");
          pending.reserve(capacity);
          pending.push_back({parent.item(field, k - 1), inArm});
        }
        return success();
      };
      if (failed(enqueue(declaration, "body", false)))
        return failure();
      while (!pending.empty()) {
        PendingStatement statement = pending.pop_back_val();
        if (statement.node.kind() == "If") {
          if (failed(enqueue(statement.node, "orelse", true)) ||
              failed(enqueue(statement.node, "body", true)))
            return failure();
          continue;
        }
        if (!statement.inArm || statement.node.kind() != "Expr")
          continue;
        // Each child() copies the path and can move all retained steps when
        // appending. The second child starts with the first child's new step.
        TableQueryCharge charge;
        std::string reason;
        uint64_t pathCapacity =
            3 * std::max(statement.node.path.size() + 1,
                         AstNode().path.capacity()) + 1;
        bool fits = TableQueryBudget::addProduct(
                        charge, TableQueryResource::Slots, pathCapacity,
                        2 * ((sizeof(AstStep) + 7) / 8)) &&
                    TableQueryBudget::addProduct(
                        charge, TableQueryResource::Work,
                        statement.node.path.size(), 4) &&
                    TableQueryBudget::add(charge, TableQueryResource::Work, 4);
        if (!fits || !queryBudget.reserve(charge, reason))
          return error() << (fits ? reason
                                 : "source callable scan budget exhausted");
        AstNode call = statement.node.child("value");
        if (call.kind() != "Call")
          continue;
        AstNode function = call.child("func");
        if (intrinsic(function, "log") || intrinsic(function, "report")) {
          transactionModuleNames.insert(moduleName);
          break;
        }
      }
    }
  }
  llvm::DenseSet<DictionaryAttr> globalRuleDefinitions;
  for (const auto &global : behavioralRules) globalRuleDefinitions.insert(global.second.value);
  for (size_t i = 0; i < source.module.array("body").size(); ++i) {
    AstNode module = source.module.item("body", i);
    if (module.kind() != "FunctionDef" ||
        (!hasDecorator(module, "module") && !hasDecorator(module, "system"))) continue;
    auto &entries = staged[module.string("name")];
    llvm::StringSet<> localNames;
    for (const auto &entry : entries) localNames.insert(entry.first.string("name"));
    auto visit = [&](auto &&self, const AstNode &node) -> LogicalResult {
      if (node.kind() == "ClassDef" || node.kind() == "Lambda") return success();
      if (node.kind() == "Call" && node.child("func").kind() == "Name") {
        StringRef name = node.child("func").string("id");
        auto global = behavioralRules.find(name);
        if (global != behavioralRules.end() && !localNames.contains(name)) {
          auto syntax = readCallableSyntax(global->second,
              [&](const AstNode &site) { return resolveBinding(site); }, error);
          if (failed(syntax)) return failure();
          entries.push_back({global->second, *syntax});
          localNames.insert(name);
        }
      }
      for (NamedAttribute field : node.fields()) {
        if (auto child = dyn_cast<DictionaryAttr>(field.getValue())) {
          if (child.getAs<StringAttr>("kind") && failed(self(self, node.child(field.getName().getValue())))) return failure();
        } else if (auto children = dyn_cast<ArrayAttr>(field.getValue()))
          for (size_t k = 0; k < children.size(); ++k)
            if (auto child = dyn_cast<DictionaryAttr>(children[k]); child && child.getAs<StringAttr>("kind") &&
                failed(self(self, node.item(field.getName().getValue(), k)))) return failure();
      }
      return success();
    };
    for (size_t j = 0; j < module.array("body").size(); ++j)
      if (failed(visit(visit, module.item("body", j)))) return failure();
    // A staged source-global template may call another template that has no
    // direct use in this Module. Close the same callable inventory before
    // creating signatures; appending each name once also bounds recursion.
    for (size_t j = 0; j < entries.size(); ++j) {
      AstNode declaration = entries[j].first;
      if (globalRuleDefinitions.contains(declaration.value) &&
          failed(visit(visit, declaration)))
        return failure();
    }
  }
  // A Rule may be a callable definition without an autonomous registration.
  // Local nested invocations use the same typed effect producer as Methods.
  for (size_t i = 0; i < source.module.array("body").size(); ++i) {
    AstNode module = source.module.item("body", i);
    auto entries = staged.find(module.string("name"));
    if (module.kind() != "FunctionDef" || entries == staged.end()) continue;
    StringRef moduleName = module.string("name");
    llvm::StringSet<> localRules;
    llvm::StringMap<unsigned> registrations;
    for (const auto &entry : entries->second)
      if (entry.second.marker == MarkerKind::Rule)
        localRules.insert(entry.first.string("name"));
    for (size_t j = 0; j < module.array("body").size(); ++j) {
      auto statement = module.item("body", j);
      auto call = statement.child("value");
      if (call.kind() == "Call" && call.child("func").kind() == "Name" &&
          localRules.contains(call.child("func").string("id")))
        ++registrations[call.child("func").string("id")];
    }
    for (const auto &name : localRules)
      if (!registrations.lookup(name.getKey()))
        callableRuleNames[moduleName].insert(name.getKey());
    auto visit = [&](auto &&self, const AstNode &node) -> void {
      if (node.kind() == "FunctionDef" || node.kind() == "Lambda") return;
      if (node.kind() == "Call" && node.child("func").kind() == "Name" &&
          localRules.contains(node.child("func").string("id")))
        callableRuleNames[moduleName].insert(node.child("func").string("id"));
      for (NamedAttribute field : node.fields()) {
        if (auto child = dyn_cast<DictionaryAttr>(field.getValue())) {
          if (child.getAs<StringAttr>("kind")) self(self, node.child(field.getName().getValue()));
        } else if (auto children = dyn_cast<ArrayAttr>(field.getValue()))
          for (size_t k = 0; k < children.size(); ++k)
            if (auto child = dyn_cast<DictionaryAttr>(children[k]);
                child && child.getAs<StringAttr>("kind"))
              self(self, node.item(field.getName().getValue(), k));
      }
    };
    llvm::StringSet<> moduleOwners;
    for (size_t j = 0; j < module.array("body").size(); ++j) {
      auto statement = module.item("body", j);
      if (statement.kind() == "AnnAssign")
        moduleOwners.insert(assignmentRoot(statement.child("target")));
      auto value = statement.child("value");
      if (statement.kind() == "Assign" && statement.array("targets").size() == 1 &&
          value.kind() == "Call" && value.child("func").kind() == "Subscript" &&
          intrinsic(value.child("func").child("value"), "table"))
        moduleOwners.insert(assignmentRoot(statement.item("targets", 0)));
    }
    for (const auto &entry : entries->second) {
      llvm::StringSet<> formals;
      bool typedContract = static_cast<bool>(entry.first.child("returns"));
      auto args = entry.first.child("args");
      for (size_t k = 0; k < args.array("args").size(); ++k) {
        formals.insert(args.item("args", k).string("arg"));
        typedContract &= static_cast<bool>(args.item("args", k).child("annotation"));
      }
      if (typedContract && entry.second.marker == MarkerKind::Rule)
        callableRuleNames[moduleName].insert(entry.first.string("name"));
      auto effects = [&](auto &&self, const AstNode &node) -> void {
        if (node.kind() == "FunctionDef" || node.kind() == "Lambda") return;
        if (typedContract && (node.kind() == "For" || node.kind() == "While"))
          transactionModuleNames.insert(moduleName);
        auto ownerWrite = [&](const AstNode &target) {
          (void)forEachAssignmentLeaf(target, [&](const AstNode &leaf) {
            StringRef root = assignmentRoot(leaf);
            if (moduleOwners.contains(root) && !formals.contains(root))
              transactionModuleNames.insert(moduleName);
            return success();
          });
        };
        if (node.kind() == "Assign")
          for (size_t k = 0; k < node.array("targets").size(); ++k)
            ownerWrite(node.item("targets", k));
        else if (node.kind() == "AnnAssign" || node.kind() == "AugAssign" || node.kind() == "For")
          ownerWrite(node.child("target"));
        for (StringRef field : {"body", "orelse"}) {
          auto statements = node.array(field);
          for (size_t k = 0; statements && k < statements.size(); ++k)
            self(self, node.item(field, k));
        }
      };
      for (size_t j = 0; j < entry.first.array("body").size(); ++j) {
        auto statement = entry.first.item("body", j);
        visit(visit, statement);
        effects(effects, statement);
      }
    }
    if (!callableRuleNames[moduleName].empty() ||
        llvm::any_of(registrations, [](const auto &entry) { return entry.second > 1; }))
      transactionModuleNames.insert(moduleName);
  }
  // Every authored Rule registration uses the same transaction producer.
  // Static elaboration-only binding Rules are no longer a second Rule route.
  for (const auto &entry : staged)
    if (!entry.second.empty()) transactionModuleNames.insert(entry.first());
  // Classify the actual static module-call graph before reading callable
  // contracts. This includes imported transaction value modules and propagates
  // their publication route through local parents without making them handles.
  llvm::StringMap<SmallVector<std::string, 0>> edges;
  llvm::StringSet<> moduleNames;
  for (size_t i = 0; i < source.module.array("body").size(); ++i) {
    AstNode module = source.module.item("body", i);
    if (module.kind() == "FunctionDef" &&
        (hasDecorator(module, "module") || hasDecorator(module, "system")))
      moduleNames.insert(module.string("name"));
  }
  for (size_t i = 0; i < source.module.array("body").size(); ++i) {
    AstNode module = source.module.item("body", i);
    if (module.kind() != "FunctionDef" ||
        !moduleNames.contains(module.string("name")))
      continue;
    StringRef moduleName = module.string("name");
    if (methodOwnerNames.contains(moduleName))
      transactionModuleNames.insert(moduleName);
    auto walk = [&](auto &&self, const AstNode &node) -> void {
      if (node.kind() == "FunctionDef" || node.kind() == "Lambda")
        return;
      if (node.kind() == "Call") {
        AstNode function = node.child("func");
        if (function.kind() == "Name" &&
            moduleNames.contains(function.string("id")) &&
            !lexicallyShadowed(function, function.string("id")))
          edges[moduleName].push_back(function.string("id").str());
        auto binding = lookupBinding(function);
        if (binding && binding->category == BindingCategory::Module) {
          auto view = headers.lookupModule(binding->symbol);
          if (view && view.semanticKind &&
              view.semanticKind.getValue() == "transactions")
            transactionModuleNames.insert(moduleName);
        }
      }
      for (NamedAttribute field : node.fields()) {
        if (auto child = dyn_cast<DictionaryAttr>(field.getValue())) {
          if (child.getAs<StringAttr>("kind"))
            self(self, node.child(field.getName().getValue()));
        } else if (auto children = dyn_cast<ArrayAttr>(field.getValue())) {
          for (size_t j = 0; j < children.size(); ++j)
            if (auto child = dyn_cast<DictionaryAttr>(children[j]);
                child && child.getAs<StringAttr>("kind"))
              self(self, node.item(field.getName().getValue(), j));
        }
      }
    };
    for (size_t j = 0; j < module.array("body").size(); ++j)
      walk(walk, module.item("body", j));
  }
  bool changed;
  do {
    changed = false;
    for (auto &entry : edges)
      if (!transactionModuleNames.contains(entry.first()))
        for (const std::string &child : entry.second)
          if (transactionModuleNames.contains(child)) {
            transactionModuleNames.insert(entry.first());
            changed = true;
            break;
          }
  } while (changed);
  // Build one typed callable inventory for all registered Rules and Methods.
  for (auto &moduleEntry : staged) {
    StringRef moduleName = moduleEntry.first();
    if (!transactionModuleNames.contains(moduleName))
      continue;
    for (auto &entry : moduleEntry.second) {
      AstNode declaration = entry.first;
      CapturedCallableSyntax syntax = entry.second;
      SourceCallableDecl callable{declaration, syntax};
      callable.lexical = !globalRuleDefinitions.contains(declaration.value);
      callable.autonomous = callable.lexical && syntax.marker == MarkerKind::Rule;
      AstNode arguments = declaration.child("args");
      if (!arguments.array("posonlyargs").empty() ||
          !arguments.array("kwonlyargs").empty() ||
          ((!callable.lexical || syntax.marker != MarkerKind::Rule) &&
           !arguments.array("defaults").empty()) || arguments.child("vararg") ||
          arguments.child("kwarg"))
        return error() << "Rule/Method parameters require ordinary required "
                          "positional arguments";
      if (callable.lexical && syntax.marker == MarkerKind::Rule &&
          arguments.array("defaults").size() != arguments.array("args").size())
        return error() << "autonomous Rule formal requires an explicit default binding";
      llvm::StringSet<> names;
      for (size_t k = 0; k < arguments.array("args").size(); ++k) {
        AstNode argument = arguments.item("args", k);
        if (!names.insert(argument.string("arg")).second)
          return error() << "Rule/Method parameter requires a unique name";
        if (!argument.child("annotation")) {
          if (syntax.marker == MarkerKind::Method)
            return error() << "Method parameter requires an explicit annotation";
          callable.inferredSignature = true;
          callable.inputs.push_back({argument.string("arg").str(), {}, argument, {}, false});
          continue;
        }
        auto type = portType(
            argument.child("annotation"),
            FlatSymbolRefAttr::get(b.getContext(), qualify(moduleName)));
        if (failed(type))
          return failure();
        callable.inputs.push_back(
            {argument.string("arg").str(), *type, argument,
             annotationKind(argument.child("annotation")),
             fixedAnnotation(argument.child("annotation"))});
      }
      if (syntax.marker == MarkerKind::Rule) {
        auto assigned = [&](auto &&self, const AstNode &node) -> void {
          if (node.kind() == "FunctionDef" || node.kind() == "Lambda") return;
          auto target = [&](const AstNode &binding) {
            (void)forEachAssignmentLeaf(binding, [&](const AstNode &leaf) {
              StringRef root = assignmentRoot(leaf);
              if (llvm::any_of(callable.inputs, [&](const Port &port) { return port.name == root; }))
                callable.assignedFormals.insert(root);
              return success();
            });
          };
          if (node.kind() == "Assign")
            for (size_t k = 0; k < node.array("targets").size(); ++k)
              target(node.item("targets", k));
          else if (node.kind() == "AnnAssign" || node.kind() == "AugAssign" || node.kind() == "For")
            target(node.child("target"));
          for (NamedAttribute field : node.fields()) {
            if (auto child = dyn_cast<DictionaryAttr>(field.getValue())) {
              if (child.getAs<StringAttr>("kind")) self(self, node.child(field.getName().getValue()));
            } else if (auto children = dyn_cast<ArrayAttr>(field.getValue()))
              for (size_t k = 0; k < children.size(); ++k)
                if (auto child = dyn_cast<DictionaryAttr>(children[k]);
                    child && child.getAs<StringAttr>("kind"))
                  self(self, node.item(field.getName().getValue(), k));
          }
        };
        for (size_t k = 0; k < declaration.array("body").size(); ++k)
          assigned(assigned, declaration.item("body", k));
      }
      AstNode returns = declaration.child("returns");
      bool none =
          returns.kind() == "Constant" && isa<UnitAttr>(returns.get("value"));
      if (!returns) {
        if (syntax.marker == MarkerKind::Method)
          return error() << "Method requires an explicit return annotation";
        callable.inferredSignature = true;
        bool valueReturn = false;
        // Seed result inference from the suites that may execute in the outer
        // statement context. Actual zero-trip and targeting-break admission
        // remains with emitLoopElse: a dead body's break cannot make else
        // conditional, and a live conditional return must still be rejected.
        auto resultPresence = [&](auto &&self, const AstNode &statement) -> LogicalResult {
          if (failed(chargeLoopDescriptorWork(statement, "Rule result presence")))
            return failure();
          auto value = statement.child("value");
          if (statement.kind() == "Return" && value &&
              !(value.kind() == "Constant" && isa<UnitAttr>(value.get("value"))))
            valueReturn = true;
          if (statement.kind() == "For" || statement.kind() == "While")
            for (size_t k = 0; k < statement.array("orelse").size(); ++k)
              if (failed(self(self, statement.item("orelse", k))))
                return failure();
          return success();
        };
        for (size_t k = 0; k < declaration.array("body").size(); ++k)
          if (failed(resultPresence(resultPresence, declaration.item("body", k))))
            return failure();
        callable.inferResults = valueReturn;
        none = true;
      }
      if (!none) {
        if (returns.kind() == "Dict" && syntax.marker == MarkerKind::Method)
          return error() << "Method returns require a scalar, nominal type or fixed tuple";
        ModuleDecl contract;
        contract.symbol = FlatSymbolRefAttr::get(b.getContext(), qualify(moduleName));
        llvm::StringSet<> resultNames;
        if (returns.kind() != "Dict")
          for (const Port &input : callable.inputs) resultNames.insert(input.name);
        if (failed(readReturnContract(contract, returns, resultNames, true)))
          return failure();
        callable.returnShape = contract.returnShape;
        callable.resultContracts = std::move(contract.outputs);
        for (const Port &result : callable.resultContracts)
          callable.results.push_back(result.type);
      }
      SmallVector<Type> inputs;
      for (const Port &port : callable.inputs)
        inputs.push_back(port.type);
      if (llvm::all_of(inputs, [](Type type) { return static_cast<bool>(type); }))
        callable.type = FunctionType::get(b.getContext(), inputs, callable.results);
      auto &inventory = syntax.marker == MarkerKind::Method
                            ? sourceMethods[moduleName]
                            : sourceRules[moduleName];
      if (!inventory.try_emplace(declaration.string("name"), callable).second)
        return error() << "duplicate Rule/Method declaration name";
    }
  }
  // Forwarded owner parameters retain write intent through the whole static
  // Rule call graph. This pass records which formal positions can propose;
  // the emitted body still derives the actual D and raw intent SSA.
  llvm::StringMap<llvm::StringMap<FlatSymbolRefAttr>> receiverSymbols;
  llvm::StringMap<FlatSymbolRefAttr> sourceModuleSymbols;
  for (size_t i = 0; i < source.module.array("body").size(); ++i) {
    auto node = source.module.item("body", i);
    if (node.kind() == "FunctionDef" && (hasDecorator(node, "module") || hasDecorator(node, "system")))
      sourceModuleSymbols[node.string("name")] = FlatSymbolRefAttr::get(b.getContext(), qualify(node.string("name")));
  }
  for (size_t moduleIndex = 0; moduleIndex < source.module.array("body").size(); ++moduleIndex) {
    auto module = source.module.item("body", moduleIndex);
    if (!sourceModuleSymbols.contains(module.string("name"))) continue;
    auto &receivers = receiverSymbols[module.string("name")];
    for (size_t i = 0; i < module.array("body").size(); ++i) {
      auto statement = module.item("body", i);
      if (statement.kind() != "Assign" || statement.array("targets").size() != 1 ||
          statement.item("targets", 0).kind() != "Name") continue;
      StringRef name = statement.item("targets", 0).string("id");
      auto value = statement.child("value");
      if (value.kind() == "Call") {
        auto function = value.child("func");
        if (intrinsic(function, "instance_ref") && !value.array("args").empty()) {
          auto provider = value.item("args", 0);
          if (provider.kind() == "Name" && sourceModuleSymbols.contains(provider.string("id")) &&
              !lexicallyShadowed(provider, provider.string("id")))
            receivers[name] = sourceModuleSymbols.lookup(provider.string("id"));
          else if (auto binding = lookupBinding(provider);
                   binding && binding->category == BindingCategory::Module)
            receivers[name] = binding->symbol;
        } else if (function.kind() == "Name" && sourceModuleSymbols.contains(function.string("id")) &&
            !lexicallyShadowed(function, function.string("id")))
          receivers[name] = sourceModuleSymbols.lookup(function.string("id"));
        else if (auto binding = lookupBinding(function);
                 binding && binding->category == BindingCategory::Module)
          receivers[name] = binding->symbol;
      } else if (value.kind() == "Name" && receivers.contains(value.string("id")))
        receivers[name] = receivers.lookup(value.string("id"));
    }
  }
  do {
    changed = false;
    for (auto &module : sourceRules)
      for (auto &entry : module.second) {
        SourceCallableDecl &caller = entry.second;
        auto visit = [&](auto &&self, const AstNode &node) -> LogicalResult {
          if (node.kind() == "FunctionDef" || node.kind() == "Lambda") return success();
          if (failed(chargeLoopDescriptorWork(node, "Rule formal proposal closure")))
            return failure();
          if (node.kind() == "Call") {
            auto function = node.child("func");
            SourceCallableDecl *target = nullptr;
            std::optional<ac::SourceMethodView> imported;
            StringRef calleeName;
            FlatSymbolRefAttr receiver;
            if (function.kind() == "Name") {
              calleeName = function.string("id");
              auto found = module.second.find(calleeName);
              if (found != module.second.end()) target = &found->second;
            } else if (function.kind() == "Attribute" && function.child("value").kind() == "Name") {
              calleeName = function.string("attr");
              receiver = receiverSymbols[module.first()].lookup(function.child("value").string("id"));
              if (receiver) {
                for (const auto &decl : sourceModuleSymbols)
                  if (decl.second == receiver) {
                    auto found = sourceRules[decl.first()].find(calleeName);
                    if (found != sourceRules[decl.first()].end()) target = &found->second;
                    break;
                  }
                if (!target) {
                  auto view = headers.lookupModule(receiver);
                  if (view) {
                    auto method = ac::lookupSourceMethod(view.declaration, calleeName, body->getOperation());
                    if (failed(method)) return failure();
                    imported = *method;
                  }
                }
              }
            }
            SmallVector<StringRef> names;
            SmallVector<unsigned> writable;
            if (target) {
              for (auto [index, port] : llvm::enumerate(target->inputs)) {
                names.push_back(port.name);
                if (target->assignedFormals.contains(port.name)) writable.push_back(index);
              }
            } else if (imported) {
              for (Attribute raw : imported->getParameters())
                names.push_back(cast<DictionaryAttr>(raw).getAs<StringAttr>("name").getValue());
              auto proposals = imported->getFormalProposals();
              if (proposals)
                for (Attribute raw : proposals) writable.push_back(cast<IntegerAttr>(raw).getInt());
            }
            if (!writable.empty()) {
              auto actuals = normalizeCallArguments(node, names, error);
              if (failed(actuals)) return failure();
              for (unsigned index : writable) {
                auto actual = (*actuals)[index];
                if (actual.kind() != "Name") continue;
                StringRef name = actual.string("id");
                if (llvm::any_of(caller.inputs, [&](const Port &port) { return port.name == name; }))
                  changed |= caller.assignedFormals.insert(name).second;
              }
            }
          }
          for (NamedAttribute field : node.fields()) {
            if (auto child = dyn_cast<DictionaryAttr>(field.getValue())) {
              if (child.getAs<StringAttr>("kind") && failed(self(self, node.child(field.getName().getValue()))))
                return failure();
            } else if (auto children = dyn_cast<ArrayAttr>(field.getValue()))
              for (size_t k = 0; k < children.size(); ++k)
                if (auto child = dyn_cast<DictionaryAttr>(children[k]);
                    child && child.getAs<StringAttr>("kind") &&
                    failed(self(self, node.item(field.getName().getValue(), k))))
                  return failure();
          }
          return success();
        };
        for (size_t i = 0; i < caller.declaration.array("body").size(); ++i)
          if (failed(visit(visit, caller.declaration.item("body", i)))) return failure();
      }
  } while (changed);
  for (auto &module : callableRuleNames)
    for (const auto &name : module.second) {
      auto rule = sourceRules[module.first()].find(name.getKey());
      if (rule == sourceRules[module.first()].end())
        return error() << "callable Rule lacks a source declaration";
      if (!sourceMethods[module.first()].try_emplace(name.getKey(), rule->second).second)
        return error() << "Rule and Method callable names conflict";
    }
  for (auto &module : sourceRules)
    for (const auto &entry : module.second)
      sourceMethods[module.first()].try_emplace(entry.first(), entry.second);
  // Ordering metadata remains lexical to an owning Module. A source-global
  // Rule can carry a guard but cannot name an outer Module registration.
  for (size_t i = 0; i < source.module.array("body").size(); ++i) {
    AstNode declaration = source.module.item("body", i);
    if (declaration.kind() != "FunctionDef")
      continue;
    bool marked = false;
    for (size_t j = 0; j < declaration.array("decorator_list").size(); ++j) {
      AstNode decorator = declaration.item("decorator_list", j);
      AstNode target =
          decorator.kind() == "Call" ? decorator.child("func") : decorator;
      auto resolved = resolveBinding(target);
      marked |= resolved && resolved->marker == MarkerKind::Rule;
    }
    if (!marked)
      continue;
    auto syntax = readCallableSyntax(
        declaration, [&](const AstNode &node) { return resolveBinding(node); },
        error);
    if (succeeded(syntax) && syntax->after)
      return error() << "source after is retired; independent Rules read current state";
    if (failed(syntax))
      return failure();
  }
  return success();
}

FailureOr<SmallVector<Value>> Importer::sourceMethodCall(
    const AstNode &node, OpBuilder &at, FlatSymbolRefAttr owner,
    llvm::StringMap<Value> &values, llvm::StringMap<Instance *> &instances,
    std::optional<bool> tupleCall) {
  if (!activeSourceEffects || node.kind() != "Call")
    return failure();
  AstNode function = node.child("func");
  SourceCallableDecl *target = nullptr;
  std::optional<ac::SourceMethodView> imported;
  Instance *receiver = nullptr;
  const StaticInstanceReference *relative = nullptr;
  bool recognizedReceiver = false;
  bool nativeQueue = false;
  StringRef methodName;
  std::string specializedMethodName;
  SmallVector<Attribute> path;
  StringAttr reference;
  FlatSymbolRefAttr moduleSymbol;
  if (function.kind() == "Name" && activeSourceEffects->methods) {
    methodName = function.string("id");
    auto found = activeSourceEffects->methods->find(methodName);
    if (found != activeSourceEffects->methods->end()) {
      target = &found->second;
      moduleSymbol = activeSourceEffects->module->symbol;
    }
  } else if (function.kind() == "Attribute" &&
             function.child("value").kind() == "Name") {
    StringRef receiverName = function.child("value").string("id");
    auto found = instances.find(receiverName);
    if (found != instances.end()) {
      recognizedReceiver = true;
      receiver = found->second;
      methodName = function.string("attr");
      if (memoryInstance(receiver))
        return memoryMethodCall(node, *receiver, at, owner, values, instances,
                                tupleCall);
      nativeQueue = queueInstance(receiver);
      if (nativeQueue && methodName != "push" && methodName != "pop" &&
          methodName != "peek")
        return error() << "unknown Queue operation";
      bool localReceiver = false;
      for (auto &candidate : modules)
        if (candidate.symbol == receiver->callee) {
          localReceiver = true;
          auto methods = sourceMethods.find(candidate.node.string("name"));
          if (methods != sourceMethods.end()) {
            auto method = methods->second.find(methodName);
            if (method != methods->second.end())
              target = &method->second;
          }
          break;
        }
      if (!localReceiver && !nativeQueue) {
        auto view = headers.lookupModule(receiver->callee);
        if (!view)
          return error() << "Method receiver lacks a validated module contract";
        auto method = ac::lookupSourceMethod(view.declaration, methodName,
                                             body->getOperation());
        if (failed(method))
          return failure();
        imported = *method;
      }
      moduleSymbol = receiver->callee;
      // Aliases retain the actual instance identity, not their local spelling.
      if (!receiver->reference.empty())
        reference = at.getStringAttr(receiver->reference);
      else path.push_back(at.getStringAttr(receiver->name));
    } else {
      auto &references = staticInstanceReferences[activeSourceEffects->module->symbol.getValue()];
      auto selected = references.find(receiverName);
      if (selected != references.end()) {
        relative = &selected->second;
        if (relative->ancestorDepth || relative->childNames.size() != 1)
          return error() << "Rule receiver must be a direct child or declared Module-reference interface";
        recognizedReceiver = true;
        methodName = function.string("attr");
        moduleSymbol = relative->expectedModule;
        llvm::append_range(path, relative->childNames);
        bool localProvider = false;
        for (const auto &candidate : modules)
          if (candidate.symbol == moduleSymbol) {
            localProvider = true;
            auto inventory = sourceMethods.find(candidate.node.string("name"));
            if (inventory != sourceMethods.end()) {
              auto method = inventory->second.find(methodName);
              if (method != inventory->second.end()) target = &method->second;
            }
            break;
          }
        if (!localProvider) {
          auto provider = headers.lookupModule(moduleSymbol);
          if (!provider)
            return error() << "reference Method requires its authenticated provider interface";
          auto method = ac::lookupSourceMethod(provider.declaration, methodName, body->getOperation());
          if (failed(method))
            return failure();
          imported = *method;
        }
      }
    }
  }
  if (!target && !imported && !nativeQueue && recognizedReceiver)
    return error() << "unknown Method on statically identified instance";
  if (!target && !imported && !nativeQueue)
    return failure();
  if (nativeQueue && activeSourceEffects->callable &&
      !activeSourceEffects->callable->lexical)
    return error() << "global Rule cannot capture a caller Module Queue handle";
  if (target && activeSourceEffects->callable &&
      !activeSourceEffects->callable->lexical && target->lexical)
    return error() << "source-global Rule cannot capture a Module-local callable";
  auto importedVisibility = imported ? imported->getVisibility() : StringAttr();
  if ((target && (target->autonomous || target->privateSpecialization || !target->stateFormals.empty())) ||
      (importedVisibility && importedVisibility.getValue() == "private"))
    return error() << "private compiler callable is not an authored source interface";
  if (relative && activeSourceEffects->callable && !activeSourceEffects->callable->lexical)
    return error() << "source-global Rule cannot capture a Module-local static reference";
  if (target && target->inferredSignature && (receiver || relative))
    return error() << "callable Rule export requires explicit parameter and result annotations";
  if (activeSourceEffects->guard)
    return error() << "guard cannot call a Method";
  if (activeSourceEffects->pureExpression)
    return error()
           << "Method calls are forbidden in branch tests and conditional expressions";

  SmallVector<Port> importedInputs, importedResults;
  SmallVector<Type> importedResultTypes;
  SmallVector<unsigned> proposalInputs;
  if (imported) {
    for (Attribute raw : imported->getParameters()) {
      auto parameter = cast<DictionaryAttr>(raw);
      importedInputs.push_back(sourceCallPort(
          parameter.getAs<DictionaryAttr>("constraint"),
          parameter.getAs<StringAttr>("name").getValue(), node));
    }
    for (Attribute raw : imported->getResultConstraints())
      importedResults.push_back(
          sourceCallPort(cast<DictionaryAttr>(raw), "result", node));
    llvm::append_range(importedResultTypes,
                       imported->getFunctionType().getResults());
    auto proposals = imported->getFormalProposals();
    if (proposals)
      for (Attribute raw : proposals)
        proposalInputs.push_back(cast<IntegerAttr>(raw).getInt());
  } else if (nativeQueue) {
    Port payload = receiver->outputs[2];
    if (methodName == "push") {
      payload.name = "value";
      importedInputs.push_back(payload);
    } else {
      payload.name = "result";
      importedResults.push_back(payload);
      importedResultTypes.push_back(payload.type);
    }
  }
  if (target && target->syntax.marker == MarkerKind::Rule)
    for (auto [index, port] : llvm::enumerate(target->inputs))
      if (target->assignedFormals.contains(port.name) &&
          !target->stateFormals.contains(port.name)) proposalInputs.push_back(index);
  SmallVector<Port> inputContracts = target ? target->inputs : importedInputs;
  SmallVector<Port> resultContracts = target ? target->resultContracts : importedResults;
  DictionaryAttr receiverSignature;
  if (receiver && !nativeQueue &&
      (!receiver->parameters.empty() || !receiver->typeArguments.empty())) {
    if (receiver->declaration) {
      receiverSignature = receiver->declaration->getAttrDictionary();
    } else {
      auto provider = llvm::find_if(modules, [&](const ModuleDecl &candidate) {
        return candidate.symbol == receiver->callee;
      });
      if (provider == modules.end())
        return error() << "Method receiver lacks its parameter signature";
      auto signature = moduleSignatureAttrs(*provider);
      if (failed(signature)) return failure();
      receiverSignature = *signature;
    }
    // Bind copies: separate instances must not rewrite the provider contract.
    for (auto *ports : {&inputContracts, &resultContracts})
      for (Port &port : *ports) {
        auto type = substitute(port.type, receiverSignature, receiver->parameters,
                               receiver->typeArguments);
        if (failed(type)) return failure();
        port.type = *type;
      }
  }
  ArrayRef<Port> inputs = inputContracts;
  SmallVector<StringRef> formalNames;
  for (const Port &port : inputs) formalNames.push_back(port.name);
  auto actuals = normalizeCallArguments(node, formalNames, error);
  if (failed(actuals)) return failure();
  llvm::StringSet<> writableOwners;
  llvm::StringSet<> writableFormals;
  SmallVector<Attribute> formalOwnerBindings;
  SmallVector<unsigned> deferredReferences;
  for (unsigned index : proposalInputs) {
    auto actual = (*actuals)[index];
    if (actual.kind() != "Name" || !activeSourceEffects->states) continue;
    auto state = activeSourceEffects->states->find(actual.string("id"));
    if (state == activeSourceEffects->states->end()) {
      std::string intentName = ("$intent." + actual.string("id")).str();
      if (!values.contains(intentName) || !activeSourceEffects->callable) continue;
      if (!writableFormals.insert(actual.string("id")).second)
        return error() << "overlapping writable owner aliases";
      auto &callerInputs = activeSourceEffects->callable->inputs;
      auto formal = llvm::find_if(callerInputs, [&](const Port &port) {
        return port.name == actual.string("id");
      });
      if (formal == callerInputs.end()) return error() << "forwarded formal lacks its caller contract";
      deferredReferences.push_back(index);
      formalOwnerBindings.push_back(at.getDictionaryAttr(
          {at.getNamedAttr("formal", at.getI64IntegerAttr(index)),
           at.getNamedAttr("caller_formal", at.getI64IntegerAttr(std::distance(callerInputs.begin(), formal)))}));
      continue;
    }
    if (!writableOwners.insert(state->second.name).second)
      return error() << "overlapping writable owner aliases";
    const Port &contract = inputs[index];
    auto boundary = ownerBoundary(state->second);
    auto equivalent = contract.type ? equivalentBoundaryTypes(boundary.contract().type, contract.type,
                                               at.getBlock()->getParentOp()) : FailureOr<bool>(true);
    if (contract.type && (failed(equivalent) || !*equivalent ||
        boundary.contract().sourceKind != contract.sourceKind ||
        boundary.contract().fixedBits != contract.fixedBits))
      return error() << "writable Rule owner actual requires its exact declared type and kind";
    deferredReferences.push_back(index);
    formalOwnerBindings.push_back(at.getDictionaryAttr(
        {at.getNamedAttr("formal", at.getI64IntegerAttr(index)),
         at.getNamedAttr("state", at.getStringAttr(state->second.name))}));
  }
  // Private local owner specializations omit D/E suffixes, but their owner
  // reference inputs still use the same call-entry read ordering.
  if (target)
    for (auto [index, port] : llvm::enumerate(inputs))
      if (target->stateFormals.contains(port.name))
        deferredReferences.push_back(index);
  auto arguments = bindCallableArguments(node, inputs, at, owner, values, instances,
                                         deferredReferences);
  if (failed(arguments)) return failure();
  if (target && target->syntax.marker == MarkerKind::Rule && !receiver && !relative) {
    SourceCallableDecl specialized = *target;
    for (auto [index, port] : llvm::enumerate(specialized.inputs)) {
      auto actual = (*actuals)[index];
      auto binding = inferredBoundary(port.name, (*arguments)[index], actual, true);
      bool ownerActual = false;
      if (actual.kind() == "Name" && activeSourceEffects->states) {
        auto state = activeSourceEffects->states->find(actual.string("id"));
        if (state != activeSourceEffects->states->end()) {
          binding = ownerBoundary(state->second);
          ownerActual = true;
          if (specialized.assignedFormals.contains(port.name))
            specialized.stateFormals[port.name] = state->second.name;
        }
      }
      auto bound = bindRuleFormal(port.node, actual, (*arguments)[index], binding,
                                   ownerActual, at, owner);
      if (failed(bound)) return failure();
      if (!port.type) {
        auto formalNode = port.node;
        port = bound->boundary.contract();
        port.name = bound->name;
        port.node = formalNode;
      }
      (*arguments)[index] = bound->value;
    }
    if (specialized.inferredSignature || !specialized.stateFormals.empty()) {
      if (!activeSourceEffects->specialize)
        return error() << "Rule actual specialization lacks its lexical worklist";
      if (activeSourceEffects->callable) {
        const auto &caller = *activeSourceEffects->callable;
        if (sameSourceSite(caller.declaration, specialized.declaration) ||
            llvm::is_contained(caller.specializationAncestry, specialized.declaration.value))
          return error() << "recursive Rule calls are unsupported";
        specialized.specializationAncestry = caller.specializationAncestry;
        specialized.specializationAncestry.push_back(caller.declaration.value);
      }
      specialized.actualFacts.assign(arguments->begin(), arguments->end());
      SmallVector<Type> parameterTypes;
      for (const Port &port : specialized.inputs) parameterTypes.push_back(port.type);
      specialized.type = FunctionType::get(b.getContext(), parameterTypes, specialized.results);
      auto resolved = (*activeSourceEffects->specialize)(methodName, specialized);
      if (failed(resolved)) return failure();
      specializedMethodName = *resolved;
      methodName = specializedMethodName;
      target = &activeSourceEffects->methods->find(methodName)->second;
      inputContracts = target->inputs;
      resultContracts = target->resultContracts;
      inputs = inputContracts;
      llvm::erase_if(proposalInputs, [&](unsigned index) {
        return target->stateFormals.contains(inputs[index].name);
      });
      llvm::erase_if(formalOwnerBindings, [&](Attribute raw) {
        unsigned index = cast<DictionaryAttr>(raw).getAs<IntegerAttr>("formal").getInt();
        return !llvm::is_contained(proposalInputs, index);
      });
    }
  }
  SmallVector<Type> physicalResults = target ? target->results : importedResultTypes;
  if (receiverSignature)
    for (Type &type : physicalResults) {
      auto resolved = substitute(type, receiverSignature, receiver->parameters,
                                 receiver->typeArguments);
      if (failed(resolved)) return failure();
      type = *resolved;
    }
  if (target)
    for (unsigned index : proposalInputs) {
      physicalResults.push_back(inputs[index].type);
      physicalResults.push_back(internalBits(1, target->declaration, moduleSymbol));
    }
  size_t publicResults = physicalResults.size() - 2 * proposalInputs.size();
  bool tupleResult = target ? target->returnShape == ReturnShape::Tuple ||
                                 (target->returnShape == ReturnShape::Mapping && target->results.size() != 1)
                            : imported ? imported->getReturnForm().getValue() == "tuple"
                                       : false;
  if (tupleCall && tupleResult != *tupleCall)
    return error() << (tupleResult ? "tuple Method call requires direct Tuple unpacking"
                                  : "single Method result cannot be Tuple-unpacked");
  auto enabled = trueValue(node, at, owner);
  if (failed(enabled))
    return failure();
  auto nested = FlatSymbolRefAttr::get(b.getContext(), methodName);
  auto callee =
      SymbolRefAttr::get(b.getContext(), moduleSymbol.getValue(), {nested});
  auto operation = createOp(
      at, node.location(b.getContext(), source.path),
      ac::SourceMethodCallOp::getOperationName(), SmallVector<Value>{*enabled},
      physicalResults,
      {at.getNamedAttr("callee", callee),
       at.getNamedAttr("instance_path", at.getArrayAttr(path)),
       at.getNamedAttr("occurrence", sourceOccurrence(at, owner, node)),
       at.getNamedAttr("ac.location", sourceSpan(at, source.path, node))});
  if (reference) operation->setAttr("ac.reference", reference);
  if (relative) {
    operation->setAttr("receiver_kind", at.getStringAttr("reference"));
    operation->setAttr("ancestor_depth", at.getI64IntegerAttr(relative->ancestorDepth));
  }
  operation->insertOperands(1, *arguments);
  if (!formalOwnerBindings.empty())
    operation->setAttr("ac.formal_owner_bindings", at.getArrayAttr(formalOwnerBindings));
  for (auto [result, contract] :
       llvm::zip(operation->getResults(), resultContracts)) {
    remember(result, contract.sourceKind);
    if (contract.fixedBits)
      fixedValues.insert(result);
  }
  for (auto [ordinal, index] : llvm::enumerate(proposalInputs)) {
    auto actual = (*actuals)[index];
    if (actual.kind() != "Name") continue;
    Value data = operation->getResult(publicResults + 2 * ordinal);
    Value intent = operation->getResult(publicResults + 2 * ordinal + 1);
    remember(data, inputs[index].sourceKind);
    if (inputs[index].fixedBits) fixedValues.insert(data);
    remember(intent, ac::detail::ValueKind::Boolean);
    fixedValues.erase(intent);
    std::string intentName = ("$intent." + actual.string("id")).str();
    if (Value prior = values.lookup(intentName)) {
      // A lexical Rule formal is an ordinary SSA snapshot until the outer
      // invocation binds its proposal to an actual physical owner.
      Value previous = values.lookup(actual.string("id"));
      auto selected = select(intent, data, previous, node, at, owner);
      if (failed(selected)) return failure();
      values[intentName] = createOp(at, node.location(b.getContext(), source.path),
          ac::BitsBinaryOp::getOperationName(), {prior, intent}, {prior.getType()},
          {at.getNamedAttr("opcode", at.getStringAttr("or"))})->getResult(0);
      remember(values.lookup(intentName), ac::detail::ValueKind::Boolean);
      auto &callerInputs = activeSourceEffects->callable->inputs;
      auto formal = llvm::find_if(callerInputs, [&](const Port &port) {
        return port.name == actual.string("id");
      });
      if (formal == callerInputs.end()) return error() << "forwarded proposal lacks its caller formal";
      Value snapshot =
          createOp(
              at, node.location(b.getContext(), source.path), "ac.formal.write",
              {data, intent, *selected, previous}, {previous.getType()},
              {at.getNamedAttr("formal", at.getI64IntegerAttr(std::distance(
                                             callerInputs.begin(), formal))),
               at.getNamedAttr("selectors", at.getArrayAttr({})),
               at.getNamedAttr("operandSegmentSizes",
                               at.getDenseI32ArrayAttr({1, 1, 1, 0, 1})),
               at.getNamedAttr("occurrence", sourceOccurrence(at, owner, node)),
               at.getNamedAttr("ac.location",
                               sourceSpan(at, source.path, node))})
              ->getResult(0);
      remember(snapshot, formal->sourceKind);
      if (formal->fixedBits) fixedValues.insert(snapshot);
      values[actual.string("id")] = snapshot;
      continue;
    }
    if (!activeSourceEffects->states) continue;
    auto state = activeSourceEffects->states->find(actual.string("id"));
    if (state == activeSourceEffects->states->end()) continue;
    createOp(at, node.location(b.getContext(), source.path),
             ac::SourceStateWriteOp::getOperationName(), {intent, data}, {},
             {at.getNamedAttr("state", at.getStringAttr(state->second.name)),
              at.getNamedAttr("selectors", at.getArrayAttr({})),
              at.getNamedAttr("occurrence", sourceOccurrence(at, owner, node))});
  }
  return SmallVector<Value>(operation->getResults().take_front(publicResults));
}

FailureOr<std::optional<Value>> Importer::sourceEffectExpression(
    const AstNode &node, OpBuilder &at, FlatSymbolRefAttr owner,
    llvm::StringMap<Value> &values, llvm::StringMap<Instance *> &instances) {
  if (!activeSourceEffects)
    return std::optional<Value>();
  if (node.kind() == "Name" && !queryBound(node.string("id")) &&
      activeSourceEffects->states) {
    auto found = activeSourceEffects->states->find(node.string("id"));
    if (found != activeSourceEffects->states->end()) {
      if (structuredSource) {
        Value handle = values.lookup(node.string("id"));
        if (!handle || !isa<ac::StateType>(handle.getType()))
          handle = found->second.op->getResult(0);
        auto read = createOp(
            at, node.location(b.getContext(), source.path), "sac.load", {handle},
            TypeRange{found->second.type}, {});
        rememberState(read->getResult(0), found->second);
        return std::optional<Value>(read->getResult(0));
      }
      auto path = trueValue(node, at, owner);
      if (failed(path))
        return failure();
      auto read = createOp(
          at, node.location(b.getContext(), source.path),
          ac::SourceStateReadOp::getOperationName(), {*path},
          TypeRange{found->second.type},
          {at.getNamedAttr("state", at.getStringAttr(found->second.name)),
           at.getNamedAttr("selectors", at.getArrayAttr({})),
           at.getNamedAttr("occurrence", sourceOccurrence(at, owner, node))});
      rememberState(read->getResult(0), found->second);
      return std::optional<Value>(read->getResult(0));
    }
  }
  bool methodCall = false;
  if (node.kind() == "Call") {
    AstNode function = node.child("func");
    methodCall = function.kind() == "Name" && activeSourceEffects->methods &&
                 activeSourceEffects->methods->contains(function.string("id"));
    if (function.kind() == "Attribute" && function.child("value").kind() == "Name") {
      StringRef receiver = function.child("value").string("id");
      methodCall |= instances.contains(receiver);
      if (activeSourceEffects->module) {
        auto references = staticInstanceReferences.find(activeSourceEffects->module->symbol.getValue());
        methodCall |= references != staticInstanceReferences.end() &&
                      references->second.contains(receiver);
      }
    }
  }
  if (!methodCall)
    return std::optional<Value>();
  auto results = sourceMethodCall(node, at, owner, values, instances);
  if (failed(results))
    return failure();
  if (results->size() != 1)
    return error() << "Method expression requires exactly one result";
  return std::optional<Value>(results->front());
}
