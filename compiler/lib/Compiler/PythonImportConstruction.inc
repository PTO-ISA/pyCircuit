// SPDX-License-Identifier: BSD-3-Clause
// Evaluate only the construction language. Visiting a coordinate records
// endpoint identities and scalar values; it never copies a hardware statement.
Location loc(const AstNode &node) {
  return node.location(b.getContext(), imp.source.path);
}

bool isInteger(const AstNode &node) {
  if (node.kind() == "Name" && environment.contains(node.string("id")))
    return true;
  if (node.kind() == "BinOp")
    return isInteger(node.child("left")) && isInteger(node.child("right"));
  return closed(node);
}

FailureOr<ac::MathIntAttr> scalar(const AstNode &node) {
  if (node.kind() == "Name")
    if (auto value = environment.lookup(node.string("id")))
      return value;
  if (node.kind() != "BinOp") {
    if (auto value = literals.lookup(node.value))
      return value;
    if (!closed(node))
      return error(node) << "static construction requires a closed Integer";
    auto result = integer(node);
    if (failed(result))
      return failure();
    literals[node.value] = *result;
    return *result;
  }
  auto a = scalar(node.child("left"));
  auto c = scalar(node.child("right"));
  if (failed(a) || failed(c))
    return failure();
  StringRef code = llvm::StringSwitch<StringRef>(node.child("op").kind())
      .Case("Add", "add").Case("Sub", "sub").Case("Mult", "mul")
      .Case("FloorDiv", "floordiv").Case("Mod", "mod")
      .Case("LShift", "shl").Case("RShift", "shr")
      .Case("BitAnd", "and_bits").Case("BitOr", "or_bits")
      .Case("BitXor", "xor_bits").Default("");
  auto value = construction.binary(loc(node), code, *a, *c);
  if (failed(value))
    return failure();
  return cast<ac::MathIntAttr>(*value);
}

LogicalResult collectAccess(const AstNode &node, bool target,
                            StaticModuleGraph::Site &site) {
  auto name = node.child("value").string("id");
  auto &array = arrays.find(name)->second;
  if (position <= array.declaration)
    return error(node) << "declare ac.array before use";
  auto number = scalar(node.child("slice"));
  if (failed(number))
    return failure();
  auto index = construction.integer(loc(node), *number);
  if (failed(index))
    return failure();
  if (*index >= array.count)
    return error(node) << "ac.array index out of range: " << name << "[" << *index << "]";
  auto &graph = *decl.graph;
  auto key = std::make_pair(b.getStringAttr(name), *index);
  if (target) {
    auto &id = destinations[node.value];
    if (!id) {
      id = fresh(name, destinations.size() - 1);
      graph.elementTypes.try_emplace(id.getValue(), array.type);
      site.outputs.push_back(id);
    }
    auto lane = int32_t(site.active.size() - 1);
    if (!graph.drivers.try_emplace(key, StaticModuleGraph::Driver{id, lane}).second)
      return error(node) << "duplicate ac.array binding: " << name << "[" << *index << "]";
  } else {
    auto &read = graph.accesses[node.value];
    if (!read.name) {
      read.name = fresh("static_input", graph.accesses.size() - 1);
      read.type = array.type;
      read.site = node;
    }
    read.keys.push_back(key);
  }
  return success();
}

LogicalResult collect(const AstNode &node, bool target,
                      StaticModuleGraph::Site &site) {
  if (node.kind() == "FunctionDef" || node.kind() == "ClassDef")
    return success();
  if (node.kind() == "Subscript" && node.child("value").kind() == "Name" &&
      arrays.contains(node.child("value").string("id")))
    return collectAccess(node, target, site);
  if (!target && (node.kind() == "BinOp" || (node.kind() == "Name" && environment.contains(node.string("id")))) &&
      isInteger(node) && (!axes.empty() || environment.contains(node.string("id")))) {
    auto value = scalar(node);
    if (failed(value))
      return failure();
    constants[node.value].push_back(*value);
    return success();
  }
  if (target && node.kind() == "Name" && !axes.empty() && site.active.size() == 1)
    site.outputs.push_back(b.getStringAttr(node.string("id")));
  for (auto attr : node.fields()) {
    auto field = attr.getName().getValue();
    bool lhs = (node.kind() == "Assign" && field == "targets") ||
               (target && node.kind() == "Tuple" && field == "elts");
    if (auto nested = dyn_cast<DictionaryAttr>(attr.getValue())) {
      if (nested.getAs<StringAttr>("kind") && failed(collect(node.child(field), lhs, site)))
        return failure();
    } else if (auto list = dyn_cast<ArrayAttr>(attr.getValue())) {
      for (auto [i, item] : llvm::enumerate(list))
        if (auto nested = dyn_cast<DictionaryAttr>(item);
            nested && nested.getAs<StringAttr>("kind") &&
            failed(collect(node.item(field, i), lhs, site)))
          return failure();
    }
  }
  return success();
}

