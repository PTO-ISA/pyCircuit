#ifndef PYCIRCUIT_GFIRTOCPP_EMITVALUES_H
#define PYCIRCUIT_GFIRTOCPP_EMITVALUES_H
#include "Target/GFIRToCpp/Model/TypedPlan.h"
namespace acir::gfir_to_cpp {
mlir::FailureOr<std::string>
typedExpression(const TypedPlan &plan, mlir::OpResult result,
                llvm::ArrayRef<std::string> arguments);
}
#endif
