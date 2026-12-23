// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit/Analysis/GFIR/TableAnalysis.h"
#include "pycircuit/Dialect/GFIR/StructuredProgram.h"
#include "mlir/Interfaces/SideEffectInterfaces.h"
#include "mlir/Pass/Pass.h"
#include "mlir/Pass/PassRegistry.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"

using namespace mlir;

namespace acir::gfir {
namespace {

constexpr StringLiteral kindAttr = "gfir.table_kind";
constexpr StringLiteral patternAttr = "gfir.table_pattern";

bool literalIs(DictionaryAttr parameters, StringRef name, StringRef expected) {
  auto expr = parameters.getAs<ac::StaticExprAttr>(name);
  if (!expr)
    return false;
  auto tree = expr.getTree();
  auto kind = tree.getAs<StringAttr>("kind");
  auto value = tree.getAs<DictionaryAttr>("value");
  if (!kind || kind.getValue() != "literal" || !value)
    return false;
  auto number = value.getAs<ac::MathIntAttr>("value");
  return number && number.getCanonicalValue() == expected;
}

// Recognize only the canonical transition emitted by compact-history-state.
// A rotate alone is a view. It says nothing about the next state.
Value shiftedSample(Value value, VarOp state, StringAttr field) {
  auto map = value.getDefiningOp<ac::TableMapOp>();
  if (!map || map->getNumResults() != 1 || map.getTables().size() != 1 ||
      map.getCaptures().size() != 1 || map.getShape().size() != 1)
    return {};
  auto rotate = map.getTables().front().getDefiningOp<ac::TableViewOp>();
  if (!rotate || rotate.getKind() != "rotate" ||
      !literalIs(rotate.getParameters(), "axis", "0") ||
      !literalIs(rotate.getParameters(), "offset", "-1"))
    return {};
  Value old = rotate.getInput();
  if (field) {
    auto get = old.getDefiningOp<ac::StructGetOp>();
    if (!get || get.getFieldAttr() != field)
      return {};
    old = get.getValue();
  }
  auto read = old.getDefiningOp<ReadOp>();
  if (!read || read.getStateAttr().getAttr() != state.getSymNameAttr() ||
      read->getBlock() != state->getBlock())
    return {};
  Block &row = map.getBody().front();
  if (row.getNumArguments() != 3 || row.getTerminator()->getNumOperands() != 1)
    return {};
  auto select = row.getTerminator()->getOperand(0).getDefiningOp<ac::BitsSelectOp>();
  if (!select || select.getTrueValue() != row.getArgument(2) ||
      select.getFalseValue() != row.getArgument(1))
    return {};
  auto cmp = select.getCondition().getDefiningOp<ac::BitsCompareOp>();
  if (!cmp || cmp.getPredicate() != "eq" || cmp.getLhs() != row.getArgument(0))
    return {};
  auto zero = cmp.getRhs().getDefiningOp<ac::BitsConstant4Op>();
  if (!zero || zero.getPattern().find_first_not_of('0') != StringRef::npos)
    return {};
  return map.getCaptures().front();
}

// Require an isolated single writer, a true arm containing the proposed
// version, and a false arm holding the same state. Other update forms stay
// general, even if part of their dataflow happens to look like a shift.
void findHistory(ModuleOp module, const ac::HardwareAnalysis &hardware,
                 TableAnalysis &result) {
  Block &graph = module.getBody().front();
  auto vars = graph.getOps<VarOp>();
  auto rules = graph.getOps<RuleOp>();
  if (!llvm::hasSingleElement(vars) || !llvm::hasSingleElement(rules) ||
      !graph.getOps<MethodOp>().empty() || !graph.getOps<InstanceOp>().empty())
    return;
  VarOp state = *vars.begin();
  RuleOp rule = *rules.begin();
  Block &body = rule.getBody().front();
  if (body.getNumArguments() != 2 || rule.getCaptures().size() != 2 ||
      body.getOperations().size() != 4)
    return;
  auto read = dyn_cast<ReadOp>(body.front());
  auto write = dyn_cast<WriteOp>(body.back().getPrevNode());
  if (!read || !write || write.getIndex() || write.getFieldsAttr() ||
      write.getStateAttr() != read.getStateAttr() ||
      read.getStateAttr().getAttr() != state.getSymNameAttr())
    return;
  auto branch = write.getValue().getDefiningOp<IfOp>();
  if (!branch || branch.getPredicate() != body.getArgument(1))
    return;
  auto yields = [](Region &region, Value expected) {
    Block &arm = region.front();
    return llvm::hasSingleElement(arm) && arm.back().getNumOperands() == 1 &&
           arm.back().getOperand(0) == expected;
  };
  if (!yields(branch.getThenBody(), body.getArgument(0)) ||
      !yields(branch.getElseBody(), read.getValue()))
    return;

  Value proposed = rule.getCaptures().front();
  StringAttr field;
  if (auto record = proposed.getDefiningOp<ac::StructCreateOp>()) {
    auto definition = hardware.lookupStruct(cast<ac::StructType>(proposed.getType()));
    if (!definition || definition.getFields().empty() || record.getValues().empty())
      return;
    field = cast<DictionaryAttr>(definition.getFields()[0]).getAs<StringAttr>("name");
    proposed = record.getValues().front();
  }
  if (Value sample = shiftedSample(proposed, state, field))
    result.history.try_emplace(state, HistoryShift{
        field, rule.getCaptures()[1], sample, write.getOperation()});
}

struct Fields {
  SmallVector<NamedAttribute> kinds, patterns;
  void add(StringAttr key, TableClassification tags) {
    if (tags.kind) {
      kinds.emplace_back(key, tags.kind);
      patterns.emplace_back(key, tags.pattern);
    }
  }
  TableClassification finish(MLIRContext *ctx) const {
    if (kinds.empty())
      return {};
    return {DictionaryAttr::get(ctx, kinds), DictionaryAttr::get(ctx, patterns)};
  }
};

struct Classifier {
  Classifier(MLIRContext *ctx, const ac::HardwareAnalysis &hardware,
             TableAnalysis &result)
      : ctx(ctx), hardware(hardware), result(result) {}
  MLIRContext *ctx;
  const ac::HardwareAnalysis &hardware;
  TableAnalysis &result;
  llvm::DenseMap<Type, TableClassification> stateTypes;
  llvm::DenseSet<Value> constants;

