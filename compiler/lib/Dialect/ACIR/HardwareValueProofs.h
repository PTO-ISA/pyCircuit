#ifndef ACIR_LIB_DIALECT_ACIR_HARDWAREVALUEPROOFS_H
#define ACIR_LIB_DIALECT_ACIR_HARDWAREVALUEPROOFS_H

#include "pycircuit/Dialect/ACIR/HardwareAnalysis.h"

namespace acir::ac::detail {

inline bool literalIs(mlir::Value value, uint64_t expected,
                      const HardwareAnalysis &analysis, mlir::Operation *site,
                      unsigned depth = 0) {
  if (depth > 128)
    return false;
  if (auto extract = value.getDefiningOp<BitsExtractOp>()) {
    auto low = analysis.evaluateStatic(extract.getLow(), {}, site);
    auto integer =
        mlir::succeeded(low) ? mlir::dyn_cast<MathIntAttr>(*low) : MathIntAttr();
    if ((expected == 0 ||
         (expected == 1 && integer && integer.getCanonicalValue() == "0")) &&
        literalIs(extract.getInput(), expected, analysis, site, depth + 1))
      return true;
  }
  if (auto resize = value.getDefiningOp<BitsResizeOp>()) {
    auto width = analysis.getPackedWidth(resize.getInput().getType(), {}, site);
    if ((expected == 0 ||
         (expected == 1 &&
          (resize.getMode() != "sext" || (mlir::succeeded(width) && *width > 1)))) &&
        literalIs(resize.getInput(), expected, analysis, site, depth + 1))
      return true;
  }
  auto constant = value.getDefiningOp<BitsConstantOp>();
  if (!constant)
    return false;
  auto evaluated = analysis.evaluateStatic(constant.getValue(), {}, site);
  auto integer = mlir::succeeded(evaluated)
                     ? mlir::dyn_cast<MathIntAttr>(*evaluated)
                     : MathIntAttr();
  uint64_t actual = 0;
  return integer && !integer.getValue().getValue().getAsInteger(10, actual) &&
         actual == expected;
}

inline bool nonzero(mlir::Value value, const HardwareAnalysis &analysis,
                    mlir::Operation *site, unsigned depth = 0) {
  if (depth > 128)
    return false;
  if (literalIs(value, 1, analysis, site))
    return true;
  if (auto constant = value.getDefiningOp<BitsConstantOp>()) {
    auto evaluated = analysis.evaluateStatic(constant.getValue(), {}, site);
    auto integer = mlir::succeeded(evaluated)
                       ? mlir::dyn_cast<MathIntAttr>(*evaluated)
                       : MathIntAttr();
    return integer && integer.getValue().getValue() != "0";
  }
  if (auto resize = value.getDefiningOp<BitsResizeOp>()) {
    auto before =
        analysis.getPackedWidth(resize->getOperand(0).getType(), {}, site);
    auto after = analysis.getPackedWidth(value.getType(), {}, site);
    return mlir::succeeded(before) && mlir::succeeded(after) && *after >= *before &&
           nonzero(resize->getOperand(0), analysis, site, depth + 1);
  }
  if (auto binary = value.getDefiningOp<BitsBinaryOp>())
    if (binary.getOpcode() == "or" &&
        (nonzero(binary.getLhs(), analysis, site, depth + 1) ||
         nonzero(binary.getRhs(), analysis, site, depth + 1)))
      return true;
  auto select = value.getDefiningOp<BitsSelectOp>();
  if (!select)
    return false;
  bool left = nonzero(select.getTrueValue(), analysis, site, depth + 1);
  bool right = nonzero(select.getFalseValue(), analysis, site, depth + 1);
  if (left && right)
    return true;
  auto compare = select.getCondition().getDefiningOp<BitsCompareOp>();
  if (!compare || !literalIs(compare.getRhs(), 0, analysis, site))
    return false;
  return (compare.getPredicate() == "eq" && left &&
          select.getFalseValue() == compare.getLhs()) ||
         (compare.getPredicate() == "ne" && right &&
          select.getTrueValue() == compare.getLhs());
}

} // namespace acir::ac::detail

#endif // ACIR_LIB_DIALECT_ACIR_HARDWAREVALUEPROOFS_H
