#ifndef PYCIRCUIT_COMPILER_STRUCTURED_VALUE_UPDATES_H
#define PYCIRCUIT_COMPILER_STRUCTURED_VALUE_UPDATES_H

#include "llvm/ADT/STLFunctionalExtras.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/Support/LogicalResult.h"

namespace mlir {
class OpBuilder;
}
namespace acir::ac {
class HardwareAnalysis;
}

namespace acir::compiler {

/// Select equal-typed logical values, preserving four-state merge semantics
/// at every Bits or Enum leaf of a Struct or a rank-one Table.
mlir::FailureOr<mlir::Value> selectStructuredValue(
    ac::HardwareAnalysis &hardware, mlir::Operation &site,
    mlir::OpBuilder &builder, mlir::Value condition, mlir::Value yes,
    mlir::Value no, mlir::Type type,
    llvm::function_ref<mlir::LogicalResult()> charge = {});

/// Expand SAC value updates into expressions admitted by the Structured GFIR
/// graph. This operates on the private package before verification and publication.
mlir::LogicalResult lowerStructuredValueUpdates(mlir::ModuleOp package);

/// Trim unused graph projections and Rule inputs/outputs after transaction
/// closure and helper lowering. Registered Rules retain their ordered bodies.
mlir::LogicalResult pruneUnusedStructuredRuleValues(mlir::ModuleOp package);

} // namespace acir::compiler

#endif
