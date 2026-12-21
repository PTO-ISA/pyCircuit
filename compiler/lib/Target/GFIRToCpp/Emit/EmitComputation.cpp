// SPDX-License-Identifier: BSD-3-Clause
#include "Target/GFIRToCpp/Emit/Scheduled.h"
#include "Target/GFIRToCpp/Emit/EmitTables.h"

using namespace mlir;
namespace acir::gfir_to_cpp {
namespace {
std::string slot(unsigned field) { return "value_" + std::to_string(field); }

// A Table remains a single C++ value even if the semantic graph distinguishes
// fields of its rows. Only descend through actual Struct members.
std::string project(const TypedPlan &plan, const gfir::StructuredWire &wire) {
  auto type = plan.ids.at(wire.endpoint.value.getType());
  std::string path;
  for (auto field : wire.endpoint.path) {
    const auto &fields = plan.types[type].fields;
    if (fields.empty())
      break;
    auto key = identifier(field.getValue());
    for (const auto &[name, id] : fields)
      if (name == key) {
        path += "." + name;
        type = id;
        break;
      }
  }
  return path;
}

bool constantTable(const TypedPlan &plan, OpResult result) {
  if (!isa<ac::TableType>(result.getType()))
    return false;
  auto kind = plan.program.tables.classifications.lookup(result.getOwner()).kind;
  if (auto kinds = dyn_cast_or_null<DictionaryAttr>(kind))
    kind = kinds.get("r" + std::to_string(result.getResultNumber()));
  auto leaf = dyn_cast_or_null<StringAttr>(kind);
  return leaf && leaf.getValue() == "constant";
}
} // namespace

// Initial values are evaluated in Reset, independent of the first Work. Use
// a separate, iterative walk over their constant expressions, including
// initializers with forward SSA references. Never read a tick's result slot.
LogicalResult ScheduledModule::initializers() {
  llvm::DenseMap<Value, std::string> values;
  llvm::DenseSet<Value> active;
  for (auto var : module.op->getRegion(0).front().getOps<gfir::VarOp>()) {
    if (var.getResetValue())
      return var.emitOpError("a separate reset expression is unsupported");
    SmallVector<std::pair<Value, bool>> stack{{var.getInitial(), false}};
    while (!stack.empty()) {
      auto [v, finish] = stack.pop_back_val();
      if (values.contains(v))
        continue;
      auto result = dyn_cast<OpResult>(v);
      if (!result || isa<gfir::CallOp, gfir::ReadOp, gfir::ResultOp>(result.getOwner()))
        return var.emitOpError("initial value must be a closed expression");
      auto *op = result.getOwner();
      if (!finish) {
        if (!active.insert(v).second)
          return var.emitOpError("recursive initial expression");
        stack.emplace_back(v, true);
        for (auto arg : op->getOperands())
          stack.emplace_back(tableSource(op, arg), false);
        continue;
      }
      active.erase(v);
      std::vector<std::string> args;
      for (auto arg : op->getOperands())
        args.push_back(values.at(tableSource(op, arg)));
      auto value = typedExpression(plan, result, args);
      if (failed(value))
        return failure();
      bool table = constantTable(plan, result);
      auto local = (table ? "pyc_rows_" : "initial_") + std::to_string(values.size());
      reset += std::string("    [[maybe_unused]] ") + (table ? "static " : "") +
               "const auto " + local + " = " + *value + ";\n";
      values.try_emplace(v, local);
    }
    auto initial = values.at(var.getInitial());
    if (history) {
      auto field = history->field ? "." + identifier(history->field.str()) : "";
      reset += "    ring.reset(" + initial + field + ");\n";
      for (auto &[key, value] : historyFields)
        reset += "    saved_" + key + " = " + initial + "." + key + ";\n";
    } else if (isa<ac::TableType>(var.getInitial().getType()))
      reset += "    state_" + nameOf(var) + ".reset(" + initial + ");\n";
    else
      reset += "    state_" + nameOf(var) + " = " + initial + ";\n";
  }
  return success();
}

// Join only fields of the requested subtree. A one-member Struct is
// still a Struct, while multiple row paths can denote one packed Table.
std::string ScheduledModule::assemble(Type type, ArrayRef<unsigned> ids) const {
  if (ids.size() == 1 && !isa<ac::StructType>(type))
    return fields[ids.front()];
  unsigned pos = 0;
  auto build = [&](auto &&self, TypeId id) -> std::string {
    auto &layout = plan.types[id];
    if (layout.fields.empty()) {
      auto field = ids[pos++];
      while (pos < ids.size() && def.wires[ids[pos]].low == def.wires[field].low)
        ++pos;
      return fields[field];
    }
    std::vector<std::string> args;
    for (auto &[name, nested] : layout.fields)
      args.push_back(self(self, nested));
    return layout.cpp + "{" + target::join(args, ", ") + "}";
  };
  return build(build, plan.ids.at(type));
}

LogicalResult ScheduledModule::graphValues() {
  if (failed(initializers()))
    return failure();
  auto index = plan.definition.at(module.op);
  auto &live = plan.schedule.live[index];
  auto &checked = plan.schedule.checked[index];
  auto declare = [&](unsigned id, Type type, const std::string &name) {
    std::string storage = plan.type(type);
    if (checked[id])
      storage = "pyc_model::Computed<" + storage + ">";
    h << "    " << storage << " " << name << "{};\n";
  };
  fields.resize(def.wires.size());
  llvm::DenseSet<Value> storage;
  auto first = [&](Value v) { return def.valueWires.at(v).front(); };

  // Build the read expressions independently of textual SSA order. Only
  // true computations and bound inputs need storage. A child output names
  // the already produced field, never an entry point into its Work.
  for (auto [i, wire] : llvm::enumerate(def.wires)) {
    if (!live[i])
      continue;
    auto v = wire.endpoint.value;
    auto *op = v.getDefiningOp();
    auto &text = fields[i];
    if (!op) {
      auto arg = cast<BlockArgument>(v);
      if (root)
        text = "input_" + std::to_string(arg.getArgNumber()) + project(plan, wire);
      else {
        unsigned input = plan.schedule.inputSlot[index][i];
        auto name = "input_" + std::to_string(input);
        if (input == i)
          declare(input, wire.type, name);
        text = name + (checked[input] ? ".read()" : "");
      }
      continue;
    }
    if (wire.call) {
      auto &child = module.instances[bindings.graphCalls.at(op)];
      text = child.member + ".read_field_" + std::to_string(wire.call->output) + "()";
      continue;
    }
    if (isa<ac::StructGetOp, ac::StructCreateOp>(op))
      continue;
    if (auto read = dyn_cast<gfir::ReadOp>(op)) {
      if (history && history->field && !wire.endpoint.path.empty() &&
          wire.endpoint.path.front() != history->field) {
        text = "saved_" + identifier(wire.endpoint.path.front().getValue());
        continue;
      }
      if (history)
        text = historyRecord();
      else
        text = "state_" + identifier(read.getState()) +
               (isa<ac::TableType>(v.getType()) ? ".current()" : "");
    } else if (isa<ac::BitsConstantOp, ac::BitsConstant4Op, ac::ValueZeroOp>(op)) {
      auto value = typedExpression(plan, cast<OpResult>(v), {});
      if (failed(value))
        return failure();
      text = *value;
    } else {
      if (indexedView(op) || (history && !historyCone.contains(v)))
        continue;
      if (storage.insert(v).second)
        declare(first(v), v.getType(), slot(first(v)));
      text = slot(first(v)) + (checked[first(v)] ? ".read()" : "");
    }
    text += project(plan, wire);
  }

  // Follow only the corresponding field. Constructing a whole record here
  // would introduce false dependencies between valid and downstream ready.
  for (auto [id, wire] : llvm::enumerate(def.wires)) {
    if (!live[id] || !fields[id].empty())
      continue;
    SmallVector<unsigned> chain;
    unsigned at = id;
    while (fields[at].empty()) {
      auto &current = def.wires[at];
      auto *op = current.endpoint.value.getDefiningOp();
      if (!isa_and_nonnull<ac::StructCreateOp, ac::StructGetOp>(op))
        break;
      if (current.dependencies.size() != 1 || chain.size() >= def.wires.size())
        return op->emitOpError("expected a unique source for each Struct field");
      chain.push_back(at);
      at = current.dependencies.front();
    }
    for (unsigned alias : chain)
      fields[alias] = fields[at];
  }

  for (auto &[v, ids] : def.valueWires)
    graph[v] = assemble(v.getType(), ids);

  for (Operation &op : module.op->getRegion(0).front()) {
    if (auto call = dyn_cast<gfir::CallOp>(op)) {
      if (!bindings.graphCalls.contains(call) &&
          (!def.clocked || !def.clocked->fifoCalls.contains(call)))
        return call.emitOpError("unsupported module graph interface");
    } else if (!op.getNumResults() && !isa<gfir::RuleOp, gfir::MethodOp,
                 gfir::InstanceOp, gfir::YieldOp, gfir::VarOp>(op))
      return op.emitOpError("unsupported module graph effect");
    for (OpResult result : op.getResults())
      if (storage.contains(result) && failed(expression(result)))
        return failure();
  }

  if (!root) {
    for (auto [i, output] : llvm::enumerate(def.outputs)) {
      auto field = output.wire;
      if (!live[field])
        continue;
      auto &type = plan.type(def.wires[field].type);
      h << "    " << type << " read_field_" << i << "() const;\n";
      out << type << " " << module.className << "::read_field_" << i
          << "() const { return " << fields[field] << "; }\n";
    }
  } else {
    auto *yield = module.op->getRegion(0).front().getTerminator();
    for (auto [i, value] : llvm::enumerate(yield->getOperands()))
      out << plan.type(value.getType()) << " " << module.className << "::read_output_"
          << i << "() { return " << get(value) << "; }\n";
  }
  return success();
}

LogicalResult ScheduledModule::expression(OpResult result) {
  auto *op = result.getOwner();
  std::string expr, check;
  if (auto value = dyn_cast<gfir::ResultOp>(op)) {
    auto name = identifier(value.getRule());
    check = "if (!fire_" + name + ") throw pyc_model::Unavailable{}; ";
    expr = "result_" + name + "_" + std::to_string(value.getOrdinal());
  } else if (isa<gfir::CallOp>(op)) {
    auto use = def.clocked->fifoCalls.at(op);
    const auto &q = def.clocked->fifos[use.fifo];
    auto name = qname(q);
    using K = gfir::StructuredFifoAccess;
    unsigned lane = result.getResultNumber();
    if (use.access == K::RawIn || (use.access == K::Status && lane == 0))
      expr = "gfsim::Bits<1>(" + rawReady(q) + ")";
    else if (lane == (use.access == K::Status ? 1u : 0u))
      expr = "gfsim::Bits<1>(queue_" + name + ".valid())";
    else
      expr = "queue_" + name + ".data()";
  } else {
    std::vector<std::string> args;
    for (Value operand : op->getOperands()) {
      if (history && isa<ac::TableGetOp, ac::TableReadOp>(op) && ringRead(operand))
        args.push_back("ring.current()");
      else
        args.push_back(get(tableSource(op, operand)));
    }
    auto value = typedExpression(plan, result, args);
    if (failed(value))
      return failure();
    expr = std::move(*value);
  }
  if (constantTable(plan, result)) {
    check = "static const auto pyc_rows = " + expr + "; ";
    expr = "pyc_rows";
  }
  unsigned first = def.valueWires.at(result).front();
  if (plan.schedule.checked[plan.definition.at(module.op)][first])
    compute[result] = "    " + slot(first) + ".assign([&] { " + check +
                      "return " + expr + "; });\n";
  else if (!check.empty())
    compute[result] = "    { " + check + slot(first) + " = " + expr + "; }\n";
  else
    compute[result] = "    " + slot(first) + " = " + expr + ";\n";
  return success();
}

void ScheduledModule::emitInput(unsigned definition, StringRef receiver, unsigned port,
                                StringRef value, StringRef indent) {
  unsigned defId = plan.definition.at(model.modules[definition].op);
  out << indent << receiver << ".input_" << port;
  if (plan.schedule.checked[defId][port])
    out << ".assign([&] { return " << value << "; });\n";
  else
    out << " = " << value << ";\n";
}

void ScheduledModule::evaluate(const Evaluation &action) {
  if (action.child) {
    auto inst = cast<gfir::InstanceOp>(action.child);
    auto &child = module.instances[module.instanceByName.lookup(inst.getSymName())];
    emitInput(child.definition, child.member, action.destination, fields[action.field], "    ");
    return;
  }
  auto value = def.wires[action.field].endpoint.value;
  // An index-only Table view or a proven History shift has no allocation.
  if (auto found = compute.find(value); found != compute.end())
    out << found->second;
}
} // namespace acir::gfir_to_cpp
