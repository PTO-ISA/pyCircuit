// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "Dialect/ACIR/SourceCheckBudget.h"
#include "pycircuit/Dialect/GFIR/StructuredProgram.h"

namespace acir::gfir::detail {

/// Drop stale table facts, reanalyze the rewritten package and publish its
/// new table annotations. Never use the pre-rewrite analysis for this step.
mlir::LogicalResult verifyAfterRewrite(mlir::ModuleOp package);

/// Verify the package, select the root and analyze definitions in dependency
/// order. The resulting program still needs hierarchy and execution checks.
mlir::FailureOr<StructuredProgram>
analyzeDefinitions(mlir::ModuleOp package, ac::HardwareAnalysis &hardware,
                   ac::detail::SourceCheckBudget &budget);

mlir::LogicalResult
verifyExecutionContract(mlir::ModuleOp package, StructuredProgram &program,
                        ac::HardwareAnalysis &hardware,
                        ac::detail::SourceCheckBudget &budget);

} // namespace acir::gfir::detail
