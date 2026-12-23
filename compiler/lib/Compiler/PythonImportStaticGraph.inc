// SPDX-License-Identifier: BSD-3-Clause
// Elaborate the Module graph, leaving the captured AST and all ordered
// Rule/Method bodies alone. A slot is a name for a wire, never a state owner.
class Importer::StaticGraphBuilder {
  Importer &imp;
  ModuleDecl &decl;
  OpBuilder &b;
  struct Array {
    Type type;
    uint64_t count;
    unsigned declaration;
    llvm::DenseMap<uint64_t, StringAttr> slots;
  };
  llvm::StringMap<Array> arrays;
  llvm::StringSet<> reserved;
  llvm::StringSet<> owners, assigned;
  llvm::StringSet<> driven;
  llvm::MapVector<StringAttr, AstNode> reads;
  llvm::StringMap<StringAttr> locals;
  SmallVector<Attribute> loops;
  SourceWalkSummary work;
  unsigned position = 0;
  llvm::StringMap<StringAttr> indices, integers;
  SmallVector<DictionaryAttr, 2> frames;
  llvm::DenseMap<DictionaryAttr, uint64_t> loopNodes, trips;
  std::optional<analysis::ConstructionQueries> hardware;
  analysis::ConstructionContext construction;
  llvm::DenseMap<DictionaryAttr, SmallVector<Attribute>> constants;
  llvm::DenseMap<DictionaryAttr, StringAttr> destinations;
  llvm::StringMap<ac::MathIntAttr> environment;
  llvm::DenseMap<DictionaryAttr, ac::MathIntAttr> literals;
  SmallVector<unsigned> axes;
  bool compact = false;

  InFlightDiagnostic error(const AstNode &site) {
    return mlir::emitError(site.location(b.getContext(), imp.source.path));
  }

  bool arrayCall(const AstNode &node) {
    auto fn = node.child("func");
    return node.kind() == "Call" && fn.kind() == "Subscript" &&
           imp.intrinsic(fn.child("value"), "array");
  }

  bool protectedName(StringRef name) const {
    return owners.contains(name) || imp.names.contains(name) ||
           imp.structs.contains(name) || imp.enums.contains(name) ||
           imp.behavioralRules.contains(name) ||
           llvm::is_contained(sourceGrammarBindings, name);
  }

  // The ordinary closed-Integer evaluator also handles imported constants
  // and arithmetic on an already substituted induction variable.
  FailureOr<ac::MathIntAttr> integer(const AstNode &site) {
    auto expr = imp.staticExpr(site, decl.symbol, nullptr, false);
    if (failed(expr))
      return failure();
    // The package is immutable during construction. Build its symbol index
    // lazily, once for all the loops and slots in this Module.
    if (!hardware)
      hardware.emplace(*imp.body->getBody());
    auto raw = hardware->resolveStatic(*expr, {}, imp.body->getOperation());
    if (failed(raw))
      return failure();
    auto value = dyn_cast<ac::MathIntAttr>(raw->value);
    if (!value)
      return error(site) << "static construction requires a closed Integer";
    return value;
  }

  FailureOr<uint64_t> number(const AstNode &site) {
    auto value = integer(site);
    if (failed(value))
      return failure();
    uint64_t result;
    if (value->getCanonicalValue().getAsInteger(10, result) ||
        result > INT64_MAX)
      return error(site) << "static construction requires a nonnegative Integer";
    return result;
  }

  LogicalResult declare(const AstNode &stmt, const AstNode &call) {
    auto target = stmt.item("targets", 0);
    if (stmt.array("targets").size() != 1 || target.kind() != "Name" ||
        call.array("args").size() != 1 || !call.array("keywords").empty())
      return error(stmt) << "expected name = ac.array[T](length)";
    StringRef name = target.string("id");
    if (protectedName(name))
      return error(target) << "ac.array shadows an existing binding: " << name;
    auto type = imp.portType(call.child("func").child("slice"), decl.symbol);
    if (failed(type))
      return failure();
    auto count = number(call.item("args", 0));
    if (failed(count))
      return failure();
    if (!arrays.try_emplace(name, Array{*type, *count, position, {}}).second)
      return error(target) << "duplicate ac.array declaration: " << name;
    return success();
  }

