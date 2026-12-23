// Source authority is serialized once, after local domain inference. Imported
// call sites consume the registry's validated contract without provider source.
bool Importer::moduleCall(const AstNode &node) const {
  if (node.kind() != "Call")
    return false;
  auto binding = lookupBinding(node.child("func"));
  return binding && binding->category == BindingCategory::Module;
}
FailureOr<DictionaryAttr> Importer::sourceConstraint(const Port &port) {
  using ac::detail::ValueKind;
  StringRef kind;
  ac::SourceDomainAttr domain;
  if (port.sourceKind == ValueKind::Boolean) {
    kind = "boolean";
    domain = ac::SourceDomainAttr::get(
        b.getContext(),
        b.getDictionaryAttr({b.getNamedAttr("kind", b.getStringAttr("bool"))}));
  } else if (port.sourceKind == ValueKind::Integer) {
    kind = "integer";
    ac::HardwareAnalysis analysis(*body);
    auto width = analysis.getPackedWidth(port.type, {}, body->getOperation());
    if (failed(width))
      return failure();
    if (*width >= std::numeric_limits<unsigned>::max())
      return error() << "source Integer domain exceeds compiler representation "
                        "capacity";
    llvm::APInt upper(static_cast<unsigned>(*width) + 1, 1);
    upper <<= static_cast<unsigned>(*width);
    domain = ac::SourceDomainAttr::get(
        b.getContext(),
        b.getDictionaryAttr(
            {b.getNamedAttr("kind", b.getStringAttr("integer")),
             b.getNamedAttr("lower",
                            ac::MathIntAttr::get(b.getContext(),
                                                 llvm::APSInt::getUnsigned(0))),
             b.getNamedAttr("upper",
                            ac::MathIntAttr::get(b.getContext(),
                                                 llvm::APSInt(upper, true)))}));
  } else if (port.fixedBits && isa<ac::BitsType>(port.type))
    kind = "fixed_bits";
  else if (isa<ac::StructType, ac::EnumType>(port.type))
    kind = "nominal";
  else if (isa<ac::TableType>(port.type))
    kind = "table";
  else
    return error() << "source call input lacks authoritative source kind";
  SmallVector<NamedAttribute> fields{
      b.getNamedAttr("kind", b.getStringAttr("hardware")),
      b.getNamedAttr("type", TypeAttr::get(port.type)),
      b.getNamedAttr("source_kind", b.getStringAttr(kind))};
  if (domain)
    fields.push_back(b.getNamedAttr("domain", domain));
  return b.getDictionaryAttr(fields);
}
Port Importer::sourceCallPort(DictionaryAttr constraint, StringRef name,
                             const AstNode &callSite) const {
  StringRef kind = constraint.getAs<StringAttr>("source_kind").getValue();
  std::optional<ac::detail::ValueKind> sourceKind;
  if (kind == "boolean")
    sourceKind = ac::detail::ValueKind::Boolean;
  if (kind == "integer")
    sourceKind = ac::detail::ValueKind::Integer;
  return {name.str(), constraint.getAs<TypeAttr>("type").getValue(), callSite,
          sourceKind, kind == "fixed_bits"};
}

Port Importer::structFieldPort(DictionaryAttr field, const AstNode &site) const {
  StringRef name = field.getAs<StringAttr>("name").getValue();
  if (auto constraint = field.getAs<DictionaryAttr>("source_constraint"))
    return sourceCallPort(constraint, name, site);
  Type type = field.getAs<TypeAttr>("type").getValue();
  return {name.str(), type, site, std::nullopt, isa<ac::BitsType>(type)};
}

void Importer::rememberStructField(Value value, DictionaryAttr field,
                                   const AstNode &site) {
  Port port = structFieldPort(field, site);
  remember(value, port.sourceKind);
  if (port.fixedBits)
    fixedValues.insert(value);
  else
    fixedValues.erase(value);
}

