// SPDX-License-Identifier: BSD-3-Clause
// Close the endpoint map after all actual arguments have been typed. Template
// bodies are shared by all coordinates of one syntactic binding. The region
// references these bodies by SSA so renaming cannot invalidate a connection.
auto &construction = *decl.graph;
auto location = [&](const AstNode &n) { return n.location(b.getContext(), source.path); };
for (auto &entry : construction.sites) {
  auto &site = entry.second;
  if (site.outputs.size() != 1 || !site.expression ||
      site.expression.empty() || site.expression[0] != b.getStringAttr("name"))
    continue;
  // A scalar outside the loop (e.g. an idle packet) remains a broadcast.
  auto &v = moduleValues[site.outputs.front().getValue()];
  if (!v)
    return error() << "unresolved construction output";
  SmallVector<int32_t> zeros(site.active.size(), 0);
  v = indexedValue(at, v.getLoc(), v.getType(), "select", {v}, zeros, zeros);
}
for (auto &[key, read] : construction.accesses) {
  SmallVector<Value> drivers;
  SmallVector<int32_t> sources, indices;
  llvm::DenseMap<Value, unsigned> ids;
  for (const auto &slot : read.keys) {
    auto driver = construction.drivers.lookup(slot);
    Value value = moduleValues.lookup(driver.name.getValue());
    if (!value)
      return mlir::emitError(location(read.site)) << "unresolved static driver";
    auto [it, first] = ids.try_emplace(value, drivers.size());
    if (first)
      drivers.push_back(value);
    sources.push_back(it->second);
    indices.push_back(driver.lane);
  }
  auto op = moduleValues.lookup(read.name.getValue()).getDefiningOp();
  op->setOperands(drivers);
  op->setAttr("sources", b.getDenseI32ArrayAttr(sources));
  op->setAttr("indices", b.getDenseI32ArrayAttr(indices));
}
// Keep construction integers in their own lexical SSA scope. Captured
// hardware endpoints precede the named integer operands on a static_bind.
// A branch joins the versions of the same variables on both paths.
using Scope = llvm::MapVector<StringAttr, Value>;
auto emitSite = [&](auto &&self, OpBuilder &dst, const AstNode &stmt,
                    Scope &scope, bool root = false) -> LogicalResult {
  if (stmt.kind() == "Pass")
    return success();
  auto &site = construction.sites.find(stmt.value)->second;
  auto loc = location(stmt);
  bool loop = stmt.kind() == "For";
  bool binding = !loop && stmt.kind() != "If";
  SmallVector<Value> values;
  SmallVector<Attribute> names;
  if (binding) {
    for (auto name : site.outputs) {
      auto value = moduleValues.lookup(name.getValue());
      if (!value)
        return mlir::emitError(loc) << "unbound construction template: " << name;
      values.push_back(value);
    }
  }
  if (loop) {
    for (Attribute pair : site.carry) {
      auto name = cast<StringAttr>(cast<ArrayAttr>(pair)[0]);
      names.push_back(name);
      if (!root) {
        auto value = scope.lookup(name);
        if (!value)
          return mlir::emitError(loc) << "missing incoming construction integer " << name;
        values.push_back(value);
      }
    }
  } else {
    for (auto [name, value] : scope) {
      names.push_back(name);
      values.push_back(value);
    }
  }
  if (binding) {
    SmallVector<Type> results;
    if (site.integer)
      results.push_back(b.getI64Type());
    auto *op = createOp(dst, loc, "ac.source.static_bind", values, results,
                        {b.getNamedAttr("active", b.getDenseI32ArrayAttr(site.active)),
                         b.getNamedAttr("targets", site.targets),
                         b.getNamedAttr("expression", site.expression),
                         b.getNamedAttr("names", b.getArrayAttr(names))});
    if (site.integer)
      scope[cast<StringAttr>(cast<ArrayAttr>(site.targets[0])[1])] = op->getResult(0);
    return success();
  }
  SmallVector<Type> types(values.size(), b.getI64Type());
  Operation *op = loop
      ? createOp(dst, loc, "ac.source.static_for", values, types,
                 {b.getNamedAttr("index", stmt.child("target").get("id")),
                  b.getNamedAttr("count", b.getI64IntegerAttr(site.count)),
                  b.getNamedAttr("iter_args", site.carry)}, 1)
      : createOp(dst, loc, "ac.source.static_if", values, types,
                 {b.getNamedAttr("condition", site.expression),
                  b.getNamedAttr("names", b.getArrayAttr(names))}, 2);
  for (auto [i, region] : llvm::enumerate(op->getRegions())) {
    StringRef key = i ? "orelse" : "body";
    auto &block = region.emplaceBlock();
    Scope local(scope);
    if (loop) {
      local[cast<StringAttr>(stmt.child("target").get("id"))] =
          block.addArgument(b.getI64Type(), loc);
      for (auto name : names)
        local[cast<StringAttr>(name)] = block.addArgument(b.getI64Type(), loc);
    }
    auto inner = OpBuilder::atBlockEnd(&block);
    for (size_t j = 0; j < stmt.array(key).size(); ++j)
      if (failed(self(self, inner, stmt.item(key, j), local, false)))
        return failure();
    SmallVector<Value> outputs;
    for (auto name : names)
      outputs.push_back(local.lookup(cast<StringAttr>(name)));
    createOp(inner, loc, "ac.source.static_yield", outputs, {},
             {b.getNamedAttr("names", b.getArrayAttr(names))});
  }
  for (auto [name, value] : llvm::zip(names, op->getResults()))
    scope[cast<StringAttr>(name)] = value;
  return success();
};
for (const auto &site : construction.roots) {
  Scope scope;
  if (failed(emitSite(emitSite, at, site, scope, true)))
    return failure();
}
