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

/// Materialize borrowed endpoints and capture ordered Queue status without
/// adding admission demands. Return an empty result when no rewrite is needed.
mlir::FailureOr<mlir::OwningOpRef<ac::SourceModuleOp>>
prepareStructuredQueues(ac::SourceModuleOp source);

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