  TableClassification leaf(StringRef kind, StringRef pattern = "general") {
    return {StringAttr::get(ctx, kind), StringAttr::get(ctx, pattern)};
  }

  // Cache the layout by type. A history proof overrides only its actual
  // declaration, never another instance of a structurally identical record.
  TableClassification stateType(Type type) {
    if (isa<ac::TableType>(type))
      return leaf("state");
    auto record = dyn_cast<ac::StructType>(type);
    if (!record)
      return {};
    auto [pos, inserted] = stateTypes.try_emplace(type, TableClassification{});
    if (!inserted)
      return pos->second;
    auto definition = hardware.lookupStruct(record);
    if (!definition)
      return {};
    Fields fields;
    for (auto entry : definition.getFields()) {
      auto field = cast<DictionaryAttr>(entry);
      fields.add(field.getAs<StringAttr>("name"),
                 stateType(field.getAs<TypeAttr>("type").getValue()));
    }
    return stateTypes[type] = fields.finish(ctx);
  }

  TableClassification state(VarOp var) {
    auto tags = stateType(var.getInitial().getType());
    auto shift = result.history.find(var);
    if (!tags.kind || shift == result.history.end())
      return tags;
    if (!shift->second.field)
      return leaf("state", "shift_history");
    NamedAttrList patterns(cast<DictionaryAttr>(tags.pattern));
    patterns.set(shift->second.field, StringAttr::get(ctx, "shift_history"));
    return {tags.kind, patterns.getDictionary(ctx)};
  }

  TableClassification produced(Value value) const {
    auto output = dyn_cast<OpResult>(value);
    if (!output)
      return {};
    auto tags = result.classifications.lookup(output.getOwner());
    if (!tags.kind || output.getOwner()->getNumResults() == 1)
      return tags;
    auto key = "r" + std::to_string(output.getResultNumber());
    return {cast<DictionaryAttr>(tags.kind).get(key),
            cast<DictionaryAttr>(tags.pattern).get(key)};
  }

