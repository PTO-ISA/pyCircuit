// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit/Analysis/GFIR/ProgramAnalysis.h"

#include "Analysis/GFIR/DependencyAnalysis.h"
#include "Analysis/GFIR/TransactionAnalysis.h"
#include "Dialect/GFIR/StructuredVerification.h"
#include <utility>

namespace acir::gfir {

mlir::FailureOr<StructuredProgram> analyzeProgram(mlir::ModuleOp package) {
  // Keep the same symbol/type queries and work budget across all phases.
  ac::HardwareAnalysis hardware(package);
  ac::detail::SourceCheckBudget budget{{}};
  auto program = detail::analyzeDefinitions(package, hardware, budget);
  if (mlir::failed(program))
    return mlir::failure();

  // Definitions describe formal receivers. Resolve actual instances once,
  // before any transaction or resource analysis uses them.
  if (package->hasAttr("gfir.hierarchy")) {
    auto hierarchy = bindStructuredHierarchy(package, *program);
    if (mlir::failed(hierarchy))
      return mlir::failure();
    program->hierarchy = std::move(*hierarchy);
  }
  if (mlir::failed(detail::verifyExecutionContract(package, *program, hardware,
                                                  budget)))
    return mlir::failure();

  if (program->hierarchy &&
      (mlir::failed(analyzeTransactions(*program, budget)) ||
       mlir::failed(analyzeQueues(*program, budget)) ||
       mlir::failed(analyzeDependencies(*program, budget))))
    return mlir::failure();
  return program;
}

} // namespace acir::gfir
