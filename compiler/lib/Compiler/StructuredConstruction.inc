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
auto emitSite = [&](auto &&self, OpBuilder &dst, const AstNode &stmt) -> LogicalResult {
  if (stmt.kind() == "Pass")
    return success();
  auto &site = construction.sites.find(stmt.value)->second;
  auto loc = location(stmt);
  bool loop = stmt.kind() == "For";
  if (!loop && stmt.kind() != "If") {
    SmallVector<Value> values;
    for (auto name : site.outputs) {
      auto value = moduleValues.lookup(name.getValue());
      if (!value)
        return mlir::emitError(loc) << "unbound construction template: " << name;
      values.push_back(value);
    }
    createOp(dst, loc, "ac.source.static_bind", values, {},
             {b.getNamedAttr("active", b.getDenseI32ArrayAttr(site.active)),
              b.getNamedAttr("targets", site.targets),
              b.getNamedAttr("expression", site.expression)});
    return success();
  }
  Operation *op = loop
      ? createOp(dst, loc, "ac.source.static_for", {}, {},
                 {b.getNamedAttr("index", stmt.child("target").get("id")),
                  b.getNamedAttr("count", b.getI64IntegerAttr(site.count)),
                  b.getNamedAttr("iter_args", site.carry)}, 1)
      : createOp(dst, loc, "ac.source.static_if", {}, {},
                 {b.getNamedAttr("condition", site.expression)}, 2);
  for (auto [i, region] : llvm::enumerate(op->getRegions())) {
    StringRef key = i ? "orelse" : "body";
    auto &block = region.emplaceBlock();
    auto inner = OpBuilder::atBlockEnd(&block);
    for (size_t j = 0; j < stmt.array(key).size(); ++j)
      if (failed(self(self, inner, stmt.item(key, j))))
        return failure();
    SmallVector<Attribute> names;
    if (loop)
      for (auto pair : site.carry)
        names.push_back(cast<ArrayAttr>(pair)[0]);
    createOp(inner, loc, "ac.source.static_yield", {}, {},
             {b.getNamedAttr("names", b.getArrayAttr(names))});
  }
  return success();
};
for (const auto &site : construction.roots)
  if (failed(emitSite(emitSite, at, site)))
    return failure();
