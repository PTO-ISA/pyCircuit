// SPDX-License-Identifier: BSD-3-Clause
#include "Target/GFIRToCpp/Emit/Scheduled.h"
#include "Target/GFIRToCpp/Emit/EmitTables.h"
#include "pycircuit/Analysis/GFIR/ConstructionPlan.h"

using namespace mlir;
namespace acir::gfir_to_cpp {
namespace {
std::string slot(unsigned field) { return "value_" + std::to_string(field); }
std::string storageSlot(const gfir::StructuredDefinition &def, unsigned field) {
  auto *op = def.wires[field].endpoint.value.getDefiningOp();
  bool indexed = def.construction && def.construction->domain(op);
  return slot(field) + (indexed ? "[lane]" : "");
}

// A Table remains a single C++ value even if the semantic graph distinguishes
// fields of its rows. Only descend through actual Struct members.
std::string project(const TypedPlan &plan, const gfir::StructuredWire &wire,
                    unsigned aggregateDepth = 0) {
  auto type = plan.ids.at(wire.endpoint.value.getType());
  std::string path;
  for (auto field : ArrayRef<StringAttr>(wire.endpoint.path).drop_back(aggregateDepth)) {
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

std::string inputName(const TypedPlan &plan, const gfir::StructuredDefinition &def,
                      unsigned slot, unsigned aggregateDepth = 0) {
  const auto &wire = def.wires[slot];
  auto value = wire.endpoint.value;
  if (!plan.wholeStructs.contains(value))
    return "input_" + std::to_string(slot);
  return "input_" + std::to_string(def.valueWires.at(value).front()) +
         project(plan, wire, aggregateDepth);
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
std::string ScheduledModule::assemble(Type type, ArrayRef<unsigned> ids,
                                       ArrayRef<unsigned> demand) const {
  if (ids.size() == 1 && !isa<ac::StructType>(type))
    return fields[ids.front()];
  unsigned pos = 0;
  auto build = [&](auto &&self, TypeId id) -> std::string {
    auto &layout = plan.types[id];
    if (layout.fields.empty()) {
      unsigned start = pos;
      auto field = ids[pos++];
      while (pos < ids.size() && def.wires[ids[pos]].low == def.wires[field].low)
        ++pos;
      if (!demand.empty()) {
        auto &live = plan.schedule.live[plan.definition.at(module.op)];
        if (!llvm::any_of(demand.slice(start, pos - start), [&](unsigned i) { return live[i]; }))
          return layout.cpp + "{}";
      }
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
    if (def.construction)
      if (auto domain = def.construction->domain(def.wires[id].endpoint.value.getDefiningOp()))
        storage = "::std::array<" + storage + ", " + std::to_string(domain->active.size()) + ">";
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
      else if (plan.wholeStructs.contains(v)) {
        if (i == first(v))
          declare(i, v.getType(), "input_" + std::to_string(i));
        text = inputName(plan, def, i);
      } else {
        unsigned input = plan.schedule.inputSlot[index][i];
        auto name = "input_" + std::to_string(input);
        if (input == i)
          declare(input, wire.type, name);
        text = name + (checked[input] ? ".read()" : "");
      }
      continue;
    }
    if (auto read = dyn_cast<ac::StaticGetOp>(op);
        read && read.getKind() == "select" && wire.dependencies.size() == 1 &&
        def.wires[wire.dependencies.front()].call) {
      // Reading a single output field must not sample a sibling whose
      // producing transaction has yet to run (e.g. status.done vs rx_bytes).
      text = indexedChildField(read, wire.dependencies.front());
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
      text = storageSlot(def, first(v)) + (checked[first(v)] ? ".read()" : "");
    }
    text += project(plan, wire);
  }

  for (auto [id, source] : llvm::enumerate(bindings.fieldSources))
    if (id != source)
      fields[id] = fields[source];

  // A whole-value consumer (e.g. a Rule capturing a packet for a state
  // write) can use the same storage as a transfer. Projections still use
  // fields[] so they never acquire dependencies on the other members.
  for (auto &[v, ids] : def.valueWires) {
    if (!plan.wholeStructs.contains(v)) {
      graph[v] = assemble(v.getType(), ids);
    } else if (auto arg = dyn_cast<BlockArgument>(v)) {
      graph[v] = "input_" + std::to_string(root ? arg.getArgNumber() : ids.front());
    } else {
      graph[v] = storageSlot(def, ids.front());
    }
  }

  for (Operation &op : module.op->getRegion(0).front()) {
    if (auto call = dyn_cast<gfir::CallOp>(op)) {
      if (!bindings.graphCalls.contains(call) &&
          (!def.clocked || !def.clocked->fifoCalls.contains(call)))
        return call.emitOpError("unsupported module graph interface");
    } else if (!op.getNumResults() && !isa<gfir::RuleOp, gfir::MethodOp,
                 gfir::InstanceOp, gfir::StaticForOp, gfir::YieldOp, gfir::VarOp>(op))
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
  if (auto read = dyn_cast<ac::StaticGetOp>(op)) {
    expr = indexedValue(read);
  } else if (auto value = dyn_cast<gfir::ResultOp>(op)) {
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
  if (constantTable(plan, result) && !(def.construction && def.construction->domain(op))) {
    check = "static const auto pyc_rows = " + expr + "; ";
    expr = "pyc_rows";
  }
  unsigned first = def.valueWires.at(result).front();
  if (plan.schedule.checked[plan.definition.at(module.op)][first])
    compute[result] = "    " + storageSlot(def, first) + ".assign([&] { " + check +
                      "return " + expr + "; });\n";
  else if (!check.empty())
    compute[result] = "    { " + check + storageSlot(def, first) + " = " + expr + "; }\n";
  else
    compute[result] = "    " + storageSlot(def, first) + " = " + expr + ";\n";
  return success();
}

const std::string &ScheduledModule::transferValue(unsigned field, unsigned aggregateDepth) const {
  return aggregateDepth ? get(def.wires[field].endpoint.value) : fields[field];
}

void ScheduledModule::emitInput(unsigned definition, StringRef receiver, unsigned port,
                                StringRef value, StringRef indent, unsigned aggregateDepth) {
  unsigned defId = plan.definition.at(model.modules[definition].op);
  out << indent << receiver << "."
      << inputName(plan, plan.program.definitions[defId], port, aggregateDepth);
  if (plan.schedule.checked[defId][port])
    out << ".assign([&] { return " << value << "; });\n";
  else
    out << " = " << value << ";\n";
}

void ScheduledModule::evaluate(const Evaluation &action) {
  if (action.child) {
    auto inst = cast<gfir::InstanceOp>(action.child);
    auto &child = module.instances[module.instanceByName.lookup(inst.getSymName())];
    emitInput(child.definition, child.member, action.destination,
              transferValue(action.field, action.aggregateDepth), "    ", action.aggregateDepth);
    return;
  }
  auto value = def.wires[action.field].endpoint.value;
  // An index-only Table view or a proven History shift has no allocation.
  if (auto found = compute.find(value); found != compute.end())
    out << found->second;
}
} // namespace acir::gfir_to_cpp