  StringAttr fresh(StringRef name, uint64_t i) {
    auto stem = (Twine(name) + "_" + Twine(i)).str();
    std::string candidate = stem;
    for (unsigned suffix = 1; reserved.contains(candidate) ||
                              imp.names.contains(candidate); ++suffix)
      candidate = (Twine(stem) + "__" + Twine(suffix)).str();
    reserved.insert(candidate);
    return b.getStringAttr(candidate);
  }

  // Retain the source path and span. Only the view handed to the existing
  // expression and instance builders has its binder/slot references lowered.
  AstNode replace(AstNode node, StringRef kind, DictionaryAttr fields) {
    NamedAttrList attrs(node.value);
    attrs.set("kind", b.getStringAttr(kind));
    attrs.set("fields", fields);
    node.value = attrs.getDictionary(b.getContext());
    return node;
  }

  AstNode asName(const AstNode &node, StringAttr id) {
    // Graph binding uses Load/Store to distinguish a forward input from
    // the output it refers to.
    SmallVector<NamedAttribute> fields{b.getNamedAttr("id", id)};
    if (auto context = node.get("ctx"))
      fields.push_back(b.getNamedAttr("ctx", context));
    return replace(node, "Name", b.getDictionaryAttr(fields));
  }

  AstNode asInteger(const AstNode &node, StringAttr value) {
    auto literal = b.getDictionaryAttr({b.getNamedAttr("integer", value)});
    return replace(node, "Constant",
                   b.getDictionaryAttr({b.getNamedAttr("value", literal)}));
  }

  // Only closed Integer arithmetic is eligible as a construction alias.
  // In particular, a bound port, Bits value or hardware read cannot select
  // a static branch, even when its run-time value happens to be constant.
  bool closed(const AstNode &node) {
    if (node.kind() == "Constant")
      return isa_and_nonnull<DictionaryAttr>(node.get("value"));
    if (auto constant = imp.sourceConstant(node))
      return isa<ac::MathIntAttr>(constant.get("value"));
    if (node.kind() != "BinOp")
      return false;
    auto op = node.child("op").kind();
    return (op == "Add" || op == "Sub" || op == "Mult" || op == "LShift" ||
            op == "RShift" || op == "BitAnd" || op == "BitOr" || op == "BitXor") &&
           closed(node.child("left")) && closed(node.child("right"));
  }

  FailureOr<AstNode> slot(const AstNode &node, Array &array, bool target) {
    if (position <= array.declaration)
      return error(node) << "declare ac.array before use";
    auto index = rewrite(node.child("slice"), /*target=*/false, /*index=*/true);
    if (failed(index))
      return failure();
    auto i = number(*index);
    if (failed(i))
      return failure();
    StringRef name = node.child("value").string("id");
    if (*i >= array.count)
      return error(node) << "ac.array index out of range: " << name << "[" << *i << "]";
    StringAttr &id = array.slots[*i];
    if (!id) {
      id = fresh(name, *i);
      decl.graph->elementTypes.try_emplace(id.getValue(), array.type);
    }
    if (target) {
      if (!driven.insert(id.getValue()).second)
        return error(node) << "duplicate ac.array binding: " << name << "[" << *i << "]";
    } else {
      reads.try_emplace(id, node);
    }
    return asName(node, id);
  }

