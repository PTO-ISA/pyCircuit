#ifndef ACIR_LIB_COMPILER_STRUCTUREDEXECUTIONPROJECTION_H
#define ACIR_LIB_COMPILER_STRUCTUREDEXECUTIONPROJECTION_H

#include "mlir/IR/BuiltinOps.h"
#include "pycircuit/Dialect/SAC/SACOps.h"
#include "llvm/ADT/StringMap.h"

namespace acir::compiler {

/// Derive a timing or functional boundary for a proved SAC request transport.
mlir::FailureOr<mlir::OwningOpRef<sac::ModuleOp>> projectStructuredRequests(
    sac::ModuleOp root, mlir::ModuleOp sourceUnit,
    const llvm::StringMap<mlir::Operation *> &modules, llvm::StringRef execution);

} // namespace acir::compiler

#endif // ACIR_LIB_COMPILER_STRUCTUREDEXECUTIONPROJECTION_H
