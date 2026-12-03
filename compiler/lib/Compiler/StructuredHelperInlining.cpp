#include "StructuredHelperInlining.h"

#include "Dialect/ACIR/ACIRSourceContracts.h"
#include "Dialect/ACIR/SourceCheckBudget.h"
#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "pycircuit/Dialect/ACIR/HardwareAnalysis.h"
#include "pycircuit/Dialect/GFIR/GFIROps.h"
#include "pycircuit/Dialect/SAC/SACOps.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/IRMapping.h"
#include "mlir/IR/SymbolTable.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/Support/MathExtras.h"
#include <algorithm>
#include <limits>

using namespace mlir;

namespace acir::compiler {
namespace {

constexpr unsigned maxHelperNesting = 256;

class HelperInliner {
public:
  explicit HelperInliner(ModuleOp package) : symbols(package), hardware(package) {
    budget.setPhase("structured helper expansion");
  }

  FailureOr<SmallVector<Value>> call(func::CallOp call, ValueRange operands,
                                    OpBuilder &builder);
  LogicalResult lowerMatch(sac::MatchOp match);
  LogicalResult graphIf(Operation &branch);

private:
  LogicalResult clone(Operation &operation, OpBuilder &builder,
                      IRMapping &mapping);
  LogicalResult lowerIf(Operation &branch, OpBuilder &builder,
                        IRMapping &mapping);
  FailureOr<SmallVector<Value>> lowerArm(Block &block, OpBuilder &builder,
                                         IRMapping mapping);
  FailureOr<Value> choose(Operation &site, OpBuilder &builder, Value condition,
                          Value yes, Value no, Type type);
  Operation *make(OpBuilder &builder, Operation &site, StringRef name,
                  ValueRange operands, TypeRange results,
                  ArrayRef<NamedAttribute> attrs = {});

