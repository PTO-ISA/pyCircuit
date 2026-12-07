#ifndef PYCIRCUIT_COMPILER_STRUCTURED_VALUE_UPDATES_H
#define PYCIRCUIT_COMPILER_STRUCTURED_VALUE_UPDATES_H

#include "mlir/IR/BuiltinOps.h"
#include "mlir/Support/LogicalResult.h"

namespace acir::compiler {

/// Expand SAC value updates into expressions admitted by the Structured GFIR
/// graph. This operates on the private package before verification and publication.
mlir::LogicalResult lowerStructuredValueUpdates(mlir::ModuleOp package);

/// Trim unused graph projections and Rule inputs/outputs after transaction
/// closure and helper lowering. Registered Rules retain their ordered bodies.
mlir::LogicalResult pruneUnusedStructuredRuleValues(mlir::ModuleOp package);

} // namespace acir::compiler

#endif
