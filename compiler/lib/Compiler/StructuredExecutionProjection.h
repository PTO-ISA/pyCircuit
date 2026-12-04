#ifndef ACIR_LIB_COMPILER_STRUCTUREDEXECUTIONPROJECTION_H
#define ACIR_LIB_COMPILER_STRUCTUREDEXECUTIONPROJECTION_H

#include "mlir/IR/BuiltinOps.h"
#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "llvm/ADT/StringMap.h"

namespace acir::compiler {

/// Derive a timing or functional boundary for a proved Source ACIR request transport.
mlir::FailureOr<mlir::OwningOpRef<ac::SourceModuleOp>> projectStructuredRequests(
    ac::SourceModuleOp root, mlir::ModuleOp sourceUnit,
    const llvm::StringMap<mlir::Operation *> &modules, llvm::StringRef execution);

} // namespace acir::compiler

#endif // ACIR_LIB_COMPILER_STRUCTUREDEXECUTIONPROJECTION_H
