#ifndef ACIR_LIB_COMPILER_STRUCTUREDLINK_H
#define ACIR_LIB_COMPILER_STRUCTUREDLINK_H

#include "SourceUnit.h"
#include "pycircuit/Dialect/GFIR/GFIROps.h"

namespace acir::compiler {

struct StructuredLinkUnit {
  mlir::ModuleOp body;
  mlir::ModuleOp header;
};

// What a structured link does with module references and cross-instance
// Method calls.
enum class HierarchyMode {
  // Close designs that need a transaction root, as before.
  Default,
  // Keep every selected definition, its Method bodies and reference
  // bindings. The package is flagged gfir.hierarchy and is re-read on its own
  // before it is returned. Nothing falls back to a closure.
  Preserve,
};

// Link the selected definition closure without running routed-ACIR lowering.
// The returned package owns all cloned operations; the input units remain
// unchanged. No output files are published by this routine.
mlir::FailureOr<mlir::OwningOpRef<mlir::ModuleOp>>
linkStructuredUnits(llvm::ArrayRef<StructuredLinkUnit> units,
                    llvm::StringRef top, ac::detail::EmitError emitError,
                    llvm::StringRef resetSemantics = "strict",
                    mlir::DictionaryAttr parameterOverrides = {},
                    llvm::StringRef execution = {},
                    HierarchyMode hierarchy = HierarchyMode::Default);

// Read-only admission of one already published Source ACIR body/interface pair.
mlir::LogicalResult
verifyStructuredSourceUnit(mlir::ModuleOp body, mlir::ModuleOp header,
                           ac::detail::EmitError emitError);

// Verify the native structured-package envelope and return its selected root.
// This intentionally does not pull the flow emitter into the linker library.
mlir::FailureOr<acir::gfir::ModuleOp>
verifyStructuredPackage(mlir::ModuleOp package,
                        ac::detail::EmitError emitError);

} // namespace acir::compiler

#endif // ACIR_LIB_COMPILER_STRUCTUREDLINK_H
