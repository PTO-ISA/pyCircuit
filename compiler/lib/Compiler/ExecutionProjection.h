#ifndef ACIR_LIB_COMPILER_EXECUTIONPROJECTION_H
#define ACIR_LIB_COMPILER_EXECUTIONPROJECTION_H

#include "mlir/IR/Attributes.h"
#include "mlir/Support/LogicalResult.h"

namespace mlir {
class Operation;
}

namespace acir::compiler {

mlir::LogicalResult validateExecutionModelDeclaration(mlir::Operation *owner,
                                                      mlir::Attribute model);

} // namespace acir::compiler

#endif
