// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "pycircuit/Dialect/GFIR/StructuredProgram.h"

namespace acir::gfir {

/// Consumers that materialize whole Table rows must account for every field
/// of a demanded packed Table, even when a reader projects just one member.
/// Ordinary Struct ports stay field-sensitive in both modes.
enum class TableDemand { Fields, WholeRows };

/// Verify one GFIR package and build the shared facts for its consumers.
/// The result borrows the IR. Reanalyze after rewriting the package.
mlir::FailureOr<StructuredProgram> analyzeProgram(
    mlir::ModuleOp package, TableDemand demand = TableDemand::Fields);
/// Reuse the caller's analysis for an unchanged package through emission.
mlir::FailureOr<StructuredProgram> analyzeProgram(ac::HardwareAnalysis &hardware,
                                                 TableDemand demand);

/// Passes use getAnalysis<ProgramAnalysis>() to share the same result until
/// a rewrite invalidates it. Direct callers own the result of analyzeProgram.
struct ProgramAnalysis {
  explicit ProgramAnalysis(mlir::ModuleOp package)
      : result(analyzeProgram(package)) {}
  mlir::FailureOr<StructuredProgram> result;
};

} // namespace acir::gfir
