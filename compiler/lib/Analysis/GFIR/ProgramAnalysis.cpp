// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit/Analysis/GFIR/ProgramAnalysis.h"

#include "Analysis/GFIR/DependencyAnalysis.h"
#include "Analysis/GFIR/TransactionAnalysis.h"
#include "Dialect/GFIR/StructuredVerification.h"
#include "pycircuit/Analysis/GFIR/TableAnalysis.h"
#include <utility>

namespace acir::gfir {

mlir::FailureOr<StructuredProgram> analyzeProgram(mlir::ModuleOp package,
                                                   TableDemand demand) {
  ac::HardwareAnalysis hardware(package);
  return analyzeProgram(hardware, demand);
}

mlir::FailureOr<StructuredProgram> analyzeProgram(ac::HardwareAnalysis &hardware,
                                                 TableDemand demand) {
  auto package = hardware.getPackage();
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

  if (mlir::failed(analyzeTables(package, hardware, program->tables)) ||
      mlir::failed(buildTableIndices(hardware, program->tables)))
    return mlir::failure();

  // Closed packages have no instance-bound Rule plan. For preserved
  // hierarchies, native accesses belong to the already bound transactions.
  if (program->hierarchy &&
      (mlir::failed(analyzeTransactions(*program, budget)) ||
       mlir::failed(analyzeQueues(*program, budget)) ||
       mlir::failed(analyzeClocks(*program, budget)) ||
       mlir::failed(analyzeMemories(*program, budget)) ||
       mlir::failed(analyzeDependencies(*program, budget, demand))))
    return mlir::failure();
  return program;
}

} // namespace acir::gfir
