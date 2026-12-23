#ifndef PYCIRCUIT_COMPILER_STRUCTURED_HELPER_INLINING_H
#define PYCIRCUIT_COMPILER_STRUCTURED_HELPER_INLINING_H

#include "mlir/IR/BuiltinOps.h"
#include "mlir/Support/LogicalResult.h"

namespace acir::compiler {

/// Expand verified, pure source helpers and graph-level value branches before
/// admitting a closed GFIR graph.
mlir::LogicalResult inlineStructuredHelpers(mlir::ModuleOp package);

} // namespace acir::compiler

#endif