LogicalResult recordStatement(const AstNode &stmt) {
  auto &site = decl.graph->sites[stmt.value];
  unsigned coordinate = 0;
  for (auto [axis, index] : llvm::zip(axes, construction.coordinates()))
    coordinate = coordinate * axis + index;
  site.active.push_back(coordinate);
  if (stmt.kind() == "Assign" && stmt.array("targets").size() == 1) {
    auto target = stmt.item("targets", 0);
    auto rhs = stmt.child("value");
    if (target.kind() == "Name") {
      StringRef name = target.string("id");
      if (isInteger(rhs)) {
        auto value = scalar(rhs);
        if (failed(value))
          return failure();
        environment[name] = *value;
        site.integer = true;
        return success();
      }
      environment.erase(name);
    }
  }
  return collect(stmt, false, site);
}

LogicalResult visitBody(const AstNode &parent, StringRef field) {
  for (size_t i = 0; i < parent.array(field).size(); ++i) {
    auto stmt = parent.item(field, i);
    if (stmt.kind() == "Pass")
      continue;
    if (stmt.kind() == "For") {
      if (failed(visitLoop(stmt)))
        return failure();
    } else if (stmt.kind() == "If") {
      auto test = condition(stmt.child("test"));
      if (failed(test) ||
          failed(construction.branch(loc(stmt), b.getBoolAttr(*test), [&](bool selected) {
            return visitBody(stmt, selected ? "body" : "orelse");
          })))
        return failure();
    } else if (failed(recordStatement(stmt))) {
      return failure();
    }
  }
  return success();
}

LogicalResult visitLoop(const AstNode &loop) {
  auto count = trips.lookup(loop.value);
  auto index = loop.child("target").string("id");
  axes.push_back(count);
  auto pop = llvm::scope_exit([&] { axes.pop_back(); environment.erase(index); });
  auto &site = decl.graph->sites[loop.value];
  site.count = count;
  if (!site.carry) {
    SmallVector<StringRef> names;
    for (auto &entry : environment)
      if (assigned.contains(entry.first()))
        names.push_back(entry.first());
    llvm::sort(names);
    SmallVector<Attribute> inputs;
    for (StringRef name : names)
      inputs.push_back(b.getArrayAttr({b.getStringAttr(name), environment.lookup(name)}));
    site.carry = b.getArrayAttr(inputs);
  }
  return construction.forRange(loc(loop), count, [&](uint64_t ordinal) {
    environment[index] = construction.literal(b.getContext(), ordinal);
    return visitBody(loop, "body");
  });
}

// Lower an authored call exactly once, after all effective coordinates are
// known. A literal uses the largest lane as the contextual width witness.
LogicalResult templates(const AstNode &node, StringRef key) {
  for (size_t i = 0; i < node.array(key).size(); ++i) {
    auto stmt = node.item(key, i);
    auto &site = decl.graph->sites[stmt.value];
    if (stmt.kind() == "Pass")
      continue;
    if (stmt.kind() == "For") {
      site.count = trips.lookup(stmt.value);
      if (!site.carry)
        site.carry = b.getArrayAttr({});
      if (failed(templates(stmt, "body")))
        return failure();
    } else if (stmt.kind() == "If") {
      site.expression = describe(stmt.child("test"));
      if (failed(templates(stmt, "body")) || failed(templates(stmt, "orelse")))
        return failure();
    } else {
      SmallVector<Attribute> targets;
      if (failed(forEachAssignmentLeaf(stmt.item("targets", 0), [&](const AstNode &leaf) {
            targets.push_back(describe(leaf));
            return success();
          })))
        return failure();
      site.targets = b.getArrayAttr(targets);
      site.expression = describe(stmt.child("value"));
      if (site.active.empty() || site.integer)
        continue;
      auto lowered = rewrite(stmt);
      if (failed(lowered))
        return failure();
      decl.graph->statements.push_back({*lowered, {}});
    }
  }
  return success();
}

LogicalResult construct(const llvm::DenseSet<unsigned> &expansions) {
  compact = true;
  auto &graph = *decl.graph;
  graph.loops = b.getArrayAttr({});
  for (position = 0; position < decl.node.array("body").size(); ++position) {
    auto stmt = decl.node.item("body", position);
    if (stmt.kind() == "Assign" && arrayCall(stmt.child("value")))
      continue;
    if (expansions.contains(position)) {
      graph.roots.push_back(stmt);
      if (failed(planLoop(stmt, 1)) || failed(visitLoop(stmt)) ||
          failed(templates(stmt, "body")))
        return failure();
    } else {
      if (failed(recordStatement(stmt)))
        return failure();
      auto result = rewrite(stmt);
      if (failed(result))
        return failure();
      graph.statements.push_back({*result, {}});
    }
  }
  for (auto &[key, read] : graph.accesses)
    for (const auto &slot : read.keys)
      if (!graph.drivers.contains(slot))
        return error(read.site) << "undriven ac.array element: " << slot.first.getValue()
                                << "[" << slot.second << "]";
  return success();
}