  FailureOr<AstNode> rewrite(const AstNode &node, bool target = false,
                             bool index = false) {
    if (node.kind() == "FunctionDef" || node.kind() == "ClassDef")
      return node;
    if (compact) {
      if (auto id = destinations.lookup(node.value))
        return asName(node, id);
      auto access = decl.graph->accesses.find(node.value);
      if (access != decl.graph->accesses.end())
        return asName(node, access->second.name);
      auto found = constants.find(node.value);
      if (found != constants.end()) {
        auto &laneValues = found->second;
        auto maximum = cast<ac::MathIntAttr>(laneValues.front());
        for (auto v : laneValues) {
          auto n = cast<ac::MathIntAttr>(v);
          if (llvm::APSInt::compareValues(llvm::APSInt(n.getCanonicalValue()),
                                         llvm::APSInt(maximum.getCanonicalValue())) > 0)
            maximum = n;
        }
        auto item = asInteger(node, b.getStringAttr(maximum.getCanonicalValue()));
        if (!llvm::all_equal(laneValues)) {
          NamedAttrList fields(item.value);
          fields.set("construction_values", b.getArrayAttr(laneValues));
          item.value = fields.getDictionary(b.getContext());
        }
        return item;
      }
    }
    if (node.kind() == "Subscript" && node.child("value").kind() == "Name") {
      auto found = arrays.find(node.child("value").string("id"));
      if (found != arrays.end())
        return slot(node, found->second, target);
    }
    // Check the original destination before a projection can be rewritten
    // into an ordinary local update on a synthetic name.
    if (target && (node.kind() == "Subscript" || node.kind() == "Attribute")) {
      auto base = node.child("value");
      while (base.kind() == "Subscript" || base.kind() == "Attribute")
        base = base.child("value");
      if (base.kind() == "Name" && arrays.contains(base.string("id")))
        return error(node) << "bind a whole ac.array element";
    }
    if (node.kind() == "Name") {
      StringRef name = node.string("id");
      if (arrays.contains(name))
        return error(node) << "ac.array requires a static element index: " << name;
      if (auto value = indices.lookup(name)) {
        if (target)
          return error(node) << "cannot reassign a static loop index";
        return asInteger(node, value);
      }
      if (!target && (index || !frames.empty()))
        if (auto value = integers.lookup(name))
          return asInteger(node, value);
      if (auto id = locals.lookup(name))
        return asName(node, id);
      return node;
    }
    if (node.kind() == "Lambda" && (!frames.empty() || !locals.empty()))
      return error(node) << "lambda captures in static construction are unsupported";
    NamedAttrList fields(node.fields());
    for (NamedAttribute field : node.fields()) {
      StringRef key = field.getName().getValue();
      bool lhs = (node.kind() == "Assign" && key == "targets") ||
                 (node.kind() == "AugAssign" && key == "target") ||
                 (target && node.kind() == "Tuple" && key == "elts");
      if (auto child = dyn_cast<DictionaryAttr>(field.getValue())) {
        if (!child.getAs<StringAttr>("kind"))
          continue;
        auto result = rewrite(node.child(key), lhs, index);
        if (failed(result))
          return failure();
        fields.set(key, result->value);
      } else if (auto list = dyn_cast<ArrayAttr>(field.getValue())) {
        SmallVector<Attribute> items;
        for (auto [i, item] : llvm::enumerate(list)) {
          Attribute transformed = item;
          if (auto dict = dyn_cast<DictionaryAttr>(item);
              dict && dict.getAs<StringAttr>("kind")) {
            auto result = rewrite(node.item(key, i), lhs, index);
            if (failed(result))
              return failure();
            transformed = result->value;
          }
          items.push_back(transformed);
        }
        fields.set(key, b.getArrayAttr(items));
      }
    }
    auto result = replace(node, node.kind(), fields.getDictionary(b.getContext()));
    if ((index || !frames.empty()) && result.kind() == "BinOp") {
      auto op = result.child("op").kind();
      if ((op == "FloorDiv" || op == "Mod") &&
          closed(result.child("left")) && closed(result.child("right"))) {
        auto lhs = integer(result.child("left"));
        auto rhs = integer(result.child("right"));
        if (failed(lhs) || failed(rhs))
          return failure();
        using ac::detail::ValueOpcode;
        auto value = ac::detail::evaluateValue(
            op == "FloorDiv" ? ValueOpcode::FloorDiv : ValueOpcode::Mod,
            {*lhs, *rhs}, [&] { return error(node); });
        if (failed(value))
          return failure();
        auto folded = cast<ac::MathIntAttr>(*value).getCanonicalValue();
        return asInteger(node, b.getStringAttr(folded));
      }
    }
    return result;
  }

