#ifndef PYCIRCUIT_TARGET_GFIRTOCPP_ANALYSIS_BUILDMODEL_H
#define PYCIRCUIT_TARGET_GFIRTOCPP_ANALYSIS_BUILDMODEL_H

#include "Target/GFIRToCpp/Model/CppModel.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/Support/LogicalResult.h"

namespace acir::ac {
class HardwareAnalysis;
}

namespace acir::gfir {
struct StructuredProgram;
}

namespace acir::gfir_to_cpp {

// Reads one verified structured GFIR package into the model the emitters
// print: the definitions, the root, every call bound to the instance and
// Method it reaches, and the Work, Xfer and Reset plans of each definition.
// An operation outside the subset this backend translates is diagnosed at
// its own location and stops the analysis.
mlir::FailureOr<CppModel> buildCppModel(
    const ac::HardwareAnalysis &hardware, const gfir::StructuredProgram &program,
    bool staticLoopReuse = true, unsigned parallelDepth = 0);

// The last step of buildCppModel: the observation slots of the instance tree
// below the root, in instance order.
mlir::LogicalResult planObservations(CppModel &model);

} // namespace acir::gfir_to_cpp

#endif
