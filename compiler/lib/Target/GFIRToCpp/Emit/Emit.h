#ifndef PYCIRCUIT_TARGET_GFIRTOCPP_EMIT_EMIT_H
#define PYCIRCUIT_TARGET_GFIRTOCPP_EMIT_EMIT_H

#include "Target/Common/EmitResult.h"
#include "Target/GFIRToCpp/Model/CppModel.h"
#include "llvm/ADT/StringRef.h"
#include "mlir/Support/LogicalResult.h"

#include <string>

namespace acir::gfir_to_cpp {

// EmitSystem.cpp: the public entry, the root adapter, the driver and the
// model configuration.
std::string emitSystemHeader();
mlir::FailureOr<std::string> emitSystemSource(const CppModel &model);
std::string emitDriver();
llvm::StringRef simulationConfig();

// EmitBundle.cpp: every file of the project, registered once.
mlir::FailureOr<acir::target::EmitResult> emitBundle(const CppModel &model);

} // namespace acir::gfir_to_cpp

#endif
