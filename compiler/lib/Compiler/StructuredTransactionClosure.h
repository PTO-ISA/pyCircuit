#ifndef PYCIRCUIT_COMPILER_STRUCTUREDTRANSACTIONCLOSURE_H
#define PYCIRCUIT_COMPILER_STRUCTUREDTRANSACTIONCLOSURE_H

#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "mlir/IR/OwningOpRef.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringMap.h"

namespace acir::compiler {

// Identify ordinary definitions that can have multiple registrations writing
// one state after actual instance binding.
bool mayShareStructuredState(ac::SourceModuleOp module);

bool needsStructuredTransactionClosure(
    llvm::ArrayRef<mlir::Operation *> selected,
    const llvm::StringMap<mlir::Operation *> &modules);

// Resolve ModuleRef parameters and native resources against the actual
// occurrence tree before moving a Method's effects into its calling Rule.
mlir::FailureOr<mlir::OwningOpRef<ac::SourceModuleOp>>
closeStructuredTransactions(ac::SourceModuleOp root,
                            const llvm::StringMap<mlir::Operation *> &modules);

} // namespace acir::compiler

#endif
