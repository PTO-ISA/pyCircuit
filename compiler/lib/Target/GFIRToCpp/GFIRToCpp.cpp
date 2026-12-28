#include "Target/GFIRToCpp/GFIRToCpp.h"

#include "Target/GFIRToCpp/Analysis/BuildModel.h"
#include "Target/GFIRToCpp/Emit/Emit.h"
#include "pycircuit/Analysis/GFIR/ProgramAnalysis.h"

#include <cstdlib>

namespace acir::gfir_to_cpp {

mlir::FailureOr<acir::target::EmitResult>
emitGFIRToCpp(mlir::ModuleOp package, bool staticLoopReuse) {
  // Only a hierarchy link retains the instance bindings needed for scheduling.
  if (!package->hasAttr("gfir.hierarchy"))
    return package.emitOpError(
        "behavioral C++ requires GFIR linked with --preserve-hierarchy");
  ac::HardwareAnalysis hardware(package);
  auto program = gfir::analyzeProgram(hardware, gfir::TableDemand::WholeRows);
  if (mlir::failed(program))
    return mlir::failure();
  if (!program->hierarchy || !program->transactions || !program->dependencies)
    return package.emitOpError(
        "behavioral C++ requires a bound execution plan");
  const char *parallel = std::getenv("PYC_PARALLEL_DEPTH");
  const long depth = parallel ? std::strtol(parallel, nullptr, 10) : 0;
  auto model = buildCppModel(hardware, *program, staticLoopReuse,
                             depth > 0 ? static_cast<unsigned>(depth) : 0);
  if (mlir::failed(model))
    return mlir::failure();
  return emitBundle(*model);
}

} // namespace acir::gfir_to_cpp