  // A compact, non-executable description of the original connection. Keep
  // callee, lanes, index expressions and operand order, not Python source text.
  ArrayAttr describe(const AstNode &node) {
    auto str = [&](StringRef text) { return b.getStringAttr(text); };
    if (!node)
      return b.getArrayAttr({str("none")});
    if (node.kind() == "Name")
      return b.getArrayAttr({str("name"), str(node.string("id"))});
    if (node.kind() == "Constant") {
      if (auto raw = dyn_cast<DictionaryAttr>(node.get("value")))
        if (auto integer = raw.getAs<StringAttr>("integer"))
          return b.getArrayAttr({str("integer"), integer});
      if (auto bit = dyn_cast<BoolAttr>(node.get("value")))
        return b.getArrayAttr({str("bool"), str(bit.getValue() ? "true" : "false")});
    }
    if (node.kind() == "Subscript")
      return b.getArrayAttr({str("index"), describe(node.child("value")),
                             describe(node.child("slice"))});
    if (node.kind() == "Attribute")
      return b.getArrayAttr({str("field"), describe(node.child("value")),
                             str(node.string("attr"))});
    if (node.kind() == "BinOp")
      return b.getArrayAttr({str(node.child("op").kind()), describe(node.child("left")),
                             describe(node.child("right"))});
    if (node.kind() == "Compare" && node.array("ops").size() == 1)
      return b.getArrayAttr({str(node.item("ops", 0).kind()),
                             describe(node.child("left")),
                             describe(node.item("comparators", 0))});
    if (node.kind() == "UnaryOp")
      return b.getArrayAttr({str(node.child("op").kind()), describe(node.child("operand"))});
    if (node.kind() == "BoolOp") {
      SmallVector<Attribute> values{str(node.child("op").kind())};
      for (size_t i = 0; i < node.array("values").size(); ++i)
        values.push_back(describe(node.item("values", i)));
      return b.getArrayAttr(values);
    }
    if (node.kind() == "Slice")
      return b.getArrayAttr({str("slice"), describe(node.child("lower")),
                             describe(node.child("upper")), describe(node.child("step"))});
    if (node.kind() == "Call") {
      SmallVector<Attribute> args{str("call"), describe(node.child("func"))};
      for (size_t i = 0; i < node.array("args").size(); ++i)
        args.push_back(describe(node.item("args", i)));
      for (size_t i = 0; i < node.array("keywords").size(); ++i) {
        auto kw = node.item("keywords", i);
        args.push_back(b.getArrayAttr({str("keyword"), str(kw.string("arg")),
                                       describe(kw.child("value"))}));
      }
      return b.getArrayAttr(args);
    }
    // Keep unsupported value expressions opaque to future consumers.
    return b.getArrayAttr({str("opaque"), str(node.kind())});
  }

  FailureOr<bool> condition(const AstNode &node) {
    if (node.kind() == "UnaryOp" && node.child("op").kind() == "Not") {
      auto result = condition(node.child("operand"));
      if (failed(result))
        return failure();
      return !*result;
    }
    if (node.kind() == "BoolOp") {
      bool conjunction = node.child("op").kind() == "And";
      bool result = conjunction;
      for (size_t i = 0; i < node.array("values").size(); ++i) {
        auto operand = condition(node.item("values", i));
        if (failed(operand))
          return failure();
        if (*operand != conjunction)
          result = !conjunction;
      }
      return result;
    }
    if (node.kind() == "Constant")
      if (auto bit = dyn_cast_or_null<BoolAttr>(node.get("value")))
        return bit.getValue();
    if (auto constant = imp.sourceConstant(node))
      if (auto bit = dyn_cast_or_null<BoolAttr>(constant.get("value")))
        return bit.getValue();
    if (node.kind() != "Compare" || node.array("ops").size() != 1)
      return error(node) << "static construction requires a closed Boolean condition";
    auto lhs = compact ? scalar(node.child("left")) : integer(node.child("left"));
    auto rhs = compact ? scalar(node.item("comparators", 0)) : integer(node.item("comparators", 0));
    if (failed(lhs) || failed(rhs))
      return failure();
    int order = llvm::APSInt::compareValues(llvm::APSInt(lhs->getCanonicalValue()),
                                            llvm::APSInt(rhs->getCanonicalValue()));
    auto op = node.item("ops", 0).kind();
    if (op == "Eq") return order == 0;
    if (op == "NotEq") return order != 0;
    if (op == "Lt") return order < 0;
    if (op == "LtE") return order <= 0;
    if (op == "Gt") return order > 0;
    if (op == "GtE") return order >= 0;
    return error(node) << "unsupported static comparison";
  }

