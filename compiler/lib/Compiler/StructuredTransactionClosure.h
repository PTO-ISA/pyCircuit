#ifndef PYCIRCUIT_COMPILER_STRUCTUREDTRANSACTIONCLOSURE_H
#define PYCIRCUIT_COMPILER_STRUCTUREDTRANSACTIONCLOSURE_H

#include "pycircuit/Dialect/SAC/SACOps.h"
#include "mlir/IR/OwningOpRef.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringMap.h"

namespace acir::compiler {

bool needsStructuredTransactionClosure(
    llvm::ArrayRef<mlir::Operation *> selected,
    const llvm::StringMap<mlir::Operation *> &modules);

// Resolve ModuleRef parameters and native resources against the actual
// occurrence tree before moving a Method's effects into its calling Rule.
mlir::FailureOr<mlir::OwningOpRef<sac::ModuleOp>>
closeStructuredTransactions(sac::ModuleOp root,
                            const llvm::StringMap<mlir::Operation *> &modules);

} // namespace acir::compiler

#endif
