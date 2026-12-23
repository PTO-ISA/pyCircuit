// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "Target/GFIRToCpp/Model/TypedPlan.h"

namespace acir::gfir_to_cpp {

// Indexed consumers can address the source of a view directly. An escaping
// view must instead be materialized once as its own logical table value.
bool indexedView(mlir::Operation *op);
mlir::Value tableSource(mlir::Operation *consumer, mlir::Value value);

mlir::FailureOr<std::string>
tableExpression(const TypedPlan &plan, mlir::OpResult result,
                llvm::ArrayRef<std::string> arguments);

} // namespace acir::gfir_to_cpp
