#ifndef ACIR_LIB_COMPILER_STRUCTUREDSOURCE_H
#define ACIR_LIB_COMPILER_STRUCTUREDSOURCE_H

#include "SourceUnit.h"

namespace acir::compiler {

// Omit source coordinates and diagnostic origins at structured IR boundaries.
void stripStructuredProvenance(mlir::ModuleOp module);

// Compile the same captured Python AST and binding plan, but emit Structured
// Source ACIR directly instead of producing and normalizing legacy source ACIR.
mlir::FailureOr<SourceUnitArtifacts> compileStructuredPythonSourceUnit(
    mlir::ModuleOp transport, mlir::DictionaryAttr sourceOwner,
    const SourceHeaderRegistry &headers, ac::detail::EmitError emitError);

// Derive a unit's published interface from its implementation body. The
// producer publishes this result and the linker recomputes it to reject a
// stale interface, so both must share one extraction.
mlir::FailureOr<mlir::OwningOpRef<mlir::ModuleOp>>
extractStructuredSourceInterface(mlir::ModuleOp body);

// Read-only verification of one published SAC body and its derived interface.
mlir::LogicalResult
verifyStructuredSourceUnit(mlir::ModuleOp body, mlir::ModuleOp interface,
                           ac::detail::EmitError emitError);

} // namespace acir::compiler

#endif // ACIR_LIB_COMPILER_STRUCTUREDSOURCE_H
