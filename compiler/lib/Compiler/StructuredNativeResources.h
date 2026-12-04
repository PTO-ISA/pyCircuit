#ifndef PYCIRCUIT_COMPILER_STRUCTUREDNATIVERESOURCES_H
#define PYCIRCUIT_COMPILER_STRUCTUREDNATIVERESOURCES_H

#include "mlir/IR/BuiltinOps.h"
#include "mlir/Support/LogicalResult.h"
#include "llvm/ADT/SmallVector.h"

namespace acir::ac {
class SourceCallOp;
class SourceModuleOp;
} // namespace acir::ac

namespace acir::compiler {

/// Capture ordered Queue status from the graph without adding an admission
/// demand. An empty result means the original module requires no rewrite.
mlir::FailureOr<mlir::OwningOpRef<ac::SourceModuleOp>>
captureStructuredQueueStatus(ac::SourceModuleOp source);

/// Create an executable native primitive declaration in the package, then
/// return detached operations for the instance and any bound graph interfaces.
mlir::FailureOr<llvm::SmallVector<mlir::Operation *>>
materializeStructuredResource(mlir::Operation &source, mlir::ModuleOp package);

/// Return the operations for a call on a statically resolved Source ACIR resource.
/// The last operation is the GFIR call. The preceding operations define any
/// constant arguments absent from the source spelling.
mlir::FailureOr<llvm::SmallVector<mlir::Operation *>>
materializeStructuredResourceCall(ac::SourceCallOp call, mlir::Operation &resource,
                                  mlir::ModuleOp package);

} // namespace acir::compiler

#endif // PYCIRCUIT_COMPILER_STRUCTUREDNATIVERESOURCES_H
