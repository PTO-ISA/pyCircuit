#include "SampledResetMasks.h"
#include "llvm/ADT/APSInt.h"
#include "mlir/IR/Builders.h"
#include "llvm/ADT/STLExtras.h"

using namespace mlir;
namespace acir::detail {
namespace {

ac::StaticExprAttr bitsLiteralAttribute(Type payload, DictionaryAttr occurrence,
                                        MLIRContext *context, bool one) {
  Builder builder(context);
  auto type = cast<ac::BitsType>(payload);
  auto literal = ac::MathIntAttr::get(
      context, llvm::APSInt(llvm::APInt(1, one ? 1 : 0), true));
  NamedAttrList fields(
      {builder.getNamedAttr("kind", builder.getStringAttr("literal")),
       builder.getNamedAttr(
           "value",
           builder.getDictionaryAttr(
               {builder.getNamedAttr("kind", builder.getStringAttr("integer")),
                builder.getNamedAttr("value", literal)})),
       builder.getNamedAttr("origin", occurrence)});
  if (auto width = dyn_cast<ac::StaticExprAttr>(type.getWidthSpec()))
    if (auto location = width.getTree().get("location"))
      fields.set("location", location);
  return ac::StaticExprAttr::get(context, fields.getDictionary(context));
}

} // namespace

SmallVector<unsigned> resetMaskOutputs(ac::RuleOp rule) {
  auto row = rule->getAttrOfType<DictionaryAttr>("ac.sampled_admission");
  SmallVector<unsigned> outputs;
  auto add = [&](unsigned index) {
    if (!llvm::is_contained(outputs, index)) outputs.push_back(index);
  };
  add(row.getAs<IntegerAttr>("fire_result").getInt());
  auto owner = cast<ac::ModuleOp>(rule->getParentOp());
  auto wiring = owner->getAttrOfType<DictionaryAttr>("ac.transaction_wiring");
  if (wiring) for (Attribute raw : wiring.getAs<ArrayAttr>("writers")) {
    auto writer = cast<DictionaryAttr>(raw);
    if (writer.get("registration") != rule->getAttr("occurrence")) continue;
    unsigned ordinary = writer.getAs<IntegerAttr>("ordinary_results").getInt();
    for (auto [index, candidate] : llvm::enumerate(writer.getAs<ArrayAttr>("candidates"))) {
      (void)candidate;
      add(ordinary + 2 * index + 1);
    }
  }
  unsigned next = row.getAs<IntegerAttr>("fire_result").getInt() + 1;
  if (auto observations = row.getAs<ArrayAttr>("observations"))
    for (Attribute raw : observations) {
      add(next);
      next += 1 + cast<DictionaryAttr>(raw).getAs<IntegerAttr>("value_count").getInt();
    }
  unsigned controls = row.getAs<ArrayAttr>("controls").size();
  next += 2 * controls;
  for (Attribute raw : row.getAs<ArrayAttr>("body_checks")) {
    (void)raw;
    add(next + 1); next += 2;
  }
  if (auto proposals = row.getAs<ArrayAttr>("queue_proposals"))
    for (Attribute raw : proposals) {
      auto proposal = cast<DictionaryAttr>(raw);
      add(next + 1);
      next += proposal.getAs<StringAttr>("kind").getValue() == "push" ? 3 : 2;
    }
  if (auto proposals = row.getAs<ArrayAttr>("memory_proposals"))
    for (Attribute raw : proposals) {
      auto proposal = cast<DictionaryAttr>(raw);
      add(next + 1);
      next += 2 + proposal.getAs<ArrayAttr>("arguments").size();
    }
  llvm::sort(outputs);
  return outputs;
}

bool resetMaskCandidateOutput(ac::RuleOp rule, unsigned index) {
  auto owner = cast<ac::ModuleOp>(rule->getParentOp());
  auto wiring = owner->getAttrOfType<DictionaryAttr>("ac.transaction_wiring");
  if (!wiring) return false;
  for (Attribute raw : wiring.getAs<ArrayAttr>("writers")) {
    auto writer = cast<DictionaryAttr>(raw);
    if (writer.get("registration") != rule->getAttr("occurrence")) continue;
    unsigned ordinary = writer.getAs<IntegerAttr>("ordinary_results").getInt();
    return index >= ordinary && index < ordinary + 2 * writer.getAs<ArrayAttr>("candidates").size() &&
        (index - ordinary) % 2 == 1;
  }
  return false;
}

bool hasResetMask(ac::RuleOp rule) {
  auto row = rule->getAttrOfType<DictionaryAttr>("ac.sampled_admission");
  auto masked = row ? row.getAs<BoolAttr>("reset_masked") : BoolAttr();
  return masked && masked.getValue();
}

void addSampledResetMask(ac::RuleOp rule) {
  auto row = rule->getAttrOfType<DictionaryAttr>("ac.sampled_admission");
  auto resets = row ? row.getAs<ArrayAttr>("resets") : ArrayAttr();
  if (!resets || resets.empty() || hasResetMask(rule)) return;
  auto &block = rule.getBody().front();
  auto yield = cast<ac::YieldOp>(block.back());
  OpBuilder builder(yield);
  unsigned clock = row.getAs<IntegerAttr>("clock_capture").getInt();
  Type bit = block.getArgument(clock).getType();
  auto create = [&](StringRef name, ValueRange operands, ArrayRef<NamedAttribute> attrs) {
    OperationState op(rule.getLoc(), name);
    op.addOperands(operands); op.addTypes(bit); op.addAttributes(attrs);
    return builder.create(op)->getResult(0);
  };
  Value mask;
  for (Attribute raw : resets) {
    auto reset = cast<DictionaryAttr>(raw);
    Value input = block.getArgument(reset.getAs<IntegerAttr>("capture").getInt());
    bool high = reset.getAs<StringAttr>("polarity").getValue() == "high";
    Value activeLevel = create(ac::BitsConstantOp::getOperationName(), {}, {
        builder.getNamedAttr("value", bitsLiteralAttribute(bit, rule->getAttrOfType<DictionaryAttr>("occurrence"), rule.getContext(), high))});
    Value active = create(ac::BitsCompareOp::getOperationName(), {input, activeLevel}, {
        builder.getNamedAttr("predicate", builder.getStringAttr("case_eq"))});
    Value inactive = create(ac::BitsUnaryOp::getOperationName(), {active}, {
        builder.getNamedAttr("opcode", builder.getStringAttr("not"))});
    mask = mask ? create(ac::BitsBinaryOp::getOperationName(), {mask, inactive}, {
        builder.getNamedAttr("opcode", builder.getStringAttr("and"))}) : inactive;
  }
  unsigned fireIndex = row.getAs<IntegerAttr>("fire_result").getInt();
  Value fire = create(ac::BitsBinaryOp::getOperationName(), {yield->getOperand(fireIndex), mask}, {
      builder.getNamedAttr("opcode", builder.getStringAttr("and"))});
  for (unsigned index : resetMaskOutputs(rule)) {
    if (index == fireIndex) { yield->setOperand(index, fire); continue; }
    Value old = yield->getOperand(index);
    Value gated;
    if (resetMaskCandidateOutput(rule, index)) {
      auto enabled = cast<ac::BitsBinaryOp>(old.getDefiningOp());
      gated = create(ac::BitsBinaryOp::getOperationName(), {fire, enabled.getRhs()}, {
          builder.getNamedAttr("opcode", builder.getStringAttr("and"))});
    } else gated = create(ac::BitsBinaryOp::getOperationName(), {old, mask}, {
        builder.getNamedAttr("opcode", builder.getStringAttr("and"))});
    yield->setOperand(index, gated);
  }
  NamedAttrList metadata(row);
  metadata.set("reset_masked", builder.getBoolAttr(true));
  rule->setAttr("ac.sampled_admission", metadata.getDictionary(rule.getContext()));
}

} // namespace acir::detail
