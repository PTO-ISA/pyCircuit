// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "pycircuit/Dialect/GFIR/StructuredProgram.h"
#include "llvm/ADT/SetVector.h"

namespace acir::gfir {

/// Only straight-line, fully classified Methods have a summary. A writer
/// may invalidate earlier reads but can never be eliminated as a query.
struct MethodAccess {
  llvm::SmallSetVector<mlir::Operation *, 4> reads, writes;
};

class ReadAnalysis {
public:
  explicit ReadAnalysis(const StructuredProgram &program);
  const MethodAccess *lookup(CallOp call) const;

private:
  bool summarize(const StructuredClocked &plan, MethodOp method,
                 MethodAccess &access) const;

  llvm::DenseMap<mlir::Operation *, mlir::Operation *> targets;
  llvm::DenseMap<mlir::Operation *, MethodAccess> summaries;
};

} // namespace acir::gfir
