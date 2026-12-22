#include "Target/GFIRToCpp/GFIRToCpp.h"

#include "Target/GFIRToCpp/Analysis/BuildModel.h"
#include "Target/GFIRToCpp/Emit/Emit.h"
#include "pycircuit/Analysis/GFIR/ProgramAnalysis.h"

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
  for (const auto &def : program->definitions)
    if (def.clocked && !def.clocked->memories.empty())
      return package.emitOpError("behavioral C++ does not support native memories");
  auto model = buildCppModel(hardware, *program, staticLoopReuse);
  if (mlir::failed(model))
    return mlir::failure();
  return emitBundle(*model);
}

} // namespace acir::gfir_to_cpp
