#ifndef PYCIRCUIT_CONVERSION_GFIRTOHWIR_H
#define PYCIRCUIT_CONVERSION_GFIRTOHWIR_H

#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/OwningOpRef.h"
#include "mlir/Support/LogicalResult.h"
#include <memory>

namespace mlir {
class Pass;
}

namespace acir::detail {
/// Materialize a closed structured GFIR graph without changing the input.
/// The returned candidate has passed native and common HWIR verification.
mlir::FailureOr<mlir::OwningOpRef<mlir::ModuleOp>>
materializeStructuredHardware(mlir::ModuleOp package);

/// Replace compact Structured CDC operations in a private final candidate.
mlir::LogicalResult materializeStructuredCDC(mlir::ModuleOp candidate);

} // namespace acir::detail

namespace acir {
std::unique_ptr<mlir::Pass> createLowerStructuredGFIRPass();
void registerGFIRToHWIRPasses();
} // namespace acir
#endif
