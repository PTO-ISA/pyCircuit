// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "pycircuit/Dialect/GFIR/StructuredProgram.h"

namespace acir::gfir {

/// Verify one GFIR package and build the shared facts for its consumers.
/// The result borrows the IR. Reanalyze after rewriting the package.
mlir::FailureOr<StructuredProgram> analyzeProgram(
    mlir::ModuleOp package);

/// Passes use getAnalysis<ProgramAnalysis>() to share the same result until
/// a rewrite invalidates it. Direct callers own the result of analyzeProgram.
struct ProgramAnalysis {
  explicit ProgramAnalysis(mlir::ModuleOp package)
      : result(analyzeProgram(package)) {}
  mlir::FailureOr<StructuredProgram> result;
};

} // namespace acir::gfir
