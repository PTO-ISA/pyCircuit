// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "pycircuit/Conversion/GFIRToHWIR.h"

namespace acir::detail {

/// An empty successful result means the input is already a scalar graph.
/// Only the hardware path needs to allocate this private concrete graph.
mlir::FailureOr<mlir::OwningOpRef<mlir::ModuleOp>>
materializeConstruction(mlir::ModuleOp package,
                        ac::detail::SourceCheckBudget *linkBudget);

} // namespace acir::detail