  // Validate and reserve the complete rectangular iteration space before
  // producing instances. Each syntactic loop owns just one template, even
  // when an enclosing induction variable selects a different branch.
  LogicalResult planLoop(const AstNode &loop, uint64_t parents, ArrayAttr guard = {}) {
    auto diagnostic = [&] { return error(loop); };
    if (failed(checkRangeForSyntax(loop, diagnostic)))
      return failure();
    if (imp.lexicallyShadowed(loop.child("iter").child("func"), "range") ||
        imp.names.contains("range"))
      return error(loop) << "static loop range builtin is shadowed";
    auto count = number(loop.child("iter").item("args", 0));
    if (failed(count))
      return failure();
    StringRef binder = loop.child("target").string("id");
    if (arrays.contains(binder) || protectedName(binder) ||
        assigned.contains(binder) || indices.contains(binder))
      return error(loop) << "static loop index shadows an existing binding";
    indices[binder] = {};
    auto restore = llvm::scope_exit([&] { indices.erase(binder); });
    uint64_t total, nodes = loopNodes.lookup(loop.value);
    TableQueryCharge charge;
    std::string reason;
    if (!pureCheckedProduct(parents, *count, total) ||
        !TableQueryBudget::add(charge, TableQueryResource::Occurrences, total) ||
        !TableQueryBudget::addProduct(charge, TableQueryResource::Work, total, nodes) ||
        !TableQueryBudget::addProduct(charge, TableQueryResource::Slots,
                                      total, loop.array("body").size() + nodes) ||
        !imp.queryBudget.reserve(charge, reason))
      return error(loop) << "static loop expansion exceeds the compiler budget " << reason;

    trips[loop.value] = *count;
    SmallVector<Attribute> bindings, path;
    for (auto &step : loop.path) {
      if (step.index)
        path.push_back(b.getI64IntegerAttr(*step.index));
      else
        path.push_back(b.getStringAttr(step.field));
    }
    auto slot = loops.size();
    loops.emplace_back();
    if (failed(planBody(loop, "body", total, guard, bindings)))
      return failure();
    loops[slot] = b.getDictionaryAttr({
        b.getNamedAttr("path", b.getArrayAttr(path)),
        b.getNamedAttr("index", b.getStringAttr(binder)),
        b.getNamedAttr("count", b.getI64IntegerAttr(*count)),
        b.getNamedAttr("bindings", b.getArrayAttr(bindings))});
    return success();
  }

  LogicalResult planBody(const AstNode &parent, StringRef field,
                         uint64_t parents, ArrayAttr guard,
                         SmallVectorImpl<Attribute> &bindings) {
    for (size_t j = 0; j < parent.array(field).size(); ++j) {
      auto stmt = parent.item(field, j);
      if (stmt.kind() == "Pass")
        continue;
      if (stmt.kind() == "For") {
        if (failed(planLoop(stmt, parents, guard)))
          return failure();
        continue;
      }
      if (stmt.kind() == "If") {
        auto test = describe(stmt.child("test"));
        auto guarded = [&](ArrayAttr predicate) {
          return guard ? b.getArrayAttr({b.getStringAttr("And"), guard, predicate})
                       : predicate;
        };
        auto inverse = b.getArrayAttr({b.getStringAttr("Not"), test});
        if (failed(planBody(stmt, "body", parents, guarded(test), bindings)) ||
            failed(planBody(stmt, "orelse", parents, guarded(inverse), bindings)))
          return failure();
        continue;
      }
      if (stmt.kind() != "Assign" || stmt.array("targets").size() != 1 ||
          arrayCall(stmt.child("value")))
        return error(stmt) << "static construction expects direct assignments, "
                              "static if or for; declare ac.array outside the loop";
      auto target = stmt.item("targets", 0);
      SmallVector<Attribute> targets;
      if (failed(forEachAssignmentLeaf(target, [&](const AstNode &leaf) -> LogicalResult {
            if (leaf.kind() != "Name" &&
                !(leaf.kind() == "Subscript" &&
                  arrays.contains(leaf.child("value").string("id"))))
              return error(leaf) << "static construction targets a name or ac.array element";
            if (leaf.kind() == "Name") {
              auto name = leaf.string("id");
              if (indices.contains(name))
                return error(leaf) << "cannot reassign a static loop index";
              if (arrays.contains(name) || protectedName(name))
                return error(leaf) << "static construction cannot rebind " << name;
            }
            targets.push_back(describe(leaf));
            return success();
          })))
        return failure();
      auto value = describe(stmt.child("value"));
      if (guard)
        value = b.getArrayAttr({b.getStringAttr("guard"), guard, value});
      bindings.push_back(b.getDictionaryAttr({
          b.getNamedAttr("targets", b.getArrayAttr(targets)),
          b.getNamedAttr("value", value)}));
    }
    return success();
  }

#include "PythonImportConstruction.inc"