  SymbolTable symbols;
  ac::HardwareAnalysis hardware;
  ac::detail::SourceCheckBudget budget{ac::HardwareSourceCheckLimits{}};
  llvm::SmallPtrSet<Operation *, 8> active;
};

Operation *HelperInliner::make(OpBuilder &builder, Operation &site,
                               StringRef name, ValueRange operands,
                               TypeRange results,
                               ArrayRef<NamedAttribute> attrs) {
  OperationState state(site.getLoc(), name);
  state.addOperands(operands);
  state.addTypes(results);
  state.addAttributes(attrs);
  return builder.create(state);
}

FailureOr<Value> HelperInliner::choose(Operation &site, OpBuilder &builder,
                                       Value condition, Value yes, Value no,
                                       Type type) {
  if (failed(budget.debit(8, &site)))
    return failure();
  if (!ac::areEquivalentHardwareTypes(yes.getType(), type) ||
      !ac::areEquivalentHardwareTypes(no.getType(), type))
    return site.emitOpError("conditional helper result type mismatch");
  if (yes == no)
    return yes;
  if (isa<ac::BitsType>(type))
    return make(builder, site, ac::BitsSelectOp::getOperationName(),
                {condition, yes, no}, {type})->getResult(0);
  if (auto structure = dyn_cast<ac::StructType>(type)) {
    auto declaration = hardware.lookupStruct(structure);
    if (!declaration)
      return site.emitOpError("missing helper result Struct declaration");
    SmallVector<Value> fields;
    for (auto [ordinal, raw] : llvm::enumerate(declaration.getFields())) {
      auto field = cast<DictionaryAttr>(raw);
      auto name = field.getAs<StringAttr>("name");
      Type fieldType = field.getAs<TypeAttr>("type").getValue();
      auto getField = [&](Value record) -> Value {
        if (auto constructed = record.getDefiningOp<ac::StructCreateOp>())
          return constructed->getOperand(ordinal);
        return make(builder, site, ac::StructGetOp::getOperationName(),
                    {record}, {fieldType},
                    {builder.getNamedAttr("field", name)})->getResult(0);
      };
      Value onTrue = getField(yes);
      Value onFalse = getField(no);
      auto selected = choose(site, builder, condition, onTrue, onFalse, fieldType);
      if (failed(selected))
        return failure();
      fields.push_back(*selected);
    }
    return make(builder, site, ac::StructCreateOp::getOperationName(), fields,
                {type})->getResult(0);
  }
  if (auto table = dyn_cast<ac::TableType>(type)) {
    auto element = dyn_cast<ac::BitsType>(table.getElementType());
    auto shape = hardware.getTableShape(table, {}, &site);
    if (failed(shape))
      return failure();
    if (!element || shape->size() != 1 || !shape->front())
      return site.emitOpError("conditional helper requires rank-one Bits Table results");
    unsigned ordinalWidth = std::max(1u, llvm::Log2_64_Ceil(shape->front()));
    auto *ctx = builder.getContext();
    auto ordinalType = ac::BitsType::get(
        ctx, ac::MathIntAttr::get(ctx, llvm::APSInt::getUnsigned(ordinalWidth)));
    OperationState state(site.getLoc(), ac::TableMapOp::getOperationName());
    state.addOperands({yes, no, condition});
    state.addTypes(type);
    state.addAttribute("shape", table.getShape());
    state.addAttribute("operandSegmentSizes",
                       builder.getDenseI32ArrayAttr({2, 1}));
    auto *block = &state.addRegion()->emplaceBlock();
    block->addArgument(ordinalType, site.getLoc());
    Value onTrue = block->addArgument(element, site.getLoc());
    Value onFalse = block->addArgument(element, site.getLoc());
    Value predicate = block->addArgument(condition.getType(), site.getLoc());
    OpBuilder row(ctx);
    row.setInsertionPointToEnd(block);
    Value selected = make(row, site, ac::BitsSelectOp::getOperationName(),
                          {predicate, onTrue, onFalse}, {element})->getResult(0);
    make(row, site, ac::YieldOp::getOperationName(), {selected}, {});
    return builder.create(state)->getResult(0);
  }
  return site.emitOpError("unsupported conditional helper result type ") << type;
}

FailureOr<SmallVector<Value>>
HelperInliner::lowerArm(Block &block, OpBuilder &builder, IRMapping mapping) {
  if (block.empty() || !block.getArguments().empty() ||
      !isa<gfir::YieldOp, sac::YieldOp>(block.getTerminator()))
    return block.getParentOp()->emitOpError("expected a pure helper branch with a yield");
  for (Operation &operation : block.without_terminator())
    if (failed(clone(operation, builder, mapping)))
      return failure();
  SmallVector<Value> values;
  for (Value value : block.getTerminator()->getOperands()) {
    auto mapped = mapping.lookupOrNull(value);
    if (!mapped)
      return block.getTerminator()->emitOpError("unresolved helper branch yield");
    values.push_back(mapped);
  }
  return values;
}

LogicalResult HelperInliner::lowerIf(Operation &branch, OpBuilder &builder,
                                      IRMapping &mapping) {
  if (branch.getNumOperands() != 1 || branch.getNumRegions() != 2 ||
      !branch.getRegion(0).hasOneBlock() || !branch.getRegion(1).hasOneBlock() ||
      !isa<ac::BitsType>(branch.getOperand(0).getType()))
    return branch.emitOpError("expected a structured pure Bits branch");
  auto yes = lowerArm(branch.getRegion(0).front(), builder, mapping);
  if (failed(yes))
    return failure();
  auto no = lowerArm(branch.getRegion(1).front(), builder, mapping);
  if (failed(no))
    return failure();
  if (yes->size() != branch.getNumResults() || no->size() != branch.getNumResults())
    return branch.emitOpError("conditional helper result arity mismatch");
  Value condition = mapping.lookup(branch.getOperand(0));
  for (auto [result, onTrue, onFalse] :
       llvm::zip_equal(branch.getResults(), *yes, *no)) {
    auto value = choose(branch, builder, condition, onTrue, onFalse, result.getType());
    if (failed(value))
      return failure();
    mapping.map(result, *value);
  }
  return success();
}

LogicalResult HelperInliner::lowerMatch(sac::MatchOp match) {
  ArrayRef<int32_t> counts = match.getCaseCounts();
  ArrayRef<int64_t> keys = match.getKeys();
  if (counts.empty() || counts.size() != match.getCaseRegions().size())
    return match.emitOpError("expected a nonempty key group for every case");
  size_t keyCount = 0;
  for (int32_t count : counts) {
    if (count <= 0 || static_cast<size_t>(count) > keys.size() - keyCount)
      return match.emitOpError("keys must match the case_counts segmentation");
    keyCount += count;
  }
  if (keyCount != keys.size())
    return match.emitOpError("keys must match the case_counts segmentation");
  for (Region &region : match->getRegions()) {
    if (!region.hasOneBlock() || region.front().getNumArguments() ||
        region.front().empty() ||
        !isa<gfir::YieldOp>(region.front().getTerminator()))
      return match.emitOpError("case requires a single block ending in gfir.yield");
  }

  Value subject = match.getSubject();
  Type subjectType = subject.getType();
  auto width = hardware.getPackedWidth(subjectType, {}, match);
  if (failed(width))
    return failure();
  if (*width == 0 || *width > std::numeric_limits<unsigned>::max())
    return match.emitOpError("case subject width is out of range");

  OpBuilder builder(match);
  auto *ctx = builder.getContext();
  auto predicateType = ac::BitsType::get(
      ctx, ac::MathIntAttr::get(ctx, llvm::APSInt::getUnsigned(1)));
  Operation *outer = nullptr;
  Block *priorElse = nullptr;
  size_t keyOffset = 0;
  // Keep tests in source order so only the first matching case executes.
  for (auto [count, arm] : llvm::zip_equal(counts, match.getCaseRegions())) {
    if (priorElse)
      builder.setInsertionPointToEnd(priorElse);
    Value condition;
    for (int64_t key : keys.slice(keyOffset, count)) {
      if (failed(budget.debit(16 + llvm::divideCeil(*width, 64), match)))
        return failure();
      llvm::APInt code(64, static_cast<uint64_t>(key));
      unsigned keyWidth = key < 0 ? code.getSignificantBits() : code.getActiveBits();
      if (keyWidth > *width)
        return match.emitOpError("case key does not fit the subject width: ") << key;
      code = key < 0 ? code.sextOrTrunc(*width) : code.zextOrTrunc(*width);
      auto literal = ac::MathIntAttr::get(ctx, llvm::APSInt(code, true));
      Value constant =
          make(builder, *match, ac::BitsConstantOp::getOperationName(), {},
               {subjectType}, {builder.getNamedAttr("value", literal)})
              ->getResult(0);
      Value equal =
          make(builder, *match, ac::BitsCompareOp::getOperationName(),
               {subject, constant}, {predicateType},
               {builder.getNamedAttr("predicate", builder.getStringAttr("eq"))})
              ->getResult(0);
      condition = condition
                      ? make(builder, *match, ac::BitsBinaryOp::getOperationName(),
                             {condition, equal}, {predicateType},
                             {builder.getNamedAttr("opcode", builder.getStringAttr("or"))})
                            ->getResult(0)
                      : equal;
    }
    keyOffset += count;
    OperationState state(match.getLoc(), gfir::IfOp::getOperationName());
    state.addOperands(condition);
    state.addTypes(match.getResultTypes());
    state.addRegion()->takeBody(arm);
    state.addRegion();
    Operation *branch = builder.create(state);
    if (priorElse)
      make(builder, *match, gfir::YieldOp::getOperationName(),
           branch->getResults(), {});
    else
      outer = branch;
    if (keyOffset < keys.size())
      priorElse = &branch->getRegion(1).emplaceBlock();
    else
      branch->getRegion(1).takeBody(match.getDefaultRegion());
  }
  match->replaceAllUsesWith(outer->getResults());
  match.erase();
  return success();
}

LogicalResult HelperInliner::graphIf(Operation &branch) {
  IRMapping mapping;
  branch.walk([&](Operation *operation) {
    for (Value operand : operation->getOperands()) {
      auto *owner = operand.getParentBlock()->getParentOp();
      if (auto *definition = operand.getDefiningOp())
        owner = definition;
      if (!branch.isAncestor(owner))
        mapping.map(operand, operand);
    }
  });
  OpBuilder builder(&branch);
  if (failed(lowerIf(branch, builder, mapping)))
    return failure();
  SmallVector<Value> results;
  for (Value result : branch.getResults())
    results.push_back(mapping.lookup(result));
  branch.replaceAllUsesWith(results);
  branch.erase();
  return success();
}

LogicalResult HelperInliner::clone(Operation &operation, OpBuilder &builder,
                                    IRMapping &mapping) {
  if (failed(budget.debit(8 + operation.getNumOperands() +
                              operation.getNumResults(), &operation)))
    return failure();
  for (Value operand : operation.getOperands())
    if (!mapping.contains(operand))
      return operation.emitOpError("unresolved structured helper operand");
  if (auto nested = dyn_cast<func::CallOp>(operation)) {
    SmallVector<Value> operands;
    for (Value operand : operation.getOperands())
      operands.push_back(mapping.lookup(operand));
    auto values = call(nested, operands, builder);
    if (failed(values))
      return failure();
    for (auto [result, value] : llvm::zip_equal(nested.getResults(), *values))
      mapping.map(result, value);
    return success();
  }
  if (isa<gfir::IfOp, sac::IfOp>(operation))
    return lowerIf(operation, builder, mapping);
  if (operation.getName().getDialectNamespace() == "scf")
    return operation.emitOpError("helper control flow must be normalized to SAC");
  if (!ac::detail::isCombinationalHardwareOperation(&operation) &&
      !isa<ac::YieldOp, gfir::YieldOp, sac::YieldOp, sac::StructSetOp,
           sac::TableSetOp, gfir::LoopOp, gfir::StepOp, gfir::OrdinalBitsOp,
           sac::LoopOp, sac::StepOp, sac::OrdinalOp>(operation))
    return operation.emitOpError("operation is not a pure structured helper value");
  StringRef target;
  if (isa<sac::LoopOp>(operation))
    target = gfir::LoopOp::getOperationName();
  else if (isa<sac::StepOp>(operation))
    target = gfir::StepOp::getOperationName();
  else if (isa<sac::OrdinalOp>(operation))
    target = gfir::OrdinalBitsOp::getOperationName();
  Operation *copy;
  if (target.empty()) {
    copy = builder.cloneWithoutRegions(operation, mapping);
  } else {
    SmallVector<Value> operands;
    for (Value operand : operation.getOperands())
      operands.push_back(mapping.lookup(operand));
    OperationState state(operation.getLoc(), target);
    state.addOperands(operands);
    state.addTypes(operation.getResultTypes());
    state.addAttributes(operation.getAttrs());
    for (unsigned i = 0; i < operation.getNumRegions(); ++i)
      state.addRegion();
    copy = builder.create(state);
    mapping.map(operation.getResults(), copy->getResults());
  }
  for (auto [oldRegion, newRegion] :
       llvm::zip_equal(operation.getRegions(), copy->getRegions())) {
    if (!oldRegion.hasOneBlock())
      return operation.emitOpError("expected a single-block helper value region");
    auto &oldBlock = oldRegion.front();
    auto &newBlock = newRegion.emplaceBlock();
    if (failed(budget.debit(oldBlock.getNumArguments() + 1, &operation)))
      return failure();
    IRMapping local(mapping);
    for (BlockArgument arg : oldBlock.getArguments())
      local.map(arg, newBlock.addArgument(arg.getType(), arg.getLoc()));
    OpBuilder nested = OpBuilder::atBlockEnd(&newBlock);
    for (Operation &child : oldBlock)
      if (failed(clone(child, nested, local)))
        return failure();
  }
  return success();
}

FailureOr<SmallVector<Value>>
HelperInliner::call(func::CallOp site, ValueRange operands, OpBuilder &builder) {
  auto helper = symbols.lookup<func::FuncOp>(site.getCallee());
  if (!helper || !helper.getBody().hasOneBlock() || helper.getBody().front().empty())
    return site.emitOpError("expected a defined single-block structured helper");
  if (active.size() == maxHelperNesting || !active.insert(helper.getOperation()).second)
    return site.emitOpError("recursive or excessively nested structured helper");
  auto leave = llvm::scope_exit([&] { active.erase(helper.getOperation()); });
  auto &block = helper.getBody().front();
  auto yield = dyn_cast<func::ReturnOp>(block.getTerminator());
  if (!yield || block.getNumArguments() != operands.size() ||
      yield.getNumOperands() != site.getNumResults())
    return site.emitOpError("structured helper signature mismatch");
  IRMapping local;
  for (auto [argument, operand] : llvm::zip_equal(block.getArguments(), operands)) {
    if (!ac::areEquivalentHardwareTypes(argument.getType(), operand.getType()))
      return site.emitOpError("structured helper argument type mismatch");
    local.map(argument, operand);
  }
  for (Operation &operation : block.without_terminator())
    if (failed(clone(operation, builder, local)))
      return failure();
  SmallVector<Value> results;
  for (auto [result, returned] : llvm::zip_equal(site.getResults(), yield.getOperands())) {
    auto value = local.lookupOrNull(returned);
    if (!value || !ac::areEquivalentHardwareTypes(result.getType(), value.getType()))
      return site.emitOpError("structured helper result type mismatch");
    results.push_back(value);
  }
  return results;
}

} // namespace

LogicalResult inlineStructuredHelpers(mlir::ModuleOp package) {
  HelperInliner inliner(package);
  SmallVector<func::CallOp> calls;
  for (auto module : package.getOps<gfir::ModuleOp>())
    module.walk([&](func::CallOp call) { calls.push_back(call); });
  for (auto call : calls) {
    OpBuilder builder(call);
    auto values = inliner.call(call, call.getOperands(), builder);
    if (failed(values))
      return failure();
    call->replaceAllUsesWith(*values);
    call.erase();
  }
  for (auto helper : llvm::make_early_inc_range(package.getOps<func::FuncOp>()))
    helper.erase();
  SmallVector<sac::MatchOp> matches;
  for (auto module : package.getOps<gfir::ModuleOp>())
    module.walk([&](sac::MatchOp match) { matches.push_back(match); });
  for (auto match : matches)
    if (failed(inliner.lowerMatch(match)))
      return failure();
  SmallVector<Operation *> graphBranches;
  for (auto module : package.getOps<gfir::ModuleOp>())
    module.walk<WalkOrder::PostOrder>([&](Operation *operation) {
      if (isa<gfir::IfOp, sac::IfOp>(operation) &&
          !operation->getParentOfType<gfir::RuleOp>() &&
          !operation->getParentOfType<gfir::MethodOp>())
        graphBranches.push_back(operation);
    });
  for (Operation *operation : graphBranches)
    if (failed(inliner.graphIf(*operation)))
      return failure();
  return success();
}

} // namespace acir::compiler
