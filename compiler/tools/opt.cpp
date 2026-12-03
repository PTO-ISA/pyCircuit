#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "pycircuit/Dialect/ACIR/GFIRPackageValidation.h"
#include "pycircuit/Dialect/ACIR/HWIRPackageValidation.h"
#include "pycircuit/Dialect/ACIR/TransactionalContracts.h"
#include "pycircuit/Dialect/GFIR/GFIRDialect.h"
#include "pycircuit/Dialect/GFIR/StructuredProgram.h"
#include "pycircuit/Dialect/SAC/SACDialect.h"
#include "pycircuit/Conversion/ACIRToGFIR.h"
#include "pycircuit/Conversion/GFIRToHWIR.h"
#include "pycircuit/Transforms/Passes.h"
#include "Compiler/SourceRuleWrites.h"
#include "Compiler/SourceMemoryBindings.h"

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/Dialect/SCF/IR/SCF.h"
#include "mlir/Tools/mlir-opt/MlirOptMain.h"
#include "mlir/Transforms/Passes.h"

int main(int argc, char **argv) {
  mlir::DialectRegistry dialects;
  dialects.insert<acir::ac::ACIRDialect, acir::gfir::GFIRDialect,
                  acir::sac::SACDialect, mlir::arith::ArithDialect,
                  mlir::func::FuncDialect, mlir::scf::SCFDialect>();
  acir::registerGFIRValidationPasses();
  acir::gfir::registerStructuredGFIRPasses();
  acir::registerHWIRValidationPasses();
  acir::registerACIRPasses();
  acir::registerACIRToGFIRPasses();
  acir::registerGFIRToHWIRPasses();
  acir::compiler::detail::registerSourceCompilerPasses();
  acir::compiler::detail::registerSourceBindingsPass();
  mlir::registerCanonicalizerPass();
  mlir::registerCSEPass();
  return mlir::asMainReturnCode(
      mlir::MlirOptMain(argc, argv, "pycircuit IR optimizer\n", dialects));
}
