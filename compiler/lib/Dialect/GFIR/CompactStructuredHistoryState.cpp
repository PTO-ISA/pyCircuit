#include "pycircuit/Dialect/GFIR/StructuredProgram.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/IRMapping.h"
#include "mlir/IR/SymbolTable.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringSet.h"
#include <bit>

using namespace mlir;

namespace acir::gfir {
namespace {

struct StateUpdate {
  VarOp variable;
  Value active;
  std::optional<unsigned> previous;
  SmallVector<ReadOp, 1> graphReads;
  SmallVector<ReadOp, 1> ruleReads;
};

struct HistoryPlan {
  RuleOp rule;
  Value guard;
  SmallVector<StateUpdate> updates;
  SmallVector<unsigned> history;
  SmallVector<unsigned, 2> scalars;
};

bool hasOtherAttributes(Operation *op, ArrayRef<StringRef> allowed) {
  return llvm::any_of(op->getAttrs(), [&](NamedAttribute attr) {
    return !llvm::is_contained(allowed, attr.getName().getValue());
  });
}

std::optional<HistoryPlan> planHistory(const StructuredDefinition &definition,
                                       ac::HardwareAnalysis &hardware) {
  auto module = definition.module;
  if (!definition.clocked || definition.explicitDomains || definition.hasChecks() ||
      !definition.inputAvailability.empty() || !definition.outputAvailability.empty() ||
      !definition.childStates.empty() || !definition.incomingStates.empty() ||
      !module.getBody().front().getOps<InstanceOp>().empty())
    return std::nullopt;
  const auto &clocked = *definition.clocked;
  if (clocked.variables.size() < 2 || clocked.rules.size() != 1 ||
      !clocked.methods.empty() || !clocked.boundVariables.empty() ||
      !clocked.fifos.empty() || !clocked.memories.empty() ||
      !clocked.dataCaptureUses.empty())
    return std::nullopt;
  const auto &rule = clocked.rules.front();
  auto operation = rule.operation;
  if (rule.sampled || !rule.requirements.empty() || !rule.checks.empty() ||
      !rule.guardCaptures.empty() || !rule.assertions.empty() ||
      !rule.observations.empty() || rule.afterSnapshot ||
      operation.getFunctionType().getNumResults() != 0 ||
      hasOtherAttributes(operation, {"sym_name", "function_type"}))
    return std::nullopt;
  auto &body = operation.getBody().front();
  HistoryPlan plan;
  plan.rule = operation;
  llvm::DenseMap<StringAttr, unsigned> stateNames;
  llvm::DenseMap<Operation *, unsigned> reads;
  for (auto [index, declaration] : llvm::enumerate(clocked.variables)) {
    auto variable = declaration;
    Type type = variable.getInitial().getType();
    auto width = hardware.getPackedWidth(type, {}, variable);
    if (!isa<ac::BitsType>(type) || failed(width) || !*width || *width > 64 ||
        variable.getResetValue() || hasOtherAttributes(variable, {"sym_name"}))
      return std::nullopt;
    stateNames.try_emplace(variable.getSymNameAttr(), index);
    plan.updates.push_back({variable, {}, {}, {}, {}});
  }
  auto uses = SymbolTable::getSymbolUses(&module.getBody());
  if (!uses)
    return std::nullopt;
  for (const auto &use : *uses) {
    auto symbol = use.getSymbolRef();
    auto found = stateNames.find(symbol.getRootReference());
    if (found == stateNames.end())
      continue;
    auto index = found->second;
    auto &update = plan.updates[index];
    auto *user = use.getUser();
    if (auto read = dyn_cast<ReadOp>(user)) {
      if (symbol != read.getStateAttr() ||
          read.getValue().getType() != update.variable.getInitial().getType() ||
          hasOtherAttributes(read, {"state"}))
        return std::nullopt;
      if (read->getBlock() == &body) {
        reads.try_emplace(read, index);
        update.ruleReads.push_back(read);
      } else if (read->getBlock() == &module.getBody().front()) {
        update.graphReads.push_back(read);
      } else {
        return std::nullopt;
      }
    } else if (auto write = dyn_cast<WriteOp>(user);
               !write || symbol != write.getStateAttr() || user->getBlock() != &body) {
      return std::nullopt;
    }
  }

  bool writing = false;
  for (Operation &op : body) {
    if (isa<ReadOp>(op)) {
      if (writing || !reads.contains(&op))
        return std::nullopt;
    } else if (auto write = dyn_cast<WriteOp>(op)) {
      writing = true;
      auto state = clocked.stateAccesses.find(write);
      auto select = write.getValue().getDefiningOp<ac::BitsSelectOp>();
      if (state == clocked.stateAccesses.end() || !select || write.getIndex() ||
          hasOtherAttributes(write, {"state"}))
        return std::nullopt;
      auto index = state->second;
      auto &update = plan.updates[index];
      auto hold = reads.find(select.getFalseValue().getDefiningOp());
      auto guard = dyn_cast<BlockArgument>(select.getCondition());
      if (update.active || hold == reads.end() || hold->second != index ||
          !guard || guard.getOwner() != &body)
        return std::nullopt;
      auto source = dyn_cast<BlockArgument>(operation.getCaptures()[guard.getArgNumber()]);
      if (!source || source.getOwner() != &module.getBody().front() ||
          (plan.guard && plan.guard != source))
        return std::nullopt;
      plan.guard = source;
      update.active = select.getTrueValue();
      if (auto previous = reads.find(update.active.getDefiningOp());
          previous != reads.end() && previous->second != index)
        update.previous = previous->second;
    } else if (!isa<YieldOp, ac::BitsConstantOp, ac::BitsConstant4Op, ac::BitsUnaryOp,
                    ac::BitsBinaryOp, ac::BitsCompareOp, ac::BitsSelectOp,
                    ac::BitsConcatOp, ac::BitsExtractOp, ac::BitsResizeOp>(op)) {
      // The proposal is computed in the graph, so even an inactive sample
      // must be able to evaluate it without effects or a new failure.
      return std::nullopt;
    }
  }

  SmallVector<std::optional<unsigned>> next(plan.updates.size());
  for (auto [index, update] : llvm::enumerate(plan.updates)) {
    if (!update.active || update.active.getType() != update.variable.getInitial().getType())
      return std::nullopt;
    if (update.previous) {
      auto &successor = next[*update.previous];
      if (successor)
        return std::nullopt;
      successor = index;
    }
  }
  std::optional<unsigned> head;
  for (auto [index, update] : llvm::enumerate(plan.updates)) {
    if (update.previous)
      continue;
    if (!next[index]) {
      plan.scalars.push_back(index);
      continue;
    }
    if (head)
      return std::nullopt;
    head = index;
  }
  if (!head)
    return std::nullopt;
  Value initial = plan.updates[*head].variable.getInitial();
  // One splat represents the exact common history initializer, including X/Z.
  for (auto row = head; row; row = next[*row]) {
    if (plan.updates[*row].variable.getInitial() != initial ||
        plan.history.size() == plan.updates.size())
      return std::nullopt;
    plan.history.push_back(*row);
  }
  if (plan.history.size() + plan.scalars.size() != plan.updates.size())
    return std::nullopt;
  return plan;
}

void applyHistory(mlir::ModuleOp package, const HistoryPlan &plan,
                  llvm::StringSet<> &usedNames) {
  auto rule = plan.rule;
  auto module = cast<ModuleOp>(rule->getParentOp());
  auto loc = rule.getLoc();
  OpBuilder builder(rule);
  auto make = [&](StringRef name, ValueRange operands = {}, TypeRange types = {},
                  ArrayRef<NamedAttribute> attrs = {}) {
    OperationState op(loc, name);
    op.addOperands(operands);
    op.addTypes(types);
    op.addAttributes(attrs);
    return builder.create(op);
  };
  auto named = [&](StringRef key, Attribute value) { return builder.getNamedAttr(key, value); };
  auto string = [&](StringRef value) { return builder.getStringAttr(value); };
  auto integer = [&](int64_t value) {
    auto location = builder.getDictionaryAttr({
        named("path", module.getSourceOwner().getAs<StringAttr>("path")),
        named("line", builder.getI64IntegerAttr(1)),
        named("column", builder.getI64IntegerAttr(1)),
        named("end_line", builder.getI64IntegerAttr(1)),
        named("end_column", builder.getI64IntegerAttr(1))});
    auto site = builder.getDictionaryAttr({
        named("definition", FlatSymbolRefAttr::get(module.getSymNameAttr())),
        named("ast_path", builder.getArrayAttr({}))});
    auto origin = builder.getDictionaryAttr({
        named("site", site), named("expansion", builder.getArrayAttr({}))});
    auto number = ac::MathIntAttr::get(builder.getContext(),
                                       llvm::APSInt(llvm::APInt(64, value), false));
    return ac::StaticExprAttr::get(builder.getContext(), builder.getDictionaryAttr({
        named("kind", string("literal")), named("location", location), named("origin", origin),
        named("value", builder.getDictionaryAttr({
            named("kind", string("integer")), named("value", number)}))}));
  };
  const unsigned rows = plan.history.size();
  auto head = plan.updates[plan.history.front()].variable;
  auto initial = head.getInitial();
  auto shape = builder.getArrayAttr({integer(rows)});
  auto table = ac::TableType::get(builder.getContext(), shape, initial.getType());
  auto indexWidth = std::bit_width(rows - 1);
  auto indexType = ac::BitsType::get(builder.getContext(), integer(indexWidth));
  Type bit = plan.guard.getType();
  // A flat compiler-owned name must avoid both existing types and namespace
  // prefixes. The emitter preserves distinct source names when escaping them.
  std::string name = "pyc_gfir_history_state";
  for (unsigned suffix = 1; !usedNames.insert(name).second; ++suffix)
    name = "pyc_gfir_history_state_" + std::to_string(suffix);
  auto structName = string(name);
  auto recordType = ac::StructType::get(builder.getContext(), structName);
  auto state = FlatSymbolRefAttr::get(head.getSymNameAttr());
  auto field = [&](StringAttr label, Type type) {
    return builder.getDictionaryAttr({named("name", label),
                                      named("type", TypeAttr::get(type))});
  };
  auto historyField = string("history");
  SmallVector<Attribute> fields{field(historyField, table)};
  SmallVector<StringAttr> scalarFields;
  SmallVector<Value> initialScalars;
  for (auto [ordinal, index] : llvm::enumerate(plan.scalars)) {
    auto variable = plan.updates[index].variable;
    auto value = variable.getInitial();
    initialScalars.push_back(value);
    auto label = string("value" + std::to_string(ordinal));
    scalarFields.push_back(label);
    fields.push_back(field(label, value.getType()));
  }
  {
    OpBuilder::InsertionGuard guard(builder);
    builder.setInsertionPointToStart(package.getBody());
    make(ac::StructOp::getOperationName(), {}, {},
         {named("sym_name", structName),
          named("fields", builder.getArrayAttr(fields))});
  }

  auto initialTable = make(ac::TableSplatOp::getOperationName(), {initial}, {table},
                           {named("shape", shape)})->getResult(0);
  auto record = [&](Value history, ValueRange scalars) {
    SmallVector<Value> values{history};
    values.append(scalars.begin(), scalars.end());
    return make(ac::StructCreateOp::getOperationName(), values, {recordType})->getResult(0);
  };
  make(VarOp::getOperationName(), {record(initialTable, initialScalars)}, {},
       {named("sym_name", head.getSymNameAttr())});
  auto read = [&] {
    return make(ReadOp::getOperationName(), {}, {recordType}, {named("state", state)})->getResult(0);
  };
  auto current = read();
  auto getField = [&](StringAttr name, Type type) {
    return make(ac::StructGetOp::getOperationName(), {current}, {type},
                {named("field", name)})->getResult(0);
  };
  auto constantIndex = [&](unsigned index) {
    auto pattern = llvm::APInt(indexWidth, index);
    std::string text(indexWidth, '0');
    for (unsigned i = 0; i < indexWidth; ++i)
      if (pattern[i])
        text[indexWidth - i - 1] = '1';
    return make(ac::BitsConstant4Op::getOperationName(), {}, {indexType},
                {named("pattern", string(text))})->getResult(0);
  };
  auto history = getField(historyField, table);

  // Find the active expression slice first. The packed update replaces the
  // per-lane shift and hold operations, so their old-state reads need no
  // individual Table lookups.
  auto &body = rule.getBody().front();
  auto appended = plan.updates[plan.history.front()].active;
  SmallVector<Value> work{appended};
  for (unsigned index : plan.scalars)
    work.push_back(plan.updates[index].active);
  llvm::SmallPtrSet<Operation *, 16> live;
  llvm::SmallDenseSet<Value> liveCaptures;
  while (!work.empty()) {
    auto value = work.pop_back_val();
    if (auto *op = value.getDefiningOp()) {
      if (live.insert(op).second)
        work.append(op->operand_begin(), op->operand_end());
    } else {
      liveCaptures.insert(value);
    }
  }
  auto needsPrevious = [&](unsigned index) {
    const auto &update = plan.updates[index];
    return llvm::any_of(update.ruleReads, [&](ReadOp read) {
      return live.contains(read);
    }) || llvm::any_of(update.graphReads, [&](ReadOp read) {
      return llvm::any_of(read.getValue().getUses(), [&](OpOperand &use) {
        return use.getOwner() != rule ||
               liveCaptures.contains(body.getArgument(use.getOperandNumber()));
      });
    });
  };
  SmallVector<Value> previous(plan.updates.size());
  for (auto [index, field, value] : llvm::zip(plan.scalars, scalarFields, initialScalars))
    if (needsPrevious(index))
      previous[index] = getField(field, value.getType());
  for (auto [i, index] : llvm::enumerate(plan.history))
    if (needsPrevious(index))
      previous[index] = make(ac::TableGetOp::getOperationName(), {history, constantIndex(i)},
                             {initial.getType(), bit})->getResult(0);

  for (auto [index, update] : llvm::enumerate(plan.updates))
    if (previous[index])
      for (auto graphRead : update.graphReads)
        graphRead.getValue().replaceAllUsesWith(previous[index]);
  IRMapping mapping;
  mapping.map(body.getArguments(), rule.getCaptures());
  for (auto [index, update] : llvm::enumerate(plan.updates))
    for (auto read : update.ruleReads)
      if (live.erase(read))
        mapping.map(read.getValue(), previous[index]);
  for (Operation &op : body)
    if (live.contains(&op))
      builder.clone(op, mapping);
  auto rotated = make(ac::TableViewOp::getOperationName(), {history}, {table}, {
      named("kind", string("rotate")), named("parameters", builder.getDictionaryAttr({
          named("axis", integer(0)), named("offset", integer(-1))}))})->getResult(0);
  OperationState map(loc, ac::TableMapOp::getOperationName());
  map.addOperands({rotated, mapping.lookup(appended)});
  map.addTypes(table);
  map.addAttribute("shape", shape);
  map.addAttribute("operandSegmentSizes", builder.getDenseI32ArrayAttr({1, 1}));
  map.addRegion();
  auto *shifted = builder.create(map);
  {
    OpBuilder::InsertionGuard guard(builder);
    auto *row = new Block();
    shifted->getRegion(0).push_back(row);
    auto ordinal = row->addArgument(indexType, loc);
    auto old = row->addArgument(initial.getType(), loc);
    auto inserted = row->addArgument(initial.getType(), loc);
    builder.setInsertionPointToEnd(row);
    auto first = make(ac::BitsCompareOp::getOperationName(), {ordinal, constantIndex(0)}, {bit},
                      {named("predicate", string("eq"))})->getResult(0);
    auto next = make(ac::BitsSelectOp::getOperationName(), {first, inserted, old},
                     {initial.getType()})->getResult(0);
    make(ac::YieldOp::getOperationName(), {next});
  }
  SmallVector<Value> proposedScalars;
  for (unsigned index : plan.scalars)
    proposedScalars.push_back(mapping.lookup(plan.updates[index].active));
  auto proposed = record(shifted->getResult(0), proposedScalars);

  OperationState replacement(loc, RuleOp::getOperationName());
  replacement.addOperands({proposed, plan.guard});
  replacement.addAttribute("sym_name", rule.getSymNameAttr());
  replacement.addAttribute("function_type", TypeAttr::get(
      builder.getFunctionType({recordType, bit}, {})));
  replacement.addRegion();
  auto *updated = builder.create(replacement);
  auto *ordered = new Block();
  updated->getRegion(0).push_back(ordered);
  auto proposal = ordered->addArgument(recordType, loc);
  auto enabled = ordered->addArgument(bit, loc);
  builder.setInsertionPointToEnd(ordered);
  auto committed = read();
  OperationState branch(loc, IfOp::getOperationName());
  branch.addOperands(enabled);
  branch.addTypes(recordType);
  branch.addRegion();
  branch.addRegion();
  auto *choice = builder.create(branch);
  Value alternatives[] = {proposal, committed};
  for (auto [i, value] : llvm::enumerate(alternatives)) {
    OpBuilder::InsertionGuard guard(builder);
    auto *arm = new Block();
    choice->getRegion(i).push_back(arm);
    builder.setInsertionPointToEnd(arm);
    make(YieldOp::getOperationName(), {value});
  }
  make(WriteOp::getOperationName(), choice->getResults(), {}, {named("state", state)});
  make(YieldOp::getOperationName());

  rule.erase();
  for (const auto &update : plan.updates) {
    for (ReadOp read : update.graphReads)
      read.erase();
    update.variable->erase();
  }
}

} // namespace

bool compactStructuredHistoryState(mlir::ModuleOp package,
                                  const StructuredProgram &program) {
  auto selected = program.root;
  // This rewrite relies on the closed hardware plan to prove eligibility.
  if (program.hierarchy || selected.getKind() != "module")
    return false;
  ac::HardwareAnalysis hardware(package);
  SmallVector<HistoryPlan> plans;
  for (const auto &definition : program.definitions)
    if (auto plan = planHistory(definition, hardware))
      plans.push_back(std::move(*plan));
  llvm::StringSet<> usedNames;
  for (Operation &op : *package.getBody())
    if (auto name = op.getAttrOfType<StringAttr>("sym_name"))
      usedNames.insert(name.getValue().split('.').first);
  for (const auto &plan : plans)
    applyHistory(package, plan, usedNames);
  return !plans.empty();
}

} // namespace acir::gfir
