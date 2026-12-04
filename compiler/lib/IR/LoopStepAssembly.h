#ifndef PYCIRCUIT_IR_LOOPSTEPASSEMBLY_H
#define PYCIRCUIT_IR_LOOPSTEPASSEMBLY_H

#include "mlir/IR/OpImplementation.h"
#include "llvm/ADT/STLExtras.h"

namespace acir::detail {

inline mlir::ParseResult parseLoopStep(mlir::OpAsmParser &parser,
                                      mlir::OperationState &result) {
  using namespace mlir;
  SmallVector<OpAsmParser::UnresolvedOperand, 4> values;
  SmallVector<Type, 1> valueTypes;
  if (parser.parseLParen())
    return failure();
  SMLoc valuesLoc = parser.getCurrentLocation();
  if (parser.parseOperandList(values) || parser.parseRParen() ||
      parser.parseOptionalAttrDict(result.attributes) || parser.parseColon() ||
      parser.parseLParen())
    return failure();
  // A loop without carried values prints the empty type list `()`, which the
  // declarative type-list parser cannot read back; accept it explicitly.
  if (failed(parser.parseOptionalRParen()) &&
      (parser.parseTypeList(valueTypes) || parser.parseRParen()))
    return failure();
  SmallVector<OpAsmParser::UnresolvedOperand, 1> breakIf;
  SmallVector<Type, 1> breakIfTypes;
  SMLoc breakIfLoc = parser.getCurrentLocation();
  if (succeeded(parser.parseOptionalKeyword("break_if"))) {
    OpAsmParser::UnresolvedOperand predicate;
    Type type;
    breakIfLoc = parser.getCurrentLocation();
    if (parser.parseOperand(predicate) || parser.parseColon() ||
        parser.parseType(type))
      return failure();
    breakIf.push_back(predicate);
    breakIfTypes.push_back(type);
  }
  result.addAttribute("operandSegmentSizes",
                      parser.getBuilder().getDenseI32ArrayAttr(
                          {int32_t(values.size()), int32_t(breakIf.size())}));
  if (parser.resolveOperands(values, valueTypes, valuesLoc, result.operands) ||
      parser.resolveOperands(breakIf, breakIfTypes, breakIfLoc,
                             result.operands))
    return failure();
  return success();
}

inline void printLoopStep(mlir::OpAsmPrinter &printer, mlir::Operation *op,
                          mlir::ValueRange values, mlir::Value breakIf) {
  printer << '(' << values << ')';
  printer.printOptionalAttrDict(op->getAttrs(), {"operandSegmentSizes"});
  printer << " : (";
  llvm::interleaveComma(values.getTypes(), printer,
                        [&](mlir::Type type) { printer.printType(type); });
  printer << ')';
  if (breakIf) {
    printer << " break_if " << breakIf << " : ";
    printer.printType(breakIf.getType());
  }
}

} // namespace acir::detail

#endif