  // Update aliases only after the RHS was rewritten. This preserves both
  // x = Child(x) and link = link + 1 across iterations and branch boundaries.
  LogicalResult trackIntegers(const AstNode &stmt) {
    if (stmt.kind() != "Assign" || stmt.array("targets").size() != 1) {
      if (stmt.kind() == "If" || stmt.kind() == "For" || stmt.kind() == "While")
        integers.clear();
      return success();
    }
    auto target = stmt.item("targets", 0);
    auto rhs = stmt.child("value");
    if (target.kind() == "Name" &&
        !decl.graph->elementTypes.contains(target.string("id")) && closed(rhs)) {
      auto value = integer(rhs);
      if (failed(value))
        return failure();
      integers[target.string("id")] = b.getStringAttr(value->getCanonicalValue());
      return success();
    }
    return forEachAssignmentLeaf(target, [&](const AstNode &leaf) {
      integers.erase(imp.assignmentRoot(leaf));
      return success();
    });
  }

  LogicalResult expandBody(const AstNode &parent, StringRef field) {
    for (size_t j = 0; j < parent.array(field).size(); ++j) {
      auto stmt = parent.item(field, j);
      if (stmt.kind() == "Pass")
        continue;
      if (stmt.kind() == "For") {
        if (failed(expand(stmt)))
          return failure();
        continue;
      }
      if (stmt.kind() == "If") {
        auto test = rewrite(stmt.child("test"));
        if (failed(test))
          return failure();
        auto selected = condition(*test);
        if (failed(selected) ||
            failed(expandBody(stmt, *selected ? "body" : "orelse")))
          return failure();
        continue;
      }
      auto lowered = rewrite(stmt);
      if (failed(lowered) || failed(trackIntegers(*lowered)))
        return failure();
      auto target = stmt.item("targets", 0);
      if (target.kind() == "Name" &&
          (imp.moduleCall(stmt.child("value")) || imp.queueCall(stmt.child("value")))) {
        StringRef name = target.string("id");
        auto ordinal = frames.back().getAs<IntegerAttr>("ordinal").getInt();
        locals[name] = fresh(name, ordinal);
        NamedAttrList fields(lowered->fields());
        fields.set("targets", b.getArrayAttr({asName(target, locals[name]).value}));
        *lowered = replace(*lowered, "Assign", fields.getDictionary(b.getContext()));
      }
      decl.graph->statements.push_back({*lowered, frames});
    }
    return success();
  }

  LogicalResult expand(const AstNode &loop) {
    auto count = trips.lookup(loop.value);
    auto binder = loop.child("target").string("id");
    auto site = occurrence(b, decl.symbol, loop, {}).getAs<DictionaryAttr>("site");
    for (uint64_t ordinal = 0; ordinal < count; ++ordinal) {
      indices[binder] = b.getStringAttr(std::to_string(ordinal));
      frames.push_back(b.getDictionaryAttr({
          b.getNamedAttr("kind", b.getStringAttr("iteration")),
          b.getNamedAttr("site", site),
          b.getNamedAttr("ordinal", b.getI64IntegerAttr(ordinal)),
          b.getNamedAttr("value", b.getDictionaryAttr({
              b.getNamedAttr("kind", b.getStringAttr("integer")),
              b.getNamedAttr("value", ac::MathIntAttr::get(
                  b.getContext(), llvm::APSInt::getUnsigned(ordinal)))}))}));
      if (failed(expandBody(loop, "body")))
        return failure();
      frames.pop_back();
    }
    indices.erase(binder);
    return success();
  }

