#ifndef PYCIRCUIT_LIB_ANALYSIS_GFIR_TRANSACTIONANALYSIS_H
#define PYCIRCUIT_LIB_ANALYSIS_GFIR_TRANSACTIONANALYSIS_H

#include "Dialect/ACIR/SourceCheckBudget.h"
#include "pycircuit/Dialect/GFIR/StructuredProgram.h"
#include "llvm/ADT/STLFunctionalExtras.h"

namespace acir::gfir {
// One site in template space. A single site can drive multiple physical
// ports and can even contend with another lane of itself.
struct PhysicalDriver {
  unsigned transaction, step;
  analysis::Conditions::Id condition;
  const WriteRegion *region = nullptr; // Only state writes can merge in one Rule.
};

struct DriverConflict {
  unsigned first, second; // Indices in the supplied driver list.
  unsigned firstLane, secondLane, targetLane;
  bool indexed;
  void describe(mlir::InFlightDiagnostic &diagnostic) const;
};

mlir::LogicalResult checkDrivers(
    const StructuredHierarchy &hierarchy, TransactionAnalysis &analysis,
    ac::detail::SourceCheckBudget &budget, llvm::ArrayRef<PhysicalDriver> drivers,
    unsigned &capacity, uint64_t &comparisons,
    llvm::function_ref<mlir::LogicalResult(DriverConflict)> conflict);

mlir::LogicalResult analyzeTransactions(StructuredProgram &program,
                                       ac::detail::SourceCheckBudget &budget);
mlir::LogicalResult analyzeQueues(StructuredProgram &program,
                                 ac::detail::SourceCheckBudget &budget);
mlir::LogicalResult analyzeMemories(StructuredProgram &program,
                                   ac::detail::SourceCheckBudget &budget);
}
#endif
