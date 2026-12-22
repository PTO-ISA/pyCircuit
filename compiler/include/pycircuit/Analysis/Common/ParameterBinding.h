#ifndef PYCIRCUIT_ANALYSIS_COMMON_PARAMETERBINDING_H
#define PYCIRCUIT_ANALYSIS_COMMON_PARAMETERBINDING_H

#include "pycircuit/Dialect/ACIR/HardwareAnalysisContext.h"
#include "mlir/IR/Diagnostics.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include <variant>

namespace acir::analysis {

/// Declarations use dictionaries (name, optional default) and type names.
/// Positional actuals use integer expressions and TypeAttrs in the same order.
struct ParameterList {
  mlir::ArrayAttr integers;
  mlir::ArrayAttr types;

  static ParameterList declarations(mlir::DictionaryAttr attrs);
};

/// A dictionary represents sparse keyword arguments, including root overrides.
using ParameterArguments = std::variant<ParameterList, mlir::DictionaryAttr>;

struct IntegerArgument {
  mlir::StringAttr name;
  mlir::Attribute value;
  const ac::HardwareBindings &scope;
  bool fromDefault;
};

/// Keep each caller's diagnostics at its original source location.
struct ParameterDiagnostics {
  llvm::StringRef arity = "instance parameter arity mismatch";
  llvm::StringRef invalidType = "invalid instance type arguments";
  llvm::StringRef missingInteger = "missing required static parameter";
  llvm::StringRef unknownName = "unknown or repeated instance parameter";
};

/// A caller without a materialized definition (source import) may omit owner.
/// Explicit instance arguments are resolved in parent. Defaults and root
/// arguments see only the bindings already established in declaration order.
/// Resolvers decide whether to preserve an expression or demand a closed value.
mlir::FailureOr<ac::HardwareBindings> bindParameters(
    mlir::Operation *owner, ParameterList formals, ParameterArguments actuals,
    const ac::HardwareBindings *parent,
    llvm::function_ref<mlir::InFlightDiagnostic()> error,
    llvm::function_ref<mlir::FailureOr<mlir::Attribute>(IntegerArgument)>
        resolveInteger,
    llvm::function_ref<mlir::FailureOr<mlir::Type>(mlir::Type)> resolveType = {},
    ParameterDiagnostics diagnostics = {});

/// Only consumers serializing actuals or constructing a specialization key
/// need to materialize the positional form of a successful binding.
ParameterList orderedParameters(mlir::MLIRContext *context,
                                ParameterList formals,
                                const ac::HardwareBindings &bindings);

} // namespace acir::analysis
#endif