  // Inspect original syntax before allocating per-iteration objects. The
  // same source walk also reserves names so internal bindings never collide.
  LogicalResult inspect(const AstNode &node, bool &construction, bool nested = false) {
    uint64_t before = work.nodes;
    std::string reason;
    if (!imp.queryBudget.enter(reason))
      return error(node) << reason;
    auto leave = llvm::scope_exit([&] { imp.queryBudget.leave(); });
    if (failed(imp.chargeSourceWalk(node, work)))
      return failure();
    if (node.kind() == "Name") {
      reserved.insert(node.string("id"));
      if (!nested)
        construction |= arrays.contains(node.string("id"));
    } else if (node.kind() == "FunctionDef" || node.kind() == "ClassDef") {
      reserved.insert(node.string("name"));
      nested = true;
    } else if (!nested && node.kind() == "Call") {
      construction |= imp.moduleCall(node) || imp.queueCall(node);
    } else if (!nested && node.kind() == "Assign") {
      for (size_t i = 0; i < node.array("targets").size(); ++i)
        if (failed(forEachAssignmentLeaf(node.item("targets", i), [&](const AstNode &target) {
              if (target.kind() == "Name")
                assigned.insert(target.string("id"));
              return success();
            })))
          return failure();
    }
    for (NamedAttribute field : node.fields()) {
      StringRef key = field.getName().getValue();
      if (auto child = dyn_cast<DictionaryAttr>(field.getValue())) {
        if (child.getAs<StringAttr>("kind") &&
            failed(inspect(node.child(key), construction, nested)))
          return failure();
      } else if (auto list = dyn_cast<ArrayAttr>(field.getValue())) {
        for (auto [i, item] : llvm::enumerate(list)) {
          auto child = dyn_cast<DictionaryAttr>(item);
          if (child && child.getAs<StringAttr>("kind") &&
              failed(inspect(node.item(key, i), construction, nested)))
            return failure();
        }
      }
    }
    if (node.kind() == "For")
      loopNodes[node.value] = work.nodes - before;
    return success();
  }

public:
  StaticGraphBuilder(Importer &imp, ModuleDecl &decl)
      : imp(imp), decl(decl), b(imp.b) {}

  LogicalResult build() {
    auto size = decl.node.array("body").size();
    bool candidate = false;
    for (position = 0; position < size; ++position) {
      auto stmt = decl.node.item("body", position);
      candidate |= stmt.kind() == "For" ||
                   (stmt.kind() == "Assign" && arrayCall(stmt.child("value")));
      if (stmt.kind() == "AnnAssign")
        owners.insert(stmt.child("target").string("id"));
      if (stmt.kind() == "FunctionDef")
        owners.insert(stmt.string("name"));
    }
    if (!candidate)
      return success();
    auto args = decl.node.child("args");
    for (size_t i = 0; i < args.array("args").size(); ++i)
      owners.insert(args.item("args", i).string("arg"));
    for (const auto &param : decl.parameters)
      owners.insert(param.name);
    for (StringRef name : owners.keys())
      reserved.insert(name);
    for (position = 0; position < size; ++position) {
      auto stmt = decl.node.item("body", position);
      if (stmt.kind() == "Assign" && arrayCall(stmt.child("value")) &&
          failed(declare(stmt, stmt.child("value"))))
        return failure();
    }
    llvm::DenseSet<unsigned> expansions;
    for (position = 0; position < size; ++position) {
      auto stmt = decl.node.item("body", position);
      bool construction = false;
      if (failed(inspect(stmt, construction)))
        return failure();
      if (stmt.kind() == "For" && construction)
        expansions.insert(position);
    }
    if (expansions.empty() && arrays.empty())
      return success();

    decl.graph.emplace();
    if (!expansions.empty() && std::getenv("PYC_STATIC_CONSTRUCTION"))
      return construct(expansions);
    for (position = 0; position < size; ++position) {
      auto stmt = decl.node.item("body", position);
      if (stmt.kind() == "Assign" && arrayCall(stmt.child("value")))
        continue;
      if (expansions.contains(position)) {
        if (failed(planLoop(stmt, 1)) || failed(expand(stmt)))
          return failure();
        continue;
      }
      auto result = rewrite(stmt);
      if (failed(result) || failed(trackIntegers(*result)))
        return failure();
      decl.graph->statements.push_back({*result, {}});
    }
    for (const auto &[name, use] : reads)
      if (!driven.contains(name.getValue()))
        return error(use) << "undriven ac.array element: " << name.getValue();
    decl.graph->loops = b.getArrayAttr(loops);
    return success();
  }
};

LogicalResult Importer::prepareStaticGraphs() {
  for (auto &decl : modules)
    if (failed(StaticGraphBuilder(*this, decl).build()))
      return failure();
  return success();
}
