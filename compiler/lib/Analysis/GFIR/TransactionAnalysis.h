#ifndef PYCIRCUIT_LIB_ANALYSIS_GFIR_TRANSACTIONANALYSIS_H
#define PYCIRCUIT_LIB_ANALYSIS_GFIR_TRANSACTIONANALYSIS_H

#include "Dialect/ACIR/SourceCheckBudget.h"
#include "pycircuit/Dialect/GFIR/StructuredProgram.h"

namespace acir::gfir {
mlir::LogicalResult analyzeClocks(StructuredProgram &program,
                                  ac::detail::SourceCheckBudget &budget);
mlir::LogicalResult analyzeTransactions(StructuredProgram &program,
                                       ac::detail::SourceCheckBudget &budget);
mlir::LogicalResult analyzeQueues(StructuredProgram &program,
                                 ac::detail::SourceCheckBudget &budget);
mlir::LogicalResult analyzeMemories(StructuredProgram &program,
                                   ac::detail::SourceCheckBudget &budget);
}
#endif
