#include "Target/GFIRToCpp/Emit/Scheduled.h"
#include "Target/GFIRToCpp/Emit/EmitTables.h"
#include "Target/Common/Metadata.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/Support/JSON.h"

using namespace mlir;
namespace acir::gfir_to_cpp {
namespace {

std::string pathText(ArrayAttr fields) {
  std::string path;
  if (fields)
    for (Attribute f : fields)
      path += "." + identifier(cast<StringAttr>(f).getValue());
  return path;
}

std::string projection(StringRef type, const std::string &path) {
  return "[](" + type.str() + "& dst, const " + type.str() +
         "& src) noexcept { dst" + path + " = src" + path + "; }";
}

struct RegionWriter {
  ScheduledModule &owner;
  const TypedPlan &plan;
  const Rule *rule;
  Operation *callable;
  llvm::raw_ostream &out;
  llvm::DenseMap<Value, std::string> locals;
  unsigned count = 0;
  std::string pad = "    ";
  std::string stop;
  llvm::DenseSet<Value> deferred{};

  const std::string &get(Value v) const { return locals.at(v); }
  std::string fresh() { return "v" + std::to_string(count++); }
  void bind(Value value, std::string expr) {
    auto name = fresh();
    locals[value] = name;
    out << pad << "[[maybe_unused]] const auto " << name << " = " << expr << ";\n";
  }
  void reject(const std::string &condition) {
    out << pad << "if (" << condition << ") { tx.ok = false; " << stop << " }\n";
  }

