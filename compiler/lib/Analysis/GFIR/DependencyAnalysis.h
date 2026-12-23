// SPDX-License-Identifier: BSD-3-Clause
#ifndef PYCIRCUIT_LIB_ANALYSIS_GFIR_DEPENDENCYANALYSIS_H
#define PYCIRCUIT_LIB_ANALYSIS_GFIR_DEPENDENCYANALYSIS_H

#include "Dialect/ACIR/SourceCheckBudget.h"
#include "pycircuit/Analysis/GFIR/ProgramAnalysis.h"

namespace acir::gfir {
mlir::LogicalResult analyzeDependencies(StructuredProgram &program,
                                       ac::detail::SourceCheckBudget &budget,
                                       TableDemand demand);
}
#endif
