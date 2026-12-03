#include "StructuredValueUpdates.h"

#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "pycircuit/Dialect/ACIR/HardwareAnalysis.h"
#include "pycircuit/Dialect/SAC/SACOps.h"

#include "mlir/IR/Builders.h"
#include "llvm/ADT/APSInt.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/MathExtras.h"

#include <algorithm>

using namespace mlir;

namespace acir::compiler {
namespace {

Operation *make(OpBuilder &builder, Location loc, StringRef name,
                ValueRange operands, TypeRange results,
                ArrayRef<NamedAttribute> attrs = {}) {
  OperationState state(loc, name);
  state.addOperands(operands);
  state.addTypes(results);
  state.addAttributes(attrs);
  return builder.create(state);
}

ac::BitsType bits(MLIRContext *context, unsigned width) {
  return ac::BitsType::get(
      context, ac::MathIntAttr::get(context, llvm::APSInt::getUnsigned(width)));
}

FailureOr<Value> replaceField(ac::HardwareAnalysis &hardware, Operation *site,
                              OpBuilder &builder, Value record, Value value,
                              ArrayRef<Attribute> path) {
  if (path.empty()) {
    if (!ac::areEquivalentHardwareTypes(record.getType(), value.getType()))
      return site->emitOpError("structured field replacement type mismatch");
    return value;
  }
  auto type = dyn_cast<ac::StructType>(record.getType());
  auto declaration = type ? hardware.lookupStruct(type) : ac::StructOp();
  if (!declaration)
    return site->emitOpError("missing declaration for structured field update");

  Location loc = site->getLoc();
  auto constructed = record.getDefiningOp<ac::StructCreateOp>();
  SmallVector<Value> fields;
  bool found = false;
  for (auto [ordinal, raw] : llvm::enumerate(declaration.getFields())) {
    auto field = cast<DictionaryAttr>(raw);
    auto name = field.getAs<StringAttr>("name");
    Type fieldType = field.getAs<TypeAttr>("type").getValue();
    if (name == path.front() && path.size() == 1) {
      if (!ac::areEquivalentHardwareTypes(fieldType, value.getType()))
        return site->emitOpError("structured field replacement type mismatch");
      fields.push_back(value);
      found = true;
      continue;
    }
    Value previous = constructed ? constructed->getOperand(ordinal) : Value();
    if (!previous || previous.getType() != fieldType)
      previous = make(builder, loc, ac::StructGetOp::getOperationName(),
                      {record}, {fieldType},
                      {builder.getNamedAttr("field", name)})->getResult(0);
    if (name == path.front()) {
      auto nested = replaceField(hardware, site, builder, previous, value,
                                 path.drop_front());
      if (failed(nested))
        return failure();
      previous = *nested;
      found = true;
    }
    fields.push_back(previous);
  }
  if (!found)
    return site->emitOpError("unknown field in structured update path");
  return make(builder, loc, ac::StructCreateOp::getOperationName(),
              fields, {type})->getResult(0);
}

FailureOr<Value> replaceTableRow(ac::HardwareAnalysis &hardware,
                                sac::TableSetOp update,
                                OpBuilder &builder) {
  auto table = update.getTable();
  auto type = cast<ac::TableType>(update.getResult().getType());
  auto shape = hardware.getTableShape(type, {}, update);
  if (failed(shape))
    return failure();
  if (shape->size() != 1 || update.getIndices().size() != 1)
    return update.emitOpError("expected a rank-one structured table update");
  auto element = dyn_cast<ac::BitsType>(type.getElementType());
  Value replacement = update.getValue();
  if (!element || !ac::areEquivalentHardwareTypes(element, replacement.getType()))
    return update.emitOpError("structured table replacement requires matching Bits rows");
  if (!ac::areEquivalentHardwareTypes(type, table.getType()))
    return update.emitOpError("structured table result type differs from its input");

  Value index = update.getIndices().front();
  auto indexWidth = hardware.getPackedWidth(index.getType(), {}, update);
  if (failed(indexWidth))
    return failure();
  unsigned ordinalWidth = std::max(1u, llvm::Log2_64_Ceil(shape->front()));
  auto loc = update.getLoc();
  auto *context = builder.getContext();
  Type ordinalType = *indexWidth == ordinalWidth
                         ? index.getType()
                         : bits(context, ordinalWidth);

  // Capture the index and replacement once. The row ordinal expands to the
  // index width for comparisons, so out-of-range indices do not wrap.
  OperationState state(loc, ac::TableMapOp::getOperationName());
  state.addOperands({table, index, replacement});
  state.addTypes(type);
  state.addAttribute("shape", type.getShape());
  state.addAttribute("operandSegmentSizes", builder.getDenseI32ArrayAttr({1, 2}));
  auto *body = new Block();
  state.addRegion()->push_back(body);
  Value ordinal = body->addArgument(ordinalType, loc);
  Value previous = body->addArgument(element, loc);
  Value selected = body->addArgument(index.getType(), loc);
  Value next = body->addArgument(replacement.getType(), loc);

  OpBuilder row(context);
  row.setInsertionPointToEnd(body);
  auto widen = [&](Value value, Type wider) {
    return make(row, loc, ac::BitsResizeOp::getOperationName(), {value}, {wider},
                {row.getNamedAttr("mode", row.getStringAttr("zext"))})
        ->getResult(0);
  };
  if (*indexWidth > ordinalWidth)
    ordinal = widen(ordinal, selected.getType());
  else if (*indexWidth < ordinalWidth)
    selected = widen(selected, ordinal.getType());
  auto equal = make(row, loc, ac::BitsCompareOp::getOperationName(),
                    {ordinal, selected}, {bits(context, 1)},
                    {row.getNamedAttr("predicate", row.getStringAttr("eq"))})
                   ->getResult(0);
  auto value = make(row, loc, ac::BitsSelectOp::getOperationName(),
                    {equal, next, previous}, {element})->getResult(0);
  make(row, loc, ac::YieldOp::getOperationName(), {value}, {});
  return builder.create(state)->getResult(0);
}

} // namespace

LogicalResult lowerStructuredValueUpdates(ModuleOp package) {
  ac::HardwareAnalysis hardware(package);
  SmallVector<Operation *> updates;
  package.walk([&](Operation *op) {
    if (isa<sac::StructSetOp, sac::TableSetOp>(op))
      updates.push_back(op);
  });
  for (Operation *op : updates) {
    OpBuilder builder(op);
    FailureOr<Value> replacement = failure();
    if (auto update = dyn_cast<sac::StructSetOp>(op))
      replacement = replaceField(hardware, op, builder, update.getRecord(),
                                 update.getValue(), update.getFields().getValue());
    else
      replacement = replaceTableRow(hardware, cast<sac::TableSetOp>(op), builder);
    if (failed(replacement))
      return failure();
    op->getResult(0).replaceAllUsesWith(*replacement);
    op->erase();
  }
  return success();
}

} // namespace acir::compiler
