// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "pycircuit/Dialect/GFIR/StructuredProgram.h"

namespace acir::gfir {

/// Graph reads and local ordered reads need no hierarchy analysis. The
/// linker can fold them before paying for field and dependency analysis.
bool reuseUnboundReads(mlir::ModuleOp package);

/// After reuseUnboundReads, use verified bindings to revisit definitions
/// with ordered Method calls. On change the caller must discard the
/// borrowed program and verify the rewritten package.
bool reuseBoundReads(const StructuredProgram &program);

void registerReuseReadsPass();

} // namespace acir::gfir