  LogicalResult call(gfir::CallOp op);
  LogicalResult effect(gfir::EffectOp op);
  LogicalResult writeState(gfir::WriteOp op);
  void planDemand(Block &body);
  void pure(Value result, std::string expr);
  LogicalResult block(Block &body);
  LogicalResult branch(gfir::IfOp op);
  LogicalResult loop(gfir::LoopOp op);
};

// Follow strict uses backwards within each straight-line part of this block.
// A select demands only its predicate unconditionally. Nested arms have their
// own demand, and a guard or call may stop execution before a later use.
void RegionWriter::planDemand(Block &body) {
  llvm::DenseSet<Value> required;
  for (Operation &op : llvm::reverse(body)) {
    // An arm can execute for its effects while a later select skips its value.
    if (isa<gfir::YieldOp>(op) && isa<gfir::IfOp>(op.getParentOp())) {
      for (auto [value, result] : llvm::zip_equal(op.getOperands(), op.getParentOp()->getResults()))
        if (!deferred.contains(result))
          required.insert(value);
      continue;
    }
    if (isa<gfir::IfOp>(op)) {
      for (Value result : op.getResults())
        if (!required.contains(result))
          deferred.insert(result);
      required.clear();
    } else if (isa<gfir::CallOp, gfir::GuardOp, gfir::LoopOp>(op)) {
      required.clear();
    } else if (op.getNumOperands() && op.getNumResults() && !isa<gfir::ReadOp>(op)) {
      bool eager = false;
      for (OpResult result : op.getResults()) {
        if (required.contains(result))
          eager = true;
        else
          deferred.insert(result);
      }
      if (!eager)
        continue;
      if (auto select = dyn_cast<ac::BitsSelectOp>(op)) {
        required.insert(select.getCondition());
        continue;
      }
      // Testing in_range does not read the row, or even the table.
      if (isa<ac::TableGetOp>(op) && !required.contains(op.getResult(0))) {
        required.insert(op.getOperand(1));
        continue;
      }
    }
    for (Value operand : op.getOperands())
      required.insert(operand);
  }
}

// Only pure SSA expressions can move. State reads, snapshots, Queue accesses
// and Method calls are bound at their original position in the transaction.
void RegionWriter::pure(Value result, std::string expr) {
  if (result.use_empty())
    return;
  if (!deferred.contains(result))
    return bind(result, std::move(expr));
  if (result.hasOneUse() && expr.size() <= 256) {
    locals[result] = std::move(expr);
    return;
  }
  // Bound expression growth at fan-out and on long chains. Compute once at
  // the definition, but observe unavailability only on the selected path.
  auto name = fresh();
  out << pad << "pyc_model::Computed<" << plan.type(result.getType()) << "> " << name << ";\n"
      << pad << name << ".assign([&] { return " << expr << "; });\n";
  locals[result] = name + ".read()";
}

LogicalResult RegionWriter::call(gfir::CallOp op) {
  auto &clocked = *owner.def.clocked;
  if (auto it = clocked.transactionMemoryCalls.find(op);
      it != clocked.transactionMemoryCalls.end()) {
    const auto &use = it->second;
    auto memory = memoryName(clocked.memories[use.memory]);
    using K = gfir::StructuredMemoryAccess;
    switch (use.access) {
    case K::Request:
      out << pad << memory << ".request(tx.fire, " << get(op->getOperand(0)) << ");\n";
      break;
    case K::Result:
      // Check at the call site, including unused results. A request in the
      // current transaction cannot supply this committed snapshot.
      reject("!" + memory + ".available()");
      bind(op->getResult(0), memory + ".result()");
      break;
    case K::Write:
      out << pad << memory << ".write(tx.fire, " << get(op->getOperand(0)) << ", "
          << get(op->getOperand(1)) << ", " << get(op->getOperand(2)) << ");\n";
      break;
    case K::Read:
      return op.emitOpError("asynchronous Memory read in synchronous model");
    }
    return success();
  }
  if (auto it = clocked.fifoCalls.find(op); it != clocked.fifoCalls.end()) {
    auto &q = clocked.fifos[it->second.fifo];
    auto key = owner.qname(q);
    auto queue = "queue_" + key, slot = "req_" + key;
    using K = gfir::StructuredFifoAccess;
    if (it->second.access == K::In) {
      // This is the admission recipe of the bound physical Queue. The
      // credited pop must have already been reached by this transaction,
      // or published by an earlier successful Rule in the static plan.
      std::string test = "!" + queue + ".space()";
      auto credit = plan.pushCredit.lookup(op);
      if (credit.external)
        test += " && !" + owner.rawPop(q);
      if (credit.earlier)
        test += " && !tx.hasPop(" + slot + ".pop)";
      reject(test);
      out << pad << slot << ".input.edit(tx.fire, {}) = " << get(op->getOperand(0)) << ";\n";
    } else if (it->second.access == K::Out || it->second.access == K::View) {
      reject("!" + queue + ".valid()");
      bind(op->getResult(0), queue + ".front()");
      if (it->second.access == K::Out)
        out << pad << "tx.pop(" << slot << ".pop);\n";
    } else {
      return op.emitOpError("raw handshake in ordered region");
    }
    return success();
  }

  const auto &method = owner.bindings.methods.at(op);
  std::string invocation = method.callee + "(tx";
  for (auto value : method.arguments)
    invocation += ", " + get(value);
  invocation += ")";
  if (op->getNumResults() == 0)
    out << pad << invocation << ";\n";
  else if (op->getNumResults() == 1)
    bind(op->getResult(0), invocation);
  else {
    std::vector<std::string> names;
    for (Value value : op->getResults()) {
      names.push_back(fresh());
      locals[value] = names.back();
    }
    out << pad << "[[maybe_unused]] const auto [" << target::join(names, ", ")
        << "] = " << invocation << ";\n";
  }
  out << pad << "if (!tx.ok) " << stop << "\n";
  return success();
}

LogicalResult RegionWriter::effect(gfir::EffectOp op) {
  if (op.getKind() == "assert") {
    auto ref = op->getAttrOfType<DenseI32ArrayAttr>("source_site");
    StringRef refusal;
    auto site = target::resolveSourceSite(owner.model.sourceSites,
        ref ? ref.asArrayRef() : ArrayRef<int32_t>(), &refusal, true);
    if (failed(site))
      return op.emitOpError(refusal);
    std::string source;
    llvm::raw_string_ostream json(source);
    json << llvm::json::Value(llvm::json::Object{
        {"path", site->source.path}, {"package", site->source.package},
        {"line", int64_t(site->span[0])}, {"column", int64_t(site->span[1])}});
    auto message = op->getAttrOfType<StringAttr>("message");
    out << pad << "if (!" << get(op->getOperand(0)) << ".toBool() && "
        << "tx.error.phase == gfsim::SimFailurePhase::None)\n"
        << pad << "    tx.error = {gfsim::SimFailurePhase::Check, \"source_check_failed\", "
        << cppString(message ? message.str() : "assertion failed") << ", path, "
        << cppString(source) << ", {}};\n";
    return success();
  }
  if (!rule || op.getKind() != "log")
    return op.emitOpError("unsupported Method effect");
  auto log = llvm::find_if(rule->observations,
                           [&](const Observation &item) { return item.op == op; });
  if (log == rule->observations.end())
    return op.emitOpError("missing observation descriptor");
  out << pad << "reached[" << log->firstSlot << "] = true;\n";
  for (auto [i, value] : llvm::enumerate(op->getOperands()))
    out << pad << "logged[" << log->firstSlot + i << "] = " << get(value) << ".value();\n";
  return success();
}

LogicalResult RegionWriter::branch(gfir::IfOp op) {
  for (Value result : op->getResults()) {
    locals[result] = fresh();
    auto type = plan.type(result.getType());
    if (deferred.contains(result))
      type = "pyc_model::Computed<" + type + ">";
    out << pad << "[[maybe_unused]] " << type << " " << get(result) << "{};\n";
  }
  out << pad << "if (" << get(op.getPredicate()) << ".toBool()) {\n";
  for (auto [index, arm] : llvm::enumerate(op->getRegions())) {
    if (index)
      out << pad << "} else {\n";
    pad += "    ";
    if (failed(block(arm.front())))
      return failure();
    auto yield = arm.front().getTerminator();
    for (auto [value, result] : llvm::zip_equal(yield->getOperands(), op->getResults())) {
      if (deferred.contains(result))
        out << pad << get(result) << ".assign([&] { return " << get(value) << "; });\n";
      else
        out << pad << get(result) << " = " << get(value) << ";\n";
    }
    pad.resize(pad.size() - 4);
  }
  out << pad << "}\n";
  for (Value result : op->getResults())
    if (deferred.contains(result))
      locals[result] += ".read()";
  return success();
}

LogicalResult RegionWriter::loop(gfir::LoopOp op) {
  auto &body = op.getBody().front();
  auto step = cast<gfir::StepOp>(body.getTerminator());
  auto ordinal = fresh();
  auto done = op->getResult(op->getNumOperands());
  locals[done] = fresh();
  // The last result is natural completion, including a zero-trip loop.
  out << pad << "[[maybe_unused]] gfsim::Bits<1> " << get(done) << "(1);\n";
  for (auto [i, initial] : llvm::enumerate(op->getOperands())) {
    Value next = op->getResult(i);
    locals[next] = fresh();
    out << pad << "[[maybe_unused]] auto " << get(next) << " = " << get(initial) << ";\n";
  }
  if (!op.getTripCount())
    return success();
  out << pad << "for (::std::uint64_t " << ordinal << " = 0; " << ordinal
      << " < " << op.getTripCount() << "ULL; ++" << ordinal << ") {\n";
  pad += "    ";
  locals[body.getArgument(0)] = ordinal;
  for (unsigned i = 0; i < op->getNumOperands(); ++i)
    bind(body.getArgument(i + 1), get(op->getResult(i)));
  if (failed(block(body)))
    return failure();
  for (auto [i, value] : llvm::enumerate(step.getValues()))
    out << pad << get(op->getResult(i)) << " = " << get(value) << ";\n";
  if (Value test = step.getBreakIf())
    out << pad << "if (" << get(test) << ".toBool()) { " << get(done)
        << " = gfsim::Bits<1>(0); break; }\n";
  pad.resize(pad.size() - 4);
  out << pad << "}\n";
  return success();
}

LogicalResult RegionWriter::writeState(gfir::WriteOp op) {
  auto var = stateForAccess(owner.def, op);
  if (!var)
    return op.emitOpError("unbound state write");
  auto t = var.getInitial().getType();
  auto name = nameOf(var);
  auto path = pathText(op.getFieldsAttr());
  auto rhs = get(op.getValue());
  // HardwareAnalysis proves the full unsigned index is in range before
  // a checked gfir.write can reach emission, even for a wide Bits index.
  if (auto table = dyn_cast<ac::TableType>(t)) {
    auto view = "state_" + name + ".view(tx.fire)";
    if (Value index = op.getIndex()) {
      auto row = get(index) + ".value()";
      auto field = pathText(op.getRowFieldsAttr());
      if (field.empty())
        out << pad << view << ".write(" << row << ", " << rhs << ");\n";
      else
        out << pad << view << ".project(" << row << ", "
            << projection(plan.type(table.getElementType()), field) << ")"
            << field << " = " << rhs << ";\n";
    } else if (auto fill = op.getValue().getDefiningOp<ac::TableSplatOp>()) {
      out << pad << view << ".fill(" << get(fill.getInput()) << ");\n";
    } else {
      out << pad << view << ".writeAll(" << rhs << ");\n";
    }
    return success();
  }
  if (path.empty()) {
    out << pad << "next_" << name << ".edit(tx.fire, state_" << name << ") = " << rhs << ";\n";
    return success();
  }
  if (op.getIndex() && plan.writers.lookup(var) > 1)
    return op.emitOpError("multi-writer indexed update inside a Struct needs a nested Table slot");
  out << pad << "next_" << name << ".project(tx.fire, state_" << name << ", "
      << projection(plan.type(t), path) << ")" << path;
  if (op.getIndex())
    out << "[" << get(op.getIndex()) << ".value()]" << pathText(op.getRowFieldsAttr());
  out << " = " << rhs << ";\n";
  return success();
}

LogicalResult RegionWriter::block(Block &block) {
  planDemand(block);
  for (Operation &item : block.without_terminator()) {
    Operation *op = &item;
    if (isa<gfir::ReadOp>(op)) {
      auto state = stateForAccess(owner.def, op);
      if (!state)
        return op->emitOpError("unbound state read");
      auto name = nameOf(state);
      if (isa<ac::TableType>(op->getResult(0).getType())) {
        bool sparse = llvm::all_of(op->getUsers(), [&](Operation *use) {
          // writeAll accepts a snapshot. A Struct member or Table row
          // instead owns a concrete value, fixed at this read's version.
          if (auto write = dyn_cast<gfir::WriteOp>(use)) {
            auto dst = stateForAccess(owner.def, write);
            return dst && !write.getIndex() &&
                   isa<ac::TableType>(dst.getInitial().getType());
          }
          return isa<ac::TableReadOp, ac::TableGetOp, ac::TableViewOp, ac::TableMapOp>(use);
        });
        bind(op->getResult(0), "state_" + name + ".snapshot(tx.fire)" +
             (sparse ? "" : ".materialize()"));
        continue;
      }
      bind(op->getResult(0), plan.writers.lookup(state)
             ? "next_" + name + ".read(tx.fire, state_" + name + ")"
             : "state_" + name);
    } else if (auto update = dyn_cast<gfir::StructUpdateOp>(op)) {
      auto before = update.getRecord();
      auto name = get(before);
      if (deferred.contains(update.getResult())) {
        auto copy = fresh();
        pure(update.getResult(), "[&] { auto " + copy + " = " + name + "; " + copy +
             pathText(update.getFields()) + " = " + get(update.getValue()) +
             "; return " + copy + "; }()");
        continue;
      }
      if (deferred.contains(before) || !before.hasOneUse() ||
          !before.getDefiningOp<gfir::StructUpdateOp>() ||
          before.getDefiningOp()->getBlock() != op->getBlock()) {
        name = fresh();
        out << pad << "[[maybe_unused]] auto " << name << " = " << get(before) << ";\n";
      }
      locals[update.getResult()] = name;
      out << pad << name << pathText(update.getFields()) << " = "
          << get(update.getValue()) << ";\n";
    } else if (auto write = dyn_cast<gfir::WriteOp>(op)) {
      if (failed(writeState(write)))
        return failure();
    } else if (auto invocation = dyn_cast<gfir::CallOp>(op)) {
      if (failed(call(invocation)))
        return failure();
    } else if (auto test = dyn_cast<gfir::GuardOp>(op)) {
      reject("!" + get(test.getPredicate()) + ".toBool()");
    } else if (auto check = dyn_cast<gfir::EffectOp>(op)) {
      if (failed(effect(check)))
        return failure();
    } else if (auto cond = dyn_cast<gfir::IfOp>(op)) {
      if (failed(branch(cond)))
        return failure();
    } else if (auto range = dyn_cast<gfir::LoopOp>(op)) {
      if (failed(loop(range)))
        return failure();
    } else {
      if (!op->getNumResults())
        return op->emitOpError("unsupported ordered effect");
      if (indexedView(op))
        continue;
      if (auto field = dyn_cast<ac::StructGetOp>(op)) {
        auto &projected = plan.program.dependencies->projections;
        auto result = field.getResult();
        if (auto it = projected.find(result); it != projected.end()) {
          if (!it->second.empty())
            pure(result, owner.assemble(result.getType(), it->second));
          continue;
        }
      }
      std::vector<std::string> args;
      for (Value v : op->getOperands())
        args.push_back(get(tableSource(op, v)));
      for (OpResult result : op->getResults()) {
        auto value = typedExpression(plan, result, args);
        if (failed(value))
          return failure();
        pure(result, std::move(*value));
      }
    }
  }
  return success();
}
} // namespace

LogicalResult ScheduledModule::body(Operation *op, const Rule *rule) {
  auto ret = rule ? "void" : resultType(op);
  auto name = (rule ? "rule_" : "method_") + nameOf(op);
  auto &block = op->getRegion(0).front();
  RegionWriter writer{*this, plan, rule, op, out, llvm::DenseMap<Value, std::string>()};
  writer.stop = ret == "void" ? "return;" : "return {};";
  std::string params = "[[maybe_unused]] pyc_model::Frame& tx";
  auto captureArgs = block.getArguments();
  if (!rule) {
    auto method = cast<gfir::MethodOp>(op);
    if (method.getWritableAttr())
      return op->emitOpError("bound writable Method formals are unsupported");
    for (auto [i, arg] : llvm::enumerate(method.getExplicitArguments())) {
      auto key = "arg" + std::to_string(i);
      params += ", [[maybe_unused]] const " + plan.type(arg.getType()) + "& " + key;
      writer.locals[arg] = key;
    }
    captureArgs = method.getCaptureArguments();
  }
  h << "    " << ret << " " << name << "(" << params << ");\n";
  out << ret << " " << module.className << "::" << name << "(" << params << ") {\n";
  if (history && rule) {
    historyRule();
    out << "}\n";
    return success();
  }
  // Both Rules and Methods read their own module's scheduled captures at
  // the point of use. An unselected arm must not demand an absent result.
  for (auto [arg, value] : llvm::zip_equal(captureArgs, op->getOperands()))
    writer.locals[arg] = get(value);
  if (failed(writer.block(block)))
    return failure();
  std::vector<std::string> values;
  for (auto [i, value] : llvm::enumerate(block.getTerminator()->getOperands())) {
    if (rule)
      out << "    result_" << rule->name << "_" << i << " = " << writer.get(value) << ";\n";
    else
      values.push_back(writer.get(value));
  }
  if (!values.empty())
    out << "    return " << (values.size() == 1 ? values.front() :
                               "::std::make_tuple(" + target::join(values, ", ") + ")")
        << ";\n";
  out << "}\n";
  return success();
}

} // namespace acir::gfir_to_cpp
