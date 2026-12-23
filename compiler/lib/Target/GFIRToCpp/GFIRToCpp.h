#ifndef PYCIRCUIT_TARGET_GFIRTOCPP_GFIRTOCPP_H
#define PYCIRCUIT_TARGET_GFIRTOCPP_GFIRTOCPP_H

#include "Target/Common/EmitResult.h"
#include "llvm/Support/JSON.h"
#include "mlir/IR/BuiltinOps.h"

#include <string>

namespace acir::gfir_to_cpp {

// Validates a hierarchy-preserving GFIR package against the subset this backend
// translates, builds its behavioral model and generates the split-file C++
// project. An operation outside the subset is diagnosed at its own location
// and stops the emission.
mlir::FailureOr<acir::target::EmitResult>
emitGFIRToCpp(mlir::ModuleOp package, bool staticLoopReuse = true);

// A diagnostic projection of the same verified plan used for emission.
mlir::FailureOr<std::string> describeSchedule(mlir::ModuleOp package,
                                              bool staticLoopReuse = true);

// The project in the JSON layout the Python reader unpacks: the fields every
// output reports, then the behavioral ones (layout, root_cpp_name, the
// support, system and driver files) and the module files grouped by source.
mlir::FailureOr<llvm::json::Object>
buildGFIRCppJson(const acir::target::EmitResult &result);

// The same project as one translation unit: the support header, the module
// headers, the system header, the module implementations and the system
// implementation, each kind with the definitions a module instantiates
// first. The driver stays a file of its own.
mlir::FailureOr<std::string>
renderGFIRCppSource(const acir::target::EmitResult &result);

} // namespace acir::gfir_to_cpp

#endif