FailureOr<Value> Importer::structFieldZero(DictionaryAttr field,
                                          const AstNode &site, OpBuilder &at,
                                          FlatSymbolRefAttr symbol) {
  auto value = constant(field.getAs<TypeAttr>("type").getValue(), 0, site, at,
                        symbol);
  if (succeeded(value) && field.get("source_constraint")) {
    fixedValues.erase(*value);
    remember(*value, ac::detail::ValueKind::Boolean, {}, b.getBoolAttr(false));
  }
  return value;
}

bool Importer::methodOwner(const AstNode &function) const {
  if (function.kind() == "Name" &&
      methodOwnerNames.contains(function.string("id")) &&
      !lexicallyShadowed(function, function.string("id"))) {
    auto found = local.find(function.string("id"));
    if (found != local.end() && modules[found->second].sourceInputCount == 0 &&
        modules[found->second].outputs.empty()) return true;
  }
  if (function.kind() == "Name" &&
      !lexicallyShadowed(function, function.string("id"))) {
    auto target = local.find(function.string("id"));
    auto rules = callableRuleNames.find(function.string("id"));
    if (target != local.end() && rules != callableRuleNames.end() &&
        !rules->second.empty()) {
      const ModuleDecl &decl = modules[target->second];
      if (decl.transactionEffects && decl.sourceInputCount == 0 &&
          decl.outputs.empty() && !decl.system)
        return true;
    }
  }
  return false;
}

// Reconstruct authored positional order without materializing reference values
// as hardware SSA operands. Static integer/type arguments remain keyword-only.
FailureOr<SmallVector<AstNode>> Importer::moduleActuals(
    DictionaryAttr signature, const AstNode &call) {
  auto data = signature.getAs<ArrayAttr>("ac.parameters");
  auto refs = signature.getAs<ArrayAttr>("ac.reference_parameters");
  size_t count = (data ? data.size() : 0) + (refs ? refs.size() : 0);
  SmallVector<StringRef> names(count);
  for (Attribute raw : refs ? refs : b.getArrayAttr({})) {
    auto row = cast<DictionaryAttr>(raw);
    unsigned position = row.getAs<IntegerAttr>("position").getInt();
    if (position >= count || !names[position].empty())
      return error() << "invalid module reference formal position";
    names[position] = row.getAs<StringAttr>("name").getValue();
  }
  unsigned position = 0;
  for (Attribute raw : data ? data : b.getArrayAttr({})) {
    while (position < count && !names[position].empty()) ++position;
    names[position++] = cast<DictionaryAttr>(raw).getAs<StringAttr>("name").getValue();
  }
  SmallVector<AstNode> actuals(count);
  if (call.array("args").size() > count)
    return error() << "too many direct module arguments";
  for (size_t i = 0; i < call.array("args").size(); ++i)
    actuals[i] = call.item("args", i);
  for (size_t i = 0; i < call.array("keywords").size(); ++i) {
    auto kw = call.item("keywords", i);
    auto name = dyn_cast_or_null<StringAttr>(kw.get("arg"));
    if (!name) return error() << "module calls do not admit **kwargs";
    auto found = llvm::find(names, name.getValue());
    if (found == names.end()) {
      bool staticFormal = false;
      for (Attribute raw : signature.getAs<ArrayAttr>("parameters"))
        staticFormal |= cast<DictionaryAttr>(raw).getAs<StringAttr>("name") == name;
      for (Attribute raw : signature.getAs<ArrayAttr>("type_parameters"))
        staticFormal |= raw == name;
      if (staticFormal) continue;
      return error() << "unknown direct module argument";
    }
    unsigned index = std::distance(names.begin(), found);
    if (actuals[index]) return error() << "repeated direct module argument";
    actuals[index] = kw.child("value");
  }
  for (auto [index, actual] : llvm::enumerate(actuals))
    if (!actual || actual.kind() == "Starred")
      return error() << "missing or unsupported direct module argument for parameter '"
                     << names[index] << "'";
  return actuals;
}