  TableClassification classify(Operation *op) {
    if (auto module = dyn_cast<ModuleOp>(op))
      findHistory(module, hardware, result);
    if (auto var = dyn_cast<VarOp>(op))
      return state(var);
    if (auto rule = dyn_cast<RuleOp>(op)) {
      for (auto [input, arg] : llvm::zip(rule.getCaptures(),
                                         rule.getBody().front().getArguments()))
        if (constants.contains(input))
          constants.insert(arg);
    }
    if (op->getName().getDialectNamespace() != "ac" || !op->getNumResults())
      return {};
    // Verified map regions are pure and isolated. Their row arguments are
    // determined by the shape, table inputs and explicit captures.
    bool closed = isMemoryEffectFree(op) &&
                  (op->getNumOperands() ||
                   isa<ac::BitsConstantOp, ac::BitsConstant4Op, ac::EnumCreateOp>(op)) &&
                  llvm::all_of(op->getOperands(),
                               [&](Value v) { return constants.contains(v); });
    if (closed)
      constants.insert(op->result_begin(), op->result_end());
    if (isa<ac::TableViewOp>(op))
      return leaf("view");
    if (isa<ac::TableCreateOp, ac::TableSplatOp, ac::TableMapOp>(op)) {
      auto tags = leaf(closed ? "constant" : "computed");
      if (op->getNumResults() == 1)
        return tags;
      Fields results;
      for (unsigned i = 0; i < op->getNumResults(); ++i)
        results.add(StringAttr::get(ctx, "r" + std::to_string(i)), tags);
      return results.finish(ctx);
    }
    if (auto record = dyn_cast<ac::StructCreateOp>(op)) {
      auto type = cast<ac::StructType>(record.getResult().getType());
      if (!stateType(type).kind)
        return {};
      Fields fields;
      for (auto [attr, input] :
           llvm::zip(hardware.lookupStruct(type).getFields(), record.getValues()))
        fields.add(cast<DictionaryAttr>(attr).getAs<StringAttr>("name"),
                   produced(input));
      return fields.finish(ctx);
    }
    return {};
  }
};

class ClassifyTablesPass
    : public PassWrapper<ClassifyTablesPass, OperationPass<mlir::ModuleOp>> {
public:
  MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(ClassifyTablesPass)
  StringRef getArgument() const final { return "gfir-classify-tables"; }
  StringRef getDescription() const final {
    return "Recompute table ownership, value kind and shift-history proofs";
  }
  void runOnOperation() final {
    auto package = getOperation();
    clearTableAnnotations(package);
    auto program = analyzeStructured(package);
    if (failed(program))
      return signalPassFailure();
    program->tables.annotate();
  }
};

} // namespace

LogicalResult analyzeTables(mlir::ModuleOp package,
                            const ac::HardwareAnalysis &hardware,
                            TableAnalysis &result) {
  result.classifications.clear();
  result.history.clear();
  result.views.clear();
  Classifier classifier(package.getContext(), hardware, result);
  auto status = package.walk<WalkOrder::PreOrder>([&](Operation *op) {
    auto expected = classifier.classify(op);
    if (expected.kind)
      result.classifications.try_emplace(op, expected);
    auto kind = op->getAttr(kindAttr);
    auto pattern = op->getAttr(patternAttr);
    if (!kind && !pattern)
      return WalkResult::advance();
    if (!kind || !pattern)
      op->emitOpError("requires gfir.table_kind and gfir.table_pattern together");
    else if (!expected.kind)
      op->emitOpError("table classification is not allowed on this operation");
    else if (kind != expected.kind || pattern != expected.pattern)
      op->emitOpError() << "incorrect table classification, expected "
                        << kindAttr << " = " << expected.kind << ", "
                        << patternAttr << " = " << expected.pattern;
    else
      return WalkResult::advance();
    return WalkResult::interrupt();
  });
  return success(!status.wasInterrupted());
}

LogicalResult buildTableIndices(const ac::HardwareAnalysis &hardware,
                                TableAnalysis &result) {
  for (const auto &[op, classification] : result.classifications) {
    auto view = dyn_cast<ac::TableViewOp>(op);
    if (!view || view.getInput().getType().getShape().size() != 1 ||
        view.getResult().getType().getShape().size() != 1)
      continue;
    TableIndexTransform transform;
    // Rank-one reshape/transpose preserve the ordinal. The verified slice
    // is affine, so two source ordinals suffice even for a very large table.
    if (view.getKind() == "slice" || view.getKind() == "rotate") {
      auto base = hardware.getViewSourceOrdinal(view, 0);
      auto size = hardware.getTableSize(view.getResult().getType(), {}, view);
      if (failed(base) || failed(size))
        return failure();
      transform.offset = *base;
      if (view.getKind() == "rotate") {
        if (*base)
          transform.wrap = *size;
      } else if (*size > 1) {
        auto second = hardware.getViewSourceOrdinal(view, 1);
        if (failed(second))
          return failure();
        transform.stride = *second - *base;
      }
    }
    result.views[op] = transform;
  }
  return success();
}

LogicalResult verifyTableAnnotations(mlir::ModuleOp package) {
  auto found = package.walk([](Operation *op) {
    return op->hasAttr(kindAttr) || op->hasAttr(patternAttr)
               ? WalkResult::interrupt()
               : WalkResult::advance();
  });
  if (!found.wasInterrupted())
    return success();
  TableAnalysis result;
  return analyzeTables(package, ac::HardwareAnalysis(package), result);
}

void TableAnalysis::annotate() const {
  for (const auto &[op, tags] : classifications) {
    op->setAttr(kindAttr, tags.kind);
    op->setAttr(patternAttr, tags.pattern);
  }
}

void clearTableAnnotations(mlir::ModuleOp package) {
  package.walk([](Operation *op) {
    op->removeAttr(kindAttr);
    op->removeAttr(patternAttr);
  });
}

void registerTableAnalysisPass() { PassRegistration<ClassifyTablesPass>(); }

} // namespace acir::gfir
