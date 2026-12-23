#include "Target/GFIRToCpp/Emit/Scheduled.h"

using namespace mlir;
namespace acir::gfir_to_cpp {

// The proof in TableAnalysis is intentionally narrow: a single state and
// Rule, a hold arm, and one sampled element shifted into ordinal zero.
// Only demanded whole-value uses may materialize a copy of the ring.
bool ScheduledModule::ringRead(Value value) const {
  if (history->field) {
    auto get = value.getDefiningOp<ac::StructGetOp>();
    if (!get || get.getFieldAttr() != history->field)
      return false;
    value = get.getValue();
  }
  return bool(value.getDefiningOp<gfir::ReadOp>());
}

std::string ScheduledModule::historyRecord() const {
  const std::string snapshot = "ring.current().materialize()";
  if (!history->field)
    return snapshot;
  auto var = def.clocked->variables.front();
  std::string record = plan.type(var.getInitial().getType()) + "{" + snapshot;
  for (auto &[key, value] : historyFields)
    record += ", saved_" + key;
  return record + "}";
}

LogicalResult ScheduledModule::planHistory() {
  if (!def.clocked || module.rules.empty() || def.clocked->variables.size() != 1)
    return success();
  auto var = def.clocked->variables.front();
  const auto &facts = plan.program.tables.history;
  auto found = facts.find(var);
  if (found == facts.end())
    return success();
  auto rule = cast<gfir::RuleOp>(module.rules.front().op);
  // The ring shortcut implements only a shift effect, not Rule results.
  if (signature(rule).getNumResults())
    return success();
  history = &found->second;
  std::string fire = "fire_" + nameOf(rule);
  Type rows = var.getInitial().getType();
  if (history->field) {
    auto record = rule.getCaptures().front().getDefiningOp<ac::StructCreateOp>();
    const auto &layout = plan.types[plan.ids.at(rows)];
    rows = record.getValues().front().getType();
    for (unsigned i = 1; i < layout.fields.size(); ++i) {
      auto key = layout.fields[i].first;
      auto next = record.getValues()[i];
      historyFields.emplace_back(key, next);
      h << "    " << plan.type(next.getType()) << " saved_" << key << "{}, proposed_"
        << key << "{};\n";
      commit += "    if (" + fire + " && shifting) saved_" + key +
                " = proposed_" + key + ";\n";
    }
  }
  h << "    gfsim::HistoryTable<" << plan.type(rows) << "::row_type, "
    << plan.type(rows) << "::size> ring;\n"
    << "    bool shifting = false;\n";
  clear += "    ring.discard();\n    shifting = false;\n";
  commit += "    ring.commit(" + fire + ");\n";

  // Drop the proven rotate/map cone. An independent user of an intermediate
  // still keeps it alive. A direct row lookup reads the logical ring index.
  SmallVector<Value> stack{var.getInitial(), history->enable, history->sample};
  for (auto &[key, value] : historyFields)
    stack.push_back(value);
  auto *yield = module.op->getRegion(0).front().getTerminator();
  llvm::append_range(stack, yield->getOperands());
  while (!stack.empty()) {
    auto value = stack.pop_back_val();
    auto *op = value.getDefiningOp();
    if (!op || !historyCone.insert(value).second)
      continue;
    if (auto get = dyn_cast<ac::StructGetOp>(op);
        get && get.getValue().getDefiningOp<gfir::ReadOp>() &&
        get.getFieldAttr() != history->field)
      continue;
    for (Value input : op->getOperands())
      if (!isa<ac::TableGetOp, ac::TableReadOp>(op) || !ringRead(input))
        stack.push_back(input);
  }
  return success();
}

void ScheduledModule::historyRule() {
  out << "    shifting = " << get(history->enable) << ".toBool();\n"
      << "    if (shifting) {\n        ring.view().shift("
      << get(history->sample) << ");\n";
  for (auto &[key, next] : historyFields)
    out << "        proposed_" << key << " = " << get(next) << ";\n";
  out << "    }\n";
}

} // namespace acir::gfir_to_cpp
